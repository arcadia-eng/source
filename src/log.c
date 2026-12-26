#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "history.h"
#include "sync.h"
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    const uint8_t *fan, *ids;
    size_t count;
} oid_index;

static bool next_index(source_odb *odb, size_t *i, oid_index *index) {
    while (*i < odb->pack_count) {
        const source_pack *p = &odb->packs[(*i)++];
        if (p->covered || !p->obj_count)
            continue;
        if (p->idx_version != 2)
            return false;
        index->fan = p->idx_map + 8;
        index->ids = index->fan + 1024;
        index->count = p->obj_count;
        return true;
    }
    if ((*i)++ == odb->pack_count && odb->midx) {
        index->fan = odb->midx->oidf;
        index->ids = odb->midx->oidl;
        index->count = source_get_be32(index->fan + 1020);
        return true;
    }
    index->count = 0;
    return true;
}

int source_history_prefix(const char **s, const char *words);
SOURCE_COLD int source_history_expand(source_odb *odb, const char *name, size_t n, source_oid *oid);

SOURCE_COLD int source_history_expand(source_odb *odb, const char *name, size_t n, source_oid *oid) {
    size_t full = source_oid_hexsz(odb->hash_alg);
    if (n < 4 || n >= full)
        return SOURCE_ERR_NOTFOUND;
    char hex[SOURCE_OID_MAX_HEXSZ + 1];
    memcpy(hex, name, n);
    memset(hex + n, '0', full - n);
    source_oid low;
    if (source_oid_from_hex(hex, full, odb->hash_alg, &low))
        return SOURCE_ERR_NOTFOUND;
    if (source_odb_index(odb) || odb->alt_count)
        return SOURCE_ERR_UNSUPPORTED;
    source_oid_to_hex(&low, hex);
    char dir[] = {hex[0], hex[1], 0};
    DIR *d = source_opendir_joined(odb->objects_dir, dir, NULL, 0);
    int rc = SOURCE_ERR_NOTFOUND;
    if (d) {
        errno = 0;
        struct dirent *entry;
        while ((entry = readdir(d))) {
            const char *s = entry->d_name;
            if (strncmp(s, hex + 2, n - 2) || strlen(s) != full - 2)
                continue;
            memcpy(hex + 2, s, full - 2);
            source_oid id;
            if (source_oid_from_hex(hex, full, odb->hash_alg, &id))
                continue;
            if (!rc) {
                closedir(d);
                return SOURCE_ERR_EXISTS;
            }
            *oid = id;
            rc = 0;
        }
        int error = errno;
        if (closedir(d) || error)
            return SOURCE_ERR_IO;
    } else if (errno != ENOENT) {
        return SOURCE_ERR_IO;
    }
    size_t i = 0;
    oid_index index;
    for (;;) {
        if (!next_index(odb, &i, &index))
            return SOURCE_ERR_UNSUPPORTED;
        if (!index.count)
            return rc;
        size_t start = source_oid_lower_bound(&low, index.fan, index.ids);
        for (size_t j = start; j < index.count; j++) {
            const uint8_t *id = index.ids + j * low.len;
            if (memcmp(id, low.bytes, n / 2) || (n % 2 && (id[n / 2] & 0xf0) != low.bytes[n / 2]))
                break;
            if (!rc && memcmp(oid->bytes, id, low.len))
                return SOURCE_ERR_EXISTS;
            memcpy(oid->bytes, id, low.len);
            oid->len = low.len;
            rc = 0;
        }
    }
}

static void extend_oid(const source_oid *id, const uint8_t *other, size_t *width) {
    size_t byte = 0;
    while (byte < id->len && id->bytes[byte] == other[byte])
        byte++;
    if (byte == id->len)
        return;
    size_t n = byte * 2 + (((id->bytes[byte] ^ other[byte]) & 0xf0u) == 0);
    if (n >= *width)
        *width = n + 1;
}

static void neighbors(const source_oid *id, const uint8_t *fan, const uint8_t *list, size_t count, size_t *width) {
    size_t lo = source_oid_lower_bound(id, fan, list);
    for (size_t i = lo ? lo - 1 : lo; i < count && i <= lo + 1; i++)
        extend_oid(id, list + i * id->len, width);
}

typedef struct short_name {
    char hex[SOURCE_OID_MAX_HEXSZ + 1];
    size_t width;
    struct short_name *next;
} short_name;

typedef struct {
    short_name *buckets[256];
    size_t full;
    int fd;
    atomic_uint next;
} loose_scan;

static void *scan_loose(void *arg) {
    loose_scan *scan = arg;
    size_t full = scan->full, rest = full - 2;
    for (;;) {
        unsigned i = atomic_fetch_add_explicit(&scan->next, 1, memory_order_relaxed);
        if (i >= 256)
            return NULL;
        short_name *head = scan->buckets[i];
        if (!head)
            continue;
        char prefix[] = {head->hex[0], head->hex[1], 0};
        DIR *dir = source_opendir_at(scan->fd, prefix);
        if (!dir) {
            if (errno != ENOENT)
                return scan;
            continue;
        }
        errno = 0;
        struct dirent *entry;
        while ((entry = readdir(dir))) {
            const char *s = entry->d_name;
            for (short_name *n = head; n; n = n->next) {
                size_t len = 2;
                while (len < full && n->hex[len] == s[len - 2])
                    len++;
                if (len >= n->width && len < full && strlen(s) == rest && strspn(s, "0123456789abcdef") == rest)
                    n->width = len + 1;
            }
        }
        int error = errno;
        if (closedir(dir) || error)
            return scan;
    }
}

static bool abbreviate(source_odb *odb, size_t width, short_name *names, size_t count,
                       commit **rows, const source_oid *ids) {
    size_t full = source_oid_hexsz(odb->hash_alg);
    size_t pos = 0, packed = 0;
    oid_index index;
    for (size_t i = 0; i < count; i++)
        names[i].width = 0;
    for (;;) {
        if (!next_index(odb, &pos, &index))
            return false;
        if (!index.count)
            break;
        packed += index.count;
        for (size_t i = 0; i < count; i++) {
            const source_oid *id = rows ? &rows[i]->oid : &ids[i];
            neighbors(id, index.fan, index.ids, index.count, &names[i].width);
        }
    }
    if (!width) {
        width = 7;
        for (; packed >= 16384; packed >>= 2)
            width++;
    }
    loose_scan scan = {.full = full};
    size_t dirs = 0;
    for (size_t i = 0; i < count; i++) {
        short_name *n = names + i;
        const source_oid *id = rows ? &rows[i]->oid : &ids[i];
        source_oid_to_hex(id, n->hex);
        if (n->width < width)
            n->width = width;
        if (n->width == full)
            continue;
        n->next = scan.buckets[id->bytes[0]];
        dirs += !n->next;
        scan.buckets[id->bytes[0]] = n;
    }
    scan.fd = open(odb->objects_dir, O_RDONLY | O_DIRECTORY);
    if (scan.fd < 0)
        return false;
    pthread_t workers[7];
    size_t started = 0;
    while (started < sizeof(workers) / sizeof(*workers) && dirs >= (started + 1) * 8 &&
           !pthread_create(&workers[started], NULL, scan_loose, &scan))
        started++;
    bool ok = !scan_loose(&scan);
    while (started) {
        void *failed;
        if (pthread_join(workers[--started], &failed) || failed)
            ok = false;
    }
    close(scan.fd);
    return ok;
}

SOURCE_COLD bool source_history_id(history *h, const source_oid *id, size_t width) {
    short_name name;
    if (width >= (size_t)id->len * 2) {
        source_oid_to_hex(id, name.hex);
        name.width = (size_t)id->len * 2;
    } else if (source_odb_index(&h->odb) || h->odb.alt_count || !abbreviate(&h->odb, width, &name, 1, NULL, id))
        return false;
    return !source_buf_append(&h->out, name.hex, name.width);
}

bool source_file_patch(source_buf *out, source_odb *odb, const source_index_entry *e,
                       source_buf *work, source_oid *oid);

bool source_diff_patch(source_buf *out, const char *common_dir, source_hash_alg alg,
                       const source_index_entry *const *entries, size_t count) {
    enum { MAX_FILES = 16 };
    short_name names[2 * MAX_FILES];
    source_oid ids[2 * MAX_FILES];
    source_buf patches[MAX_FILES] = {0}, work = {0};
    source_odb odb;
    if (count > MAX_FILES || source_odb_prepare(&odb, common_dir, alg))
        return false;
    bool ok = !source_odb_index(&odb) && !odb.alt_count && !odb.midx;
    for (size_t i = 0; ok && i < count; i++) {
        ids[2 * i] = entries[i]->oid;
        ok = source_file_patch(&patches[i], &odb, entries[i], &work, &ids[2 * i + 1]);
    }
    source_buf_free(&work);
    ok = ok && abbreviate(&odb, 0, names, count * 2, NULL, ids);
    for (size_t i = 0; i < count; i++) {
        const char *name = entries[i]->path;
        const char *tab = strchr(name, ' ') ? "\t" : "";
        short_name *a = &names[i * 2], *b = a + 1;
        if (ok) {
            a->hex[a->width] = b->hex[b->width] = 0;
            ok = !source_buf_appendf(out, "diff --git a/%s b/%s\nindex %s..%s %o\n--- a/%s%s\n+++ b/%s%s\n",
                                     name, name, a->hex, b->hex, entries[i]->mode, name, tab, name, tab) &&
                 !source_buf_append(out, patches[i].data, patches[i].len);
        }
        source_buf_free(&patches[i]);
    }
    source_odb_close(&odb);
    return ok;
}

static bool message(source_buf *out, commit_text *t, bool raw) {
    const uint8_t *line;
    size_t pos = t->body, len, end = out->len;
    bool started = false;
    while (source_next_line(t->data, t->len, &pos, &line, &len)) {
        while (len && (line[len - 1] == ' ' || line[len - 1] == '\t' || line[len - 1] == '\r'))
            len--;
        if (!len && !started)
            continue;
        if (raw) {
            if ((!started && source_buf_append_ch(out, '\n')) || source_buf_append(out, "    ", 4))
                return false;
        } else if (!len) {
            break;
        } else if (started && source_buf_append_ch(out, ' ')) {
            return false;
        }
        if (source_buf_append(out, line, len) || (raw && source_buf_append_ch(out, '\n')))
            return false;
        started = true;
        if (len)
            end = out->len;
    }
    out->len = end;
    return true;
}

static bool parents(history *h, commit *c, size_t width) {
    for (size_t i = 0; i < c->count; i++)
        if ((i && source_buf_append_ch(&h->out, ' ')) || !source_history_id(h, &c->parents[i]->oid, width))
            return false;
    return true;
}

static bool render(history *h, commit *c, commit_text *t, short_name *name, const char *format) {
    source_buf *out = &h->out;
    if (!format) {
        if ((out->len && source_buf_append_ch(out, h->zero ? 0 : '\n')) ||
            source_buf_append_str(out, "commit ") || !source_history_id(h, &c->oid, SIZE_MAX) ||
            source_buf_append_ch(out, '\n')) return false;
        if (h->format == RAW)
            return !source_buf_append(out, t->data, t->body - 1) && message(out, t, true);
        if (c->count > 1 && (source_buf_append_str(out, "Merge: ") || !parents(h, c, h->abbrev) ||
                             source_buf_append_ch(out, '\n'))) return false;
        return source_author_header(out, t->author) && message(out, t, true);
    }
    while (*format) {
        const char *p = format;
        size_t n = strcspn(format, "%");
        format += n;
        if (!n) {
            format++;
            enum { SHORT_ID, SUBJECT, FULL_ID, BODY, PARENTS, AUTHOR, COMMITTER, ESCAPE };
            int key = source_history_prefix(&format, "h\0s\0H\0B\0P\0a\0c\0%\0n\0x00\0x09\0");
            switch (key) {
            case -1: return false;
            case SHORT_ID:
            case FULL_ID:
                if (key == SHORT_ID && name) {
                    p = name->hex;
                    n = name->width;
                } else {
                    if (!source_history_id(h, &c->oid, SIZE_MAX)) return false;
                    continue;
                }
                break;
            case SUBJECT:
                if (!message(out, t, false)) return false;
                continue;
            case BODY:
                p = (const char *)t->data + t->body;
                n = t->len - t->body;
                break;
            case PARENTS:
                if (!parents(h, c, SIZE_MAX)) return false;
                continue;
            case AUTHOR:
            case COMMITTER: {
                p = t->author;
                if (key == COMMITTER) {
                    p = strchr(t->timestamp, '\n') + 1;
                    if (strncmp(p, "committer ", 10)) return false;
                    p += 10;
                }
                const char *lt = strchr(p, '<'), *gt = strchr(lt, '>');
                switch (*format++) {
                case 'n':
                    while (lt > p && (lt[-1] == ' ' || lt[-1] == '\t')) lt--;
                    n = (size_t)(lt - p);
                    break;
                case 'e': p = lt + 1; n = (size_t)(gt - p); break;
                case 't': p = gt + 2; n = strcspn(p, " "); break;
                default: return false;
                }
                break;
            }
            default:
                p = &"%\n\0\t"[key - ESCAPE];
                n = 1;
                break;
            }
        }
        if (source_buf_append(out, p, n)) return false;
    }
    return !h->upstream || (!source_buf_append_ch(out, 0) &&
                            !source_buf_append_ch(out, c->marks & PUSHED ? '1' : '0'));
}

bool source_history_pretty(history *h, commit **rows, size_t count, const char *format, bool separator) {
    short_name *names = NULL;
    if (format && strstr(format, "%h") && count && h->abbrev != source_oid_hexsz(h->odb.hash_alg)) {
        if (count > SIZE_MAX / sizeof(*names))
            return false;
        names = source_arena_alloc(&h->arena, count * sizeof(*names), _Alignof(short_name));
        if (!names || source_odb_index(&h->odb) || h->odb.alt_count ||
            !abbreviate(&h->odb, h->abbrev, names, count, rows, NULL))
            return false;
    }
    for (size_t i = 0; i < count; i++) {
        commit_text t = {0};
        bool ok = source_graph_text(h, rows[i], &t) &&
                  render(h, rows[i], &t, names ? names + i : NULL, format);
        free(t.data);
        if (!ok || (format && (!separator || i + 1 < count) && source_buf_append_ch(&h->out, h->zero ? 0 : '\n')))
            return false;
    }
    return true;
}
