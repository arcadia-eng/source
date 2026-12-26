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
    source_midx *m = odb->midx;
    size_t indexed = m ? source_get_be32(m->oidf + 1020) : 0;
    size_t packed = indexed;
    for (size_t i = 0; i < odb->pack_count; i++) {
        const source_pack *p = &odb->packs[i];
        if (p->covered)
            continue;
        if (p->idx_version != 2)
            return false;
        packed += p->obj_count;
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
        n->width = width;
        if (m)
            neighbors(id, m->oidf, m->oidl, indexed, &n->width);
        for (size_t j = 0; j < odb->pack_count; j++) {
            const source_pack *p = &odb->packs[j];
            if (p->covered)
                continue;
            const uint8_t *fan = p->idx_map + 8;
            neighbors(id, fan, fan + 1024, p->obj_count, &n->width);
        }
        if (n->width == full)
            continue;
        n->next = scan.buckets[id->bytes[0]];
        dirs += !n->next;
        scan.buckets[id->bytes[0]] = n;
    }
    scan.fd = open(odb->objects_dir, O_RDONLY | O_DIRECTORY);
    if (scan.fd < 0)
        return false;
    pthread_t workers[3];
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

static bool render(history *h, commit *c, commit_text *t, short_name *name) {
    source_buf *out = &h->out;
    short_name full;
    if (!name) {
        source_oid_to_hex(&c->oid, full.hex);
        full.width = (size_t)c->oid.len * 2;
        name = &full;
    }
    char term = h->zero ? '\0' : '\n';
    bool raw = h->format == RAW, line = h->format == ONELINE;
    if (raw && ((out->len && source_buf_append_ch(out, term)) || source_buf_append(out, "commit ", 7)))
        return false;
    name->hex[name->width] = raw ? '\n' : line ? ' ' : '\0';
    if (source_buf_append(out, name->hex, name->width + 1) ||
        (raw && source_buf_append(out, t->data, t->body - 1)) || !message(out, t, raw))
        return false;
    if (raw)
        return true;
    if (!line && (source_buf_append_ch(out, 0) || source_buf_append(out, t->author, t->author_len) ||
                  source_buf_append_ch(out, 0) ||
                  source_buf_append(out, t->timestamp, t->timestamp_len) ||
                  (h->upstream && (source_buf_append_ch(out, 0) ||
                                   source_buf_append_ch(out, c->marks & PUSHED ? '1' : '0')))))
        return false;
    return !source_buf_append_ch(out, term);
}

bool source_history_log(history *h, commit **rows, size_t count) {
    short_name *names = NULL;
    if (h->format == ONELINE && count && h->abbrev != source_oid_hexsz(h->odb.hash_alg)) {
        if (count > SIZE_MAX / sizeof(*names))
            return false;
        names = source_arena_alloc(&h->arena, count * sizeof(*names), _Alignof(short_name));
        if (!names || source_odb_index(&h->odb) || h->odb.alt_count ||
            !abbreviate(&h->odb, h->abbrev, names, count, rows, NULL))
            return false;
    }
    for (size_t i = 0; i < count; i++) {
        commit_text t = {0};
        bool ok = source_graph_text(h, rows[i], &t) && render(h, rows[i], &t, names ? names + i : NULL);
        free(t.data);
        if (!ok)
            return false;
    }
    return true;
}
