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
#include "worktree.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { IGNORE, CONFIG, HASH, WRITE, COMMIT, READ, DIFF };
static source_repo repo;
static source_config cfg;
static source_config_extra extra;
static source_odb odb;
static source_index idx;
static source_buf out;
static char index_path[SOURCE_PATH_MAX];
static int command;
static bool json, nul, unsupported;
static char identity[2][2][256];

static bool eq(const char *a, const char *b) {
    return !strcmp(a, b);
}

static int fatal(const char *message) {
    fprintf(stderr, "fatal: %s\n", message);
    return 128;
}

static void record(void) {
    source_buf_append_ch(&out, out.len ? ',' : '[');
}

static bool setting(const char *section, const char *sub, const char *key, const char *v) {
    if (*sub) return true;
    if (source_str_eq_ci(section, "extensions")) {
        switch (source_word_index_ci(key, "objectformat\0refstorage\0worktreeconfig\0relativeworktrees\0noop\0")) {
        case 0: return v && source_word_index_ci(v, "sha1\0sha256\0") >= 0;
        case 1: return v && source_str_eq_ci(v, "files");
        case -1: return false;
        }
    }
    if (source_str_eq_ci(section, "core")) {
        if (source_str_eq_ci(key, "repositoryformatversion")) return v && (eq(v, "0") || eq(v, "1"));
        if (command == READ && source_word_index_ci(key, "splitindex\0untrackedcache\0") >= 0 && source_parse_git_bool(v, false)) unsupported = true;
    }
    if (command == COMMIT) {
        int role = source_word_index_ci(section, "committer\0author\0user\0i18n\0");
        int field = source_word_index_ci(key, "name\0email\0");
        if (role == 3 && source_str_eq_ci(key, "commitencoding")) unsupported = true;
        if (role >= 0 && role < 3 && field >= 0) {
            if (!v || !*v || strlen(v) >= 256) return false;
            if (role < 2) strcpy(identity[role][field], v);
        }
    }
    return true;
}

static struct {
    const char *key;
    bool all, list, as_bool, path, found, bad;
} query;

static void normalize_key(char *key) {
    char *dot = strchr(key, '.');
    if (dot) {
        source_ascii_tolower_buf(key, (size_t)(dot - key));
        dot = strrchr(dot, '.');
        source_ascii_tolower_buf(dot, strlen(dot));
    }
}

static bool config_value(const char *section, const char *sub, const char *key, const char *v) {
    if (!setting(section, sub, key, v)) return false;
    char name[SOURCE_PATH_MAX], path[SOURCE_PATH_MAX];
    if (snprintf(name, sizeof(name), "%s.%s%s%s", section, sub, *sub ? "." : "", key) >= SOURCE_PATH_MAX) return false;
    normalize_key(name);
    if (!query.list && !eq(name, query.key)) return true;
    if (!query.all && !query.list) source_buf_reset(&out);
    query.found = true;
    if (query.as_bool) {
        int b = source_parse_git_bool(v, true);
        if (b < 0) {
            fprintf(stderr, "fatal: bad boolean config value '%s' for '%s'\n", v, name);
            query.bad = true;
            return true;
        }
        v = b ? "true" : "false";
    } else if (query.path && v && *v) {
        if ((*v == '~' && v[1] && v[1] != '/') || !strncmp(v, "%(prefix)", 9) ||
            !source_resolve_tilde_path(v, NULL, true, path, sizeof(path))) return false;
        v = path;
    }
    if (json) {
        record();
        source_json_append_kv(&out, "{\"key\":", name);
        source_json_append_kv(&out, ",\"value\":", v);
        return !source_buf_append_ch(&out, '}');
    }
    if (query.list && (source_buf_append_str(&out, name) || (v && source_buf_append_ch(&out, nul ? '\n' : '=')))) return false;
    return !(v && source_buf_append_str(&out, v)) && !source_buf_append_ch(&out, nul ? 0 : '\n');
}

static int config(char **a) {
    int scope = 0;
    char file[SOURCE_PATH_MAX], key[SOURCE_PATH_MAX];
    const char *only = NULL;
    while (*a && **a == '-') {
        int opt = source_word_index(*a++, "--local\0--global\0--system\0--get\0--get-all\0--bool\0--path\0--list\0-l\0-z\0--json\0");
        switch (opt) {
        case 0: case 1: case 2: if (scope) return -1; scope = opt + 1; break;
        case 3: break;
        case 4: query.all = true; break;
        case 5: query.as_bool = true; break;
        case 6: query.path = true; break;
        case 7: case 8: query.list = true; break;
        case 9: nul = true; break;
        case 10: json = true; break;
        default: return -1;
        }
    }
    if (query.list) {
        if (*a || query.all) return -1;
    } else {
        if (!*a || a[1] || !strchr(*a, '.') || strlen(*a) >= sizeof(key)) return -1;
        strcpy(key, *a);
        normalize_key(key);
        query.key = key;
    }
    if (scope == 1) {
        if (!*repo.git_dir || source_path_join(file, sizeof(file), repo.common_dir, "config")) return -1;
        only = file;
    } else if (scope == 2) {
        only = getenv("GIT_CONFIG_GLOBAL");
        if (!only) {
            if (!source_resolve_tilde_path("~/.gitconfig", NULL, true, file, sizeof(file))) return -1;
            if (access(file, R_OK) && !source_xdg_git_path("config", file, sizeof(file))) return -1;
            only = file;
        }
    } else if (scope == 3) {
        only = getenv("GIT_CONFIG_SYSTEM");
        if (!only) only = "/etc/gitconfig";
    }
    if (only && query.list && access(only, R_OK)) {
        fprintf(stderr, "fatal: unable to read config file '%s': %s\n", only, strerror(errno));
        return 128;
    }
    if (only && source_config_scan(repo.git_dir, repo.common_dir, &cfg, &extra, NULL, NULL, setting)) return -1;
    if (source_config_scan(repo.git_dir, repo.common_dir, &cfg, &extra, NULL, only, config_value) ||
        cfg.has_reftable || cfg.has_include_if || extra.has_onbranch_include) return -1;
    return query.bad ? 128 : !query.list && !query.found;
}

static int store(const source_oid *oid, const char *type, const void *data, size_t len) {
    char dir[SOURCE_PATH_MAX];
    if (source_path_join(dir, sizeof(dir), repo.common_dir, "objects")) return -1;
    return source_store_object(dir, oid, type, data, len) ? 0 : -1;
}

static int print_oid(const source_oid *oid) {
    char hex[65];
    source_oid_to_hex(oid, hex);
    if (command == HASH) return source_buf_appendf(&out, "%s\n", hex) ? 128 : 0;
    return puts(hex) < 0 ? 128 : 0;
}

static int object(const char *type, const void *data, size_t len, bool write) {
    source_oid oid;
    if (source_hash_git_object(cfg.hash_alg, type, data, len, true, &oid) ||
        (write && store(&oid, type, data, len))) return fatal("unable to write object");
    return print_oid(&oid);
}

static unsigned attributes(const char *path) {
    char dir[SOURCE_PATH_MAX], file[SOURCE_PATH_MAX];
    if (!source_path_is_safe(path, strlen(path)) || !getcwd(dir, sizeof(dir)) ||
        !source_path_is_within(repo.top_level, dir) || source_path_join(dir, sizeof(dir), dir, path))
        return SOURCE_ATTR_RULE_CHECKOUT;
    unsigned rules = 0;
    do {
        if (!source_path_step_parent(dir, sizeof(dir)) || source_path_join(file, sizeof(file), dir, ".gitattributes"))
            return SOURCE_ATTR_RULE_CHECKOUT;
        rules |= source_edit_attr_file(AT_FDCWD, file);
    } while (!eq(dir, repo.top_level) && !(rules & SOURCE_ATTR_RULE_CHECKOUT));
    return rules;
}

static int read_input(const char *file, uint8_t **data, size_t *len) {
    if (file) return source_read_entire_file(file, data, len);
    source_buf b = {0};
    for (;;) {
        if (source_buf_reserve(&b, 8192)) break;
        ssize_t n = read(STDIN_FILENO, b.data + b.len, b.cap - b.len - 1);
        if (!n) {
            b.data[b.len] = 0;
            *data = (uint8_t *)b.data;
            *len = b.len;
            return 0;
        }
        if (n > 0) b.len += (size_t)n;
        else if (errno != EINTR) break;
    }
    source_buf_free(&b);
    return -1;
}

static bool valid_object(int kind, uint8_t *raw, size_t len) {
    if (!kind) return true;
    if (kind == 1) return source_tree_valid(raw, len, cfg.hash_alg);
    const uint8_t *p = raw;
    odb.hash_alg = cfg.hash_alg;
    if (!source_refs_take_oid(&odb, &p, &len, kind == 2 ? "tree " : "object ", NULL)) return false;
    if (kind == 3) return !strncmp((const char *)p, "type ", 5) && strstr((const char *)p, "\ntag ");
    while (source_refs_take_oid(&odb, &p, &len, "parent ", NULL)) {}
    return !strncmp((const char *)p, "author ", 7) && strstr((const char *)p, "\ncommitter ");
}

static int hash_object(char **a) {
    const char *type = "blob";
    bool write = false, input = false, literal = false, plain = false;
    while (*a && **a == '-') {
        const char *arg = *a++;
        if (eq(arg, "--")) break;
        if (eq(arg, "-w")) write = true;
        else if (eq(arg, "--stdin")) input = true;
        else if (eq(arg, "--literally")) literal = true;
        else if (eq(arg, "--no-filters")) plain = true;
        else if (eq(arg, "-t") && *a) type = *a++;
        else return -1;
    }
    int kind = source_word_index(type, "blob\0tree\0commit\0tag\0");
    if (kind < 0) return -1;
    if (write && (!*repo.git_dir || extra.shared_repository)) return -1;
    bool filters = !plain && kind == 0 && *repo.git_dir && *a;
    unsigned rules = 0;
    if (filters) {
        if (extra.has_attr_tree || extra.has_worktree || extra.has_invalid_config) return -1;
        rules = source_edit_attr_rules(&repo, &cfg);
        if (rules & SOURCE_ATTR_RULE_CHECKOUT) return -1;
    }
    while (input || *a) {
        uint8_t *raw;
        size_t n;
        const char *path = input && !filters ? NULL : *a;
        if (path) a++;
        else input = false;
        unsigned mask = path && filters ? rules | attributes(path) : 0;
        if (mask & SOURCE_ATTR_RULE_CHECKOUT) return -1;
        if (read_input(path, &raw, &n)) {
            if (!path) return fatal("could not read input");
            if (input) return -1;
            fprintf(stderr, "fatal: could not open '%s' for reading: %s\n", path, strerror(errno));
            return 128;
        }
        if ((mask & SOURCE_ATTR_RULE_TEXT_CLEAN) && memchr(raw, '\r', n)) {
            free(raw);
            return -1;
        }
        size_t offset = out.len;
        bool bad = !literal && !valid_object(kind, raw, n);
        int rc = bad ? fatal("refusing to create malformed object") : object(type, raw, n, write);
        free(raw);
        if (rc) return rc;
        if (!path && offset) {
            if (source_write_all(STDOUT_FILENO, out.data + offset, out.len - offset)) return 128;
            out.len = offset;
        }
    }
    return 0;
}

static bool resolve(const char *spec, source_oid *oid, bool parent) {
    source_oid commit, tree;
    if (*spec == '-') return false;
    char base[SOURCE_PATH_MAX];
    const char *suffix = strchr(spec, '^');
    if (!parent && suffix && eq(suffix, "^{tree}") && suffix - spec < SOURCE_PATH_MAX) {
        memcpy(base, spec, (size_t)(suffix - spec));
        base[suffix - spec] = 0;
        spec = base;
    }
    if (!parent && !source_oid_from_hex(spec, strlen(spec), cfg.hash_alg, oid)) {
        source_obj_type type;
        if (!source_odb_read_header(&odb, oid, &type) && type == SOURCE_OBJ_TREE) return true;
    }
    if (command == COMMIT && !parent && spec != base) return false;
    if (source_refs_resolve_commitish(repo.git_dir, repo.common_dir, NULL, &odb, spec, &commit, &tree, NULL, 0)) return false;
    *oid = parent ? commit : tree;
    return true;
}

static bool load_index(void) {
    const char *path = getenv("GIT_INDEX_FILE");
    if (path) {
        if (strlen(path) >= sizeof(index_path)) return false;
        strcpy(index_path, path);
    } else if (source_path_join(index_path, sizeof(index_path), repo.git_dir, "index")) return false;
    struct stat st;
    if (command == READ && !lstat(index_path, &st) && !S_ISREG(st.st_mode)) return false;
    int rc = source_index_read(index_path, cfg.hash_alg, &idx);
    if (rc) return rc == SOURCE_ERR_NOTFOUND;
    return source_index_verified(&idx, cfg.hash_alg);
}

static int store_tree(const source_oid *oid, const source_buf *raw) {
    return store(oid, "tree", raw->data, raw->len);
}

static int write_tree(char **a) {
    bool missing = false;
    const char *prefix = "";
    for (; *a; a++) {
        if (eq(*a, "--missing-ok")) missing = true;
        else if (!strncmp(*a, "--prefix=", 9)) prefix = *a + 9;
        else return -1;
    }
    source_oid tree = idx.root_tree_oid;
    source_obj_type type;
    if (!idx.has_root_tree || source_odb_read_header(&odb, &tree, &type) || type != SOURCE_OBJ_TREE) {
        for (size_t i = 0; i < idx.count; i++) {
            const source_index_entry *e = idx.entries + i;
            if (e->ext_flags || !source_path_is_safe(e->path, e->path_len) ||
                (i && strcmp(idx.entries[i - 1].path, e->path) >= 0)) return -1;
            if (e->mode == 0160000) continue;
            if (e->mode != 0100644 && e->mode != 0100755 && e->mode != 0120000) return -1;
            if (!missing && (source_odb_read_header(&odb, &e->oid, &type) || type != SOURCE_OBJ_BLOB)) {
                char hex[65];
                source_oid_to_hex(&e->oid, hex);
                fprintf(stderr, "error: invalid object %o %s for '%s'\n", e->mode, hex, e->path);
                return fatal("git-write-tree: error building trees");
            }
        }
        if (source_index_build_tree(&idx, cfg.hash_alg, store_tree, &tree)) return 128;
    }
    if (*prefix) {
        source_tree_key key;
        if (!source_tree_lookup(&odb, tree, prefix, &key) || key.mode != 040000) {
            fprintf(stderr, "fatal: git-write-tree: prefix %s not found\n", prefix);
            return 128;
        }
        memcpy(tree.bytes, key.bytes, tree.len);
    }
    return print_oid(&tree);
}

static bool ident(source_buf *b, bool author, time_t now) {
    const char *name = getenv(author ? "GIT_AUTHOR_NAME" : "GIT_COMMITTER_NAME");
    const char *mail = getenv(author ? "GIT_AUTHOR_EMAIL" : "GIT_COMMITTER_EMAIL");
    const char *date = getenv(author ? "GIT_AUTHOR_DATE" : "GIT_COMMITTER_DATE");
    if (!name) name = *identity[author][0] ? identity[author][0] : extra.user_name;
    if (!mail) mail = *identity[author][1] ? identity[author][1] : *extra.user_email ? extra.user_email : getenv("EMAIL");
    if (!*name || !mail || !*mail || strpbrk(name, "<>\r\n") || strpbrk(mail, "<>\r\n")) return false;
    return !source_buf_appendf(b, "%s %s <%s> ", author ? "author" : "committer", name, mail) &&
           source_ident_date(b, date, now) && !source_buf_append_ch(b, '\n');
}

static int commit_tree(char **a) {
    source_oid tree;
    if (!*a || !resolve(*a, &tree, false)) return -1;
    source_buf raw = {0};
    int rc = -1;
    char hex[65];
    source_oid_to_hex(&tree, hex);
    if (source_buf_appendf(&raw, "tree %s\n", hex)) goto done;
    a++;
    for (char **p = a; *p; p += 2) {
        if (!p[1] || source_word_index(*p, "-p\0-m\0-F\0") < 0) goto done;
        if (!eq(*p, "-p")) continue;
        source_oid parent;
        if (!resolve(p[1], &parent, true)) goto done;
        source_oid_to_hex(&parent, hex);
        if (strstr(raw.data, hex) || source_buf_appendf(&raw, "parent %s\n", hex)) goto done;
    }
    time_t now = time(NULL);
    if (!ident(&raw, true, now) || !ident(&raw, false, now) || source_buf_append_ch(&raw, '\n')) goto done;
    rc = 128;
    size_t start = raw.len;
    bool message = false;
    for (;; a += 2) {
        if (!*a && message) break;
        if (*a && eq(*a, "-p")) continue;
        if (raw.len > start && source_buf_append_ch(&raw, '\n')) goto done;
        message = true;
        if (*a && eq(*a, "-m")) {
            if (source_buf_append_str(&raw, a[1]) || (raw.data[raw.len - 1] != '\n' && source_buf_append_ch(&raw, '\n'))) goto done;
        } else {
            uint8_t *data;
            size_t len;
            if (read_input(!*a || eq(a[1], "-") ? NULL : a[1], &data, &len)) goto done;
            int error = source_buf_append(&raw, data, len);
            free(data);
            if (error || memchr(raw.data + start, 0, raw.len - start)) goto done;
            if (!*a) break;
        }
    }
    rc = object("commit", raw.data, raw.len, true);
done:
    source_buf_free(&raw);
    return rc;
}

static int replace_index(const source_diff *tree) {
    const char *v = getenv("GIT_INDEX_VERSION");
    int version = idx.version ? (int)idx.version : cfg.index_version_explicit ? cfg.index_version : 2;
    if (!idx.version && v) {
        if (strlen(v) != 1 || *v < '2' || *v > '4') return -1;
        version = *v - '0';
    }
    source_index_entry *entries = calloc(tree->count, sizeof(*entries));
    if (!entries && tree->count) return 128;
    for (size_t i = 0; i < tree->count; i++) entries[i] = tree->items[i].after;
    int rc = source_index_write(index_path, version, cfg.hash_alg, entries, tree->count, true);
    free(entries);
    return rc ? fatal("unable to write index") : 0;
}

static bool selected(char **a, const char *path) {
    if (!*a) return true;
    for (; *a; a++) {
        size_t n = source_path_trim_len(*a);
        if (eq(*a, ".") || (!strncmp(*a, path, n) && (!path[n] || path[n] == '/'))) return true;
    }
    return false;
}

static int worktree_mode(void *ctx, const source_index_entry *e, int parent, const char *leaf) {
    if ((e->flags & SOURCE_CE_VALID) || e->ext_flags || !selected(ctx, e->path)) return 0;
    if (e->mode == 0160000) return -1;
    if (parent < 0) return parent == -ENOENT || parent == -ENOTDIR ? 'D' : -1;
    struct stat st;
    if (fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW)) return errno == ENOENT || errno == ENOTDIR ? 'D' : -1;
    if (source_index_entry_matches_stat(e, &st, cfg.trust_ctime, cfg.file_mode)) return 0;
    if (S_ISLNK(st.st_mode)) return 0120000;
    if (!S_ISREG(st.st_mode)) return -1;
    return (cfg.file_mode ? st.st_mode : e->mode) & 0100 ? 0100755 : 0100644;
}

static int compare_index(const source_diff *tree, char **paths, const int *modes, int format, bool quiet) {
    source_index_entry absent = {.oid.len = (uint8_t)source_oid_rawsz(cfg.hash_alg)};
    for (size_t i = 0, j = 0; (tree && i < tree->count) || j < idx.count;) {
        const source_index_entry *r = j == idx.count ? &absent : idx.entries + j;
        const source_index_entry *l = !tree ? r : i == tree->count ? &absent : &tree->items[i].after;
        int cmp = !tree ? 0 : !l->path ? 1 : !r->path ? -1 : strcmp(l->path, r->path);
        if (cmp <= 0) i++; else l = &absent;
        if (cmp >= 0) j++; else r = &absent;
        const char *path = l->path ? l->path : r->path;
        if (!selected(paths, path)) continue;
        if (r->ext_flags & SOURCE_CE_EXT_INTENT_TO_ADD) return -1;
        source_index_entry work = absent;
        if (modes && r->mode && modes[j - 1]) {
            int mode = modes[j - 1];
            if (mode < 0) return -1;
            if (mode != 'D') work.mode = (uint32_t)mode;
            r = &work;
        }
        if (l->mode == r->mode && source_oid_eq(&l->oid, &r->oid)) continue;
        if (quiet) return 1;
        char status = !l->mode ? 'A' : !r->mode ? 'D' : ((l->mode ^ r->mode) & 0170000u) ? 'T' : 'M';
        if (!format) {
            char left[65], right[65];
            source_oid_to_hex(&l->oid, left);
            source_oid_to_hex(&r->oid, right);
            if (source_buf_appendf(&out, ":%06o %06o %s %s ", l->mode, r->mode, left, right)) return -1;
        }
        if (format != 1 && source_buf_appendf(&out, "%c%c", status, nul ? 0 : '\t')) return -1;
        if (!source_append_path(&out, path, nul ? 0 : '\n', cfg.quote_path)) return -1;
    }
    return 0;
}

static int tree_index(char **a) {
    bool cached = false, quiet = false, read = command == READ;
    int format = 0;
    source_diff tree = {0};
    if (read) {
        if (!*a || a[1]) return -1;
        if (eq(*a, "--empty")) return replace_index(&tree);
    } else {
        while (*a && **a == '-') {
            switch (source_word_index(*a++, "--cached\0--name-only\0--name-status\0--raw\0--no-renames\0-z\0--quiet\0")) {
            case 0: cached = true; break;
            case 1: format = 1; break;
            case 2: format = 2; break;
            case 3: case 4: break;
            case 5: nul = true; break;
            case 6: quiet = true; break;
            default: return -1;
            }
        }
        if (!*a || (!cached && (repo.is_bare || extra.ignore_stat))) return -1;
    }
    source_oid oid;
    if (!resolve(*a++, &oid, false)) return -1;
    if (*a && !eq(*a++, "--")) return -1;
    for (char **p = a; *p; p++) if (strpbrk(*p, "*?[:") || (!eq(*p, ".") && !source_path_is_safe(*p, source_path_trim_len(*p)))) return -1;
    bool same = !read && idx.has_root_tree && source_oid_eq(&idx.root_tree_oid, &oid);
    if (cached && same) return 0;
    int *modes = NULL;
    if (!read && !cached) {
        int root = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (root < 0) return -1;
        modes = source_scan_index(&idx, root, worktree_mode, a);
        close(root);
        if (!modes) return -1;
    }
    int rc = -1;
    if (same || !source_tree_diff(&odb, NULL, &oid, NULL, &tree))
        rc = read ? replace_index(&tree) : compare_index(same ? NULL : &tree, a, modes, format, quiet);
    free(modes);
    source_diff_free(&tree);
    return rc;
}

typedef struct layer layer;
struct layer {
    layer *parent;
    char *file;
    uint8_t *raw;
    size_t len, base, count;
    source_pattern_rule *rules;
};

static layer *rules;
static bool verbose, quiet_ignore, nonmatch, no_index;

static void pop_layer(void) {
    layer *p = rules;
    rules = p->parent;
    source_free_pattern_rules(p->rules, p->count);
    free(p->file);
    free(p->raw);
    free(p);
}

static bool load_layer(const char *file, const char *name, size_t base) {
    layer *p = calloc(1, sizeof(*p));
    if (!p) return false;
    p->parent = rules;
    rules = p;
    p->base = base;
    p->file = strdup(name ? name : file);
    if (!p->file) return false;
    struct stat st;
    if (!name && !lstat(file, &st) && S_ISLNK(st.st_mode)) return true;
    if (source_read_entire_file(file, &p->raw, &p->len)) return true;
    if (p->len >= 3 && !memcmp(p->raw, "\xef\xbb\xbf", 3)) {
        p->len -= 3;
        memmove(p->raw, p->raw + 3, p->len + 1);
    }
    return !source_parse_pattern_rules(p->raw, p->len, cfg.ignore_case ? SOURCE_RULE_IGNORE_CASE : 0,
                                       &p->rules, &p->count, NULL);
}

static bool tracked(const char *path, size_t n) {
    if (no_index) return false;
    size_t i = source_index_lower_bound(&idx, path, n);
    if (i < idx.count && eq(idx.entries[i].path, path)) return true;
    char dir[SOURCE_PATH_MAX + 1];
    memcpy(dir, path, n);
    dir[n] = '/';
    i = source_index_lower_bound(&idx, dir, n + 1);
    return i < idx.count && !strncmp(dir, idx.entries[i].path, n + 1);
}

static int ignored(const char *name, const char *prefix) {
    char path[SOURCE_PATH_MAX], folded[SOURCE_PATH_MAX];
    const char *rel = name;
    while (!strncmp(rel, "./", 2)) rel += 2;
    if (*rel == '/' && source_path_is_within(repo.top_level, rel)) {
        rel += strlen(repo.top_level);
        if (*rel == '/') rel++;
        prefix = "";
    }
    if (snprintf(path, sizeof(path), "%s%s", prefix, rel) >= SOURCE_PATH_MAX) return 128;
    size_t n = source_path_trim_len(path);
    bool dir = path[n] == '/';
    path[n] = 0;
    const layer *origin = NULL;
    const source_pattern_rule *match = NULL;
    if (!*name) return fatal("empty string is not a valid pathspec. please use . instead if you meant to match all paths");
    if (!n || eq(path, ".")) goto emit;
    if (!source_path_is_safe(path, n)) return fatal("invalid pathname");
    if (tracked(path, n)) goto emit;
    strcpy(folded, path);
    if (cfg.ignore_case) source_ascii_tolower_buf(folded, n);
    while (rules->base && (rules->base >= n || memcmp(path, rules->file, rules->base))) pop_layer();
    for (size_t base = 0;;) {
        char *slash = strchr(path + base, '/');
        size_t end = slash ? (size_t)(slash - path) : n;
        if (base > rules->base) {
            char file[SOURCE_PATH_MAX];
            if (snprintf(file, sizeof(file), "%.*s.gitignore", (int)base, path) >= SOURCE_PATH_MAX ||
                !load_layer(file, NULL, base)) return 128;
        }
        path[end] = folded[end] = 0;
        struct stat st;
        bool exists = !lstat(path, &st);
        if (slash && exists && S_ISLNK(st.st_mode)) return fatal("path is beyond a symbolic link");
        bool is_dir = slash || dir || (exists && S_ISDIR(st.st_mode));
        for (const layer *p = rules; p && !match; p = p->parent) {
            if (p->base > base) continue;
            match = source_pattern_last_rule(folded + p->base, is_dir, p->rules, p->count);
            if (match) origin = p;
        }
        if (!slash || (match && !match->negated)) break;
        path[end] = folded[end] = '/';
        match = NULL;
        base = end + 1;
    }
emit:;
    bool hit = match && (verbose || !match->negated);
    if (!quiet_ignore && (hit || nonmatch)) {
        char pattern[SOURCE_PATH_MAX] = "";
        if (match && verbose) {
            size_t pos = 0, len = 0;
            const uint8_t *line = NULL;
            for (unsigned i = 0; i < match->line; i++) source_next_line(origin->raw, origin->len, &pos, &line, &len);
            while (len && line[len - 1] == ' ' && (len == 1 || line[len - 2] != '\\')) len--;
            if (len >= sizeof(pattern)) return 128;
            memcpy(pattern, line, len);
        }
        if (json) {
            record();
            source_json_append_kv(&out, "{\"path\":", name);
            source_buf_appendf(&out, ",\"ignored\":%s", match && !match->negated ? "true" : "false");
            if (verbose && match) {
                source_json_append_kv(&out, ",\"source\":", origin->file);
                source_buf_appendf(&out, ",\"line\":%u", match->line);
                source_json_append_kv(&out, ",\"pattern\":", pattern);
            }
            source_buf_append_ch(&out, '}');
        } else {
            if (verbose) {
                char sep = nul ? 0 : ':';
                if (match) source_buf_appendf(&out, "%s%c%u%c%s", origin->file, sep, match->line, sep, pattern);
                else source_buf_appendf(&out, "%c%c", sep, sep);
                source_buf_append_ch(&out, nul ? 0 : '\t');
            }
            if (!source_append_path(&out, name, nul ? 0 : '\n', cfg.quote_path)) return 128;
        }
    }
    return !hit;
}

static bool unquote(char *line) {
    char *dst = line;
    for (char *p = line + 1; *p; p++) {
        if (*p == '"') {
            *dst = 0;
            return !p[1];
        }
        if (*p != '\\') *dst++ = *p;
        else if (*++p >= '0' && *p <= '3' && strspn(p, "01234567") >= 3) {
            *dst++ = (char)((p[0] - '0') * 64 + (p[1] - '0') * 8 + p[2] - '0');
            p += 2;
        } else {
            static const char escapes[] = "abtnvfr\\\"";
            const char *hit = strchr(escapes, *p);
            if (!*p || !hit) return false;
            *dst++ = "\a\b\t\n\v\f\r\\\""[hit - escapes];
        }
    }
    return false;
}

static int check_ignore(char **a) {
    bool input = false;
    while (*a && **a == '-') {
        const char *arg = *a++;
        if (eq(arg, "--")) break;
        if (eq(arg, "--stdin")) input = true;
        else if (eq(arg, "--no-index")) no_index = true;
        else if (eq(arg, "--json")) json = true;
        else if (eq(arg, "--quiet")) quiet_ignore = true;
        else if (eq(arg, "--verbose")) verbose = true;
        else if (eq(arg, "--non-matching")) nonmatch = true;
        else for (arg++; *arg; arg++) {
            if (*arg == 'q') quiet_ignore = true;
            else if (*arg == 'v') verbose = true;
            else if (*arg == 'n') nonmatch = true;
            else if (*arg == 'z') nul = true;
            else return -1;
        }
    }
    if (input && *a) return fatal("cannot specify pathnames with --stdin");
    if (!input && !*a) return fatal("no path specified");
    if (nul && !input) return fatal("-z only makes sense with --stdin");
    if (quiet_ignore && *a && a[1]) return fatal("--quiet is only valid with a single pathname");
    if (quiet_ignore && verbose) return fatal("cannot have both --quiet and --verbose");
    if (nonmatch && !verbose) return fatal("--non-matching is only valid with --verbose");
    if (repo.is_bare || (!no_index && !load_index())) return -1;
    char cwd[SOURCE_PATH_MAX + 1], file[SOURCE_PATH_MAX];
    if (!getcwd(cwd, SOURCE_PATH_MAX)) return -1;
    char *prefix = cwd + strlen(repo.top_level);
    if (*prefix) {
        prefix++;
        strcat(prefix, "/");
    }
    if (chdir(repo.top_level)) return -1;
    int rc = 128;
    const char *global = cfg.excludes_file;
    if (!*global && source_xdg_git_path("ignore", file, sizeof(file))) global = file;
    if ((*global && !load_layer(global, global, 0)) || source_path_join(file, sizeof(file), repo.common_dir, "info/exclude") ||
        !load_layer(file, ".git/info/exclude", 0) || !load_layer(".gitignore", NULL, 0)) goto done;
    rc = 1;
    char *line = NULL;
    size_t cap = 0;
    while (input || *a) {
        if (input) {
            ssize_t len = getdelim(&line, &cap, nul ? 0 : '\n', stdin);
            if (len < 0) break;
            if (!nul && line[len - 1] == '\n') line[--len] = 0;
            if (!nul && *line == '"' && !unquote(line)) {
                rc = fatal("line is badly quoted");
                break;
            }
        }
        int result = ignored(input ? line : *a++, prefix);
        if (result != 1) rc = result;
        if (rc == 128) break;
    }
    if (ferror(stdin)) rc = 128;
    free(line);
done:
    while (rules) pop_layer();
    return rc;
}

static int dispatch(char **args) {
    if (source_repo_env() || source_env_any("GIT_ATTR_SOURCE\0GIT_OBJECT_DIRECTORY\0GIT_ALTERNATE_OBJECT_DIRECTORIES\0GIT_CONFIG\0GIT_NAMESPACE\0")) return -1;
    int rc = source_repo_discover(NULL, &repo);
    if (rc && (rc != SOURCE_ERR_NOTFOUND || (command != HASH && command != CONFIG))) return -1;
    struct stat st;
    if (!rc && (stat(repo.git_dir, &st) || st.st_uid != geteuid() || stat(repo.common_dir, &st) || st.st_uid != geteuid())) return -1;
    if (command == CONFIG) return config(args);
    if (source_config_scan(repo.git_dir, repo.common_dir, &cfg, &extra, NULL, NULL, setting) ||
        cfg.has_reftable || cfg.has_include_if || extra.has_onbranch_include || unsupported) return -1;
    if ((command == HASH || command == WRITE || command == COMMIT) && *repo.git_dir &&
        (!source_joined_stat(repo.common_dir, "objects", &st, false) || !S_ISDIR(st.st_mode))) return -1;
    if (command == HASH) return hash_object(args);
    if (cfg.sparse_checkout || extra.has_worktree || cfg.has_promisor) return -1;
    if (command == IGNORE) return check_ignore(args);
    if (extra.shared_repository || (command != COMMIT && !load_index())) return -1;
    if (command == READ && (cfg.has_fsmonitor || cfg.has_config_hooks ||
        (source_joined_stat(*cfg.hooks_path ? cfg.hooks_path : repo.common_dir,
                            *cfg.hooks_path ? "post-index-change" : "hooks/post-index-change", &st, true) && (st.st_mode & 0111)))) return -1;
    char cwd[SOURCE_PATH_MAX];
    if (command == DIFF && !repo.is_bare && (!getcwd(cwd, sizeof(cwd)) || !eq(cwd, repo.top_level))) return -1;
    if (source_odb_open(&odb, repo.common_dir, cfg.hash_alg)) return -1;
    rc = command == WRITE ? write_tree(args) : command == COMMIT ? commit_tree(args) : tree_index(args);
    source_odb_close(&odb);
    return rc;
}

SOURCE_COLD int source_edit_plumbing(char **args) {
    command = source_word_index(*args++, "check-ignore\0config\0hash-object\0write-tree\0commit-tree\0read-tree\0diff-index\0");
    if (command < 0) return -1;
    int rc = dispatch(args);
    if (rc >= 0 && (rc < 128 || command == HASH)) {
        if (json) source_buf_append_str(&out, out.len ? "]\n" : "[]\n");
        if (out.len && source_write_all(STDOUT_FILENO, out.data, out.len)) rc = 128;
    }
    source_buf_free(&out);
    source_index_free(&idx);
    return rc;
}
