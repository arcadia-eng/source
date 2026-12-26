#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "push.h"
#include "hash.h"
#include "refs.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool source_is_ancestor(source_odb *odb, const source_oid *old, const source_oid *tip);
bool source_push_core(const char *key, const char *value);
bool source_visit_refs(const source_repo *r, source_hash_alg format, const char *prefix,
                       bool (*visit)(void *, const char *, const source_oid *), void *ctx);

#define HEADS "refs/heads/"
#define HEADS_LEN (sizeof HEADS - 1)
#define TAGS "refs/tags/"
#define TIMEOUT 120000

typedef struct {
    const char *spec, *reason, *rejection;
    size_t order;
    source_oid old, tip;
    bool force, ok, raw, forced;
    char src[512], dst[512], tracking[1024];
} update;

enum { LOCAL, REMOTE, SKIP = 2, TREE = 4, PACKED = 8 };
enum { BUCKETS = 16384 };

typedef struct object object;
struct object {
    object *next, *chain;
    source_oid oid;
    unsigned flags;
    uint32_t path;
};

typedef struct {
    object *obj;
    size_t pos;
    unsigned depth;
} delta_base;

enum { SLOTS = 8192, DELTA_MAX = 1 << 24 };

typedef struct {
    object *first, **tail;
    unsigned count, pending;
    bool full_history;
    source_arena arena;
    object *buckets[BUCKETS];
    delta_base bases[SLOTS];
} graph;

enum { QUIET, FORCE, DRY, UPSTREAM, REMOVE, ATOMIC, OPTIONS };
enum { REPORT, DELETES, TRANSACTION, OFFSET, THIN, NO_THIN, CAPS };

typedef struct {
    const char *lease;
    update *refs, *end;
    size_t capacity;
    bool opt[OPTIONS], cap[CAPS], http, format, json, porcelain;
    source_buf request;
    source_odb odb;
    source_push_remote target;
    source_packet_reader reader;
    graph objects;
    char line[65536];
} push;

extern bool source_hooks_disabled;
static size_t abbrev;

bool source_push_core(const char *key, const char *value) {
    if (source_str_eq_ci(key, "hookspath")) return source_hooks_disabled;
    if (source_str_eq_ci(key, "abbrev")) {
        if (source_str_eq_ci(value, "auto")) abbrev = 0;
        else if (source_str_eq_ci(value, "no")) abbrev = 64;
        else {
            long n = strtol(value, NULL, 10);
            if (n < 4 || n > 64 || value[strspn(value, "0123456789")]) return false;
            abbrev = (size_t)n;
        }
    }
    return true;
}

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

static bool tracking(push *p, update *u) {
    if (starts(u->dst, HEADS) && p->target.name) {
        int n = snprintf(u->tracking, sizeof u->tracking, "refs/remotes/%s/%s", p->target.name, u->dst + HEADS_LEN);
        if ((size_t)n >= sizeof u->tracking || !strcmp(u->dst + HEADS_LEN, "HEAD")) return false;
    }
    if (p->opt[UPSTREAM] && (!starts(u->src, HEADS) || !*u->tracking || strpbrk(u->src, "\"") ||
        strpbrk(p->target.name, "\"#;"))) return false;
    return true;
}

static bool refspec(push *p, update *u) {
    const char *arg = u->spec;
    u->old.len = u->tip.len = (uint8_t)source_oid_rawsz(p->target.alg);
    if (p->opt[REMOVE]) {
        if (!source_refs_is_valid_branch_name(arg) || strlen(arg) >= sizeof u->dst) return false;
        strcpy(u->dst, arg);
        return true;
    }
    u->force = p->opt[FORCE] || *arg == '+';
    arg += *arg == '+';
    char *dst = source_arena_strndup(&p->target.storage, arg, strlen(arg));
    if (!dst) return false;
    const char *name = strsep(&dst, ":");
    if (!dst) dst = u->src;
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
        } else {
            if (dst == u->src) return false;
            strcpy(u->src, name);
            u->raw = true;
        }
        if (source_oid_is_zero(&u->tip)) return false;
    }
    if (!source_refs_is_valid_branch_name(dst) || !qualify(u, starts(u->src, TAGS) ? TAGS : HEADS, dst)) return false;
    return tracking(p, u);
}

static void init_graph(graph *g) {
    g->arena.default_block_size = 16384;
    g->tail = &g->first;
}

static object *find_object(const graph *g, const source_oid *oid) {
    for (object *o = g->buckets[source_get_be16(oid->bytes) % BUCKETS]; o; o = o->chain)
        if (source_oid_eq(&o->oid, oid)) return o;
    return NULL;
}

static bool enqueue(graph *g, const source_oid *oid, unsigned flags, uint32_t path) {
    object *found = find_object(g, oid);
    if (found) {
        if (flags == TREE && (found->flags & REMOTE)) found->flags |= SKIP;
        return true;
    }
    object **head = &g->buckets[source_get_be16(oid->bytes) % BUCKETS];
    object *o = source_arena_alloc(&g->arena, sizeof *o, _Alignof(object));
    if (!o || ++g->count > (1u << 22)) return false;
    o->next = NULL;
    o->chain = *head;
    o->oid = *oid;
    o->flags = flags;
    o->path = path;
    *head = o;
    *g->tail = o;
    g->tail = &o->next;
    g->pending += !(flags & REMOTE);
    return true;
}

static bool children(push *p, graph *g, source_obj_type type, const uint8_t *s, size_t n, const object *parent) {
    unsigned remote = parent->flags & REMOTE;
    source_oid oid;
    if (type == SOURCE_OBJ_COMMIT) {
        if (!source_refs_take_oid(&p->odb, &s, &n, "tree ", &oid) || !enqueue(g, &oid, remote | TREE, 1)) return false;
        while (source_refs_take_oid(&p->odb, &s, &n, "parent ", &oid))
            if (!enqueue(g, &oid, remote && !g->full_history ? REMOTE | SKIP : remote, 0)) return false;
        return true;
    }
    if (type == SOURCE_OBJ_TAG)
        return source_refs_take_oid(&p->odb, &s, &n, "object ", &oid) && enqueue(g, &oid, remote, 0);
    if (type != SOURCE_OBJ_TREE) return type == SOURCE_OBJ_BLOB;
    size_t raw = source_oid_rawsz(p->target.alg);
    oid.len = (uint8_t)raw;
    while (n) {
        const uint8_t *end = memchr(s, 0, n);
        if (!end || (size_t)(end - s) + 1 + raw > n) return false;
        size_t used = (size_t)(end - s) + 1 + raw;
        if (memcmp(s, "160000 ", 7)) {
            memcpy(oid.bytes, end + 1, raw);
            uint32_t path = parent->path;
            const uint8_t *name = memchr(s, ' ', (size_t)(end - s));
            if (!name) return false;
            for (name++; name <= end; name++) path = (path ^ *name) * 16777619u;
            if (!enqueue(g, &oid, remote | (*s == '4' || *s == '0' ? TREE : SKIP), path)) return false;
        }
        s += used;
        n -= used;
    }
    return true;
}

typedef struct {
    source_hash_ctx hash;
    size_t pos, sent;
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

static uint8_t *put_bits(bit_writer *w, uint8_t *out, unsigned code, unsigned width) {
    emit(w, reverse_code(code, width), width);
    while (w->used >= 8) {
        *out++ = (uint8_t)w->bits;
        w->bits >>= 8;
        w->used -= 8;
    }
    return out;
}

static size_t literal_block(uint8_t *dst, const uint8_t *data, size_t n, size_t best) {
    unsigned weight[514] = {0}, parent[514] = {0};
    for (size_t i = 0; i < n; i++) weight[data[i]]++;
    weight[256] = 1;
    weight[513] = UINT32_MAX;
    unsigned nodes = 257;
    for (;;) {
        unsigned a = 513, b = 513;
        for (unsigned i = 0; i < nodes; i++) {
            if (!weight[i] || weight[i] >= weight[b]) continue;
            if (weight[i] < weight[a]) {
                b = a;
                a = i;
            } else b = i;
        }
        if (b == 513) break;
        parent[a] = parent[b] = nodes;
        weight[nodes++] = weight[a] + weight[b];
        weight[a] = weight[b] = 0;
    }
    unsigned width[514] = {0}, codes[14] = {0};
    while (nodes--) {
        if (!parent[nodes]) continue;
        unsigned bits = width[nodes] = width[parent[nodes]] + 1;
        if (bits > 13) return best;
        if (nodes < 257) codes[bits]++;
    }
    unsigned next = 0;
    for (unsigned i = 1; i <= 13; i++) {
        unsigned count = codes[i];
        codes[i] = next;
        next = (next + count) << 1;
    }
    uint8_t tmp[2048], *out = tmp;
    bit_writer w = {.bits = 5 | (14 << 13), .used = 17};
    for (unsigned i = 0; i < 18; i++) out = put_bits(&w, out, i && i != 16 ? 1 : 0, 3);
    for (unsigned i = 0; i < 257;) {
        unsigned bits = width[i];
        if (bits) parent[i] = codes[bits]++;
        unsigned run = 1;
        if (!bits) while (run < 138 && !width[i + run]) run++;
        if (run >= 3) {
            bool large = run >= 11;
            out = put_bits(&w, out, large ? 15 : 14, 4);
            emit(&w, run - (large ? 11u : 3u), large ? 7 : 3);
            i += run;
        } else {
            out = put_bits(&w, out, bits, 4);
            i++;
        }
    }
    out = put_bits(&w, out, 0, 4);
    for (size_t i = 0; i <= n; i++) {
        unsigned symbol = i < n ? data[i] : 256;
        out = put_bits(&w, out, parent[symbol], width[symbol]);
    }
    if (w.used) *out++ = (uint8_t)w.bits;
    size_t size = (size_t)(out - tmp);
    if (size >= (best ? best : n + 5)) return best;
    memcpy(dst, tmp, size);
    return size;
}

static size_t fixed_block(uint8_t *dst, const uint8_t *data, size_t n, bool last) {
    uint16_t positions[4096] = {0};
    size_t written = 0;
    bit_writer w = {.bits = 2u | last, .used = 3};
    for (size_t i = 0; i < n;) {
        if (written > n || (i >= 1024 && written >= i)) return 0;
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
    if (written + (last ? 2u : 7u) >= n + 5) return 0;
    emit(&w, 0, 7);
    if (!last) emit(&w, 0, 3);
    for (unsigned i = 0; i < w.used; i += 8) dst[written++] = (uint8_t)(w.bits >> i);
    if (!last) {
        memcpy(dst + written, "\0\0\xff\xff", 4);
        written += 4;
    }
    return written;
}

static bool entry(push *p, pack_writer *out, source_obj_type type, const uint8_t *data, size_t len,
                  const delta_base *from, size_t pos) {
    source_buf *b = &p->request;
    uint8_t header[44];
    size_t n = 0;
    uint8_t byte = (uint8_t)(((unsigned)type << 4) | (len & 15));
    for (size_t size = len >> 4; size; size >>= 7) {
        header[n++] = byte | 128;
        byte = (uint8_t)(size & 127);
    }
    header[n++] = byte;
    if (type == SOURCE_OBJ_REF_DELTA) {
        size_t raw = from->obj->oid.len;
        memcpy(header + n, from->obj->oid.bytes, raw);
        n += raw;
    } else if (type == SOURCE_OBJ_OFS_DELTA) {
        size_t distance = pos - from->pos;
        uint8_t buf[10], *end = buf + sizeof buf, *start = end;
        *--start = (uint8_t)(distance & 127);
        while ((distance >>= 7)) {
            distance--;
            *--start = (uint8_t)(distance | 128);
        }
        memcpy(header + n, start, (size_t)(end - start));
        n += (size_t)(end - start);
    }
    header[n++] = 0x78;
    header[n++] = 1;
    if (source_buf_append(b, header, n)) return false;
    uint32_t a = 1;
    uint64_t sum = 0;
    do {
        size_t k = len > 65535 ? 65535 : len;
        if (source_buf_reserve(b, k + 5)) return false;
        uint8_t *dst = (uint8_t *)b->data + b->len;
        size_t size = fixed_block(dst, data, k, k == len);
        if (len >= 128 && len <= 1024 && type >= SOURCE_OBJ_OFS_DELTA)
            size = literal_block(dst, data, k, size);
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
            out->sent += b->len - out->pos;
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

static bool walk(push *p, graph *g) {
    for (object *o = g->first; o; o = o->next) {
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
        bool ok = children(p, g, type, data, len, o);
        if (len > DELTA_MAX) o->path = 0;
        if (ok && !remote && !p->opt[DRY] && (!o->path || len < 512) &&
            (p->http || (len <= 65536 && p->request.len < 65536))) {
            ok = entry(p, NULL, type, data, len, NULL, 0);
            o->flags |= PACKED;
        }
        free(data);
        if (!ok) return false;
    }
    return true;
}

static bool expected(push *p, const char *name, source_oid *oid) {
    if (!*name || !source_oid_from_hex(name, strlen(name), p->target.alg, oid)) return true;
    if (!strcmp(name, "HEAD")) return !resolve(p, name, oid);
    if (!source_refs_is_valid_branch_name(name)) return false;
    if (starts(name, "refs/")) return !resolve(p, name, oid);
    char ref[1024];
    bool found = false;
    for (const char *base = "refs/\0" TAGS "\0" HEADS "\0refs/remotes/\0"; *base; base += strlen(base) + 1) {
        if ((size_t)snprintf(ref, sizeof ref, "%s%s", base, name) >= sizeof ref) return false;
        source_oid value;
        int rc = resolve(p, ref, &value);
        if (rc == SOURCE_ERR_NOTFOUND) continue;
        if (rc || found) return false;
        found = true;
        *oid = value;
    }
    return found;
}

static const char *check(push *p, update *u) {
    if (!source_oid_is_zero(&u->tip) && source_oid_eq(&u->old, &u->tip)) return NULL;
    if (p->lease) {
        size_t n = strcspn(p->lease, ":");
        const char *name = starts(u->dst, HEADS) ? u->dst + HEADS_LEN :
                           starts(u->dst, TAGS) ? u->dst + sizeof TAGS - 1 : u->dst;
        if (!n || matches(p->lease, n, name) || matches(p->lease, n, u->dst) ||
            (starts(u->dst, "refs/") && matches(p->lease, n, u->dst + 5))) {
            source_oid expect = {.len = u->old.len};
            const char *value = p->lease + n;
            if (*value) {
                if (!expected(p, value + 1, &expect)) return "Invalid lease";
            } else if (*u->tracking) {
                int rc = resolve(p, u->tracking, &expect);
                if (rc && rc != SOURCE_ERR_NOTFOUND) return "Cannot read tracking ref";
            }
            if (!source_oid_eq(&expect, &u->old)) {
                if (!u->force) return "stale info";
                u->forced = p->objects.full_history = true;
            }
            u->force = true;
        }
    }
    if (source_oid_is_zero(&u->tip)) return source_oid_is_zero(&u->old) ? "Remote ref not found" : NULL;
    if (source_oid_is_zero(&u->old) || (u->force && (p->json || (p->opt[QUIET] && !p->porcelain)))) {
        p->objects.full_history = true;
        return NULL;
    }
    source_obj_type type;
    bool tag_ref = starts(u->dst, TAGS);
    bool missing = source_odb_read_header(&p->odb, &u->old, &type) != 0;
    if (!tag_ref && !missing && type == SOURCE_OBJ_COMMIT && source_is_ancestor(&p->odb, &u->old, &u->tip)) return NULL;
    if (u->force) {
        u->forced = p->objects.full_history = true;
        return NULL;
    }
    if (tag_ref) return "already exists";
    if (missing) return "fetch first";
    return type == SOURCE_OBJ_COMMIT ? "non-fast-forward" : "needs force";
}

static const source_pack *complete_pack(push *p) {
    const graph *g = &p->objects;
    if (p->http || !p->cap[OFFSET] || g->pending != g->count || p->odb.pack_count != 1) return NULL;
    const source_pack *pack = p->odb.packs;
    if (pack->idx_version != 2 || !pack->pack_map || pack->obj_count != g->count) return NULL;
    source_oid oid = {.len = (uint8_t)source_oid_rawsz(p->target.alg)};
    const uint8_t *ids = pack->idx_map + 8 + 1024;
    for (size_t i = 0; i < g->count; i++, ids += oid.len) {
        if (i && memcmp(ids - oid.len, ids, oid.len) >= 0) return NULL;
        memcpy(oid.bytes, ids, oid.len);
        if (!find_object(g, &oid)) return NULL;
    }
    return pack;
}

static unsigned chunk(const uint8_t *p) {
    uint64_t a, b;
    memcpy(&a, p, 8);
    memcpy(&b, p + 8, 8);
    return (unsigned)(((a ^ b) * UINT64_C(11400714819323198485)) >> 48);
}

static uint8_t *delta_size(uint8_t *dst, size_t n) {
    while (n >= 128) {
        *dst++ = (uint8_t)(n | 128);
        n >>= 7;
    }
    *dst++ = (uint8_t)n;
    return dst;
}

typedef struct {
    uint32_t table[65536];
    uint8_t bytes[];
} delta_buffer;

static uint8_t *delta_copy(uint8_t *out, size_t off, size_t n) {
    uint8_t *op = out++;
    *op = 128;
    uint64_t fields = off | ((uint64_t)(n == 65536 ? 0 : n) << 32);
    for (unsigned bit = 1; fields; fields >>= 8, bit <<= 1) {
        if (!(fields & 255)) continue;
        *op |= (uint8_t)bit;
        *out++ = (uint8_t)fields;
    }
    return out;
}

static size_t encode_delta(delta_buffer *buf, const uint8_t *src, size_t size, const uint8_t *data, size_t len) {
    uint8_t *dst = buf->bytes, *end = dst + len * 3 / 4;
    uint8_t *out = delta_size(delta_size(dst, size), len);
    size_t limit = len < size ? len : size, head = 0, tail = 0;
    while (head + 256 <= limit && !memcmp(src + head, data + head, 256)) head += 256;
    while (head < limit && src[head] == data[head]) head++;
    while (head + tail + 256 <= limit && !memcmp(src + size - tail - 256, data + len - tail - 256, 256)) tail += 256;
    while (head + tail < limit && src[size - tail - 1] == data[len - tail - 1]) tail++;
    size_t insert = len - head - tail;
    if (insert <= 127 && head < DELTA_MAX && tail < DELTA_MAX) {
        if (head) out = delta_copy(out, 0, head);
        if (insert) {
            *out++ = (uint8_t)insert;
            memcpy(out, data + head, insert);
            out += insert;
        }
        if (tail) out = delta_copy(out, size - tail, tail);
        return (size_t)(out - dst);
    }
    memset(buf->table, 0, sizeof buf->table);
    for (size_t i = size / 16; i; i--) {
        size_t off = (i - 1) * 16;
        buf->table[chunk(src + off)] = (uint32_t)off;
    }
    size_t i = 0, start = 0;
    for (;;) {
        size_t off = 0;
        while (i + 16 <= len) {
            off = buf->table[chunk(data + i)];
            if (!memcmp(src + off, data + i, 16)) break;
            i++;
        }
        if (i + 16 > len) i = len;
        else while (i > start && off && data[i - 1] == src[off - 1]) {
            i--;
            off--;
        }
        while (start < i) {
            size_t n = i - start > 127 ? 127 : i - start;
            if ((size_t)(end - out) <= n) return 0;
            *out++ = (uint8_t)n;
            memcpy(out, data + start, n);
            out += n;
            start += n;
        }
        if (i == len) return (size_t)(out - dst);
        size_t n = 16;
        while (i + n < len && off + n < size && data[i + n] == src[off + n]) n++;
        if (n == DELTA_MAX) n--;
        i += n;
        start = i;
        out = delta_copy(out, off, n);
        if (out > end) return 0;
    }
}

static size_t try_delta(push *p, const object *from, source_obj_type type, const uint8_t *data,
                        size_t len, delta_buffer **delta) {
    uint64_t size;
    if (type == SOURCE_OBJ_BLOB && (source_odb_blob_size(&p->odb, &from->oid, &size) || size > DELTA_MAX)) return 0;
    uint8_t *src;
    size_t n, used = 0;
    source_obj_type kind;
    if (source_odb_read(&p->odb, &from->oid, &kind, &src, &n)) return 0;
    if (kind == type && n >= 512 && n <= DELTA_MAX) {
        *delta = malloc(sizeof **delta + len * 3 / 4 + 8);
        if (*delta) used = encode_delta(*delta, src, n, data, len);
    }
    free(src);
    return used;
}

static bool pack(push *p) {
    source_buf *b = &p->request;
    pack_writer out = {.pos = b->len};
    uint8_t header[12] = "PACK\0\0\0\2";
    if (source_buf_append(b, header, sizeof header) || !walk(p, &p->objects)) return false;
    const source_pack *full = complete_pack(p);
    if (full) {
        b->len = out.pos;
        return send_buffer(p) && !source_net_stream_write(p->reader.conn, full->pack_map, full->pack_len, TIMEOUT);
    }
    source_put_be32((uint8_t *)b->data + out.pos + 8, p->objects.pending);
    source_hash_init(&out.hash, p->target.alg, false);
    for (object *o = p->objects.first; o; o = o->next) {
        delta_base *slot = &p->objects.bases[o->path % SLOTS];
        if (o->flags & REMOTE) {
            if (o->path && !slot->obj && !p->cap[NO_THIN] && (p->cap[OFFSET] || p->cap[THIN])) slot->obj = o;
            continue;
        }
        if (o->flags & PACKED) continue;
        uint8_t *data;
        size_t len;
        source_obj_type type;
        if (source_odb_read(&p->odb, &o->oid, &type, &data, &len)) return false;
        size_t pos = out.sent + b->len - out.pos;
        delta_buffer *delta = NULL;
        size_t used = 0;
        bool eligible = o->path && len >= 512 && len <= DELTA_MAX;
        if (eligible && slot->obj && slot->obj->path == o->path && slot->depth < 16)
            used = try_delta(p, slot->obj, type, data, len, &delta);
        if (used) type = slot->pos ? SOURCE_OBJ_OFS_DELTA : SOURCE_OBJ_REF_DELTA;
        bool ok = entry(p, &out, type, used ? delta->bytes : data, used ? used : len, slot, pos);
        if (eligible && p->cap[OFFSET]) *slot = (delta_base){o, pos, used ? slot->depth + 1 : 0};
        free(delta);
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

static bool add_ref(void *ctx, const char *name, const source_oid *oid) {
    push *p = ctx;
    source_oid loose;
    if (!oid) {
        if (resolve(p, name, &loose)) return false;
        oid = &loose;
    }
    if (!source_refs_is_valid_branch_name(name) || strlen(name) >= sizeof p->refs->dst) return false;
    if (lookup(p, name)) return true;
    size_t n = (size_t)(p->end - p->refs);
    if (!source_vec_grow((void **)&p->refs, &p->capacity, n + 1, sizeof(update), 16)) return false;
    p->end = p->refs + n;
    update *u = p->end++;
    *u = (update){.order = SIZE_MAX, .tip = *oid, .old.len = oid->len, .force = p->opt[FORCE]};
    strcpy(u->dst, name);
    strcpy(u->src, name);
    return !source_oid_is_zero(oid) && tracking(p, u);
}

typedef struct {
    const char *dir;
    bool (*visit)(void *, const char *, const source_oid *);
    void *ctx;
    char ref[1024];
} ref_walk;

static bool loose_refs(ref_walk *walk, size_t len) {
    char *ref = walk->ref;
    char path[SOURCE_PATH_MAX];
    if (source_path_join(path, sizeof path, walk->dir, ref)) return false;
    DIR *dir = opendir(path);
    if (!dir) return errno == ENOENT;
    bool ok = true;
    while (ok) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            ok = !errno;
            break;
        }
        const char *name = entry->d_name;
        if (*name == '.') continue;
        size_t n = strlen(name);
        if (n >= 5 && !strcmp(name + n - 5, ".lock")) continue;
        struct stat st;
        if (len + n + 2 > sizeof walk->ref || fstatat(dirfd(dir), name, &st, AT_SYMLINK_NOFOLLOW)) {
            ok = false;
            break;
        }
        strcpy(ref + len, name);
        if (S_ISDIR(st.st_mode)) {
            strcpy(ref + len + n, "/");
            ok = loose_refs(walk, len + n + 1);
        } else {
            ok = S_ISREG(st.st_mode) && walk->visit(walk->ctx, ref, NULL);
        }
    }
    return !closedir(dir) && ok;
}

bool source_visit_refs(const source_repo *r, source_hash_alg format, const char *prefix,
                       bool (*visit)(void *, const char *, const source_oid *), void *ctx) {
    ref_walk walk = {.dir = r->common_dir, .visit = visit, .ctx = ctx};
    size_t len = strlen(prefix);
    if (len >= sizeof walk.ref) return false;
    strcpy(walk.ref, prefix);
    if (!loose_refs(&walk, len)) return false;
    uint8_t *raw;
    size_t size, hex = source_oid_hexsz(format);
    int rc = source_read_joined_file(r->common_dir, "packed-refs", &raw, &size);
    if (rc) return rc == SOURCE_ERR_NOTFOUND;
    bool ok = !memchr(raw, 0, size);
    char *rest = (char *)raw;
    while (ok && *rest) {
        char *line = strsep(&rest, "\n");
        if (!rest) { ok = false; break; }
        if (*line == '#' || *line == '^') continue;
        source_oid oid;
        ok = strlen(line) > hex && line[hex] == ' ' && !source_oid_from_hex(line, hex, format, &oid);
        if (ok && starts(line + hex + 1, prefix)) ok = visit(ctx, line + hex + 1, &oid);
    }
    free(raw);
    return ok;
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
                if (!p->json && !p->porcelain) fprintf(stderr, "%s\n", line + 3);
                char *reason = strchr(line + 3, ' ');
                if (!reason) return false;
                *reason++ = 0;
                update *u = lookup(p, line + 3);
                if (!u || !(u->reason = source_arena_strndup(&p->target.storage, reason, strlen(reason)))) return false;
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
                int k = source_word_index(s, "report-status\0delete-refs\0atomic\0ofs-delta\0thin-pack\0no-thin\0");
                if (k >= 0) p->cap[k] = true;
                else if (starts(s, "object-format=")) {
                    if (strcmp(s + 14, source_hash_name(p->target.alg))) return false;
                    p->format = true;
                }
            }
        }
        source_trim_ws_end(name);
        if (!source_oid_is_zero(&oid) && !enqueue(&p->objects, &oid, REMOTE, 0)) return false;
        if (p->opt[REMOVE]) {
            const char *short_name = starts(name, HEADS) ? name + HEADS_LEN :
                                     starts(name, TAGS) ? name + sizeof TAGS - 1 : NULL;
            for (update *u = p->refs; u < p->end; u++) {
                if (starts(u->spec, "refs/") ? strcmp(name, u->spec) : !short_name || strcmp(short_name, u->spec)) continue;
                if (!source_oid_is_zero(&u->old)) {
                    u->reason = "Remote ref is ambiguous";
                    continue;
                }
                if (strlen(name) >= sizeof u->dst) return false;
                strcpy(u->dst, name);
                u->old = oid;
            }
        } else {
            update *u = lookup(p, name);
            if (u) u->old = oid;
        }
    }
    return !n && p->cap[REPORT];
}

static bool advertised_target(push *p, const update *u) {
    if (find_object(&p->objects, &u->tip)) return true;
    if (!starts(u->dst, TAGS)) return false;
    source_obj_type type;
    size_t n;
    uint8_t *data;
    if (source_odb_read(&p->odb, &u->tip, &type, &data, &n)) return false;
    source_oid oid;
    const uint8_t *s = data;
    bool known = type == SOURCE_OBJ_TAG && source_refs_take_oid(&p->odb, &s, &n, "object ", &oid) &&
                 find_object(&p->objects, &oid);
    free(data);
    return known;
}

static size_t distinguish(const char *hex, const char *other, size_t width) {
    size_t i = 0;
    while (hex[i] && hex[i] == other[i]) i++;
    return hex[i] && i >= width ? i + 1 : width;
}

static void short_oid(source_odb *odb, const source_oid *oid, char hex[65]) {
    source_oid_to_hex(oid, hex);
    (void)source_odb_index(odb);
    size_t width = abbrev ? abbrev : 7, packed = 0;
    for (size_t i = 0; i < odb->pack_count; i++) {
        const source_pack *pack = odb->packs + i;
        bool v1 = pack->idx_version == 1;
        const uint8_t *fan = pack->idx_map + (v1 ? 0 : 8);
        const uint8_t *ids = fan + 1024 + (v1 ? 4 : 0);
        size_t stride = v1 ? 24 : oid->len;
        unsigned b = oid->bytes[0];
        size_t start = b ? source_get_be32(fan + (b - 1) * 4) : 0;
        size_t end = source_get_be32(fan + b * 4);
        packed += pack->obj_count;
        while (start < end) {
            size_t mid = (start + end) / 2;
            if (memcmp(ids + mid * stride, oid->bytes, oid->len) < 0) start = mid + 1;
            else end = mid;
        }
        for (size_t j = start ? start - 1 : 0; j < pack->obj_count && j <= start + 1; j++) {
            source_oid other = {.len = oid->len};
            char name[65];
            memcpy(other.bytes, ids + j * stride, other.len);
            source_oid_to_hex(&other, name);
            width = distinguish(hex, name, width);
        }
    }
    if (!abbrev) {
        size_t automatic = 7;
        for (; packed >= 16384; packed >>= 2) automatic++;
        if (width < automatic) width = automatic;
    }
    for (size_t i = 0; i <= odb->alt_count; i++) {
        char path[SOURCE_PATH_MAX], prefix[3] = {hex[0], hex[1]};
        if (source_path_join(path, sizeof path, i ? odb->alt_dirs[i - 1] : odb->objects_dir, prefix)) continue;
        DIR *dir = opendir(path);
        if (!dir) continue;
        struct dirent *entry;
        while ((entry = readdir(dir))) {
            const char *name = entry->d_name;
            if (strlen(name) == (size_t)oid->len * 2 - 2 && !name[strspn(name, "0123456789abcdef")])
                width = 2 + distinguish(hex + 2, name, width - 2);
        }
        closedir(dir);
    }
    hex[width] = 0;
}

static const char *short_ref(const char *ref) {
    if (starts(ref, HEADS)) return ref + HEADS_LEN;
    if (starts(ref, TAGS)) return ref + sizeof TAGS - 1;
    return ref;
}

static int report_group(const update *u) {
    if (u->rejection || u->reason) return 2;
    if (source_oid_eq(&u->old, &u->tip)) return 0;
    return 1;
}

static int report_order(const void *left, const void *right) {
    const update *a = left, *b = right;
    int group = report_group(a) - report_group(b);
    if (group) return group;
    bool fresh = source_oid_is_zero(&a->old);
    if (fresh != source_oid_is_zero(&b->old)) return fresh ? 1 : -1;
    if (fresh && a->order != b->order) return a->order < b->order ? -1 : 1;
    return strcmp(a->dst, b->dst);
}

static void report(push *p, const update *u) {
    const char *detail = u->rejection ? u->rejection : u->reason;
    const char *src = u->src;
    if (u->spec) {
        const char *spec = u->spec + (*u->spec == '+');
        if (matches(spec, strcspn(spec, ":"), "HEAD")) src = "HEAD";
    }
    char flag = '!';
    const char *status;
    char range[160];
    if (u->rejection) status = "[rejected]";
    else if (u->reason) status = "[remote rejected]";
    else if (source_oid_eq(&u->old, &u->tip)) {
        flag = '=';
        status = "[up to date]";
    } else if (source_oid_is_zero(&u->tip)) {
        flag = '-';
        status = "[deleted]";
    } else if (source_oid_is_zero(&u->old)) {
        flag = '*';
        status = starts(u->dst, TAGS) ? "[new tag]" : "[new branch]";
    } else {
        char old[65], tip[65];
        short_oid(&p->odb, &u->old, old);
        short_oid(&p->odb, &u->tip, tip);
        flag = u->forced ? '+' : ' ';
        snprintf(range, sizeof range, "%s%s%s", old, u->forced ? "..." : "..", tip);
        if (u->forced) detail = "forced update";
        status = range;
    }
    FILE *out = p->porcelain ? stdout : stderr;
    if (p->porcelain) fprintf(out, "%c\t%s:%s\t%s", flag, src, u->dst, status);
    else fprintf(out, " %c %-17s %s%s%s", flag, status, short_ref(src), *src ? " -> " : "", short_ref(u->dst));
    if (detail) fprintf(out, " (%s)", detail);
    fputc('\n', out);
}

static int rejected_push(push *p, update *u, const char *message, bool unpack) {
    if (p->porcelain && !(p->http && unpack)) {
        printf("To %s\n", p->target.url.url);
        report(p, u);
        if (!unpack) puts("Done");
    }
    return source_error(p->json, message, 1);
}

static int execute(push *p, bool atomic) {
    for (update *u = p->refs; u < p->end; u++) {
        if (!u->raw) continue;
        source_obj_type type;
        if (source_odb_read_header(&p->odb, &u->tip, &type)) {
            u->reason = "unpacker error";
            return rejected_push(p, u, "Cannot read source object", true);
        }
        if (starts(u->dst, HEADS) && type != SOURCE_OBJ_COMMIT) {
            u->reason = "invalid new value provided";
            return rejected_push(p, u, "Branch source is not a commit", false);
        }
    }
    init_graph(&p->objects);
    if (source_net_connect(&p->reader.conn, &p->target.url, p->target.control, TIMEOUT) || !receive(p, false))
        return source_error(p->json, "Cannot read receive-pack advertisement", 1);
    if (atomic && !p->cap[TRANSACTION]) return SOURCE_ERR_FALLBACK;
    if (p->opt[REMOVE]) {
        for (update *u = p->refs; u < p->end; u++) {
            if (u->reason) return source_error(p->json, u->reason, 1);
            if (source_oid_is_zero(&u->old)) return source_error(p->json, "Remote ref does not exist", 1);
            if (lookup(p, u->dst) != u || !tracking(p, u)) return source_error(p->json, "Invalid deletion", 1);
        }
    }
    bool rejected = false, need_pack = false, tag_exists = false;
    graph *g = &p->objects;
    source_buf *b = &p->request;
    for (update *u = p->refs; u < p->end; u++) {
        u->rejection = check(p, u);
        if (u->rejection) {
            rejected = true;
            if (!strcmp(u->rejection, "already exists")) tag_exists = true;
        } else u->ok = source_oid_eq(&u->old, &u->tip);
    }
    for (update *u = p->refs; u < p->end; u++) {
        if (u->ok || u->rejection) continue;
        if (atomic && rejected) {
            u->rejection = "atomic push failed";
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
            (!pos && source_buf_appendf(b, "%creport-status%s%s%s%s", 0, p->cap[OFFSET] ? " ofs-delta" : "",
                atomic ? " atomic" : "",
                p->format ? " object-format=" : "", p->format ? source_hash_name(p->target.alg) : "")) ||
            source_buf_append_ch(b, '\n')) return 1;
        char hdr[5];
        snprintf(hdr, sizeof hdr, "%04x", (unsigned)(b->len - pos) & 65535u);
        memcpy(b->data + pos, hdr, 4);
    }
    if (need_pack) {
        if (g->full_history && g->first) {
            bool known = true;
            for (update *u = p->refs; known && u < p->end; u++)
                if (!u->ok && !u->rejection && !source_oid_is_zero(&u->tip)) known = advertised_target(p, u);
            if (known) {
                for (object *o = g->first; o; o = o->next) o->flags |= SKIP;
            } else if (!walk(p, g)) return SOURCE_ERR_FALLBACK;
        }
        for (update *u = p->refs; u < p->end; u++)
            if (!u->ok && !u->rejection && !source_oid_is_zero(&u->tip) && !enqueue(g, &u->tip, LOCAL, 0)) return 1;
        if (p->opt[DRY] && !walk(p, g)) return source_error(p->json, "Cannot read local objects", 1);
    }
    if (!b->len || p->opt[DRY]) {
        if (!p->http && source_net_stream_write(p->reader.conn, "0000", 4, TIMEOUT)) return 1;
    } else if (source_buf_append_str(b, "0000") || (need_pack && !pack(p)) ||
               (!p->http && !send_buffer(p)) || !receive(p, true)) {
        return source_error(p->json, "Receive-pack failed", 1);
    }
    bool failed = false, announced = false;
    if (!p->json && (p->porcelain || !p->opt[QUIET] || rejected)) {
        qsort(p->refs, (size_t)(p->end - p->refs), sizeof *p->refs, report_order);
        for (update *u = p->refs; u < p->end; u++) {
            if (!p->porcelain && (!report_group(u) || (p->opt[QUIET] && !u->rejection && !u->reason))) continue;
            if (!announced) fprintf(p->porcelain ? stdout : stderr, "To %s\n", p->target.url.url);
            announced = true;
            report(p, u);
        }
        if (p->porcelain) puts("Done");
        else if (!announced) fputs("Everything up-to-date\n", stderr);
    }
    for (update *u = p->refs; !p->opt[DRY] && u < p->end; u++) {
        if (!u->ok || u->rejection) rejected = true;
        else if (!source_push_track(&p->target, u->tracking, &u->tip,
                p->opt[UPSTREAM] ? u->src + HEADS_LEN : NULL, u->dst)) failed = true;
    }
    if (failed) return source_error(p->json, "Remote accepted push, but local tracking update failed", 1);
    if (rejected) {
        if (p->json) return source_error(true, "Remote rejected push", 1);
        fprintf(stderr, "error: failed to push some refs to '%s'\n", p->target.url.url);
        if (tag_exists) fputs("hint: Updates were rejected because the tag already exists in the remote.\n", stderr);
        return 1;
    }
    if (p->json) printf("{\"ok\":true,\"dryRun\":%s,\"objects\":%u}\n", p->opt[DRY] ? "true" : "false", g->pending);
    return 0;
}

typedef struct remote remote;
struct remote {
    remote *next;
    const char *name, *url;
};

typedef struct {
    const char *branch, *upstream, *merge, *mapped;
    bool tracking_lease;
    remote *remotes;
    bool current, configured;
} defaults;

static bool settings(source_push_remote *target, defaults *cfg, const char *path) {
    uint8_t *raw;
    size_t size;
    int rc = source_read_entire_file(path, &raw, &size);
    if (rc) return rc == SOURCE_ERR_NOTFOUND;
    char *text = source_arena_strndup(&target->storage, (char *)raw, size);
    free(raw);
    if (!text || strlen(text) != size) return false;
    enum { BRANCH, PUSH, REMOTE_URL, EXTENSIONS, CORE, OTHER };
    int section = OTHER;
    const char *sub = NULL;
    while (text) {
        char *key = strsep(&text, "\n");
        key += strspn(key, " \t");
        source_trim_ws_end(key);
        if (!*key || *key == '#' || *key == ';') continue;
        if (strchr(key, '\\')) return false;
        if (*key == '[') {
            char *end = strchr(++key, ']');
            if (!end || end[1]) return false;
            *end = 0;
            char *name = strsep(&key, " \t");
            sub = NULL;
            if (key) {
                key += strspn(key, " \t");
                if (*key++ != '"' || !(end = strchr(key, '"')) || end[1]) return false;
                *end = 0;
                sub = key;
            }
            section = source_word_index_ci(name, "branch\0push\0remote\0extensions\0core\0");
            if (strchr(name, '.') || source_word_index_ci(name, "hook\0include\0includeif\0url\0http\0protocol\0submodule\0") >= 0)
                return false;
            continue;
        }
        char *value = strchr(key, '=');
        if (!value) return false;
        *value++ = 0;
        source_trim_ws_end(key);
        value += strspn(value, " \t");
        if (section == CORE && !source_push_core(key, value)) return false;
        if (source_word_index_ci(key, "worktreeconfig\0pushurl\0receivepack\0mirror\0push\0pushdefault\0pushremote\0sshcommand\0") >= 0)
            return false;
        if (section < 0 || section == OTHER) continue;
        if (*value == '"' && strlen(value) >= 2 && value[strlen(value) - 1] == '"') {
            value[strlen(value) - 1] = 0;
            value++;
        }
        if (strpbrk(value, "\"#;")) return false;
        if (section == PUSH) {
            if (sub || !source_str_eq_ci(key, "default") || source_word_index_ci(value, "simple\0current\0") < 0) return false;
            cfg->configured = true;
            cfg->current = source_str_eq_ci(value, "current");
        } else if (section == EXTENSIONS) {
            if (!source_str_eq_ci(key, "objectformat") || !source_str_eq_ci(value, "sha256")) return false;
            target->alg = SOURCE_HASH_SHA256;
        } else if (section == BRANCH && sub && !strcmp(sub, cfg->branch)) {
            if (source_str_eq_ci(key, "remote")) cfg->upstream = value;
            if (source_str_eq_ci(key, "merge")) {
                if (cfg->merge) return false;
                cfg->merge = value;
            }
        } else if (section == REMOTE_URL && cfg->tracking_lease && source_str_eq_ci(key, "fetch")) {
            if (!sub || !*sub) return false;
            if (target->name && strcmp(target->name, sub)) continue;
            char spec[1024];
            if (cfg->mapped || (size_t)snprintf(spec, sizeof spec, HEADS "*:refs/remotes/%s/*", sub) >= sizeof spec ||
                strcmp(value + (*value == '+'), spec)) return false;
            cfg->mapped = sub;
        } else if (section == REMOTE_URL && source_str_eq_ci(key, "url")) {
            if (!sub || !*sub || !*value) return false;
            remote *r = source_arena_alloc(&target->storage, sizeof *r, _Alignof(remote));
            if (!r) return false;
            *r = (remote){cfg->remotes, sub, value};
            cfg->remotes = r;
        }
    }
    return true;
}

static int prepare(push *p, bool implicit) {
    source_push_remote *t = &p->target;
    char path[SOURCE_PATH_MAX], branch[512];
    if (source_repo_env() || source_env_any("GIT_SSH\0GIT_SSH_COMMAND\0GIT_OBJECT_DIRECTORY\0GIT_NAMESPACE\0"
            "GIT_ALLOW_PROTOCOL\0GIT_PROTOCOL_FROM_USER\0") || source_repo_discover(NULL, &t->repo)) return SOURCE_ERR_FALLBACK;
    if (!source_hooks_disabled && (source_path_join(path, sizeof path, t->repo.common_dir, "hooks/pre-push") ||
            !access(path, X_OK) || (errno != ENOENT && errno != EACCES))) return SOURCE_ERR_FALLBACK;
    bool tracking_lease = p->lease && !strchr(p->lease, ':');
    if (!implicit && !tracking_lease && t->name && source_push_prepare(t)) return 0;
    if (!source_read_head_symref(t->repo.git_dir, branch, sizeof branch, NULL, 0) && implicit) return SOURCE_ERR_FALLBACK;
    defaults cfg = {.branch = branch, .tracking_lease = tracking_lease};
    t->alg = SOURCE_HASH_SHA1;
    const char *system = getenv("GIT_CONFIG_SYSTEM"), *global = getenv("GIT_CONFIG_GLOBAL"), *home = getenv("HOME");
    const char *skip = getenv("GIT_CONFIG_NOSYSTEM");
    if ((!skip || source_parse_git_bool(skip, false) != 1) && !settings(t, &cfg, system ? system : "/etc/gitconfig"))
        return SOURCE_ERR_FALLBACK;
    if (global ? !settings(t, &cfg, global) :
        ((source_xdg_git_path("config", path, sizeof path) && !settings(t, &cfg, path)) ||
         (home && (source_path_join(path, sizeof path, home, ".gitconfig") || !settings(t, &cfg, path))))) return SOURCE_ERR_FALLBACK;
    if (source_path_join(path, sizeof path, t->repo.common_dir, "config") || !settings(t, &cfg, path)) return SOURCE_ERR_FALLBACK;
    const char *upstream = cfg.upstream ? cfg.upstream : cfg.remotes && !cfg.remotes->next ? cfg.remotes->name : "origin";
    if (!t->name) t->name = upstream;
    if (tracking_lease && (!cfg.mapped || strcmp(cfg.mapped, t->name))) return SOURCE_ERR_FALLBACK;
    if (implicit && !cfg.current && !strcmp(t->name, upstream) &&
        (!cfg.merge || !starts(cfg.merge, HEADS) || strcmp(cfg.merge + HEADS_LEN, branch)))
        return source_error(p->json, "Current branch has no matching upstream", 1);
    if (implicit) {
        if (!source_refs_is_valid_branch_name(branch) || source_path_join(path, sizeof path, HEADS, branch)) return SOURCE_ERR_FALLBACK;
        p->refs->spec = source_arena_strndup(&t->storage, path, strlen(path));
        if (!p->refs->spec) return 1;
    }
    if (!cfg.configured) return source_push_prepare(t) ? 0 : SOURCE_ERR_FALLBACK;
    if (p->opt[UPSTREAM]) return SOURCE_ERR_FALLBACK;
    const char *url = NULL;
    for (remote *r = cfg.remotes; r; r = r->next) {
        if (strcmp(r->name, t->name)) continue;
        if (url || !source_refs_is_valid_branch_name(t->name)) return SOURCE_ERR_FALLBACK;
        url = r->url;
    }
    if (!url) {
        if (!strpbrk(t->name, ":/")) return SOURCE_ERR_FALLBACK;
        url = t->name;
        t->name = NULL;
    }
    if (source_net_parse_url(url, &t->url)) return SOURCE_ERR_FALLBACK;
    t->url.receive_pack = true;
    return 0;
}

static int command(push *p, int argc, char **argv) {
    bool tags = false, all = false, options = true;
    p->capacity = (size_t)argc + 1;
    p->refs = calloc(p->capacity, sizeof *p->refs);
    if (!p->refs) return 1;
    update *next = p->refs;
    for (int i = 1; i < argc; i++) {
        char *arg = argv[i];
        if (options && !strcmp(arg, "--")) {
            options = false;
            continue;
        }
        if (!options || *arg != '-') {
            if (!p->target.name) p->target.name = arg;
            else {
                next->order = (size_t)i;
                next++->spec = arg;
            }
            continue;
        }
        int k = source_word_index(arg, "--quiet\0--force\0--dry-run\0--set-upstream\0--delete\0--atomic\0-q\0-f\0-n\0-u\0-d\0");
        if (k >= 0) p->opt[k % OPTIONS] = true;
        else if (!strcmp(arg, "--tags")) tags = true;
        else if (!strcmp(arg, "--all")) all = true;
        else if (!strcmp(arg, "--porcelain")) p->porcelain = !p->json;
        else {
            if (p->lease || !starts(arg, "--force-with-lease")) return SOURCE_ERR_FALLBACK;
            arg += sizeof "--force-with-lease" - 1;
            if (*arg && (*arg++ != '=' || *arg == ':')) return SOURCE_ERR_FALLBACK;
            p->lease = arg;
        }
    }
    if (all && (tags || next != p->refs || p->opt[REMOVE]))
        return source_error(p->json, "Cannot combine --all with --tags, --delete or refspecs", 128);
    if (p->opt[REMOVE] && (tags || next == p->refs)) return source_error(p->json, "Specify refs to delete", 128);
    if (tags && p->opt[UPSTREAM]) return SOURCE_ERR_FALLBACK;
    bool implicit = !tags && !all && next == p->refs;
    int prepared = prepare(p, implicit);
    if (prepared) return prepared;
    if (implicit) next++;
    p->http = p->target.url.scheme <= SOURCE_NET_HTTPS;
    for (p->end = p->refs; p->end < next; p->end++)
        if (!refspec(p, p->end) || lookup(p, p->end->dst)) return SOURCE_ERR_FALLBACK;
    if ((all || tags) && !source_visit_refs(&p->target.repo, p->target.alg, all ? HEADS : TAGS, add_ref, p))
        return source_error(p->json, "Cannot read local refs", 1);
    if (all && p->refs == p->end) return source_error(p->json, "No branches to push", 1);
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
