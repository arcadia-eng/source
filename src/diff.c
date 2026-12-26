#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "sync.h"
#include "hash.h"
#include "history.h"
#include "refs.h"
#include "tree.h"
#include <errno.h>
#include <stdio.h>
#include "util.h"
#include <fcntl.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { MAX_BYTES = 262144, MAX_LINES = 4096, MAX_EDITS = 64, MAX_CELLS = 262144, CONTEXT = 3 };

typedef struct {
    const uint8_t *data;
    size_t len;
} Line;

typedef struct {
    Line lines[MAX_LINES];
    int count;
} Text;

typedef struct {
    int a, b, end_a, end_b;
} Change;

static bool split(Text *text, const uint8_t *data, size_t len) {
    if (len > MAX_BYTES || (len && memchr(data, 0, len < 8000 ? len : 8000)))
        return false;
    text->count = 0;
    while (len) {
        if (text->count == MAX_LINES)
            return false;
        const uint8_t *lf = memchr(data, '\n', len);
        size_t n = lf ? (size_t)(lf - data) + 1 : len;
        text->lines[text->count++] = (Line){data, n};
        data += n;
        len -= n;
    }
    return true;
}

static bool equal(Line a, Line b) {
    return a.len == b.len && !memcmp(a.data, b.data, a.len);
}

typedef struct {
    const char *path;
    int add, del;
    bool binary;
} Stat;

static bool ambiguous(const Text *text, int start, int end, bool single) {
    const Line *lines = text->lines;
    if (start == end) return false;
    if (single && start && lines[start - 1].len > 1 && equal(lines[start - 1], lines[end - 1])) return true;
    if (end < text->count)
        for (int i = start; i < end; i++)
            if (equal(lines[i], lines[end])) return true;
    return false;
}

static int changes(const Text *old, const Text *new, Change *result, Stat *stat) {
    const Line *a = old->lines, *b = new->lines;
    int start = 0, n = old->count, m = new->count;
    while (start < n && start < m && equal(a[start], b[start])) start++;
    while (n > start && m > start && equal(a[n - 1], b[m - 1])) {
        n--;
        m--;
    }
    int stride = m - start + 1, cells = (n - start + 1) * stride;
    if (cells > MAX_CELLS) return 0;
    uint16_t *length = calloc((size_t)cells, sizeof(*length));
    if (!length) return 0;
    for (int i = n - 1; i >= start; i--) {
        uint16_t *row = length + (i - start) * stride;
        for (int j = m - start - 1; j >= 0; j--) {
            uint16_t down = row[j + stride], right = row[j + 1];
            row[j] = equal(a[i], b[j + start]) ? (uint16_t)(row[j + stride + 1] + 1) : down > right ? down : right;
        }
    }
    if (stat) {
        stat->del = n - start - *length;
        stat->add = m - start - *length;
        free(length);
        return 1;
    }
    int x = start, y = start, count = 0;
    const uint16_t *p = length;
    while (x < n || y < m) {
        if (x < n && y < m && equal(a[x], b[y])) {
            x++;
            y++;
            p += stride + 1;
            continue;
        }
        if (count == MAX_EDITS) {
            count = 0;
            break;
        }
        int ax = x, by = y;
        const uint16_t *q = p;
        while (x < n && *p == p[stride]) {
            x++;
            p += stride;
        }
        while (y < m && *q == q[1]) {
            y++;
            q++;
        }
        p += y - by;
        if (*p != *q || ambiguous(old, ax, x, by == y) || ambiguous(new, by, y, ax == x)) {
            count = 0;
            break;
        }
        result[count++] = (Change){ax, by, x, y};
    }
    free(length);
    return count;
}

static bool range(source_buf *out, char sign, int start, int end) {
    int count = end - start;
    return !source_buf_appendf(out, " %c%d", sign, start + (count != 0)) &&
           (count == 1 || !source_buf_appendf(out, ",%d", count));
}

static bool heading(source_buf *out, const Text *old, int start) {
    while (start) {
        Line line = old->lines[--start];
        unsigned char c = line.data[0];
        if ((unsigned)((c | 32) - 'a') >= 26 && c != '_' && c != '$')
            continue;
        size_t len = line.len < 80 ? line.len : 80;
        while (len && (line.data[len - 1] == ' ' || line.data[len - 1] == '\t' ||
                       line.data[len - 1] == '\r' || line.data[len - 1] == '\n'))
            len--;
        if (source_buf_append_ch(out, ' ') || source_buf_append(out, line.data, len))
            return false;
        break;
    }
    return !source_buf_append_ch(out, '\n');
}

static bool emit(source_buf *out, char sign, const Text *text, int from, int to) {
    for (int i = from; i < to; i++) {
        Line line = text->lines[i];
        if (source_buf_append_ch(out, sign) || source_buf_append(out, line.data, line.len) ||
            (line.data[line.len - 1] != '\n' &&
             source_buf_append_str(out, "\n\\ No newline at end of file\n")))
            return false;
    }
    return true;
}

__attribute__((noinline)) static bool hunks(source_buf *out, const Text *old, const Text *new, Stat *stat) {
    Change list[MAX_EDITS];
    int count = changes(old, new, list, stat);
    if (stat) return count != 0;
    for (int i = 0; i < count;) {
        int last = i;
        while (last + 1 < count && list[last + 1].a - list[last].end_a <= 2 * CONTEXT)
            last++;
        int before = list[i].a < CONTEXT ? list[i].a : CONTEXT;
        int after = old->count - list[last].end_a;
        if (after > CONTEXT)
            after = CONTEXT;
        int pos = list[i].a - before, end = list[last].end_a + after;
        if (source_buf_append_str(out, "@@") || !range(out, '-', pos, end) ||
            !range(out, '+', list[i].b - before, list[last].end_b + after) ||
            source_buf_append_str(out, " @@") || !heading(out, old, pos))
            return false;
        for (; i <= last; i++) {
            Change c = list[i];
            if (!emit(out, ' ', old, pos, c.a) || !emit(out, '-', old, c.a, c.end_a) ||
                !emit(out, '+', new, c.b, c.end_b))
                return false;
            pos = c.end_a;
        }
        if (!emit(out, ' ', old, pos, end))
            return false;
    }
    return count != 0;
}

static bool plain_name(const char *name) {
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (*p < 32 || *p >= 127 || *p == '"' || *p == '\\')
            return false;
    return true;
}

typedef struct {
    uint8_t *data;
    size_t size;
} Blob;

static bool load_blob(source_odb *odb, const source_oid *oid, Blob *s) {
    if (!oid || s->data)
        return true;
    source_obj_type type;
    uint64_t size;
    return !source_odb_blob_size(odb, oid, &size) && size <= MAX_BYTES &&
           !source_odb_read(odb, oid, &type, &s->data, &s->size) && type == SOURCE_OBJ_BLOB;
}

static bool binary(Blob s) {
    return s.size && memchr(s.data, 0, s.size < 8000 ? s.size : 8000);
}

static bool text_diff(source_buf *out, Blob a, Blob b, Stat *stat) {
    Text old, new;
    return split(&old, a.data, a.size) && split(&new, b.data, b.size) && hunks(out, &old, &new, stat);
}

static bool read_regular(const char *path, source_buf *buf, const struct stat *known, uint32_t mode) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return false;
    struct stat st;
    bool ok = known || (!fstat(fd, &st) && S_ISREG(st.st_mode) && (!mode || !((st.st_mode ^ mode) & 0100)));
    if (ok) {
        off_t size = known ? known->st_size : st.st_size;
        buf->len = 0;
        ok = size >= 0 && size <= MAX_BYTES &&
             (mode ? !source_buf_reserve(buf, (size_t)size) : (size_t)size < buf->cap) &&
             read(fd, buf->data, (size_t)size + 1) == size;
        if (ok) buf->len = (size_t)size;
    }
    close(fd);
    return ok;
}

bool source_file_patch(source_buf *out, source_odb *odb, const source_index_entry *e,
                       source_buf *work, source_oid *oid);

__attribute__((noinline))
bool source_file_patch(source_buf *out, source_odb *odb, const source_index_entry *e,
                       source_buf *work, source_oid *oid) {
    enum { SLOTS = 16 };
    typedef struct {
        source_oid base, oid;
        source_buf content;
        size_t work_size;
    } Patch;
    static Patch cache[SLOTS];
    static unsigned next;

    const char *name = e->path;
    if (!S_ISREG(e->mode) || !plain_name(name))
        return false;
    if (!read_regular(name, work, NULL, e->mode)) return false;
    size_t size = work->len;
    uint8_t *data = (uint8_t *)work->data;
    for (Patch *p = cache; p < cache + SLOTS; p++) {
        if (size && p->work_size == size && source_oid_eq(&p->base, &e->oid) && !memcmp(data, p->content.data, size)) {
            uint64_t bytes;
            if (source_odb_blob_size(odb, &e->oid, &bytes) || bytes > MAX_BYTES) return false;
            *oid = p->oid;
            return !source_buf_append(out, p->content.data + size, p->content.len - size);
        }
    }

    Blob base = {0};
    bool ok = load_blob(odb, &e->oid, &base) &&
              !source_hash_git_object(odb->hash_alg, "blob", data, size, false, oid) &&
              text_diff(out, base, (Blob){data, size}, NULL);
    free(base.data);
    if (ok && size && size + out->len < MAX_BYTES) {
        Patch *p = &cache[next++ % SLOTS];
        p->work_size = 0;
        source_buf_reset(&p->content);
        if (!source_buf_append(&p->content, data, size) &&
            !source_buf_append(&p->content, out->data, out->len)) {
            p->base = e->oid;
            p->oid = *oid;
            p->work_size = size;
        }
    }
    return ok;
}

enum { PATCH, STAT, NAMES, NUMSTAT, STATUS, TREE_RAW, LIMIT = 128, DIRECT = 2048 };

typedef struct Candidate {
    struct Candidate *next;
    source_oid oid;
    uint8_t *spans;
    uint64_t size;
} Candidate;

typedef struct {
    int format, count;
    size_t abbrev;
    char **specs;
    const char *git_dir;
    unsigned filter;
    bool all_or_none;
    uint8_t *clean;
    Candidate *added, *deleted;
    bool commit, recursive, directories, show_root, no_id;
    char terminator;
    bool filemode, tree_to_work, nul, no_renames, quiet, changed, no_color, raw_utf8, worktree_config, renames_off;
    source_buf out, work;
    source_arena paths;
    source_index index;
    source_odb odb;
    Stat rows[LIMIT];
} Diff;

static SOURCE_COLD int scale(int value, int width, int max) {
    return value && max > width ? 1 + value * (width - 1) / max : value;
}

static SOURCE_COLD int columns_used(const char *path) {
    int n = 0;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++, n++) {
        if (*p < 128) continue;
        if ((*p != 0xc2 && *p != 0xc3) || (p[1] & 0xc0) != 0x80) return -1;
        p++;
    }
    return n;
}

static SOURCE_COLD bool table(Diff *d) {
    if (!d->count)
        return true;
    int names = 0, max = 0, added = 0, deleted = 0;
    int binary_width = 0;
    for (int i = 0; i < d->count; i++) {
        Stat s = d->rows[i];
        int n = columns_used(s.path);
        if (n < 0) return false;
        if (n > names)
            names = n;
        if (s.binary) {
            int bytes = snprintf(NULL, 0, "%d -> %d bytes", s.del, s.add);
            if (bytes > binary_width)
                binary_width = bytes;
            continue;
        }
        if (s.add + s.del > max)
            max = s.add + s.del;
        added += s.add;
        deleted += s.del;
    }
    int digits = snprintf(NULL, 0, "%d", max);
    if (binary_width && digits < 3) digits = 3;
    const char *cols = getenv("COLUMNS");
    long columns = cols ? strtol(cols, NULL, 10) : 80;
    if (columns < 30 || columns > 10000)
        return false;
    int space = (int)columns - digits - 6, width = max > binary_width ? max : binary_width;
    if (names + width > space) {
        int target = ((int)columns * 5 + 7) / 8;
        if (target > space - 6)
            target = space - 6;
        if (names > target)
            names = space - width > target ? space - width : target;
        width = space - names;
    }
    source_buf *out = &d->out;
    for (int i = 0; i < d->count; i++) {
        Stat s = d->rows[i];
        const char *name = s.path, *prefix = "";
        int len = columns_used(name);
        if (len > names) {
            if ((int)strlen(name) != len) return false;
            name += len - names + 3;
            const char *slash = strchr(name, '/');
            if (slash)
                name = slash;
            prefix = "...";
            len = 3 + (int)strlen(name);
        }
        if (source_buf_appendf(out, " %s%s%*s | ", prefix, name, names - len, ""))
            return false;
        if (s.binary) {
            if (source_buf_appendf(out, "%*s", digits, "Bin") ||
                ((s.del || s.add) && source_buf_appendf(out, " %d -> %d bytes", s.del, s.add)))
                return false;
        } else {
            int total = s.add + s.del;
            int bars = scale(total, width, max);
            if (s.add && s.del && bars < 2)
                bars = 2;
            int small = scale(s.add < s.del ? s.add : s.del, width, max);
            int plus = s.add < s.del ? small : bars - small;
            if (source_buf_appendf(out, "%*d%s", digits, total, total ? " " : "")) return false;
            for (int j = 0; j < bars; j++)
                if (source_buf_append_ch(out, j < plus ? '+' : '-')) return false;
        }
        if (source_buf_append_ch(out, '\n')) return false;
    }
    return !source_buf_appendf(out, " %d file%s changed", d->count, d->count == 1 ? "" : "s") &&
           ((!added && deleted) || !source_buf_appendf(out, ", %d insertion%s(+)", added, added == 1 ? "" : "s")) &&
           ((!deleted && added) || !source_buf_appendf(out, ", %d deletion%s(-)", deleted, deleted == 1 ? "" : "s")) &&
           !source_buf_append_ch(out, '\n');
}

static SOURCE_COLD size_t abbrev_width(source_odb *odb) {
    const source_midx *m = odb->midx;
    size_t width = 7, packed = m ? source_get_be32(m->oidf + 1020) : 0;
    for (size_t i = 0; i < odb->pack_count; i++)
        if (!odb->packs[i].covered)
            packed += odb->packs[i].obj_count;
    for (size_t i = 0; packed >= 16384 && i < odb->alt_count; i++) {
        const char *dir = odb->alt_dirs[i];
        char common[SOURCE_PATH_MAX];
        if (!source_joined_stat(dir, "pack/multi-pack-index", NULL, true)) continue;
        source_odb alt;
        if (source_path_dirname(dir, common, sizeof(common)) || source_odb_prepare(&alt, common, odb->hash_alg))
            return 0;
        bool ok = !strcmp(dir, alt.objects_dir) && !source_odb_index(&alt) && alt.midx;
        if (ok) {
            packed += source_get_be32(alt.midx->oidf + 1020);
            for (size_t j = 0; j < alt.midx->pack_count; j++)
                packed -= alt.packs[alt.midx->pack_map_idx[j]].obj_count;
        }
        source_odb_close(&alt);
        if (!ok) return 0;
    }
    for (; packed >= 16384; packed >>= 2)
        width++;
    return width;
}

static bool short_id(Diff *d, const source_oid *oid, char *hex) {
    source_odb *odb = &d->odb;
    const source_midx *m = odb->midx;
    if (!d->abbrev) d->abbrev = abbrev_width(odb);
    size_t width = d->abbrev;
    if (!width) return false;
    if (!oid) {
        memset(hex, '0', width);
    } else {
        source_oid_to_hex(oid, hex);
        for (size_t i = 0; i < odb->pack_count + (m != NULL); i++) {
            const source_pack *p = i < odb->pack_count ? &odb->packs[i] : NULL;
            if (p && p->covered)
                continue;
            if (p && p->idx_version != 2)
                return false;
            const uint8_t *fan = p ? p->idx_map + 8 : m->oidf;
            const uint8_t *list = p ? fan + 1024 : m->oidl;
            size_t count = source_get_be32(fan + 1020);
            size_t pos = source_oid_lower_bound(oid, fan, list);
            for (size_t j = pos ? pos - 1 : 0; j < count && j <= pos + 1; j++) {
                const uint8_t *other = list + j * oid->len;
                size_t n = 0;
                while (n < oid->len && oid->bytes[n] == other[n])
                    n++;
                if (n < oid->len) {
                    size_t match = 2 * n + ((oid->bytes[n] ^ other[n]) < 16);
                    if (match >= width)
                        width = match + 1;
                }
            }
        }
        char prefix[] = {hex[0], hex[1], 0};
        for (size_t i = 0; i <= odb->alt_count; i++) {
            const char *base = i ? odb->alt_dirs[i - 1] : odb->objects_dir;
            DIR *loose = source_opendir_joined(base, prefix, NULL, 0);
            if (!loose) {
                if (errno == ENOENT) continue;
                return false;
            }
            size_t full = (size_t)oid->len * 2;
            errno = 0;
            struct dirent *e;
            while ((e = readdir(loose))) {
                if (strncmp(e->d_name, hex + 2, width - 2) || strlen(e->d_name) != full - 2)
                    continue;
                size_t n = width;
                while (n < full && hex[n] == e->d_name[n - 2])
                    n++;
                if (n < full && strspn(e->d_name, "0123456789abcdef") == full - 2)
                    width = n + 1;
            }
            int error = errno;
            if (closedir(loose) || error)
                return false;
        }
    }
    hex[width] = 0;
    return true;
}

typedef struct {
    const source_oid *oid;
    uint32_t mode;
    bool work;
} Side;

size_t source_quote_path(char *out, const char *name, char side, bool quote_path) {
    char *p = out + 1;
    if (side) {
        *p++ = side;
        *p++ = '/';
    }
    bool quote = false;
    for (const unsigned char *s = (const unsigned char *)name; *s; s++) {
        unsigned c = *s;
        if (c == '"' || c == '\\' || (c >= 7 && c <= 13)) {
            quote = true;
            *p++ = '\\';
            *p++ = c < 32 ? "abtnvfr"[c - 7] : (char)c;
        } else if (c < 32 || c == 127 || (quote_path && c >= 128)) {
            quote = true;
            *p++ = '\\';
            *p++ = (char)('0' + (c >> 6));
            *p++ = (char)('0' + ((c >> 3) & 7));
            *p++ = (char)('0' + (c & 7));
        } else
            *p++ = (char)c;
    }
    if (quote) *out = *p++ = '"';
    else {
        p--;
        memmove(out, out + 1, (size_t)(p - out));
    }
    *p = 0;
    return (size_t)(p - out);
}

static const char *quoted_name(Diff *d, const char *name, char side) {
    char *result = source_arena_alloc(&d->paths, 4 * strlen(name) + 5, 1);
    if (result) source_quote_path(result, name, side, !d->raw_utf8);
    return result;
}

static bool content(Diff *d, Stat *s, Side a, Side b, Blob old, Blob new, bool same) {
    source_buf *out = &d->out;
    const char *path = s->path;
    bool bin = binary(old) || binary(new);
    if (d->format == PATCH) {
        const char *left = quoted_name(d, path, 'a'), *right = quoted_name(d, path, 'b');
        if (!left || !right || source_buf_appendf(out, "diff --git %s %s\n", left, right))
            return false;
        if (a.mode != b.mode) {
            if (!a.mode || !b.mode) {
                if (source_buf_appendf(out, "%s file mode %o\n", a.mode ? "deleted" : "new", a.mode | b.mode))
                    return false;
            } else if (source_buf_appendf(out, "old mode %o\nnew mode %o\n", a.mode, b.mode))
                return false;
        }
        if (same)
            return true;
        char left_id[65], right_id[65];
        if (!short_id(d, a.oid, left_id) || !short_id(d, b.oid, right_id) ||
            source_buf_appendf(out, "index %s..%s", left_id, right_id) ||
            (a.mode == b.mode && source_buf_appendf(out, " %o", a.mode)) || source_buf_append_ch(out, '\n'))
            return false;
        if (!old.size && !new.size)
            return true;
        if (!a.mode) left = "/dev/null";
        if (!b.mode) right = "/dev/null";
        if (bin)
            return !source_buf_appendf(out, "Binary files %s and %s differ\n", left, right);
        if (source_buf_appendf(out, "--- %s%s\n+++ %s%s\n", left, strchr(left, ' ') ? "\t" : "",
                               right, strchr(right, ' ') ? "\t" : ""))
            return false;
    } else if (bin) {
        s->binary = true;
        s->del = (int)old.size;
        s->add = (int)new.size;
        return true;
    }
    if (same || (!old.size && !new.size))
        return true;
    return text_diff(out, old, new, d->format == PATCH ? NULL : s);
}

static SOURCE_COLD bool absent(const char *path) {
    struct stat st;
    return lstat(path, &st) && errno == ENOENT;
}

static SOURCE_COLD bool merge_only(const char *path) {
    char rules[4096];
    source_buf buf = {.data = rules, .cap = sizeof(rules)};
    if (!read_regular(path, &buf, NULL, 0) || memchr(rules, 0, buf.len)) return false;
    rules[buf.len] = 0;
    char *save;
    for (char *line = strtok_r(rules, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *attr = line + strcspn(line, " \t\r");
        if (attr == line || strncmp(attr, " merge=", 7) || strpbrk(attr + 7, " \t\r"))
            return false;
    }
    return true;
}

static bool attributes(const source_index *idx, const char *name) {
    char path[SOURCE_PATH_MAX];
    const char *p = name;
    for (;;) {
        size_t n = (size_t)(p - name);
        if (n + sizeof(".gitattributes") > sizeof(path))
            return false;
        memcpy(path, name, n);
        memcpy(path + n, ".gitattributes", sizeof(".gitattributes"));
        size_t pos = source_index_lower_bound(idx, path, n + sizeof(".gitattributes") - 1);
        bool tracked = pos < idx->count && !strcmp(path, idx->entries[pos].path);
        if (absent(path) ? tracked : !merge_only(path))
            return false;
        p = strchr(p, '/');
        if (!p)
            return true;
        p++;
    }
}

enum { SPAN_BYTES = 512 };

static size_t shared_bytes(Blob file, uint8_t *seen, bool record) {
    size_t shared = 0;
    uint32_t a = 0, b = 0, n = 0;
    bool text = !binary(file);
    for (size_t i = 0; i < file.size; i++) {
        uint8_t c = file.data[i];
        if (text && c == '\r' && i + 1 < file.size && file.data[i + 1] == '\n') continue;
        uint32_t prev = a;
        a = ((a << 7) ^ (b >> 25)) + c;
        b = (b << 7) ^ (prev >> 25);
        if (++n < 64 && c != '\n' && i + 1 < file.size) continue;
        size_t slot = (a + b * 0x61u) % 107927u % (SPAN_BYTES * 8);
        uint8_t bit = (uint8_t)(1u << (slot % 8));
        if (record) seen[slot / 8] |= bit;
        else if (seen[slot / 8] & bit) shared += n;
        a = b = n = 0;
    }
    return shared;
}

static bool render(Diff *d, Stat *s, Side a, Side b, bool same) {
    Blob old = {0}, new = {0};
    if (b.work) new = (Blob){(uint8_t *)d->work.data, d->work.len};
    bool ok = load_blob(&d->odb, a.oid, &old) && load_blob(&d->odb, b.oid, &new) &&
              content(d, s, a, b, old, new, same);
    if (!b.work && s->binary && same) s->add = s->del = 0;
    free(old.data);
    if (!b.work) free(new.data);
    return ok;
}

static unsigned status_bit(char status) {
    return 1u << (status - 'A');
}

static bool compare(Diff *d, const char *name, Side a, Side b) {
    bool same = a.oid && b.oid && source_oid_eq(a.oid, b.oid);
    if (a.mode == b.mode && same)
        return true;
    bool type = a.mode && b.mode && ((a.mode ^ b.mode) & 0170000u);
    char status = !a.mode ? 'A' : !b.mode ? 'D' : type ? 'T' : 'M';

    if (!d->no_renames && (!a.mode || !b.mode)) {
        Candidate **list = a.mode ? &d->deleted : &d->added;
        Candidate *item = source_arena_alloc(&d->paths, sizeof(*item), _Alignof(Candidate));
        if (!item) return false;
        *item = (Candidate){.next = *list, .oid = *(a.mode ? a.oid : b.oid), .size = UINT64_MAX};
        if (b.work) {
            item->size = d->work.len;
            item->spans = source_arena_alloc(&d->paths, SPAN_BYTES, 1);
            if (!item->spans) return false;
            memset(item->spans, 0, SPAN_BYTES);
            shared_bytes((Blob){(uint8_t *)d->work.data, d->work.len}, item->spans, true);
        }
        *list = item;
    }
    if ((d->filter || d->all_or_none) && !(d->filter & status_bit(status))) {
        if (!d->all_or_none || d->quiet) return true;
    } else d->changed = true;
    if (d->quiet) return !d->no_renames;
    if (!source_path_is_safe(name, strlen(name))) return false;
    const char *display = name;
    if (!d->nul && d->format != PATCH && (d->format == STAT || !plain_name(name))) {
        display = quoted_name(d, name, 0);
        if (!display) return false;
    }
    char end = d->nul ? 0 : '\n';
    source_buf *out = &d->out;
    if (d->format == TREE_RAW) {
        char left[65], right[65];
        source_oid zero = {.len = (a.oid ? a.oid : b.oid)->len};
        source_oid_to_hex(a.oid ? a.oid : &zero, left);
        source_oid_to_hex(b.oid ? b.oid : &zero, right);
        if (source_buf_appendf(out, ":%06o %06o %s %s ", a.mode, b.mode, left, right)) return false;
    }
    if (d->format == STATUS || d->format == TREE_RAW)
        return !source_buf_appendf(out, "%c%c%s%c", status, d->nul ? 0 : '\t', display, end);
    if (d->format != NAMES) {
        if (d->count == LIMIT || !attributes(&d->index, name)) return false;
        Stat row = {.path = display};
        if (type && d->format == PATCH)
            return render(d, &row, a, (Side){0}, false) && render(d, &row, (Side){0}, b, false);
        if (!render(d, &row, a, b, same)) return false;
        if (d->format == PATCH) return true;
        if (d->format == STAT) {
            d->rows[d->count++] = row;
            return true;
        }
        if (row.binary ? source_buf_append_str(out, "-\t-\t") : source_buf_appendf(out, "%d\t%d\t", row.add, row.del))
            return false;
    }
    return !source_buf_appendf(out, "%s%c", display, end);
}

static bool no_rename_pairs(Diff *d) {
    unsigned pairs = 0;
    for (Candidate *a = d->deleted; a; a = a->next) {
        for (Candidate *b = d->added; b; b = b->next) {
            if (++pairs > LIMIT || source_oid_eq(&a->oid, &b->oid) ||
                (a->size == UINT64_MAX && source_odb_blob_size(&d->odb, &a->oid, &a->size)) ||
                (b->size == UINT64_MAX && source_odb_blob_size(&d->odb, &b->oid, &b->size)))
                return false;
            uint64_t largest = a->size > b->size ? a->size : b->size;
            if (largest - a->size > a->size || largest - b->size > b->size) continue;
            Blob old = {0}, new = {0};
            uint8_t seen[SPAN_BYTES] = {0};
            bool ok = load_blob(&d->odb, &a->oid, &old) && (b->spans || load_blob(&d->odb, &b->oid, &new));
            if (ok) {
                if (!b->spans) shared_bytes(new, seen, true);
                ok = 2 * shared_bytes(old, b->spans ? b->spans : seen, false) < largest;
            }
            free(old.data);
            free(new.data);
            if (!ok) return false;
        }
    }
    return true;
}

static Side indexed(const source_index_entry *e) {
    return (Side){.mode = e->mode, .oid = &e->oid};
}

static SOURCE_COLD const char *literal(const char *spec) {
    if (!*spec) return spec;
    while (spec[0] == '.' && spec[1] == '/') spec += 2;
    return *spec ? spec : ".";
}

static bool path_match(const char *path, const char *spec, size_t n) {
    return !path[n] || path[n] == '/' || spec[n - 1] == '/';
}

static bool selected(const Diff *d, const char *path, bool dir) {
    if (!d->specs) return true;
    for (char **s = d->specs; *s; s++) {
        const char *spec = literal(*s);
        size_t n = strlen(spec);
        if ((!strncmp(path, spec, n) && path_match(path, spec, n)) ||
            (dir && !strncmp(spec, path, strlen(path))))
            return true;
    }
    return false;
}

static bool certified(const Diff *d, const source_index_entry *e, const struct stat *st) {
    return source_index_entry_matches_stat(e, st, true, d->filemode) &&
           source_index_entry_is_certifiable(e, &d->index.index_mtime);
}

static bool work_file(Diff *d, const source_index_entry *e, Side before) {
    struct stat st;
    bool clean = d->clean && d->clean[e - d->index.entries];
    if (!clean) {
        if (!source_path_is_safe(e->path, e->path_len)) return false;
        if (lstat(e->path, &st))
            return errno == ENOENT && (!before.mode || compare(d, e->path, before, (Side){0}));
    }
    if (clean || certified(d, e, &st)) return compare(d, e->path, before, indexed(e));
    uint32_t mode;
    if (S_ISLNK(st.st_mode))
        mode = 0120000;
    else if (S_ISREG(st.st_mode))
        mode = (d->filemode ? (st.st_mode & 0100) != 0 : e->mode == 0100755) ? 0100755 : 0100644;
    else
        return false;
    if (d->quiet && !before.mode && d->no_renames)
        return compare(d, e->path, before, (Side){.mode = mode});
    if ((d->quiet || d->format == NAMES || d->format == STATUS) && before.mode &&
        (mode != before.mode || (st.st_size >= 0 && (uint64_t)st.st_size != e->file_size &&
         (e->file_size || source_oid_is_empty_blob(&e->oid)) && source_oid_eq(before.oid, &e->oid) &&
         attributes(&d->index, e->path))))
        return compare(d, e->path, before, (Side){.mode = mode});
    if (st.st_size < 0 || st.st_size > MAX_BYTES)
        return false;
    size_t n = (size_t)st.st_size;
    char dir[SOURCE_PATH_MAX];
    strcpy(dir, e->path);
    for (char *p = dir; (p = strchr(p, '/')); p++) {
        *p = 0;
        struct stat parent;
        if (lstat(dir, &parent) || !S_ISDIR(parent.st_mode)) return false;
        *p = '/';
    }
    if (mode == 0120000) {
        d->work.len = 0;
        if (source_buf_reserve(&d->work, n) || readlink(e->path, d->work.data, n + 1) != st.st_size)
            return false;
        d->work.len = n;
    } else if (!read_regular(e->path, &d->work, &st, mode))
        return false;
    source_oid oid;
    return !source_hash_git_object(d->odb.hash_alg, "blob", d->work.data, n, false, &oid) &&
           compare(d, e->path, before, (Side){&oid, mode, true});
}

typedef struct Tree Tree;
struct Tree {
    const char *name;
    const uint8_t *oid;
    Tree *child, *next;
    size_t count;
};

static Tree *cache_tree(Diff *d, const uint8_t **cursor, const uint8_t *end, unsigned depth) {
    const uint8_t *p = *cursor, *nul = memchr(p, 0, (size_t)(end - p));
    if (!nul || depth > 128)
        return NULL;
    const uint8_t *nl = memchr(nul + 1, '\n', (size_t)(end - nul - 1));
    if (!nl)
        return NULL;
    char *tail;
    long files = strtol((const char *)nul + 1, &tail, 10);
    if (tail >= (const char *)nl || *tail != ' ' || files < -1 || files > (long)d->index.count)
        return NULL;
    long children = strtol(tail + 1, &tail, 10);
    if (tail != (const char *)nl || children < 0)
        return NULL;
    Tree *node = source_arena_alloc(&d->paths, sizeof(*node), _Alignof(Tree));
    if (!node)
        return NULL;
    *node = (Tree){.name = (const char *)p};
    *cursor = nl + 1;
    if (files >= 0) {
        size_t raw = source_oid_rawsz(d->odb.hash_alg);
        if ((size_t)(end - *cursor) < raw)
            return NULL;
        node->oid = *cursor;
        node->count = (size_t)files;
        *cursor += raw;
    }
    while (children--) {
        Tree *child = cache_tree(d, cursor, end, depth + 1);
        if (!child)
            return NULL;
        child->next = node->child;
        node->child = child;
    }
    return node;
}

static Tree *cached_root(Diff *d) {
    const source_index *idx = &d->index;
    if (!idx->mmap_base) return NULL;
    size_t end = idx->mmap_len - source_oid_rawsz(d->odb.hash_alg);
    for (size_t pos = idx->entries_end; pos < end;) {
        const uint8_t *ext = idx->mmap_base + pos, *data = ext + 8;
        size_t size = source_get_be32(ext + 4);
        if (!memcmp(ext, "TREE", 4)) {
            const uint8_t *limit = data + size;
            Tree *root = cache_tree(d, &data, limit, 0);
            return data == limit ? root : NULL;
        }
        pos += 8 + size;
    }
    return NULL;
}

static bool index_file(Diff *d, const source_index_entry *e, Side before) {
    if (!selected(d, e->path, false)) return true;
    return d->tree_to_work ? work_file(d, e, before) : compare(d, e->path, before, indexed(e));
}

static bool additions(Diff *d, size_t *pos, const char *until) {
    while (*pos < d->index.count) {
        const source_index_entry *e = &d->index.entries[*pos];
        if (until && strcmp(e->path, until) >= 0)
            break;
        if (!index_file(d, e, (Side){0}))
            return false;
        (*pos)++;
    }
    return true;
}

static bool range_diff(Diff *d, size_t start, size_t end) {
    for (size_t i = start; i < end; i++) {
        if (d->clean) {
            const uint8_t *dirty = memchr(d->clean + i, 0, end - i);
            if (!dirty) break;
            i = (size_t)(dirty - d->clean);
        }
        const source_index_entry *e = d->index.entries + i;
        if (!work_file(d, e, indexed(e)))
            return false;
    }
    return true;
}

typedef struct {
    uint8_t *data;
    size_t off, size;
    source_oid oid;
    char *name;
    uint32_t mode;
} Cursor;

static bool advance(Cursor *c) {
    c->name = NULL;
    if (c->off == c->size) return true;
    uint8_t *start = c->data + c->off;
    uint8_t *nul = memchr(start, 0, c->size - c->off);
    if (!nul || (size_t)(c->data + c->size - nul - 1) < c->oid.len)
        return false;
    unsigned long mode = strtoul((char *)start, &c->name, 8);
    if ((mode != 0040000 && mode != 0100644 && mode != 0100755 && mode != 0120000) ||
        *c->name++ != ' ' || !*c->name || strchr(c->name, '/'))
        return false;
    c->mode = (uint32_t)mode;
    memcpy(c->oid.bytes, nul + 1, c->oid.len);
    c->off = (size_t)(nul + 1 - c->data) + c->oid.len;
    return true;
}

static bool open_tree(Diff *d, Cursor *c, const source_oid *id) {
    if (!id || !id->len) return true;
    source_obj_type type;
    c->oid.len = id->len;
    return !source_odb_read(&d->odb, id, &type, &c->data, &c->size) && type == SOURCE_OBJ_TREE && advance(c);
}

static int order(const Cursor *a, const Cursor *b) {
    if (!a->name) return 1;
    if (!b->name) return -1;
    const unsigned char *x = (const unsigned char *)a->name, *y = (const unsigned char *)b->name;
    while (*x && *x == *y) {
        x++;
        y++;
    }
    return (*x ? *x : S_ISDIR(a->mode) ? '/' : 0) - (*y ? *y : S_ISDIR(b->mode) ? '/' : 0);
}

static bool walk(Diff *d, const source_oid *from, const source_oid *to, Tree *cache, char *path,
                 size_t prefix, size_t *pos, unsigned depth) {
    if (cache && cache->oid && !memcmp(from->bytes, cache->oid, from->len)) {
        if (cache->count > d->index.count - *pos)
            return false;
        *pos += cache->count;
        return !d->tree_to_work || range_diff(d, *pos - cache->count, *pos);
    }
    Cursor a = {0}, b = {0};
    bool ok = depth <= 128 && open_tree(d, &a, from) && open_tree(d, &b, to);
    while (ok && (a.name || b.name)) {
        int cmp = order(&a, &b);
        if (!cmp && a.mode == b.mode && source_oid_eq(&a.oid, &b.oid))
            goto next;
        Side before = {0}, after = {0};
        if (cmp <= 0) before = (Side){.oid = &a.oid, .mode = a.mode};
        if (cmp >= 0) after = (Side){.oid = &b.oid, .mode = b.mode};
        const Cursor *entry = cmp <= 0 ? &a : &b;
        const char *name = entry->name;
        size_t len = prefix + strlen(name);
        if (len + 2 > SOURCE_PATH_MAX) {
            ok = false;
            break;
        }
        strcpy(path + prefix, name);
        if (S_ISDIR(entry->mode)) {
            path[len++] = '/';
            path[len] = 0;
        }
        if (pos && !additions(d, pos, path)) {
            ok = false;
            break;
        }
        if (S_ISDIR(entry->mode)) {
            if (!selected(d, path, true)) {
                if (pos) {
                    path[len - 1] = '0';
                    *pos = source_index_lower_bound(&d->index, path, len);
                }
            } else {
                if (d->directories) {
                    path[len - 1] = 0;
                    ok = compare(d, path, before, after);
                    path[len - 1] = '/';
                    if (!ok || !d->recursive) goto next;
                }
                Tree *child = cache ? cache->child : NULL;
                while (child && strcmp(name, child->name)) child = child->next;
                ok = walk(d, before.oid, after.oid, child, path, len, pos, depth + 1);
            }
        } else {
            const source_index_entry *e = NULL;
            if (pos && *pos < d->index.count && !strcmp(path, d->index.entries[*pos].path))
                e = &d->index.entries[(*pos)++];
            if (e) ok = index_file(d, e, before);
            else if (selected(d, path, false)) ok = compare(d, path, before, after);
        }
next:
        if (ok) ok = (cmp > 0 || advance(&a)) && (cmp < 0 || advance(&b));
    }
    free(a.data);
    free(b.data);
    return ok;
}

static SOURCE_COLD int revision(const source_repo *repo, source_hash_alg alg, const char *name, source_oid *oid) {
    const char *git = repo->git_dir, *common = repo->common_dir;
    if (source_word_index(name, "HEAD\0@\0") >= 0)
        return source_refs_read_head(git, common, alg, oid, NULL, 0);
    if (!source_oid_from_hex(name, strlen(name), alg, oid))
        return 0;
    if (!source_refs_is_valid_branch_name(name))
        return SOURCE_ERR_NOTFOUND;
    if (!strncmp(name, "refs/", 5))
        return source_refs_resolve_ref(git, common, alg, name, oid);
    int result = SOURCE_ERR_NOTFOUND;
    for (const char *p = "refs/heads/\0refs/tags/\0refs/remotes/\0refs/\0"; *p; p += strlen(p) + 1) {
        char ref[SOURCE_PATH_MAX];
        source_oid id;
        if (source_path_join(ref, sizeof(ref), p, name)) return SOURCE_ERR_FORMAT;
        int rc = source_refs_resolve_ref(git, common, alg, ref, &id);
        if (rc == SOURCE_ERR_NOTFOUND) continue;
        if (rc || !result) return SOURCE_ERR_FORMAT;
        *oid = id;
        result = 0;
    }
    return result;
}

static SOURCE_COLD bool root(Diff *d, const source_oid *id, source_oid *tree) {
    if (!source_refs_commit_tree(&d->odb, id, tree, NULL, NULL)) return true;
    source_obj_type type;
    *tree = *id;
    if (!source_odb_read_header(&d->odb, id, &type)) return type == SOURCE_OBJ_TREE;
    if (source_hash_git_object(d->odb.hash_alg, "tree", NULL, 0, false, tree) || !source_oid_eq(tree, id))
        return false;
    tree->len = 0;
    return true;
}

static SOURCE_COLD bool commit_diff(Diff *d, const source_oid *id, char *path) {
    source_oid parent, from, to;
    uint8_t *raw;
    size_t len;
    source_obj_type type;
    if (source_odb_read(&d->odb, id, &type, &raw, &len)) return false;
    const uint8_t *p = raw;
    bool ok = type == SOURCE_OBJ_COMMIT && source_refs_take_oid(&d->odb, &p, &len, "tree ", &to);
    bool has_parent = ok && source_refs_take_oid(&d->odb, &p, &len, "parent ", &parent);
    ok = ok && (len < 7 || memcmp(p, "parent ", 7));
    free(raw);
    if (!ok) return false;
    if (has_parent) {
        if (!root(d, &parent, &from)) return false;
    } else if (!d->show_root) return true;
    if (!d->no_id) {
        char hex[65];
        source_oid_to_hex(id, hex);
        if (source_buf_appendf(&d->out, "%s%c", hex, d->terminator)) return false;
    }
    return walk(d, has_parent ? &from : NULL, &to, NULL, path, 0, NULL, 0);
}

static SOURCE_COLD bool trees(Diff *d, const source_repo *repo, const char **revs, int count) {
    source_oid ids[2], from, to;
    char path[SOURCE_PATH_MAX];
    size_t pos = 0;
    for (int i = 0; i < count; i++) {
        const char *name = revs[i];
        size_t n = strcspn(name, "^~");
        if ((d->commit || name[n]) && (source_joined_stat(repo->common_dir, "shallow", NULL, false) ||
                                       source_joined_stat(repo->common_dir, "info/grafts", NULL, false))) return false;
        bool parent_spec = false;
        if (name[n]) {
            parent_spec = source_word_index(name + n, "^\0^1\0~\0~1\0") >= 0;
            if (n >= sizeof(path) || (!parent_spec && (count != 2 || strcmp(name + n, "^{tree}")))) return false;
            memcpy(path, name, n);
            path[n] = 0;
            name = path;
        }
        if (revision(repo, d->odb.hash_alg, name, ids + i)) return false;
        if (parent_spec) {
            bool parent;
            if (source_refs_commit_tree(&d->odb, ids + i, NULL, ids + i, &parent) || !parent) return false;
        }
    }
    if (!count) {
        int rc = source_refs_read_head(repo->git_dir, repo->common_dir, d->odb.hash_alg, ids, path, sizeof(path));
        if (rc == SOURCE_ERR_NOTFOUND && !strncmp(path, "refs/heads/", 11))
            return additions(d, &pos, NULL);
        if (rc) return false;
    }
    if (d->commit) return commit_diff(d, ids, path);
    if (!root(d, ids, &from)) return false;
    if (count == 2) {
        if (!root(d, ids + 1, &to)) return false;
        return source_oid_eq(&from, &to) || walk(d, &from, &to, NULL, path, 0, NULL, 0);
    }
    if (!from.len) return additions(d, &pos, NULL);
    if (d->index.has_root_tree && source_oid_eq(&from, &d->index.root_tree_oid))
        return !d->tree_to_work || range_diff(d, 0, d->index.count);
    return walk(d, &from, NULL, cached_root(d), path, 0, &pos, 0) && additions(d, &pos, NULL);
}

static SOURCE_COLD char *unquote(char *s) {
    if (*s++ != '"') return NULL;
    char *end = strpbrk(s, "\"\\");
    if (!end || *end != '"' || end[1]) return NULL;
    *end = 0;
    return s;
}

static SOURCE_COLD int gitdir_section(const char *file, char *sub, const char *git_dir) {
    sub = unquote(sub + strspn(sub, " \t"));
    if (!sub) return -1;
    bool fold = source_str_prefix_ci(sub, "gitdir/i:");
    if (!fold && !source_str_prefix_ci(sub, "gitdir:")) return -1;
    sub += fold ? 9 : 7;
    char pattern[SOURCE_PATH_MAX], target[SOURCE_PATH_MAX];
    const char *base = "**";
    if (sub[0] == '.' && sub[1] == '/') {
        if (source_path_realpath(file, target, sizeof(target)) ||
            source_path_dirname(target, target, sizeof(target))) return -1;
        base = target;
        sub += 2;
    }
    if (!source_resolve_tilde_path(sub, base, true, pattern, sizeof(pattern) - 2)) return -1;
    size_t n = strlen(pattern);
    if (source_has_complex_wildmatch(pattern, n, fold)) return -1;
    if (pattern[n - 1] == '/') strcpy(pattern + n, "**");
    if (fold) {
        strcpy(target, git_dir);
        source_ascii_tolower_buf(target, strlen(target));
        source_ascii_tolower_buf(pattern, n);
        git_dir = target;
    }
    return source_gitignore_match_path(pattern, git_dir, true, false, false);
}

static SOURCE_COLD bool config_file(Diff *d, const char *path, unsigned depth) {
    if (depth > 8) return false;
    uint8_t *raw;
    size_t size;
    int rc = source_read_entire_file(path, &raw, &size);
    if (rc) return rc == SOURCE_ERR_NOTFOUND;
    enum { CORE, EXTENSIONS, DIFF, INCLUDE, CONDITIONAL, COLOR, FILTER };
    int section = -1;
    bool ok = !memchr(raw, 0, size) && (size < 3 || memcmp(raw, "\xef\xbb\xbf", 3));
    char *save;
    for (char *p = strtok_r((char *)raw, "\n", &save); ok && p; p = strtok_r(NULL, "\n", &save)) {
        p += strspn(p, " \t");
        source_trim_ws_end(p);
        if (!*p || *p == '#' || *p == ';') continue;
        if (p[strlen(p) - 1] == '\\') {
            ok = false;
            break;
        }
        if (*p == '[') {
            char *end = strrchr(++p, ']');
            if (!end || !strchr("#;", end[1 + strspn(end + 1, " \t")])) {
                ok = false;
                break;
            }
            *end = 0;
            char *sub = p + strcspn(p, " \t.");
            if (*sub) *sub++ = 0;
            section = source_word_index_ci(p, "core\0extensions\0diff\0include\0includeif\0color\0filter\0");
            if (section == CONDITIONAL) {
                int match = gitdir_section(path, sub, d->git_dir);
                ok = match >= 0;
                section = match ? INCLUDE : -1;
            } else if (section == COLOR && d->no_color) section = -1;
            else ok = section < COLOR && (section < 0 || !*sub);
        } else if (section >= 0) {
            char *value = strchr(p, '=');
            if (!value) {
                ok = section == CORE && source_str_eq_ci(p, "lockfilepid");
                if (ok) continue;
                break;
            }
            *value++ = 0;
            value += strspn(value, " \t");
            source_trim_ws_end(p);
            if (*value == '"') {
                value = unquote(value);
                if (!value) {
                    ok = false;
                    break;
                }
            } else {
                value[strcspn(value, "#;")] = 0;
                source_trim_ws_end(value);
            }
            if (section == INCLUDE) {
                char base[SOURCE_PATH_MAX], file[SOURCE_PATH_MAX];
                ok = source_str_eq_ci(p, "path") && !strpbrk(value, "\"\\") && strncmp(value, "%(prefix)", 9) &&
                     (*value != '~' || value[1] == '/') && !source_path_dirname(path, base, sizeof(base)) &&
                     source_resolve_tilde_path(value, base, true, file, sizeof(file)) &&
                     config_file(d, file, depth + 1);
            } else if (section == DIFF) {
                int key = source_word_index_ci(p, "colormoved\0colormovedws\0algorithm\0renames\0");
                if (key == 3) {
                    ok = d->no_renames || source_word_index_ci(value, "0\0false\0no\0off\0") >= 0;
                    d->renames_off = true;
                } else if (key == 2) ok = source_word_index_ci(value, "default\0myers\0") >= 0;
                else ok = key >= 0;
            } else if (section == EXTENSIONS && source_str_eq_ci(p, "objectformat")) {
                int hash = source_word_index_ci(value, "sha1\0sha256\0");
                ok = hash >= 0;
                d->odb.hash_alg = hash ? SOURCE_HASH_SHA256 : SOURCE_HASH_SHA1;
            } else if (section == EXTENSIONS) {
                int b = source_parse_git_bool(value, false);
                ok = source_str_eq_ci(p, "worktreeconfig") && b >= 0;
                d->worktree_config = b > 0;
            } else {
                enum { FILEMODE, QUOTEPATH, LOCKFILEPID, BARE, AUTOCRLF, SPARSE, FSMONITOR, VERSION };
                int key = source_word_index_ci(p, "filemode\0quotepath\0lockfilepid\0bare\0autocrlf\0sparsecheckout\0fsmonitor\0"
                                                  "repositoryformatversion\0logallrefupdates\0ignorecase\0precomposeunicode\0"
                                                  "pager\0editor\0hookspath\0excludesfile\0compression\0untrackedcache\0");
                if (key == VERSION) ok = source_word_index(value, "0\0" "1\0") >= 0;
                else if (key < VERSION) {
                    int b = source_parse_git_bool(value, false);
                    ok = key >= 0 && b >= 0 && (key < BARE || !b);
                    if (key == FILEMODE) d->filemode = b > 0;
                    if (key == QUOTEPATH) d->raw_utf8 = !b;
                }
            }
        }
    }
    free(raw);
    return ok;
}

static SOURCE_COLD bool config_in(Diff *d, const char *dir, const char *name) {
    char path[SOURCE_PATH_MAX];
    return !source_path_join(path, sizeof(path), dir, name) && config_file(d, path, 0);
}

static SOURCE_COLD bool settings(Diff *d, const source_repo *repo) {
    char path[SOURCE_PATH_MAX];
    const char *home = getenv("HOME"), *nosys = getenv("GIT_CONFIG_NOSYSTEM"), *global = getenv("GIT_CONFIG_GLOBAL");
    d->filemode = true;
    d->git_dir = repo->git_dir;
    d->odb.hash_alg = SOURCE_HASH_SHA1;
    return ((nosys && source_parse_git_bool(nosys, false) == 1) || config_file(d, "/etc/gitconfig", 0)) &&
           (global ? config_file(d, global, 0) :
            ((!source_xdg_git_path("config", path, sizeof(path)) || config_file(d, path, 0)) &&
             (!home || config_in(d, home, ".gitconfig")))) &&
           config_in(d, repo->common_dir, "config") &&
           (!d->worktree_config || config_in(d, repo->git_dir, "config.worktree")) &&
           absent("/etc/gitattributes") && (!source_xdg_git_path("attributes", path, sizeof(path)) || absent(path)) &&
           !source_path_join(path, sizeof(path), repo->common_dir, "info/attributes") && absent(path);
}

typedef struct {
    Diff *diff;
    _Atomic size_t next;
} Scan;

enum { CHUNK = 128, JOBS = 16 };

static void *preload(void *arg) {
    Scan *scan = arg;
    Diff *d = scan->diff;
    for (;;) {
        size_t start = atomic_fetch_add_explicit(&scan->next, CHUNK, memory_order_relaxed);
        if (start >= d->index.count) return NULL;
        size_t end = start + CHUNK;
        if (end > d->index.count) end = d->index.count;
        for (size_t i = start; i < end; i++) {
            if (d->specs && d->clean[i]) continue;
            const source_index_entry *e = d->index.entries + i;
            struct stat st;
            d->clean[i] = source_path_is_safe(e->path, e->path_len) && !lstat(e->path, &st) &&
                          certified(d, e, &st);
            if (d->quiet && !d->clean[i]) {
                atomic_store_explicit(&scan->next, d->index.count, memory_order_relaxed);
                return NULL;
            }
        }
    }
}

static bool monitored(Diff *d, source_query *query) {
    size_t count = d->index.count;
    source_buf names = {0};
    bool patch = !d->tree_to_work && !d->filter && d->format == PATCH;
    const char *path = getenv("PATH");
#ifdef __APPLE__
    if (count < DIRECT * JOBS) return false;
#endif
    bool ok = path && *path && query(patch ? 'u' : 'l', &names);
    if (ok && patch && names.len && names.data[names.len - 1] == '\n') {
        d->out = names;
        return true;
    }
    if (ok) {
        memset(d->clean, 1, count);
        for (size_t off = 0; ok && off < names.len;) {
            const char *name = names.data + off;
            size_t len = strnlen(name, names.len - off);
            size_t i = source_index_lower_bound(&d->index, name, len);
            ok = len < names.len - off && i < count && !strcmp(name, d->index.entries[i].path);
            if (ok) d->clean[i] = 0;
            off += len + 1;
        }
    }
    source_buf_free(&names);
    return ok;
}

static bool scan_index(Diff *d, source_query *query) {
    pthread_t workers[JOBS];
    Scan scan = {.diff = d};
    size_t count = d->index.count, started = 0;
    bool quiet = d->quiet && !d->tree_to_work;
    bool ok;
    if (!count || (!d->specs && count <= DIRECT)) goto index_objects;
    d->clean = calloc(count, 1);
    if (!d->clean) return false;
    if (d->specs) {
        memset(d->clean, 1, count);
        size_t matches = 0;
        for (char **s = d->specs; *s; s++) {
            const char *spec = literal(*s);
            size_t n = strlen(spec);
            for (size_t i = source_index_lower_bound(&d->index, spec, n); i < count; i++) {
                const char *name = d->index.entries[i].path;
                if (strncmp(name, spec, n)) break;
                if (d->clean[i] && path_match(name, spec, n)) {
                    d->clean[i] = 0;
                    matches++;
                }
            }
        }
        if (matches <= DIRECT) goto index_objects;
        count = matches;
    } else if (quiet) {
        if (!range_diff(d, 0, CHUNK)) return false;
        memset(d->clean, 1, CHUNK);
        scan.next = CHUNK;
    } else if (!d->quiet && monitored(d, query))
        goto index_objects;
    size_t jobs = count / 1024 < JOBS ? count / 1024 : JOBS;
    while (started + 1 < jobs && !pthread_create(&workers[started], NULL, preload, &scan))
        started++;
index_objects:
    ok = quiet || !source_odb_index(&d->odb);
    if (started) preload(&scan);
    while (started)
        pthread_join(workers[--started], NULL);
    return ok;
}

SOURCE_COLD int source_diff_main(char **args, source_query *query, bool tree, bool raw_paths) {
    Diff d = {.paths.default_block_size = 32768};
    enum { CACHED, STAGED, OPT_STAT, NAME_ONLY, OPT_NUMSTAT, NAME_STATUS, SHORT_PATCH, LONG_PATCH,
           NO_RENAMES, ZERO, QUIET, NO_EXT, NO_COLOR, NEVER, IGNORE_DIRTY, NO_TEXTCONV, RELATIVE,
           EXIT_CODE, UNIFIED, RECURSE, TREES, OPT_RAW, NO_ID, ROOT };
    unsigned flags = 0, include = 0, exclude = 0;
    bool all = false;
    char **end = args + 1;
    while (*end && strcmp(*end, "--")) end++;
    bool explicit_paths = *end != NULL;
    if (explicit_paths && end[1]) d.specs = end + 1;
    const char *revs[2];
    char left[SOURCE_PATH_MAX];
    int count = 0;
    for (char **it = args + 1; it != end; it++) {
        const char *arg = *it;
        int opt = source_word_index(arg, "--cached\0--staged\0--stat\0--name-only\0--numstat\0--name-status\0-p\0--patch\0"
                                         "--no-renames\0-z\0--quiet\0--no-ext-diff\0--no-color\0--color=never\0"
                                         "--ignore-submodules=dirty\0--no-textconv\0--relative\0--exit-code\0-u\0"
                                         "-r\0-t\0--raw\0--no-commit-id\0--root\0");
        if (opt >= 0) {
            if (!tree && opt >= EXIT_CODE) return -1;
            flags |= 1u << opt;
            if (opt >= OPT_STAT && opt <= NAME_STATUS) {
                if (d.format != PATCH) return -1;
                d.format = opt - OPT_STAT + STAT;
            }
        } else if (!strncmp(arg, "--diff-filter=", 14)) {
            for (const char *p = arg + 14; *p; p++) {
                if (strchr(tree ? "ACDMRTUXB" : "AMDT", *p)) include |= status_bit(*p);
                else if (tree && *p == '*') d.all_or_none = true;
                else if (tree && strchr("acdmrtuxb", *p)) exclude |= status_bit((char)(*p - 'a' + 'A'));
                else return -1;
            }
        } else if (*arg == '-') return -1;
        else if (!explicit_paths && !absent(arg)) {
            d.specs = it;
            break;
        } else {
            const char *dots = strstr(arg, "..");
            if (dots) {
                size_t n = (size_t)(dots - arg);
                if (count || !n || n >= sizeof(left)) return -1;
                memcpy(left, arg, n);
                left[n] = 0;
                revs[count++] = left;
                arg = dots + 2;
            }
            if (count == 2) return -1;
            revs[count++] = arg;
        }
    }
    bool cached = flags & (1u << CACHED | 1u << STAGED);
    bool ignore_dirty = flags & (1u << IGNORE_DIRTY);
    bool patch = flags & (1u << SHORT_PATCH | 1u << LONG_PATCH | 1u << UNIFIED);
    if ((cached && count > 1) || (patch && d.format != PATCH)) return -1;
    if (tree) {
        if (cached || !count || ((flags & (1u << OPT_RAW)) && (patch || d.format != PATCH))) return -1;
        if (!patch && d.format == PATCH) d.format = TREE_RAW;
        d.commit = count == 1;
        d.no_id = flags & (1u << NO_ID);
        d.show_root = flags & (1u << ROOT);
        bool files = d.format <= STAT || d.format == NUMSTAT;
        d.recursive = files || (flags & (1u << RECURSE | 1u << TREES));
        d.directories = !files && (!d.recursive || (flags & (1u << TREES)));
    }
    d.tree_to_work = !tree && !cached && count == 1;
    d.quiet = flags & (1u << QUIET);
    d.terminator = flags & (1u << ZERO) ? 0 : '\n';
    d.nul = !d.terminator && d.format > STAT;
    d.no_color = tree || d.quiet || d.nul || (flags & (1u << NO_COLOR | 1u << NEVER));
    d.filter = (exclude && !include && !d.all_or_none ? ~0u : include) & ~exclude;
    d.no_renames = tree || (flags & (1u << NO_RENAMES)) || (!cached && !count) ||
                   (d.filter ? !(d.filter & (status_bit('A') | status_bit('D'))) : d.quiet);
    source_repo repo;
    char index[SOURCE_PATH_MAX];
    if ((!d.no_color && isatty(STDOUT_FILENO)) || source_repo_env() ||
        (!(flags & (1u << NO_EXT)) && getenv("GIT_EXTERNAL_DIFF")) || (ignore_dirty && !absent(".gitmodules")) ||
        (!tree && getenv("GIT_ALTERNATE_OBJECT_DIRECTORIES")) ||
        source_env_any("GIT_DIFF_OPTS\0GIT_PAGER_IN_USE\0GIT_INDEX_FILE\0GIT_OBJECT_DIRECTORY\0"
                       "GIT_ATTR_SOURCE\0GIT_CONFIG\0GIT_ICASE_PATHSPECS\0"
                       "GIT_CONFIG_SYSTEM\0GIT_CONFIG_PARAMETERS\0GIT_GLOB_PATHSPECS\0") || access(".git", F_OK) ||
        source_repo_discover(NULL, &repo) || repo.is_bare ||
        source_path_join(index, sizeof(index), repo.git_dir, "index"))
        return -1;
    if (!settings(&d, &repo))
        return -1;
    source_hash_alg alg = d.odb.hash_alg;
    d.no_renames |= d.renames_off;
    d.raw_utf8 |= raw_paths;
    for (char **s = d.specs; s && *s; s++) {
        const char *path = literal(*s);
        size_t len = strlen(path);
        bool dot = len == 1 && path[0] == '.';
        if (!len || strpbrk(path, "*?[:!\\") || (!explicit_paths && (**s == '-' || absent(path))) ||
            (!dot && !source_path_is_safe(path, len - (path[len - 1] == '/'))))
            return -1;
        if (dot) all = true;
        else if (!explicit_paths && path == *s) {
            source_oid oid;
            if (strpbrk(path, "@~^") || strstr(path, "..") || (len >= 4 && strspn(path, "0123456789abcdefABCDEF") == len) ||
                revision(&repo, alg, path, &oid) != SOURCE_ERR_NOTFOUND)
                return -1;
        }
    }
    if (all) d.specs = NULL;
    if (!tree && count != 2) {
        int rc = source_index_read(index, alg, &d.index);
        if (rc && rc != SOURCE_ERR_NOTFOUND) return -1;
    }
    bool ok = !d.index.has_unmerged && !d.index.has_split_or_sparse;
    for (size_t i = 0; ok && i < d.index.count; i++) {
        const source_index_entry *e = d.index.entries + i;
        ok = !e->ext_flags && !(e->flags & SOURCE_CE_VALID) && (!ignore_dirty || strcmp(e->path, ".gitmodules")) &&
             (e->mode == 0100644 || e->mode == 0100755 || e->mode == 0120000);
    }
    if (ok && !source_odb_prepare(&d.odb, repo.common_dir, alg)) {
        ok = (tree || cached || count == 2 ? !source_odb_index(&d.odb) : scan_index(&d, query)) &&
             (cached || count ? trees(&d, &repo, revs, count) : d.out.len || range_diff(&d, 0, d.index.count)) &&
             no_rename_pairs(&d) && (d.format != STAT || table(&d));
        source_odb_close(&d.odb);
    } else
        ok = false;
    if (d.quiet && d.changed && d.no_renames) ok = true;
    if (tree && !d.changed) d.out.len = 0;
    int result = ok ? 0 : -1;
    if (ok && ((d.out.len && source_write_all(STDOUT_FILENO, d.out.data, d.out.len)) ||
               (d.changed && (d.quiet || (flags & (1u << EXIT_CODE)))))) result = 1;
    free(d.clean);
    source_buf_free(&d.work);
    source_buf_free(&d.out);
    source_arena_free(&d.paths);
    source_index_free(&d.index);
    return result;
}
