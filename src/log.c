#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "history.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>

static void extend(const char *hex, const char *other, size_t skip, size_t *width) {
    size_t i = skip;
    while (hex[i] && hex[i] == other[i - skip])
        i++;
    if (hex[i] && i >= *width)
        *width = i + 1;
}

static void neighbors(const source_oid *id, const uint8_t *list, size_t count, const char *hex, size_t *width) {
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (memcmp(list + mid * id->len, id->bytes, id->len) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    for (size_t i = lo ? lo - 1 : lo; i < count && i <= lo + 1; i++) {
        source_oid other = {.len = id->len};
        char name[SOURCE_OID_MAX_HEXSZ + 1];
        memcpy(other.bytes, list + i * id->len, id->len);
        source_oid_to_hex(&other, name);
        extend(hex, name, 0, width);
    }
}

typedef struct short_name {
    char hex[SOURCE_OID_MAX_HEXSZ + 1];
    size_t width;
    struct short_name *next;
} short_name;

static bool abbreviate(history *h, commit **rows, size_t count, short_name *names) {
    source_odb *odb = &h->odb;
    if (source_odb_index(odb) || odb->alt_count)
        return false;
    size_t raw = source_oid_rawsz(odb->hash_alg);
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
    if (!h->abbrev) {
        h->abbrev = 7;
        for (; packed >= 16384; packed >>= 2)
            h->abbrev++;
    }
    short_name *buckets[256] = {0};
    for (size_t i = 0; i < count; i++) {
        const source_oid *id = &rows[i]->oid;
        short_name *n = names + i;
        source_oid_to_hex(id, n->hex);
        n->width = h->abbrev;
        if (n->width == raw * 2)
            continue;
        if (m)
            neighbors(id, m->oidl, indexed, n->hex, &n->width);
        for (size_t j = 0; j < odb->pack_count; j++) {
            const source_pack *p = &odb->packs[j];
            if (!p->covered)
                neighbors(id, p->idx_map + 1032, p->obj_count, n->hex, &n->width);
        }
        n->next = buckets[id->bytes[0]];
        buckets[id->bytes[0]] = n;
    }
    for (size_t i = 0; i < 256; i++) {
        short_name *head = buckets[i];
        if (!head)
            continue;
        char path[SOURCE_PATH_MAX], prefix[] = {head->hex[0], head->hex[1], 0};
        if (source_path_join(path, sizeof(path), odb->objects_dir, prefix))
            return false;
        DIR *dir = opendir(path);
        if (!dir) {
            if (errno != ENOENT)
                return false;
            continue;
        }
        errno = 0;
        struct dirent *entry;
        while ((entry = readdir(dir))) {
            const char *s = entry->d_name;
            if (strlen(s) != raw * 2 - 2 || strspn(s, "0123456789abcdef") != raw * 2 - 2)
                continue;
            for (short_name *n = head; n; n = n->next)
                extend(n->hex, s, 2, &n->width);
        }
        int error = errno;
        if (closedir(dir) || error)
            return false;
    }
    return true;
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
            if ((!started && source_buf_append_ch(out, '\n')) || source_buf_append_str(out, "    ") ||
                source_buf_append(out, line, len) || source_buf_append_ch(out, '\n'))
                return false;
        } else {
            if (!len)
                break;
            if ((started && source_buf_append_ch(out, ' ')) || source_buf_append(out, line, len))
                return false;
        }
        started = true;
        if (len)
            end = out->len;
    }
    out->len = end;
    return true;
}

static bool render(history *h, commit *c, commit_text *t, const short_name *name) {
    source_buf *out = &h->out;
    char hex[SOURCE_OID_MAX_HEXSZ + 1];
    if (!name)
        source_oid_to_hex(&c->oid, hex);
    char term = h->zero ? '\0' : '\n';
    if (h->format == RAW)
        return (!out->len || !source_buf_append_ch(out, term)) &&
               !source_buf_appendf(out, "commit %s\n", hex) &&
               !source_buf_append(out, t->data, t->body - 1) && message(out, t, true);
    bool line = h->format == ONELINE;
    if ((name ? source_buf_append(out, name->hex, name->width) : source_buf_append_str(out, hex)) ||
        source_buf_append_ch(out, line ? ' ' : '\0') || !message(out, t, false))
        return false;
    if (!line && (source_buf_append_ch(out, 0) || source_buf_append(out, t->author, t->author_len) ||
                  source_buf_append_ch(out, 0) ||
                  source_buf_append(out, t->timestamp, strspn(t->timestamp, "0123456789")) ||
                  (h->upstream && (source_buf_append_ch(out, 0) ||
                                   source_buf_append_ch(out, c->marks & PUSHED ? '1' : '0')))))
        return false;
    return !source_buf_append_ch(out, term);
}

bool source_history_log(history *h, commit **rows, size_t count) {
    short_name *names = NULL;
    if (h->format == ONELINE && count) {
        if (count > SIZE_MAX / sizeof(*names))
            return false;
        names = source_arena_alloc(&h->arena, count * sizeof(*names), _Alignof(short_name));
        if (!names || !abbreviate(h, rows, count, names))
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
