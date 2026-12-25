#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "history.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void extend(const char *hex, const char *other, size_t skip, size_t *width) {
    size_t i = skip;
    while (hex[i] && hex[i] == other[i - skip])
        i++;
    if (hex[i] && i >= *width)
        *width = i + 1;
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
    size_t b = id->bytes[0];
    size_t lo = b ? source_get_be32(fan + (b - 1) * 4) : 0;
    size_t hi = source_get_be32(fan + b * 4);
    if (hi > count)
        hi = count;
    if (lo > hi)
        lo = hi;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (memcmp(list + mid * id->len, id->bytes, id->len) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    for (size_t i = lo ? lo - 1 : lo; i < count && i <= lo + 1; i++)
        extend_oid(id, list + i * id->len, width);
}

typedef struct short_name {
    char hex[SOURCE_OID_MAX_HEXSZ + 1];
    size_t width;
    struct short_name *next;
} short_name;

static bool abbreviate(history *h, commit **rows, size_t count, short_name *names) {
    source_odb *odb = &h->odb;
    size_t raw = source_oid_rawsz(odb->hash_alg);
    size_t full = raw * 2;
    if (h->abbrev == full) {
        for (size_t i = 0; i < count; i++) {
            source_oid_to_hex(&rows[i]->oid, names[i].hex);
            names[i].width = full;
        }
        return true;
    }
    if (source_odb_index(odb) || odb->alt_count)
        return false;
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
        if (m)
            neighbors(id, m->oidf, m->oidl, indexed, &n->width);
        for (size_t j = 0; j < odb->pack_count; j++) {
            const source_pack *p = &odb->packs[j];
            if (!p->covered)
                neighbors(id, p->idx_map + 8, p->idx_map + 1032, p->obj_count, &n->width);
        }
        n->next = buckets[id->bytes[0]];
        buckets[id->bytes[0]] = n;
    }
    int objfd = open(odb->objects_dir, O_RDONLY | O_DIRECTORY);
    if (objfd < 0)
        return false;
    size_t rest = full - 2;
    bool ok = true;
    for (size_t i = 0; i < 256 && ok; i++) {
        short_name *head = buckets[i];
        if (!head)
            continue;
        char prefix[] = {head->hex[0], head->hex[1], 0};
        DIR *dir = source_opendir_at(objfd, prefix);
        if (!dir) {
            if (errno != ENOENT)
                ok = false;
            continue;
        }
        errno = 0;
        struct dirent *entry;
        while ((entry = readdir(dir))) {
            const char *s = entry->d_name;
            bool hit = false;
            for (short_name *n = head; n; n = n->next) {
                if (s[0] == n->hex[2] && s[1] == n->hex[3]) {
                    hit = true;
                    break;
                }
            }
            if (!hit || strlen(s) != rest || strspn(s, "0123456789abcdef") != rest)
                continue;
            for (short_name *n = head; n; n = n->next)
                if (s[0] == n->hex[2] && s[1] == n->hex[3])
                    extend(n->hex, s, 2, &n->width);
        }
        int error = errno;
        if (closedir(dir) || error)
            ok = false;
    }
    close(objfd);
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
            if ((!started && source_buf_append_ch(out, '\n')) || source_buf_append(out, "    ", 4) ||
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
    size_t hex_len = (size_t)c->oid.len * 2;
    if (!name)
        source_oid_to_hex(&c->oid, hex);
    char term = h->zero ? '\0' : '\n';
    if (h->format == RAW)
        return (!out->len || !source_buf_append_ch(out, term)) &&
               !source_buf_append(out, "commit ", 7) &&
               !source_buf_append(out, hex, hex_len) &&
               !source_buf_append_ch(out, '\n') &&
               !source_buf_append(out, t->data, t->body - 1) && message(out, t, true);
    bool line = h->format == ONELINE;
    if ((name ? source_buf_append(out, name->hex, name->width) : source_buf_append(out, hex, hex_len)) ||
        source_buf_append_ch(out, line ? ' ' : '\0') || !message(out, t, false))
        return false;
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
