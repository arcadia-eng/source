#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "push.h"
#include "hash.h"
#include "refs.h"
#include "util.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HEADS "refs/heads/"
#define HEADS_LEN (sizeof HEADS - 1)
#define TAGS "refs/tags/"
#define TIMEOUT 120000

typedef struct {
    const char *spec;
    source_oid old, tip;
    bool force, ok;
    char src[512], dst[512], tracking[1024];
} update;

enum { LOCAL, REMOTE, SKIP = 2, TREE = 4, PACKED = 8 };
enum { BUCKETS = 16384 };

typedef struct object object;
struct object {
    object *next, *chain;
    source_oid oid;
    unsigned flags;
};

typedef struct {
    object *first, **tail;
    unsigned count, pending;
    bool full_history;
    source_arena arena;
    object *buckets[BUCKETS];
} graph;

enum { QUIET, FORCE, DRY, UPSTREAM, REMOVE, ATOMIC, OPTIONS };
enum { REPORT, DELETES, TRANSACTION, CAPS };

typedef struct {
    const char *lease;
    update *refs, *end;
    bool opt[OPTIONS], cap[CAPS], http, format, json;
    source_buf request;
    source_odb odb;
    source_push_remote target;
    source_packet_reader reader;
    graph objects;
    char line[65536];
} push;

static bool starts(const char *s, const char *prefix) {
    return !strncmp(s, prefix, strlen(prefix));
}

static bool matches(const char *s, size_t n, const char *name) {
    return !strncmp(s, name, n) && !name[n];
}

static int resolve(push *p, const char *name, source_oid *oid) {
    return source_refs_resolve_ref(p->target.repo.git_dir, p->target.repo.common_dir, p->target.alg, name, oid);
}

static bool qualify(update *u, const char *prefix, const char *name) {
    return (size_t)snprintf(u->dst, sizeof u->dst, "%s%s", starts(name, "refs/") ? "" : prefix, name) < sizeof u->dst;
}

static bool refspec(push *p, update *u) {
    const char *arg = u->spec;
    u->force = p->opt[FORCE] || *arg == '+';
    arg += *arg == '+';
    char *dst = source_arena_strndup(&p->target.storage, arg, strlen(arg));
    if (!dst) return false;
    const char *name = p->opt[REMOVE] ? "" : strsep(&dst, ":");
    if (!dst) dst = u->src;
    u->old.len = u->tip.len = (uint8_t)source_oid_rawsz(p->target.alg);
    if (*name) {
        if (!strcmp(name, "HEAD")) {
            if (source_refs_read_head(p->target.repo.git_dir, p->target.repo.common_dir, p->target.alg, &u->tip, u->src, sizeof u->src)) return false;
        } else if (source_oid_from_hex(name, strlen(name), p->target.alg, &u->tip)) {
            if (!source_refs_is_valid_branch_name(name)) return false;
            bool full = starts(name, "refs/");
            for (int i = 0; i < (full ? 1 : 2); i++) {
                if (!qualify(u, i ? TAGS : HEADS, name)) return false;
                source_oid oid;
                int rc = resolve(p, u->dst, &oid);
                if (rc == SOURCE_ERR_NOTFOUND) continue;
                if (rc || *u->src) return false;
                u->tip = oid;
                strcpy(u->src, u->dst);
            }
            if (!*u->src) return false;
        }
        if (source_oid_is_zero(&u->tip)) return false;
    }
    if (!source_refs_is_valid_branch_name(dst) || !qualify(u, starts(u->src, TAGS) ? TAGS : HEADS, dst)) return false;
    if (starts(u->dst, HEADS) && p->target.name) {
        int n = snprintf(u->tracking, sizeof u->tracking, "refs/remotes/%s/%s", p->target.name, u->dst + HEADS_LEN);
        if ((size_t)n >= sizeof u->tracking || !strcmp(u->dst + HEADS_LEN, "HEAD")) return false;
    }
    if (p->opt[UPSTREAM] && (!starts(u->src, HEADS) || !*u->tracking || strpbrk(u->src, "\"") ||
        strpbrk(p->target.name, "\"#;"))) return false;
    return true;
}

static void init_graph(graph *g) {
    g->arena.default_block_size = 16384;
    g->tail = &g->first;
}

static bool enqueue(graph *g, const source_oid *oid, unsigned flags) {
    object **head = &g->buckets[source_get_be16(oid->bytes) % BUCKETS];
    for (object *o = *head; o; o = o->chain) {
        if (!source_oid_eq(&o->oid, oid)) continue;
        if (flags == TREE && (o->flags & REMOTE)) o->flags |= SKIP;
        return true;
    }
    object *o = source_arena_alloc(&g->arena, sizeof *o, _Alignof(object));
    if (!o || ++g->count > (1u << 22)) return false;
    o->next = NULL;
    o->chain = *head;
    o->oid = *oid;
    o->flags = flags;
    *head = o;
    *g->tail = o;
    g->tail = &o->next;
    g->pending += !(flags & REMOTE);
    return true;
}

static bool children(push *p, graph *g, source_obj_type type, const uint8_t *s, size_t n, bool parents, unsigned remote) {
    source_oid oid;
    if (type == SOURCE_OBJ_COMMIT) {
        if (!source_refs_take_oid(&p->odb, &s, &n, "tree ", &oid) || (!parents && !enqueue(g, &oid, remote | TREE))) return false;
        while (source_refs_take_oid(&p->odb, &s, &n, "parent ", &oid))
            if (!enqueue(g, &oid, remote && !g->full_history ? REMOTE | SKIP : remote)) return false;
        return true;
    }
    if (parents) return false;
    if (type == SOURCE_OBJ_TAG)
        return source_refs_take_oid(&p->odb, &s, &n, "object ", &oid) && enqueue(g, &oid, remote);
    if (type != SOURCE_OBJ_TREE) return type == SOURCE_OBJ_BLOB;
    size_t raw = source_oid_rawsz(p->target.alg);
    oid.len = (uint8_t)raw;
    while (n) {
        const uint8_t *end = memchr(s, 0, n);
        if (!end || (size_t)(end - s) + 1 + raw > n) return false;
        size_t used = (size_t)(end - s) + 1 + raw;
        if (memcmp(s, "160000 ", 7)) {
            memcpy(oid.bytes, end + 1, raw);
            if (!enqueue(g, &oid, remote | (*s == '4' || *s == '0' ? TREE : SKIP))) return false;
        }
        s += used;
        n -= used;
    }
    return true;
}

typedef struct {
    source_hash_ctx hash;
    size_t pos;
} pack_writer;

static bool send_buffer(push *p) {
    if (source_net_stream_write(p->reader.conn, p->request.data, p->request.len, TIMEOUT)) return false;
    source_buf_reset(&p->request);
    return true;
}

static unsigned reverse_code(unsigned code, unsigned width) {
    code = ((code & 0x5555) << 1) | ((code >> 1) & 0x5555);
    code = ((code & 0x3333) << 2) | ((code >> 2) & 0x3333);
    code = ((code & 0x0f0f) << 4) | ((code >> 4) & 0x0f0f);
    return (unsigned)__builtin_bswap16((uint16_t)code) >> (16 - width);
}

typedef struct {
    uint64_t bits;
    unsigned used;
} bit_writer;

static inline __attribute__((always_inline)) void emit(bit_writer *w, unsigned value, unsigned width) {
    w->bits |= (uint64_t)value << w->used;
    w->used += width;
}

static size_t fixed_block(uint8_t *dst, const uint8_t *data, size_t n, bool last) {
    uint16_t positions[4096] = {0};
    size_t written = 0;
    bit_writer w = {.bits = 2u | last, .used = 3};
    for (size_t i = 0; i < n;) {
        if (written + 8 >= n || (i >= 1024 && written >= i)) return 0;
        size_t prev = i;
        if (n - i >= 4) {
            uint32_t word;
            memcpy(&word, data + i, 4);
            unsigned slot = (word * 2654435761u) >> 20;
            prev = positions[slot];
            positions[slot] = (uint16_t)i;
            if (i - prev > 32768 || memcmp(data + prev, data + i, 4)) prev = i;
        }
        if (prev == i) {
            unsigned byte = data[i++];
            unsigned width = byte < 144 ? 8 : 9;
            emit(&w, reverse_code(byte + (byte < 144 ? 48 : 256), width), width);
        } else {
            size_t end = n - i < 258 ? n - i : 258;
            unsigned len = 4;
            while (len < end && data[i + len] == data[prev + len]) len++;
            unsigned offset = len - 3;
            unsigned extra = offset < 8 || len == 258 ? 0 : 29u - (unsigned)__builtin_clz(offset);
            unsigned symbol = len == 258 ? 285 : 257 + (offset >> extra) + 4 * extra;
            unsigned width = symbol < 280 ? 7 : 8;
            unsigned code = symbol < 280 ? symbol - 256 : symbol - 88;
            emit(&w, reverse_code(code, width), width);
            emit(&w, offset & ((1u << extra) - 1), extra);
            unsigned distance = (unsigned)(i - prev - 1);
            extra = distance < 4 ? 0 : 30u - (unsigned)__builtin_clz(distance);
            emit(&w, reverse_code((distance >> extra) + 2 * extra, 5), 5);
            emit(&w, distance & ((1u << extra) - 1), extra);
            i += len;
        }
        while (w.used >= 8) {
            dst[written++] = (uint8_t)w.bits;
            w.bits >>= 8;
            w.used -= 8;
        }
    }
    if (written + 7 >= n) return 0;
    emit(&w, 0, 7);
    if (!last) emit(&w, 0, 3);
    for (unsigned i = 0; i < w.used; i += 8) dst[written++] = (uint8_t)(w.bits >> i);
    if (!last) {
        memcpy(dst + written, "\0\0\xff\xff", 4);
        written += 4;
    }
    return written;
}

static bool entry(push *p, pack_writer *out, source_obj_type type, const uint8_t *data, size_t len) {
    source_buf *b = &p->request;
    uint8_t header[12];
    size_t n = 0;
    uint8_t byte = (uint8_t)(((unsigned)type << 4) | (len & 15));
    for (size_t size = len >> 4; size; size >>= 7) {
        header[n++] = byte | 128;
        byte = (uint8_t)(size & 127);
    }
    header[n++] = byte;
    header[n++] = 0x78;
    header[n++] = 1;
    if (source_buf_append(b, header, n)) return false;
    uint32_t a = 1;
    uint64_t sum = 0;
    do {
        size_t k = len > 65535 ? 65535 : len;
        if (source_buf_reserve(b, k + 5)) return false;
        uint8_t *dst = (uint8_t *)b->data + b->len;
        size_t size = k >= 128 ? fixed_block(dst, data, k, k == len) : 0;
        if (size) b->len += size;
        else {
            dst[0] = k == len;
            dst[1] = (uint8_t)k;
            dst[2] = (uint8_t)(k >> 8);
            dst[3] = (uint8_t)~k;
            dst[4] = (uint8_t)(~k >> 8);
            if (k) memcpy(dst + 5, data, k);
            b->len += k + 5;
        }
        if (out && !p->http && b->len >= 65536) {
            source_hash_update(&out->hash, b->data + out->pos, b->len - out->pos);
            if (!send_buffer(p)) return false;
            out->pos = 0;
        }
        size_t i = 0;
        for (; i + 4 <= k; i += 4) {
            sum += 4 * a + 4u * data[0] + 3u * data[1] + 2u * data[2] + data[3];
            a += (uint32_t)data[0] + data[1] + data[2] + data[3];
            data += 4;
        }
        for (; i < k; i++) {
            a += *data++;
            sum += a;
        }
        a %= 65521;
        sum %= 65521;
        len -= k;
    } while (len);
    source_put_be32(header, (uint32_t)sum << 16 | a);
    return !source_buf_append(b, header, 4);
}

static bool walk(push *p, graph *g, const source_oid *ancestor) {
    for (object *o = g->first; o; o = o->next) {
        if (ancestor && source_oid_eq(ancestor, &o->oid)) return true;
        if (o->flags & SKIP) continue;
        o->flags |= SKIP;
        unsigned remote = o->flags & REMOTE;
        source_obj_type type;
        uint8_t *data;
        size_t len;
        if (source_odb_read(&p->odb, &o->oid, &type, &data, &len)) {
            if (remote) continue;
            return false;
        }
        bool ok = children(p, g, type, data, len, ancestor != NULL, remote);
        if (ok && !ancestor && !remote && !p->opt[DRY] &&
            (p->http || (len <= 65536 && p->request.len < 65536))) {
            ok = entry(p, NULL, type, data, len);
            o->flags |= PACKED;
        }
        free(data);
        if (!ok) return false;
    }
    return !ancestor;
}

static const char *check(push *p, update *u) {
    if (p->lease) {
        size_t n = strcspn(p->lease, ":");
        const char *name = starts(u->dst, HEADS) ? u->dst + HEADS_LEN : u->dst;
        if (!n || matches(p->lease, n, name) || matches(p->lease, n, u->dst)) {
            source_oid expect = {.len = u->old.len};
            const char *value = p->lease + n;
            if (*value) {
                ++value;
                if (*value && source_oid_from_hex(value, strlen(value), p->target.alg, &expect) &&
                    (strcmp(value, "HEAD") || resolve(p, value, &expect))) return "Invalid lease";
            } else {
                if (!*u->tracking) return "Missing tracking ref";
                int rc = resolve(p, u->tracking, &expect);
                if (rc && rc != SOURCE_ERR_NOTFOUND) return "Cannot read tracking ref";
            }
            if (!source_oid_eq(&expect, &u->old)) return "Stale lease";
            u->force = true;
        }
    }
    if (source_oid_is_zero(&u->tip)) return source_oid_is_zero(&u->old) ? "Remote ref not found" : NULL;
    if (u->force || source_oid_is_zero(&u->old)) {
        p->objects.full_history = true;
        return NULL;
    }
    if (source_oid_eq(&u->old, &u->tip)) return NULL;
    graph *g = calloc(1, sizeof *g);
    if (!g) return "Out of memory";
    init_graph(g);
    bool ff = !starts(u->dst, TAGS) && enqueue(g, &u->tip, LOCAL) && walk(p, g, &u->old);
    source_arena_free(&g->arena);
    free(g);
    return ff ? NULL : "Rejected: non-fast-forward";
}

static bool pack(push *p) {
    source_buf *b = &p->request;
    pack_writer out = {.pos = b->len};
    uint8_t header[12] = "PACK\0\0\0\2";
    if (source_buf_append(b, header, sizeof header) || !walk(p, &p->objects, NULL)) return false;
    source_put_be32((uint8_t *)b->data + out.pos + 8, p->objects.pending);
    source_hash_init(&out.hash, p->target.alg, false);
    for (object *o = p->objects.first; o; o = o->next) {
        if (o->flags & (REMOTE | PACKED)) continue;
        uint8_t *data;
        size_t len;
        source_obj_type type;
        if (source_odb_read(&p->odb, &o->oid, &type, &data, &len)) return false;
        bool ok = entry(p, &out, type, data, len);
        free(data);
        if (!ok) return false;
    }
    source_oid digest;
    source_hash_update(&out.hash, b->data + out.pos, b->len - out.pos);
    return !source_hash_final(&out.hash, &digest) && !source_buf_append(b, digest.bytes, digest.len);
}

static update *lookup(push *p, const char *name) {
    for (update *u = p->refs; u < p->end; u++)
        if (!strcmp(u->dst, name)) return u;
    return NULL;
}

static bool receive(push *p, bool status) {
    char *line = p->line;
    if (p->http && !source_receive_request(&p->reader, status ? &p->request : NULL, TIMEOUT)) return false;
    if (status || p->http) {
        if (source_read_packet(&p->reader, line) <= 4 || strcmp(line, status ? "unpack ok\n" : "# service=git-receive-pack\n"))
            return false;
        if (!status && source_read_packet(&p->reader, line)) return false;
    }
    size_t hex = source_oid_hexsz(p->target.alg);
    int n;
    while ((n = source_read_packet(&p->reader, line)) > 4) {
        n -= 4;
        if (status) {
            source_trim_ws_end(line);
            if (starts(line, "ng ")) {
                if (!p->json) fprintf(stderr, "%s\n", line + 3);
            } else if (starts(line, "ok ")) {
                update *u = lookup(p, line + 3);
                if (u) u->ok = true;
            } else return false;
            continue;
        }
        if (!strcmp(line, "version 1\n")) continue;
        source_oid oid;
        if ((size_t)n <= hex + 1 || line[hex] != ' ' || source_oid_from_hex(line, hex, p->target.alg, &oid)) return false;
        char *name = line + hex + 1, *caps = name + strlen(name);
        if (caps < line + n) {
            ++caps;
            for (char *s; (s = strsep(&caps, " \n"));) {
                int k = source_word_index(s, "report-status\0delete-refs\0atomic\0");
                if (k >= 0) p->cap[k] = true;
                else if (starts(s, "object-format=")) {
                    if (strcmp(s + 14, source_hash_name(p->target.alg))) return false;
                    p->format = true;
                }
            }
        }
        source_trim_ws_end(name);
        if (!source_oid_is_zero(&oid) && !enqueue(&p->objects, &oid, REMOTE)) return false;
        update *u = lookup(p, name);
        if (u) u->old = oid;
    }
    return !n && p->cap[REPORT];
}

static int execute(push *p, bool atomic) {
    init_graph(&p->objects);
    if (source_net_connect(&p->reader.conn, &p->target.url, p->target.control, TIMEOUT) || !receive(p, false))
        return source_error(p->json, "Cannot read receive-pack advertisement", 1);
    if (atomic && !p->cap[TRANSACTION]) return SOURCE_ERR_FALLBACK;
    bool need_pack = false;
    graph *g = &p->objects;
    source_buf *b = &p->request;
    for (update *u = p->refs; u < p->end; u++) {
        const char *error = check(p, u);
        if (error) {
            if (!p->http) (void)source_net_stream_write(p->reader.conn, "0000", 4, TIMEOUT);
            return source_error(p->json, error, 1);
        }
        if (source_oid_eq(&u->old, &u->tip)) {
            u->ok = true;
            continue;
        }
        if (source_oid_is_zero(&u->tip)) {
            if (!p->cap[DELETES]) return SOURCE_ERR_FALLBACK;
        } else need_pack = true;
        char old[65], tip[65];
        source_oid_to_hex(&u->old, old);
        source_oid_to_hex(&u->tip, tip);
        size_t pos = b->len;
        if (source_buf_appendf(b, "0000%s %s %s", old, tip, u->dst) ||
            (!pos && source_buf_appendf(b, "%creport-status%s%s%s", 0,
                atomic ? " atomic" : "",
                p->format ? " object-format=" : "", p->format ? source_hash_name(p->target.alg) : "")) ||
            source_buf_append_ch(b, '\n')) return 1;
        char hdr[5];
        snprintf(hdr, sizeof hdr, "%04x", (unsigned)(b->len - pos) & 65535u);
        memcpy(b->data + pos, hdr, 4);
    }
    if (need_pack) {
        if (g->full_history && !walk(p, g, NULL)) return SOURCE_ERR_FALLBACK;
        for (update *u = p->refs; u < p->end; u++)
            if (!u->ok && !source_oid_is_zero(&u->tip) && !enqueue(g, &u->tip, LOCAL)) return 1;
        if (p->opt[DRY] && !walk(p, g, NULL)) return source_error(p->json, "Cannot read local objects", 1);
    }
    if (!b->len || p->opt[DRY]) {
        if (!p->http && source_net_stream_write(p->reader.conn, "0000", 4, TIMEOUT)) return 1;
    } else if (source_buf_append_str(b, "0000") || (need_pack && !pack(p)) ||
               (!p->http && !send_buffer(p)) || !receive(p, true)) {
        return source_error(p->json, "Receive-pack failed", 1);
    }
    bool rejected = false, failed = false;
    for (update *u = p->refs; u < p->end; u++) {
        if (!p->opt[DRY] && !u->ok) rejected = true;
        else if (!p->opt[DRY] && !source_push_track(&p->target, u->tracking, &u->tip,
                p->opt[UPSTREAM] ? u->src + HEADS_LEN : NULL, u->dst)) failed = true;
        else if (!p->json && !p->opt[QUIET]) fprintf(stderr, "%s%s\n", p->opt[DRY] ? "Dry run: " : "", u->dst);
    }
    if (failed) return source_error(p->json, "Remote accepted push, but local tracking update failed", 1);
    if (rejected) return source_error(p->json, "Remote rejected push", 1);
    if (p->json) printf("{\"ok\":true,\"dryRun\":%s,\"objects\":%u}\n", p->opt[DRY] ? "true" : "false", g->pending);
    return 0;
}

static int command(push *p, int argc, char **argv) {
    p->refs = calloc((size_t)argc + 1, sizeof *p->refs);
    if (!p->refs) return 1;
    update *next = p->refs;
    for (int i = 1; i < argc; i++) {
        char *arg = argv[i];
        int k = source_word_index(arg, "--quiet\0--force\0--dry-run\0--set-upstream\0--delete\0--atomic\0-q\0-f\0-n\0-u\0");
        if (k >= 0) p->opt[k % OPTIONS] = true;
        else if (*arg != '-') {
            if (!p->target.name) p->target.name = arg;
            else next++->spec = arg;
        } else {
            if (p->lease || !starts(arg, "--force-with-lease")) return SOURCE_ERR_FALLBACK;
            arg += sizeof "--force-with-lease" - 1;
            if (*arg && (*arg++ != '=' || *arg == ':')) return SOURCE_ERR_FALLBACK;
            p->lease = arg;
        }
    }
    if (!p->target.name) p->target.name = "origin";
    if (next == p->refs) {
        if (p->opt[REMOVE]) return SOURCE_ERR_FALLBACK;
        next++->spec = "HEAD";
    }
    if (!source_push_prepare(&p->target)) return SOURCE_ERR_FALLBACK;
    p->http = p->target.url.scheme <= SOURCE_NET_HTTPS;
    for (p->end = p->refs; p->end < next; p->end++)
        if (!refspec(p, p->end) || lookup(p, p->end->dst)) return SOURCE_ERR_FALLBACK;
    if (source_odb_prepare(&p->odb, p->target.repo.common_dir, p->target.alg)) return SOURCE_ERR_FALLBACK;
    void (*prev)(int) = signal(SIGPIPE, SIG_IGN);
    int rc = execute(p, p->opt[ATOMIC]);
    if (prev != SIG_ERR) signal(SIGPIPE, prev);
    source_odb_close(&p->odb);
    return rc;
}

int source_cmd_push(int argc, char **argv, bool json) {
    push *p = calloc(1, sizeof *p);
    if (!p) return 1;
    p->json = json;
    int rc = command(p, argc, argv);
    source_net_finish(p->reader.conn);
    source_buf_free(&p->request);
    source_buf_free(&p->reader.body);
    source_arena_free(&p->target.storage);
    source_arena_free(&p->objects.arena);
    free(p->refs);
    free(p);
    return rc;
}
