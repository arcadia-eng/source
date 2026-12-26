#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "sync.h"
#include "hash.h"
#include "odb.h"
#include "util.h"
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { MAX_BYTES = 262144, MAX_LINES = 4096, MAX_EDITS = 64, CONTEXT = 3 };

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
    if (!len || len > MAX_BYTES || memchr(data, 0, len < 8000 ? len : 8000))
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

static bool contains(const Text *text, int start, const Line *line) {
    for (int i = start; i < text->count; i++)
        if (&text->lines[i] != line && equal(text->lines[i], *line))
            return true;
    return false;
}

static int changes(const Text *old, const Text *new, Change *result) {
    const Line *a = old->lines, *b = new->lines;
    int x = 0, y = 0, count = 0, budget = MAX_EDITS;
    int start = 0;
    for (;;) {
        int match = x;
        while (x < old->count && y < new->count && equal(a[x], b[y])) {
            x++;
            y++;
        }
        if (x == old->count && y == new->count)
            break;
        if (count) {
            while (match < x && contains(old, 0, a + match)) {
                if (--budget < 0)
                    return 0;
                match++;
            }
            if (match == x)
                return 0;
        } else {
            if (x)
                start = x - 1;
            int n = old->count, m = new->count;
            while (n > x && m > y && equal(a[n - 1], b[m - 1])) {
                n--;
                m--;
            }
            if (n == x || m == y) {
                if (abs(n - m) > MAX_EDITS || (x && equal(a[n - 1], b[m - 1])))
                    return 0;
                result[0] = (Change){x, y, n, m};
                return 1;
            }
        }
        int ax = x, by = y;
        while (x < old->count && !contains(new, start, a + x)) {
            if (--budget < 0)
                return 0;
            x++;
        }
        while (y < new->count && !contains(old, start, b + y)) {
            if (--budget < 0)
                return 0;
            y++;
        }
        if (x == ax && y == by)
            return 0;
        result[count++] = (Change){ax, by, x, y};
    }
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

[[gnu::noinline]] static bool hunks(source_buf *out, const Text *old, const Text *new) {
    Change list[MAX_EDITS];
    int count = changes(old, new, list);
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

bool source_file_patch(source_buf *out, source_odb *odb, const source_index_entry *e,
                       source_buf *work, source_oid *oid);

[[gnu::noinline]]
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
    if (!S_ISREG(e->mode))
        return false;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++)
        if (*p < 32 || *p >= 127 || *p == '"' || *p == '\\')
            return false;
    int fd = open(name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0)
        return false;
    struct stat st;
    bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && !((st.st_mode ^ e->mode) & 0100) &&
              st.st_size > 0 && st.st_size <= MAX_BYTES;
    ok = ok && !source_buf_reserve(work, (size_t)st.st_size + 1) &&
         read(fd, work->data, (size_t)st.st_size + 1) == st.st_size;
    close(fd);
    if (!ok)
        return false;

    size_t size = (size_t)st.st_size;
    uint64_t bytes;
    const uint8_t *data = (const uint8_t *)work->data;
    if (source_odb_blob_size(odb, &e->oid, &bytes) || !bytes || bytes > MAX_BYTES)
        return false;
    for (Patch *p = cache; p < cache + SLOTS; p++) {
        if (p->work_size == size && source_oid_eq(&p->base, &e->oid) && !memcmp(data, p->content.data, size)) {
            *oid = p->oid;
            return !source_buf_append(out, p->content.data + size, p->content.len - size);
        }
    }

    Text old, new;
    source_obj_type type;
    uint8_t *base = NULL;
    size_t len;
    ok = split(&new, data, size) &&
         !source_odb_read(odb, &e->oid, &type, &base, &len) && type == SOURCE_OBJ_BLOB &&
         split(&old, base, len) &&
         !source_hash_git_object(odb->hash_alg, "blob", data, size, false, oid) &&
         hunks(out, &old, &new);
    free(base);
    if (ok && size + out->len < MAX_BYTES) {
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
