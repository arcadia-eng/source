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

static bool repeats(const Text *text, const Line *line) {
    for (int i = 0; i < text->count; i++)
        if (&text->lines[i] != line && equal(text->lines[i], *line))
            return true;
    return false;
}

static int predecessor(const int *v, int d, int k) {
    return k == -d || (k != d && v[k - 1] < v[k + 1]) ? k + 1 : k - 1;
}

typedef int Frontier[2 * MAX_EDITS + 1];

static int backtrack(const Text *old, const Text *new, Frontier *trace, int d, int k, Change *result) {
    int first = d;
    for (int i = d; i; i--) {
        const int *v = trace[i - 1] + MAX_EDITS;
        int prev = predecessor(v, i, k);
        int x = v[prev], y = x - prev;
        bool del = prev < k;
        if (del ? repeats(new, &old->lines[x]) : repeats(old, &new->lines[y]))
            return 0;
        if (first < d && result[first].a == x + del && result[first].b == y + !del) {
            result[first].a = x;
            result[first].b = y;
        } else {
            if (first < d && repeats(old, &old->lines[x + del]))
                return 0;
            result[--first] = (Change){x, y, x + del, y + !del};
        }
        k = prev;
    }
    memmove(result, result + first, (size_t)(d - first) * sizeof(*result));
    return d - first;
}

static int changes(const Text *old, const Text *new, Change *result) {
    const Line *a = old->lines, *b = new->lines;
    int start = 0, n = old->count, m = new->count;
    while (start < n && start < m && equal(a[start], b[start]))
        start++;
    while (n > start && m > start && equal(a[n - 1], b[m - 1])) {
        n--;
        m--;
    }
    if (abs(n - m) > MAX_EDITS || (n == start && m == start))
        return 0;
    if (n == start || m == start) {
        if (start && equal(a[n - 1], b[m - 1]))
            return 0;
        result[0] = (Change){start, start, n, m};
        return 1;
    }

    Frontier trace[MAX_EDITS + 1];
    trace[0][MAX_EDITS] = start;
    for (int d = 1; d <= MAX_EDITS; d++) {
        const int *v = trace[d - 1] + MAX_EDITS;
        for (int k = -d; k <= d; k += 2) {
            int prev = predecessor(v, d, k);
            int x = v[prev] + (prev < k), y = x - k;
            while (x < n && y < m && equal(a[x], b[y])) {
                x++;
                y++;
            }
            trace[d][MAX_EDITS + k] = x;
            if (x == n && y == m)
                return backtrack(old, new, trace, d, k, result);
        }
    }
    return 0;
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

bool source_diff_ids(source_odb *odb, const source_oid *old, const source_oid *new, char *ids);

static bool file_patch(source_buf *out, source_odb *odb, const source_index_entry *e, source_buf *work) {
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

    Text old, new;
    source_oid oid;
    source_obj_type type;
    uint8_t *base = NULL;
    size_t len, size = (size_t)st.st_size;
    uint64_t bytes;
    char ids[2 * SOURCE_OID_MAX_HEXSZ + 3];
    const char *tab = strchr(name, ' ') ? "\t" : "";
    const uint8_t *data = (const uint8_t *)work->data;
    ok = split(&new, data, size) &&
         !source_odb_index(odb) && !odb->alt_count && !odb->midx &&
         !source_odb_blob_size(odb, &e->oid, &bytes) && bytes && bytes <= MAX_BYTES &&
         !source_odb_read(odb, &e->oid, &type, &base, &len) && type == SOURCE_OBJ_BLOB &&
         split(&old, base, len) &&
         !source_hash_git_object(odb->hash_alg, "blob", data, size, false, &oid) &&
         source_diff_ids(odb, &e->oid, &oid, ids) &&
         !source_buf_appendf(out, "diff --git a/%s b/%s\nindex %s %o\n--- a/%s%s\n+++ b/%s%s\n",
                             name, name, ids, e->mode, name, tab, name, tab) &&
         hunks(out, &old, &new);
    free(base);
    return ok;
}

bool source_diff_patch(source_buf *out, const char *common_dir, source_hash_alg alg,
                       const source_index_entry *const *entries, size_t count) {
    source_odb odb;
    if (source_odb_prepare(&odb, common_dir, alg))
        return false;
    source_buf work = {0};
    bool ok = true;
    for (size_t i = 0; ok && i < count; i++)
        ok = file_patch(out, &odb, entries[i], &work);
    source_buf_free(&work);
    source_odb_close(&odb);
    return ok;
}
