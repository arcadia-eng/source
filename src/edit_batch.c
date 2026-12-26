#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "edit.h"
#include "config.h"
#include "deflate.h"
#include "refs.h"
#include "tree.h"
#include "util.h"
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct rules {
    struct rules *next;
    struct stat stamp;
    source_pattern_rule *items;
    size_t count;
    char path[];
} rules;

typedef struct {
    source_repo repo;
    source_config cfg;
    source_config_extra extra;
    source_odb odb;
    source_index index;
    struct stat packs, entries;
    bool opened;
    int root;
    rules *ignores;
    char index_path[SOURCE_PATH_MAX], pack_path[SOURCE_PATH_MAX], hook[SOURCE_PATH_MAX];
} session;

enum {
    REF, QUERY, OID, PREFIX, FROM, TO, FILE_ARG, NEW_OID, OLD_OID, REASON, ENCODING,
    CONTENT, PATHS, RECURSIVE, WRITE, DELETE_REF, NO_DEREF, BASE64, ARG_COUNT
};

typedef struct {
    char *op, *arg[ARG_COUNT];
    size_t content_len;
    source_buf id, paths;
    unsigned seen;
    bool text;
} request;

static bool utf8(const uint8_t *s, size_t n) {
    for (size_t i = 0; i < n;) {
        unsigned c = s[i++];
        if (!c) return false;
        if (c < 128) continue;
        unsigned more = c < 224 ? 1u : c < 240 ? 2u : 3u;
        if (c < 194 || c > 244 || more > n - i ||
            (c == 224 && s[i] < 160) || (c == 237 && s[i] >= 160) ||
            (c == 240 && s[i] < 144) || (c == 244 && s[i] >= 144)) return false;
        while (more--) if ((s[i++] & 192) != 128) return false;
    }
    return true;
}

static char *space(char *p) {
    return p + strspn(p, " \t\r\n");
}

static bool take(char **p, char c) {
    *p = space(*p);
    if (**p != c) return false;
    (*p)++;
    return true;
}

static unsigned hex4(char **p) {
    unsigned n = 0;
    for (int i = 0; i < 4; i++) {
        unsigned c = (unsigned char)**p;
        if (c >= '0' && c <= '9') c -= '0';
        else if ((c | 32u) >= 'a' && (c | 32u) <= 'f') c = (c | 32u) - 'a' + 10;
        else return 65536;
        n = n * 16 + c;
        (*p)++;
    }
    return n;
}

static char *string(char **cursor, size_t *len) {
    if (!take(cursor, '"')) return NULL;
    char *start = *cursor, *p = start, *w = start;
    while (*p != '"') {
        if ((unsigned char)*p < 32) return NULL;
        if (*p != '\\') {
            *w++ = *p++;
            continue;
        }
        p++;
        if (*p != 'u') {
            static const char escapes[] = "\"\\/bfnrt";
            const char *hit = strchr(escapes, *p);
            if (!*p++ || !hit) return NULL;
            *w++ = "\"\\/\b\f\n\r\t"[hit - escapes];
            continue;
        }
        p++;
        unsigned c = hex4(&p);
        if ((!c && !len) || c > 65535 || (c >= 0xdc00 && c <= 0xdfff)) return NULL;
        if (c >= 0xd800 && c < 0xdc00) {
            if (strncmp(p, "\\u", 2)) return NULL;
            p += 2;
            unsigned lo = hex4(&p);
            if (lo < 0xdc00 || lo > 0xdfff) return NULL;
            c = 65536 + (c - 0xd800) * 1024 + lo - 0xdc00;
        }
        if (c < 128) *w++ = (char)c;
        else {
            unsigned shift = c < 2048 ? 6u : c < 65536 ? 12u : 18u;
            *w++ = (char)((shift == 6 ? 192 : shift == 12 ? 224 : 240) | (c >> shift));
            while (shift) {
                shift -= 6;
                *w++ = (char)(128 | ((c >> shift) & 63));
            }
        }
    }
    if (len) *len = (size_t)(w - start);
    *w = 0;
    *cursor = p + 1;
    return start;
}

static bool digits(char **p) {
    size_t n = strspn(*p, "0123456789");
    *p += n;
    return n != 0;
}

static bool parse_id(char **cursor, source_buf *id) {
    char *p = space(*cursor), *start = p;
    if (*p == '"') {
        char *value = string(&p, NULL);
        if (!value) return false;
        source_json_append_escaped(id, value);
    } else {
        if (!strncmp(p, "null", 4) || !strncmp(p, "true", 4)) p += 4;
        else if (!strncmp(p, "false", 5)) p += 5;
        else {
            if (*p == '-') p++;
            if (*p == '0') p++;
            else if (!digits(&p)) return false;
            if (*p == '.') {
                p++;
                if (!digits(&p)) return false;
            }
            if (*p == 'E' || *p == 'e') {
                p++;
                if (*p == '-' || *p == '+') p++;
                if (!digits(&p)) return false;
            }
        }
        if (source_buf_append(id, start, (size_t)(p - start))) return false;
    }
    *cursor = p;
    return true;
}

static bool arguments(char **p, request *r) {
    if (!take(p, '{')) return false;
    if (take(p, '}')) return true;
    do {
        char *key = string(p, NULL);
        if (!key || !take(p, ':')) return false;
        int k = source_word_index(key, "ref\0query\0oid\0prefix\0from\0to\0file\0new_oid\0old_oid\0reason\0encoding\0"
                                       "content\0paths\0recursive\0write\0delete\0no_deref\0base64\0");
        if (k < 0 || (r->seen & (1u << k))) return false;
        r->seen |= 1u << k;
        *p = space(*p);
        if (k == PATHS) {
            if (!take(p, '[')) return false;
            if (take(p, ']')) continue;
            do {
                char *s = string(p, NULL);
                if (!s || source_buf_append(&r->paths, s, strlen(s) + 1)) return false;
            } while (take(p, ','));
            if (!take(p, ']')) return false;
        } else if (k < CONTENT || (k == CONTENT && **p == '"')) {
            r->arg[k] = string(p, k == CONTENT ? &r->content_len : NULL);
            if (!r->arg[k]) return false;
            r->text |= k == CONTENT;
        } else if (!strncmp(*p, "true", 4)) {
            r->arg[k] = *p;
            *p += 4;
        } else if (!strncmp(*p, "false", 5)) *p += 5;
        else return false;
    } while (take(p, ','));
    return take(p, '}');
}

static bool parse(char *p, size_t n, request *r) {
    if (!utf8((uint8_t *)p, n) || !take(&p, '{')) return false;
    bool args = false;
    do {
        char *key = string(&p, NULL);
        if (!key || !take(&p, ':')) return false;
        if (!strcmp(key, "op") && !r->op) {
            if (!(r->op = string(&p, NULL))) return false;
        } else if (!strcmp(key, "id") && !r->id.len) {
            if (!parse_id(&p, &r->id)) return false;
        } else if (!strcmp(key, "args") && !args) {
            if (!arguments(&p, r)) return false;
            args = true;
        } else return false;
    } while (take(&p, ','));
    return r->op && take(&p, '}') && !*space(p);
}

static bool stamp(const char *path, struct stat *st) {
    if (!lstat(path, st)) return true;
    if (errno != ENOENT && errno != ENOTDIR) return false;
    *st = (struct stat){0};
    return true;
}

static bool refresh_odb(session *s) {
    struct stat now;
    if (!stamp(s->pack_path, &now)) return false;
    if (s->opened) {
        if (source_stat_matches(&now, &s->packs, false)) return s->odb.fixed_packs;
        source_odb_close(&s->odb);
    }
    s->opened = !source_odb_open(&s->odb, s->repo.common_dir, s->cfg.hash_alg);
    s->packs = now;
    s->odb.fixed_packs = s->opened && !s->odb.has_promisor_pack && !s->odb.alt_count;
    return s->odb.fixed_packs;
}

static bool refresh_index(session *s) {
    struct stat now;
    if (s->repo.is_bare || !stamp(s->index_path, &now)) return false;
    if (!source_stat_matches(&now, &s->entries, false)) {
        source_index_free(&s->index);
        s->entries = (struct stat){0};
        if (now.st_mode && (!S_ISREG(now.st_mode) || source_index_read(s->index_path, s->cfg.hash_alg, &s->index)))
            return false;
        for (size_t i = 0; i < s->index.count; i++) {
            const source_index_entry *e = &s->index.entries[i];
            if (!source_path_is_safe(e->path, e->path_len)) {
                source_index_free(&s->index);
                return false;
            }
        }
        s->entries = now;
    }
    return !s->index.has_split_or_sparse;
}

static bool begins(const char *s, const char *prefix) {
    return !strncmp(s, prefix, strlen(prefix));
}

static int resolve_ref(session *s, const char *name, source_oid *oid) {
    return source_refs_resolve_ref(s->repo.git_dir, s->repo.common_dir, s->cfg.hash_alg, name, oid);
}

static bool lookup(session *s, const char *ref, source_oid *oid) {
    if (!source_oid_from_hex(ref, strlen(ref), s->cfg.hash_alg, oid)) return true;
    if (!strcmp(ref, "HEAD")) return !resolve_ref(s, ref, oid);
    if (!source_refs_is_valid_branch_name(ref)) return false;
    if (begins(ref, "refs/")) return !resolve_ref(s, ref, oid);
    char name[SOURCE_PATH_MAX];
    for (const char *base = "refs/\0refs/tags/\0refs/heads/\0refs/remotes/\0"; *base; base += strlen(base) + 1) {
        if (!source_path_join(name, sizeof name, base, ref) && !resolve_ref(s, name, oid)) return true;
    }
    return false;
}

static bool resolve(session *s, char *ref, bool tree, source_oid *oid) {
    if (!ref) return false;
    char *suffix = strchr(ref, '^');
    bool commit = suffix && !strcmp(suffix, "^{commit}");
    if (suffix) {
        if (!commit && strcmp(suffix, "^{tree}")) return false;
        tree |= !commit;
        *suffix = 0;
    }
    if (!lookup(s, ref, oid)) return false;
    if (!tree && !commit) return true;
    for (unsigned depth = 0; depth < 16; depth++) {
        source_obj_type type;
        if (source_odb_read_header(&s->odb, oid, &type)) return false;
        if (type == SOURCE_OBJ_TREE) return tree && !commit;
        if (type == SOURCE_OBJ_COMMIT) return !tree || !source_refs_commit_tree(&s->odb, oid, oid, NULL, NULL);
        uint8_t *raw;
        size_t len;
        if (type != SOURCE_OBJ_TAG || source_odb_read(&s->odb, oid, &type, &raw, &len)) return false;
        const uint8_t *p = raw;
        bool ok = source_refs_take_oid(&s->odb, &p, &len, "object ", oid);
        free(raw);
        if (!ok) return false;
    }
    return false;
}

static bool result_oid(source_buf *out, const source_oid *oid) {
    char hex[65];
    source_oid_to_hex(oid, hex);
    return !source_buf_appendf(out, "{\"oid\":\"%s\"}", hex);
}

static bool rev_parse(session *s, char *ref, const char *query, source_buf *out) {
    if (!query) {
        source_oid oid;
        return ref && (!strchr(ref, '^') || refresh_odb(s)) && resolve(s, ref, false, &oid) && result_oid(out, &oid);
    }
    if (ref) return false;
    const char *value;
    switch (source_word_index(query, "git_dir\0common_dir\0top_level\0is_bare\0hash_alg\0")) {
    case 0: value = s->repo.git_dir; break;
    case 1: value = s->repo.common_dir; break;
    case 2: value = s->repo.is_bare ? NULL : s->repo.top_level; break;
    case 3: return !source_buf_appendf(out, "{\"is_bare\":%s}", s->repo.is_bare ? "true" : "false");
    case 4: value = source_hash_name(s->cfg.hash_alg); break;
    default: return false;
    }
    source_buf_appendf(out, "{\"%s\":", query);
    source_json_append_kv(out, "", value);
    return !source_buf_append_ch(out, '}');
}

static void separate(source_buf *out) {
    if (out->len && out->data[out->len - 1] != '[') source_buf_append_ch(out, ',');
}

typedef struct {
    const char *name;
    source_oid packed;
} ref_entry;

typedef struct {
    const char *prefix;
    ref_entry *entries;
    size_t count, cap;
    source_arena names;
} ref_list;

static bool collect(void *ctx, const char *name, const source_oid *packed) {
    ref_list *list = ctx;
    if (!begins(name, list->prefix)) return true;
    char *copy = source_arena_strndup(&list->names, name, strlen(name));
    if (!copy || !source_vec_grow((void **)&list->entries, &list->cap, list->count + 1, sizeof(ref_entry), 16))
        return false;
    ref_entry *e = &list->entries[list->count++];
    *e = (ref_entry){.name = copy};
    if (packed) e->packed = *packed;
    return true;
}

static int ref_order(const void *a, const void *b) {
    const ref_entry *x = a, *y = b;
    int order = strcmp(x->name, y->name);
    return order ? order : x->packed.len - y->packed.len;
}

static bool refs(session *s, const char *prefix, source_buf *out) {
    ref_list list = {.prefix = prefix};
    bool ok = (!strcmp(s->repo.git_dir, s->repo.common_dir) ||
               source_visit_loose_refs(s->repo.git_dir, "refs/", 0, collect, &list)) &&
              source_visit_refs(&s->repo, s->cfg.hash_alg, "refs/", collect, &list);
    if (list.count) qsort(list.entries, list.count, sizeof(ref_entry), ref_order);
    source_buf_append_ch(out, '[');
    for (size_t i = 0; ok && i < list.count; i++) {
        ref_entry *e = list.entries + i;
        if (i && !strcmp(e->name, e[-1].name)) continue;
        char hex[65], sym[SOURCE_PATH_MAX] = "";
        source_oid oid = e->packed;
        if (!oid.len) {
            int rc = resolve_ref(s, e->name, &oid);
            if (rc == SOURCE_ERR_NOTFOUND) continue;
            if (rc) { ok = false; break; }
            const char *dir = source_refs_per_worktree(e->name) ? s->repo.git_dir : s->repo.common_dir;
            source_read_symref_joined(dir, e->name, sym, sizeof sym);
        }
        source_oid_to_hex(&oid, hex);
        separate(out);
        source_json_append_kv(out, "{\"name\":", e->name);
        source_buf_appendf(out, ",\"oid\":\"%s\"", hex);
        source_json_append_kv(out, ",\"symref\":", sym);
        source_buf_append_ch(out, '}');
    }
    source_arena_free(&list.names);
    free(list.entries);
    return ok && !source_buf_append_ch(out, ']');
}

static bool base64(source_buf *out, const uint8_t *data, size_t n) {
    static const char digits64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    if (n > SIZE_MAX / 2 || source_buf_reserve(out, (n + 2) / 3 * 4 + 2)) return false;
    char *p = out->data + out->len;
    *p++ = '"';
    for (size_t i = 0; i < n; i += 3) {
        unsigned v = (unsigned)data[i] << 16;
        if (i + 1 < n) v |= (unsigned)data[i + 1] << 8;
        if (i + 2 < n) v |= data[i + 2];
        *p++ = digits64[v >> 18];
        *p++ = digits64[(v >> 12) & 63];
        *p++ = i + 1 < n ? digits64[(v >> 6) & 63] : '=';
        *p++ = i + 2 < n ? digits64[v & 63] : '=';
    }
    *p++ = '"';
    *p = 0;
    out->len = (size_t)(p - out->data);
    return true;
}

static bool cat_file(session *s, const source_oid *oid, bool content, bool binary, source_buf *out) {
    static const char types[][7] = {"", "commit", "tree", "blob", "tag"};
    source_obj_type type;
    uint8_t *data = NULL;
    size_t n;
    if (!content && !source_odb_read_header(&s->odb, oid, &type) && type == SOURCE_OBJ_BLOB) {
        uint64_t size;
        if (source_odb_blob_size(&s->odb, oid, &size)) return false;
        n = (size_t)size;
    } else if (source_odb_read(&s->odb, oid, &type, &data, &n)) return false;
    bool ok = !source_buf_appendf(out, "{\"type\":\"%s\",\"size\":%zu", types[type], n);
    if (ok && content) {
        binary |= !utf8(data, n);
        source_buf_appendf(out, ",\"encoding\":\"%s\",\"content\":", binary ? "base64" : "utf-8");
        if (binary) ok = base64(out, data, n);
        else source_json_append_escaped(out, (char *)data);
    }
    free(data);
    return ok && !source_buf_append_ch(out, '}');
}

static void path_entry(source_buf *out, const char *path, uint32_t mode, const source_oid *oid) {
    char hex[65];
    source_oid_to_hex(oid, hex);
    separate(out);
    source_json_append_kv(out, "{\"path\":", path);
    source_buf_appendf(out, ",\"mode\":%u,\"oid\":\"%s\"", mode, hex);
}

static bool tree_entry(void *ctx, const char *path, uint32_t mode, const source_oid *oid) {
    path_entry(ctx, path, mode, oid);
    return !source_buf_appendf(ctx, ",\"type\":\"%s\"}", mode == 040000 ? "tree" : mode == 0160000 ? "commit" : "blob");
}

static bool files(const source_index *idx, const char *prefix, source_buf *out) {
    size_t n = strlen(prefix);
    source_buf_append_ch(out, '[');
    for (size_t i = source_index_lower_bound(idx, prefix, n); i < idx->count; i++) {
        const source_index_entry *e = idx->entries + i;
        if (strncmp(e->path, prefix, n)) break;
        path_entry(out, e->path, e->mode, &e->oid);
        if (source_buf_appendf(out, ",\"size\":%u}", e->file_size)) return false;
    }
    return !source_buf_append_ch(out, ']');
}

static bool diff_tree(session *s, char *from, char *to, source_buf *out) {
    source_oid a, b;
    if (!resolve(s, from, true, &a) || !resolve(s, to, true, &b)) return false;
    source_diff diff = {0};
    bool ok = !source_tree_diff(&s->odb, &a, &b, NULL, &diff);
    source_buf_append_ch(out, '[');
    for (size_t i = 0; ok && i < diff.count; i++) {
        source_change *c = diff.items + i;
        char old[65], next[65];
        c->before.oid.len = c->after.oid.len = a.len;
        source_oid_to_hex(&c->before.oid, old);
        source_oid_to_hex(&c->after.oid, next);
        separate(out);
        source_buf_appendf(out, "{\"status\":\"%c\"", c->kind == SOURCE_ADD ? 'A' : c->kind == SOURCE_DELETE ? 'D' : 'M');
        source_json_append_kv(out, ",\"path\":", c->after.path);
        ok = !source_buf_appendf(out, ",\"old_oid\":\"%s\",\"new_oid\":\"%s\"}", old, next);
    }
    source_diff_free(&diff);
    return ok && !source_buf_append_ch(out, ']');
}

static int rule_file(session *s, const char *path, rules **out) {
    *out = NULL;
    struct stat now;
    if (!stamp(path, &now)) return -1;
    if (!now.st_mode || S_ISLNK(now.st_mode)) return 0;
    if (!S_ISREG(now.st_mode)) return -1;
    rules *r = s->ignores;
    while (r && strcmp(r->path, path)) r = r->next;
    if (!r) {
        r = calloc(1, sizeof(*r) + strlen(path) + 1);
        if (!r) return -1;
        strcpy(r->path, path);
        r->next = s->ignores;
        s->ignores = r;
    }
    if (!source_stat_matches(&r->stamp, &now, false)) {
        uint8_t *raw;
        size_t n;
        if (source_read_entire_file(path, &raw, &n)) return -1;
        source_pattern_rule *items;
        size_t count;
        int rc = source_parse_pattern_rules(raw, n, s->cfg.ignore_case ? SOURCE_RULE_IGNORE_CASE : 0,
                                            &items, &count, NULL);
        free(raw);
        if (rc) return -1;
        source_free_pattern_rules(r->items, r->count);
        r->stamp = now;
        r->items = items;
        r->count = count;
    }
    *out = r;
    return 0;
}

static bool match_rules(const rules *r, const char *path, bool dir, bool ignored) {
    int match = r ? source_pattern_last_match(path, dir, r->items, r->count) : 0;
    return match ? match > 0 : ignored;
}

static int parent_dir(int root, const char *path, size_t len) {
    char dir[SOURCE_PATH_MAX];
    memcpy(dir, path, len);
    dir[len] = 0;
    int fd = root;
    for (char *p = dir; *p;) {
        char *end = strchr(p, '/');
        *end = 0;
        int child = openat(fd, p, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        int err = errno;
        if (fd != root) close(fd);
        if (child < 0) return -err;
        fd = child;
        p = end + 1;
    }
    return fd;
}

static int ignored_path(session *s, const char *name, rules *global, rules *info) {
    size_t n = strlen(name);
    bool directory = n && name[n - 1] == '/';
    n -= directory;
    if (!source_path_is_safe(name, n)) return -1;
    size_t pos = source_index_lower_bound(&s->index, name, n);
    if (pos < s->index.count && s->index.entries[pos].path_len == n &&
        !memcmp(s->index.entries[pos].path, name, n)) return 0;
    char path[SOURCE_PATH_MAX], file[SOURCE_PATH_MAX];
    memcpy(path, name, n);
    path[n] = 0;
    const char *last = strrchr(path, '/');
    size_t parent_len = last ? (size_t)(last + 1 - path) : 0;
    int parent = parent_dir(s->root, path, parent_len);
    if (parent >= 0) {
        struct stat st;
        if (!fstatat(parent, path + parent_len, &st, AT_SYMLINK_NOFOLLOW)) directory |= S_ISDIR(st.st_mode);
        if (parent != s->root) close(parent);
    } else if (parent != -ENOENT) return -1;
    if (s->cfg.ignore_case) source_ascii_tolower_buf(path, n);
    rules *stack[256];
    size_t bases[256], depth = 0;
    size_t root = strlen(s->repo.top_level);
    for (size_t base = 0;;) {
        if (depth == 256 || root + 1 + base + sizeof(".gitignore") > sizeof file) return -1;
        memcpy(file, s->repo.top_level, root);
        file[root] = '/';
        memcpy(file + root + 1, name, base);
        strcpy(file + root + 1 + base, ".gitignore");
        if (rule_file(s, file, &stack[depth])) return -1;
        bases[depth++] = base;
        char *slash = strchr(path + base, '/');
        if (slash) *slash = 0;
        bool dir = directory || slash;
        bool ignored = match_rules(global, path, dir, false);
        ignored = match_rules(info, path, dir, ignored);
        for (size_t i = 0; i < depth; i++) ignored = match_rules(stack[i], path + bases[i], dir, ignored);
        if (ignored || !slash) return ignored;
        *slash = '/';
        base = (size_t)(slash + 1 - path);
    }
}

static bool check_ignore(session *s, const source_buf *paths, source_buf *out) {
    rules *global = NULL, *info;
    char file[SOURCE_PATH_MAX];
    if (s->cfg.excludes_file[0]) {
        if (rule_file(s, s->cfg.excludes_file, &global)) return false;
    } else if (source_xdg_git_path("ignore", file, sizeof file) && rule_file(s, file, &global)) return false;
    if (source_path_join(file, sizeof file, s->repo.common_dir, "info/exclude") || rule_file(s, file, &info)) return false;
    source_buf_append_str(out, "{\"ignored\":[");
    for (size_t pos = 0; pos < paths->len;) {
        const char *path = paths->data + pos;
        pos += strlen(path) + 1;
        int ignored = ignored_path(s, path, global, info);
        if (ignored < 0) return false;
        if (ignored) {
            separate(out);
            source_json_append_escaped(out, path);
        }
    }
    return !source_buf_append_str(out, "]}");
}

typedef struct {
    const source_index *idx;
    int root;
    source_scan_entry *visit;
    void *ctx;
    atomic_size_t next;
    int *result;
} scan;

static int changed(void *ctx, const source_index_entry *e, int parent, const char *leaf) {
    session *s = ctx;
    if ((e->flags & SOURCE_CE_VALID) || (e->ext_flags & SOURCE_CE_EXT_SKIP_WORKTREE)) return 0;
    struct stat st;
    if (parent < 0) return parent == -ENOENT || parent == -ENOTDIR || parent == -ELOOP ? 'D' : '?';
    if (fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW))
        return errno == ENOENT || errno == ENOTDIR ? 'D' : '?';
    if (e->mode == 0160000) return S_ISDIR(st.st_mode) ? 0 : 'M';
    if (S_ISDIR(st.st_mode)) return 'D';
    if (source_index_entry_is_certifiable(e, &s->index.index_mtime) &&
        source_index_entry_matches_stat(e, &st, s->cfg.trust_ctime, s->cfg.file_mode)) return 0;
    source_oid oid;
    if (S_ISLNK(st.st_mode)) {
        if (!S_ISLNK(e->mode)) return 'M';
        char target[SOURCE_PATH_MAX];
        ssize_t n = readlinkat(parent, leaf, target, sizeof target);
        if (n < 0 || (size_t)n == sizeof target ||
            source_hash_git_object(s->cfg.hash_alg, "blob", target, (size_t)n, false, &oid)) return '?';
    } else {
        if (!S_ISREG(st.st_mode) || (S_ISLNK(e->mode) ? s->cfg.symlinks :
            s->cfg.file_mode && ((e->mode ^ st.st_mode) & 0100u))) return 'M';
        if (e->file_size && (uint64_t)st.st_size != e->file_size) return 'M';
        if (source_hash_blob_at(parent, leaf, s->cfg.hash_alg, (uint64_t)st.st_size, false, &oid)) return '?';
    }
    return source_oid_eq(&oid, &e->oid) ? 0 : 'M';
}

static void *scan_files(void *arg) {
    scan *work = arg;
    const source_index *idx = work->idx;
    int parent = work->root;
    const char *dir = "";
    size_t len = 0;
    for (;;) {
        size_t first = atomic_fetch_add_explicit(&work->next, 32, memory_order_relaxed);
        if (first >= idx->count) break;
        for (size_t i = first; i < first + 32 && i < idx->count; i++) {
            const source_index_entry *e = idx->entries + i;
            const char *slash = strrchr(e->path, '/');
            size_t prefix = slash ? (size_t)(slash + 1 - e->path) : 0;
            if (prefix != len || memcmp(e->path, dir, len)) {
                if (parent >= 0 && parent != work->root) close(parent);
                dir = e->path;
                len = prefix;
                parent = parent_dir(work->root, dir, len);
            }
            work->result[i] = work->visit(work->ctx, e, parent, e->path + len);
        }
    }
    if (parent >= 0 && parent != work->root) close(parent);
    return NULL;
}

int *source_scan_index(const source_index *idx, int root, source_scan_entry *visit, void *ctx) {
    scan work = {.idx = idx, .root = root, .visit = visit, .ctx = ctx, .result = calloc(idx->count + 1, sizeof(int))};
    if (!work.result) return NULL;
    pthread_t workers[7];
    int started = 0, cpus = idx->count < 64 ? 1 : source_cpu_count();
    while (started < 7 && started + 1 < cpus && (size_t)(started + 1) * 32 < idx->count &&
           !pthread_create(&workers[started], NULL, scan_files, &work)) started++;
    scan_files(&work);
    while (started) pthread_join(workers[--started], NULL);
    return work.result;
}

static bool dirty(session *s, source_buf *out) {
    const source_index *idx = &s->index;
    if (idx->has_unmerged || s->cfg.autocrlf || s->cfg.autocrlf_input || s->cfg.has_content_filter) return false;
    int *result = source_scan_index(idx, s->root, changed, s);
    if (!result) return false;
    bool ok = true;
    for (int pass = 0; pass < 2; pass++) {
        source_buf_append_str(out, pass ? "],\"deleted\":[" : "{\"modified\":[");
        for (size_t i = 0; i < idx->count; i++) {
            if (result[i] == '?') ok = false;
            if (result[i] != (pass ? 'D' : 'M')) continue;
            separate(out);
            source_json_append_escaped(out, idx->entries[i].path);
        }
    }
    free(result);
    return ok && !source_buf_append_str(out, "]}");
}

static bool hash_object(session *s, const request *r, source_buf *out) {
    char *file = r->arg[FILE_ARG];
    bool write = r->arg[WRITE] != NULL;
    if (r->text == (file != NULL) || (file && (r->seen & (1u << CONTENT)))) return false;
    source_oid oid;
    uint8_t *bytes = NULL;
    size_t n = r->content_len;
    if (file) {
        struct stat st;
        if (stat(file, &st) || !S_ISREG(st.st_mode)) return false;
        if (!write) return !source_hash_blob_at(AT_FDCWD, file, s->cfg.hash_alg, (uint64_t)st.st_size, true, &oid) &&
                           result_oid(out, &oid);
        if (source_read_entire_file(file, &bytes, &n)) return false;
    }
    const uint8_t *data = file ? bytes : (uint8_t *)r->arg[CONTENT];
    bool ok = !source_hash_git_object(s->cfg.hash_alg, "blob", data, n, true, &oid) &&
              (!write || (refresh_odb(s) && source_store_object(s->odb.objects_dir, &oid, "blob", data, n))) && result_oid(out, &oid);
    free(bytes);
    return ok;
}

static bool remove_packed(session *s, const char *ref) {
    source_ref_lock lock = {0};
    const char *dir = s->repo.common_dir;
    if (source_refs_stage(&lock, dir, "packed-refs", "", 0)) return false;
    uint8_t *raw = NULL;
    size_t len = 0;
    int rc = source_read_entire_file(lock.path, &raw, &len);
    bool ok = !rc || rc == SOURCE_ERR_NOTFOUND, removed = false, skip = false;
    size_t pos = 0, keep = 0, hex = source_oid_hexsz(s->cfg.hash_alg);
    while (ok && pos < len) {
        uint8_t *line = raw + pos, *end = memchr(line, '\n', len - pos);
        if (!end) { ok = false; break; }
        size_t n = (size_t)(end - line);
        pos += n + 1;
        if (skip && *line == '^') { skip = false; continue; }
        skip = n == hex + 1 + strlen(ref) && line[hex] == ' ' && !memcmp(line + hex + 1, ref, strlen(ref));
        if (skip) { removed = true; continue; }
        memmove(raw + keep, line, n + 1);
        keep += n + 1;
    }
    if (ok && removed) {
        int fd = open(lock.lock.data, O_WRONLY | O_NOFOLLOW);
        ok = fd >= 0 && !source_write_all(fd, raw, keep) && !fsync(fd);
        if (fd >= 0 && close(fd)) ok = false;
    }
    free(raw);
    return !source_refs_finish(&lock, ok && removed) && ok;
}

static bool reflog(session *s, const char *dir, const char *ref, const char *old, const char *next, const char *reason) {
    char name[SOURCE_PATH_MAX], path[SOURCE_PATH_MAX];
    if (source_path_join(name, sizeof name, "logs", ref) || source_path_join(path, sizeof path, dir, name)) return false;
    bool create = s->extra.log_all_ref_updates_explicit ? s->extra.log_all_ref_updates : !s->repo.is_bare;
    struct stat st;
    if (!stamp(path, &st)) return false;
    if (!st.st_mode && !s->extra.log_always && (!create || (strcmp(ref, "HEAD") && !begins(ref, "refs/heads/") &&
        !begins(ref, "refs/remotes/") && !begins(ref, "refs/notes/")))) return true;
    if ((st.st_mode && !S_ISREG(st.st_mode)) || source_refs_has_df_conflict(dir, name) || source_mkdir_parent(path))
        return false;
    source_buf ident = {0};
    bool ok = source_reflog_ident(&s->extra, &ident);
    if (ok) {
        int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW, 0666);
        ok = fd >= 0 && dprintf(fd, "%s %s %s\t%s\n", old, next, ident.data, reason) > 0;
        if (fd >= 0 && close(fd)) ok = false;
    }
    source_buf_free(&ident);
    return ok;
}

static bool update_ref(session *s, char *const *a, source_buf *out) {
    const char *ref = a[REF], *reason = a[REASON] ? a[REASON] : "";
    bool del = a[DELETE_REF] != NULL;
    source_hash_alg alg = s->cfg.hash_alg;
    source_oid current = {0}, want, next = {.len = (uint8_t)source_oid_rawsz(alg)};
    source_obj_type type = SOURCE_OBJ_NONE;
    if (!ref || strpbrk(reason, "\n\r") ||
        (a[OLD_OID] && source_oid_from_hex(a[OLD_OID], strlen(a[OLD_OID]), alg, &want)) ||
        (a[NEW_OID] && source_oid_from_hex(a[NEW_OID], strlen(a[NEW_OID]), alg, &next)) ||
        (!del && !a[NEW_OID]) || (del && !source_oid_is_zero(&next))) return false;
    del |= source_oid_is_zero(&next);
    if (!del && source_odb_read_header(&s->odb, &next, &type)) return false;
    char hex[66], old[65], sym[SOURCE_PATH_MAX];
    source_oid_to_hex(&next, hex);
    size_t n = source_oid_hexsz(alg);
    hex[n] = '\n';
    source_ref_lock locks[16] = {0};
    size_t held = 0;
    bool ok = false;
    while (held < 16) {
        bool head = !strcmp(ref, "HEAD");
        if (!head && (!begins(ref, "refs/") || !source_refs_is_valid_branch_name(ref))) break;
        bool local = source_refs_per_worktree(ref);
        const char *dir = local ? s->repo.git_dir : s->repo.common_dir;
        source_ref_lock *lock = &locks[held];
        if (source_refs_has_df_conflict(dir, ref) || source_refs_stage(lock, dir, ref, hex, del ? 0 : n + 1)) break;
        held++;
        struct stat st;
        if (!stamp(lock->path, &st) || (st.st_mode && !S_ISREG(st.st_mode))) break;
        if (!a[NO_DEREF] && source_read_symref_joined(dir, ref, sym, sizeof sym)) {
            if (!begins(sym, "refs/") || strlen(sym) == sizeof sym - 1) break;
            ref = sym;
            continue;
        }
        if ((del && head) || (!del && (head || begins(ref, "refs/heads/")) && type != SOURCE_OBJ_COMMIT)) break;
        int rc = resolve_ref(s, ref, &current);
        if (rc == SOURCE_ERR_NOTFOUND) current = (source_oid){.len = next.len};
        else if (rc) break;
        if (a[OLD_OID] && !source_oid_eq(&current, &want)) break;
        source_oid_to_hex(&current, old);
        hex[n] = 0;
        if (del) {
            if (!local && !remove_packed(s, ref)) break;
            if (unlink(lock->path) && errno != ENOENT) break;
            char log[SOURCE_PATH_MAX];
            if (!source_path_join(log, sizeof log, "logs", ref) && !source_refs_has_df_conflict(dir, log))
                source_joined_unlink(dir, log);
        } else {
            if (!reflog(s, dir, ref, old, hex, reason)) break;
            char target[SOURCE_PATH_MAX];
            if (!head && source_read_symref_joined(s->repo.git_dir, "HEAD", target, sizeof target) && !strcmp(ref, target) &&
                !reflog(s, s->repo.git_dir, "HEAD", old, hex, reason)) break;
            held--;
            if (source_refs_finish(lock, true)) break;
        }
        ok = !source_buf_appendf(out, "{\"old_oid\":\"%s\",\"new_oid\":\"%s\"}", old, hex);
        break;
    }
    while (held) source_refs_finish(&locks[--held], false);
    return ok;
}

#define ARG(k) (1u << (k))

static bool dispatch(session *s, const request *r, source_buf *out, bool *quit) {
    enum { PING, QUIT, REV_PARSE, REFS, CAT, FILES, TREE, DIFF, IGNORE, HASH, UPDATE, DIRTY };
    int op = source_word_index(r->op, "ping\0quit\0rev-parse\0refs\0cat-file\0ls-files\0ls-tree\0diff-tree\0"
                                      "check-ignore\0hash-object\0update-ref\0dirty\0");
    static const unsigned allowed[] = {
        [REV_PARSE] = ARG(REF) | ARG(QUERY), [REFS] = ARG(PREFIX),
        [CAT] = ARG(OID) | ARG(REF) | ARG(CONTENT) | ARG(ENCODING) | ARG(BASE64),
        [FILES] = ARG(PREFIX), [TREE] = ARG(OID) | ARG(REF) | ARG(PREFIX) | ARG(RECURSIVE),
        [DIFF] = ARG(FROM) | ARG(TO), [IGNORE] = ARG(PATHS),
        [HASH] = ARG(CONTENT) | ARG(FILE_ARG) | ARG(WRITE),
        [UPDATE] = ARG(REF) | ARG(NEW_OID) | ARG(OLD_OID) | ARG(DELETE_REF) | ARG(NO_DEREF) | ARG(REASON),
        [DIRTY] = 0
    };
    if (op < 0 || (r->seen & ~allowed[op])) return false;
    char *const *a = r->arg;
    const char *prefix = a[PREFIX] ? a[PREFIX] : "";
    source_oid oid;
    switch (op) {
    case PING: return !source_buf_append_str(out, "\"pong\"");
    case QUIT: *quit = true; return !source_buf_append_str(out, "null");
    case REV_PARSE: return rev_parse(s, a[REF], a[QUERY], out);
    case REFS: return refs(s, prefix, out);
    case CAT:
    case TREE:
        if ((a[OID] && a[REF]) || !refresh_odb(s) || !resolve(s, a[OID] ? a[OID] : a[REF], op == TREE, &oid))
            return false;
        if (op == TREE) {
            source_buf_append_ch(out, '[');
            return source_tree_visit(&s->odb, &oid, prefix, a[RECURSIVE] != NULL, tree_entry, out) &&
                   !source_buf_append_ch(out, ']');
        }
        if (r->text || (a[ENCODING] && source_word_index(a[ENCODING], "base64\0utf-8\0") < 0)) return false;
        return cat_file(s, &oid, a[CONTENT] || a[ENCODING] || a[BASE64],
                        a[BASE64] || (a[ENCODING] && !strcmp(a[ENCODING], "base64")), out);
    case FILES: return refresh_index(s) && files(&s->index, prefix, out);
    case DIFF: return refresh_odb(s) && diff_tree(s, a[FROM], a[TO], out);
    case IGNORE: return (r->seen & ARG(PATHS)) && refresh_index(s) && check_ignore(s, &r->paths, out);
    case HASH: return hash_object(s, r, out);
    case UPDATE: return access(s->hook, X_OK) && refresh_odb(s) && update_ref(s, a, out);
    case DIRTY: return refresh_index(s) && dirty(s, out);
    default: return false;
    }
}

static bool start(session *s) {
    source_repo *repo = &s->repo;
    if (source_repo_env() || source_env_any("GIT_INDEX_FILE\0GIT_OBJECT_DIRECTORY\0GIT_NAMESPACE\0GIT_ALTERNATE_OBJECT_DIRECTORIES\0") ||
        source_repo_discover(NULL, repo) ||
        source_config_load(repo->git_dir, repo->common_dir, NULL, NULL, &s->cfg, &s->extra) ||
        s->cfg.has_reftable || s->cfg.sparse_checkout || s->cfg.has_promisor || s->extra.shared_repository ||
        s->extra.has_worktree || s->extra.has_invalid_config ||
        source_path_join(s->pack_path, sizeof s->pack_path, repo->common_dir, "objects/pack") ||
        source_path_join(s->index_path, sizeof s->index_path, repo->git_dir, "index")) return false;
    if (s->cfg.has_config_hooks || source_hook_exists_exec(s->cfg.hooks_path, repo->common_dir,
        repo->is_bare ? repo->git_dir : repo->top_level, "reference-transaction", s->hook) || !*s->hook) return false;
    if (!repo->is_bare) {
        s->root = open(repo->top_level, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (s->root < 0 || !refresh_index(s)) return false;
    }
    return refresh_odb(s);
}

int source_edit_batch(void) {
    session s = {.root = -1};
    int rc = -1;
    if (start(&s)) {
        char *line = NULL;
        size_t cap = 0;
        source_buf out = {0};
        bool quit = false;
        ssize_t n;
        rc = 0;
        while (!quit && (n = getline(&line, &cap, stdin)) >= 0) {
            request r = {0};
            source_buf_reset(&out);
            bool valid = parse(line, (size_t)n, &r);
            bool ok = valid && dispatch(&s, &r, &out, &quit);
            if (r.id.len) printf("{\"id\":%s,", r.id.data);
            else putchar('{');
            if (ok && utf8((uint8_t *)out.data, out.len)) printf("\"ok\":true,\"result\":%s}\n", out.data);
            else printf("\"ok\":false,\"error\":\"%s\"}\n", valid ? "operation failed" : "invalid request");
            source_buf_free(&r.paths);
            source_buf_free(&r.id);
            if (fflush(stdout) || ferror(stdout)) { rc = 1; break; }
        }
        if (ferror(stdin)) rc = 1;
        free(line);
        source_buf_free(&out);
    }
    if (s.opened) source_odb_close(&s.odb);
    if (s.root >= 0) close(s.root);
    source_index_free(&s.index);
    while (s.ignores) {
        rules *next = s.ignores->next;
        source_free_pattern_rules(s.ignores->items, s.ignores->count);
        free(s.ignores);
        s.ignores = next;
    }
    return rc;
}
