#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "show.h"
#include "config.h"
#include "refs.h"
#include "util.h"
#include "worktree.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { TYPE, EXISTS, SIZE, PRETTY, CHECK, BATCH, LIST, SHOW, MEDIUM, RAW, ONELINE, HASH, SUBJECT, HASH_SUBJECT };
enum { CURRENT = 16, LOCAL = CURRENT | 1, REMOTE = CURRENT | 2, ALL = LOCAL | REMOTE, TAG = CURRENT | 4 };

typedef struct {
    int mode;
    unsigned flags;
    const char *filter;
    source_buf out;
    char name[SOURCE_PATH_MAX];
    source_repo repo;
    source_odb db;
} reader;

enum { RECURSE = 1, DIRS = 2, TREES = 4, NAMES = 8, ZERO = 16 };

static const char kinds[][7] = {"", "commit", "tree", "blob", "tag"};

static SOURCE_COLD bool plain(const unsigned char *name) {
    const unsigned char *p = name;
    while ((unsigned)*p - 32 < 95 && *p != '"' && *p != '\\')
        p++;
    return !*p;
}

static void print_quoted(const unsigned char *name) {
    putchar('"');
    for (; *name; name++) {
        unsigned c = *name;
        if (c - 7 < 7)
            printf("\\%c", "abtnvfr"[c - 7]);
        else if (c - 32 >= 95)
            printf("\\%03o", c);
        else {
            if (c == '"' || c == '\\')
                putchar('\\');
            putchar((int)c);
        }
    }
    puts("\"");
}

static SOURCE_COLD bool tree(reader *r, const uint8_t *p, size_t len, source_oid *oid, const char **path, size_t base) {
    const uint8_t *end = p + len;
    while (p < end) {
        unsigned mode = 0;
        while (p < end && *p >= '0' && *p <= '7')
            mode = mode * 8 + *p++ - '0';
        if (!mode || p == end || *p++ != ' ')
            return false;
        const uint8_t *name = p;
        p = memchr(p, 0, (size_t)(end - p));
        if (!p || p == name || end - p <= oid->len)
            return false;
        size_t n = (size_t)(p - name);
        memcpy(oid->bytes, ++p, oid->len);
        p += oid->len;
        bool dir = mode == 040000;
        const char *rest = NULL;
        if (path) {
            if (strncmp(*path, (const char *)name, n) || ((*path)[n] && (!dir || (*path)[n] != '/')))
                continue;
            if ((*path)[n])
                rest = *path + n + 1;
            if (!r) {
                *path = rest ? rest : *path + n;
                return true;
            }
        }
        if (r->mode >= SHOW) {
            printf("%s%s\n", name, dir ? "/" : "");
            continue;
        }
        unsigned flags = r->flags;
        bool descend = dir && (rest || (flags & RECURSE));
        if (base + n >= sizeof(r->name))
            return false;
        memcpy(r->name + base, name, n + 1);
        bool show_trees = (flags & (TREES | RECURSE | DIRS)) >= (RECURSE | DIRS);
        if (dir ? (!descend || show_trees) : !(flags & DIRS)) {
            if (!(flags & NAMES)) {
                char hex[SOURCE_OID_MAX_HEXSZ + 1];
                source_oid_to_hex(oid, hex);
                if (source_buf_appendf(&r->out, "%06o %s %s\t", mode, dir ? "tree" : mode == 0160000 ? "commit" : "blob", hex))
                    return false;
            }
            if (!(flags & ZERO)) {
                if (!plain((const unsigned char *)r->name)) {
                    if (r->mode != PRETTY)
                        return false;
                    source_flush_buf_stdout(&r->out);
                    print_quoted(name);
                    continue;
                }
                r->name[base + n] = '\n';
            }
            if (source_buf_append(&r->out, r->name, base + n + 1))
                return false;
        }
        if (descend) {
            source_obj_type type;
            uint8_t *child;
            size_t size;
            r->name[base + n] = '/';
            if (source_odb_read(&r->db, oid, &type, &child, &size))
                return false;
            bool ok = type == SOURCE_OBJ_TREE && tree(r, child, size, oid, rest && *rest ? &rest : NULL, base + n + 1);
            free(child);
            if (!ok)
                return false;
        }
    }
    return r != NULL;
}

static bool resolve(reader *r, const char *rev, size_t n, source_oid *oid) {
    source_hash_alg alg = r->db.hash_alg;
    if (!source_oid_from_hex(rev, n, alg, oid))
        return true;
    char *name = r->name;
    if (n >= sizeof(r->name))
        return false;
    memcpy(name, rev, n);
    name[n] = 0;
    const char *git = r->repo.git_dir, *common = r->repo.common_dir;
    if (source_word_index(name, "HEAD\0@\0") >= 0)
        return !source_refs_read_head(git, common, alg, oid, NULL, 0);
    if (!source_refs_is_valid_branch_name(name))
        return false;
    const char *prefix = "refs/\0refs/tags/\0refs/heads/\0refs/remotes/\0";
    for (;;) {
        if (source_strip_key_prefix(name, "refs/") && !source_refs_resolve_ref(git, common, alg, name, oid))
            return true;
        if (!*prefix || snprintf(name, sizeof(r->name), "%s%.*s", prefix, (int)n, rev) >= SOURCE_PATH_MAX)
            break;
        prefix += strlen(prefix) + 1;
    }
    return false;
}

static int commit(int mode, const char *hex, char *data) {
    if (mode == HASH) {
        puts(hex);
        return 0;
    }
    char *body = strstr(data, "\n\n");
    if (!body)
        return -1;
    *body = 0;
    body += 2;
    if (mode == MEDIUM) {
        char *parent = strstr(data, "\nparent ");
        if (parent && strstr(parent + 1, "\nparent "))
            return -1;
        char *author = strstr(data, "\nauthor ");
        char *last = author ? strchr(author, '>') : NULL;
        long long stamp;
        int zone;
        if (!last || sscanf(last + 1, "%11lld %5d", &stamp, &zone) != 2 || zone < -2400 || zone > 2400)
            return -1;
        time_t local = (time_t)stamp + (zone / 100 * 60 + zone % 100) * 60;
        struct tm date;
        char buf[64];
        if (!gmtime_r(&local, &date) || !strftime(buf, sizeof(buf), "%a %b %d %T %Y", &date))
            return -1;
        last[1] = 0;
        printf("commit %s\nAuthor: %s\nDate:   %.8s%s %+05d\n\n", hex, author + 8, buf, buf + 8 + (buf[8] == '0'), zone);
    } else if (mode == RAW) {
        printf("commit %s\n%s\n\n", hex, data);
    } else if (mode != SUBJECT) {
        printf("%s ", hex);
    }
    bool compact = mode >= ONELINE;
    source_trim_ws_end(body);
    const char *prefix = compact ? "" : "    ";
    while (body && *body) {
        char *line = strsep(&body, "\n");
        source_trim_ws_end(line);
        if (compact && !*line)
            break;
        printf("%s%s", prefix, line);
        prefix = compact ? " " : "\n    ";
    }
    putchar('\n');
    return 0;
}

static SOURCE_COLD int object(reader *r, const char *rev) {
    int mode = r->mode;
    bool batch = mode == CHECK || mode == BATCH;
    source_odb *db = &r->db;
    source_oid oid;
    size_t n = strcspn(rev, ":^");
    const char *suffix = rev + n;
    bool peel_commit = source_strip_key_prefix(suffix, "^{commit}") != NULL;
    if (peel_commit)
        suffix += 9;
    bool peel_tree = source_strip_key_prefix(suffix, "^{tree}") != NULL;
    if (peel_tree)
        suffix += 7;
    const char *path = *suffix == ':' ? suffix + 1 : NULL;
    if (!batch && ((*suffix && !path) || !n || memchr(rev, '~', n)))
        return -1;
    bool found = resolve(r, rev, n, &oid);
    if (!found || (*suffix && !path))
        goto missing;
    bool need_tree = peel_tree || path || mode == LIST;
    if (path && source_strip_key_prefix(path, "./"))
        path += 2;
    source_obj_type type;
    uint8_t *data = NULL;
    size_t len = 0;
    int depth = 0;
    for (;;) {
        bool final = !need_tree && !peel_commit;
        if (final && (mode <= SIZE || mode == CHECK)) {
            if (source_odb_read_header(db, &oid, &type))
                goto absent;
            if (mode <= EXISTS)
                break;
            uint64_t size;
            if (type == SOURCE_OBJ_BLOB && !source_odb_blob_size(db, &oid, &size)) {
                len = (size_t)size;
                break;
            }
        }
        if (source_odb_read(db, &oid, &type, &data, &len))
            goto absent;
        if (final)
            break;
        const uint8_t *p = data;
        bool ok;
        if ((type == SOURCE_OBJ_TAG || type == SOURCE_OBJ_COMMIT) && ++depth <= 16) {
            if (type == SOURCE_OBJ_COMMIT) {
                if (!need_tree)
                    break;
                peel_commit = false;
            }
            ok = source_refs_take_oid(db, &p, &len, type == SOURCE_OBJ_TAG ? "object " : "tree ", &oid);
        } else if (type == SOURCE_OBJ_TREE && !peel_commit) {
            if (!path || !*path)
                break;
            ok = tree(NULL, p, len, &oid, &path, 0);
            need_tree = *path != 0 || mode == LIST;
        } else {
            if (mode != LIST && (peel_tree || peel_commit))
                fprintf(stderr, "error: %s: expected %s type, but the object dereferences to %s type\n",
                        rev, peel_commit ? "commit" : "tree", kinds[type]);
            ok = false;
        }
        free(data);
        data = NULL;
        if (!ok)
            goto missing;
    }
    char hex[SOURCE_OID_MAX_HEXSZ + 1];
    source_oid_to_hex(&oid, hex);
    int rc = 0;
    if (mode == TYPE)
        puts(kinds[type]);
    else if (mode == SIZE)
        printf("%zu\n", len);
    else if (batch) {
        printf("%s %s %zu\n", hex, kinds[type], len);
        if (mode == BATCH) {
            fwrite(data, 1, len, stdout);
            putchar('\n');
        }
    } else if (mode != EXISTS) {
        if (type == SOURCE_OBJ_TREE) {
            if (mode >= SHOW)
                printf("tree %s\n\n", rev);
            if (!tree(r, data, len, &oid, r->filter ? &r->filter : NULL, 0))
                rc = mode == LIST ? -1 : 128;
        } else if (mode == PRETTY || type == SOURCE_OBJ_BLOB) {
            fwrite(data, 1, len, stdout);
        } else {
            rc = type == SOURCE_OBJ_COMMIT && mode > SHOW ? commit(mode, hex, (char *)data) : -1;
        }
    }
    free(data);
    return rc;

absent:
    if (mode == EXISTS)
        return 1;
    if (mode == TYPE || mode == SIZE) {
        fputs("fatal: git cat-file: could not get object info\n", stderr);
        return 128;
    }
missing:
    if (mode == LIST)
        return -1;
    if (batch) {
        printf("%s missing\n", rev);
        return 0;
    }
    if (path && found)
        fprintf(stderr, "fatal: path '%s' does not exist in '%.*s'\n", suffix + 1, (int)(suffix - rev), rev);
    else if (path)
        fprintf(stderr, "fatal: invalid object name '%.*s'.\n", (int)(suffix - rev), rev);
    else if (mode >= SHOW)
        return -1;
    else
        fprintf(stderr, "fatal: Not a valid object name %s\n", rev);
    return 128;
}

static int options(reader *r, char **args, const char **rev) {
    if (**args == 'b' || **args == 't') {
        bool tag = **args == 't';
        if (!args[1])
            return tag ? TAG : LOCAL;
        int i = source_word_index(args[1], "-r\0--remotes\0-a\0--all\0--show-current\0-l\0--list\0");
        return args[2] || i < 0 || (i >= 5) != tag ? -1 : (int[]){REMOTE, REMOTE, ALL, ALL, CURRENT, TAG, TAG}[i];
    }
    if (**args == 'l') {
        while (*++args && **args == '-') {
            int bit = source_word_index(*args, "-r\0-d\0-t\0--name-only\0-z\0");
            if (bit < 0)
                return -1;
            r->flags |= 1u << bit;
        }
        if (!(*rev = *args))
            return -1;
        r->filter = args[1];
        if (r->filter && (args[2] || strchr("-:", *r->filter) || !source_path_is_safe(r->filter, source_path_trim_len(r->filter))))
            return -1;
        return LIST;
    }
    if (**args == 'c') {
        if (!args[1])
            return -1;
        int mode = source_word_index(args[1], "-t\0-e\0-s\0-p\0--batch-check\0--batch\0");
        *rev = args[2];
        if (*rev ? mode >= CHECK || args[3] || **rev == '-' : mode < CHECK)
            return -1;
        return mode;
    }
    bool quiet = false;
    int mode = MEDIUM;
    for (args++; *args; args++) {
        if (source_word_index(*args, "-s\0--no-patch\0") >= 0)
            quiet = true;
        else if (source_strip_key_prefix(*args, "--format=")) {
            int fmt = source_word_index(*args + 9, "medium\0raw\0oneline\0%H\0%s\0%H %s\0");
            if (fmt < 0)
                return -1;
            mode = MEDIUM + fmt;
        } else if (**args == '-' || *rev) {
            return -1;
        } else {
            *rev = *args;
        }
    }
    if (!quiet)
        return *rev && strchr(*rev, ':') ? SHOW : -1;
    if (!*rev)
        *rev = "HEAD";
    return mode;
}

typedef struct {
    char *name;
    bool loose;
} ref;

static int compare_refs(const void *a, const void *b) {
    return strcmp(((const ref *)a)->name, ((const ref *)b)->name);
}

static SOURCE_COLD bool scan(source_buf *refs, const char *common, const char *dir) {
    DIR *d = source_opendir_joined(common, dir, NULL, 0);
    if (!d)
        return errno == ENOENT;
    struct dirent *entry;
    bool ok = true;
    while (ok && (entry = readdir(d))) {
        const char *name = entry->d_name;
        if (*name == '.')
            continue;
        char *file = source_path_join_alloc(dir, name);
        if (!file) {
            ok = false;
            break;
        }
        if (entry->d_type == DT_DIR)
            ok = scan(refs, common, file);
        else if (source_refs_is_valid_branch_name(file)) {
            ok = !source_buf_append(refs, &(ref){file, true}, sizeof(ref));
            if (ok)
                continue;
        }
        free(file);
    }
    closedir(d);
    return ok;
}

static int list_refs(reader *r) {
    int mode = r->mode;
    const char *common = r->repo.common_dir;
    char head[SOURCE_PATH_MAX];
    bool attached = source_read_head_symref(r->repo.git_dir, head, sizeof(head), NULL, 0);
    if (mode == CURRENT) {
        if (attached)
            puts(head);
        return 0;
    }
    bool local = (mode & 1) != 0;
    if ((local && !attached) || isatty(STDOUT_FILENO))
        return -1;
    source_buf refs = {0}, checked = {0};
    bool ok = true;
    static const char prefixes[][14] = {"refs/heads/", "refs/remotes/", "refs/tags/"};
    char *packed = source_read_joined_trimmed_alloc(common, "packed-refs"), *p = packed;
    for (char *s = NULL; ok; ) {
        for (unsigned i = 0; i < 3; i++) {
            if (!((mode >> i) & 1))
                continue;
            if (!s)
                ok = ok && scan(&refs, common, prefixes[i]);
            else if (source_strip_key_prefix(s, prefixes[i]))
                ok = !source_buf_append(&refs, &(ref){s, false}, sizeof(ref));
        }
        do {
            char *line = strsep(&p, "\n");
            if (!line)
                goto collected;
            s = strchr(line, ' ');
        } while (!s);
        s++;
    }
collected:
    if (local) {
        char dir[SOURCE_PATH_MAX], wt[SOURCE_PATH_MAX];
        DIR *d = source_opendir_joined(common, "worktrees", dir, sizeof(dir));
        const char *admin = common;
        do {
            if (source_read_symref_joined(admin, "HEAD", r->name, sizeof(r->name)))
                ok = ok && !source_buf_appendf(&checked, "%s\n", r->name);
            admin = wt;
        } while (d && source_readdir_joined(d, dir, wt, sizeof(wt)));
        if (d)
            closedir(d);
    }
    ref *items = (ref *)refs.data;
    size_t count = refs.len / sizeof(ref);
    if (items)
        qsort(items, count, sizeof(ref), compare_refs);
    for (size_t i = 0; i < count; i++) {
        char *name = items[i].name;
        bool loose = items[i].loose;
        if (i + 1 < count && !strcmp(name, items[i + 1].name)) {
            if (loose)
                items[i + 1] = items[i];
            continue;
        }
        if (ok) {
            if (mode == TAG) {
                puts(name + 10);
            } else {
                bool peer = name[5] == 'r';
                char mark = !peer && !strcmp(name + 11, head) ? '*' :
                            source_lines_contain(checked.data, checked.len, name, strlen(name)) ? '+' : ' ';
                const char *target = loose && source_read_symref_joined(common, name, r->name, sizeof(r->name)) ?
                    source_strip_key_prefix(r->name, peer ? prefixes[1] : prefixes[0]) : NULL;
                printf("%c %s%s%s\n", mark, name + (peer ? mode == ALL ? 5 : 13 : 11), target ? " -> " : "", target ? target : "");
            }
        }
        if (loose)
            free(name);
    }
    free(packed);
    source_buf_free(&checked);
    source_buf_free(&refs);
    return ok ? 0 : -1;
}

SOURCE_COLD __attribute__((noinline)) int source_show_main(char **args) {
    const char *rev = NULL;
    reader r;
    r.flags = 0;
    r.filter = NULL;
    r.out = (source_buf){0};
    r.mode = options(&r, args, &rev);
    source_repo *repo = &r.repo;
    source_config cfg;
    if (r.mode < 0 || source_repo_env() || source_repo_discover(NULL, repo) ||
        source_config_load(repo->git_dir, repo->common_dir, NULL, NULL, &cfg, NULL) || cfg.has_reftable)
        return -1;
    if (r.mode >= CURRENT)
        return list_refs(&r);
    if ((r.mode == LIST && !repo->is_bare && (!getcwd(r.name, sizeof(r.name)) || strcmp(r.name, repo->top_level))) ||
        source_odb_open(&r.db, repo->common_dir, cfg.hash_alg))
        return -1;
    int rc = 0;
    if (rev) {
        rc = object(&r, rev);
    } else {
        char *line = NULL;
        size_t cap = 0;
        while (getline(&line, &cap, stdin) >= 0) {
            line[strcspn(line, "\r\n")] = 0;
            if (object(&r, line) || fflush(stdout)) {
                rc = 128;
                break;
            }
        }
        free(line);
        if (ferror(stdin))
            rc = 128;
    }
    source_odb_close(&r.db);
    if (rc)
        r.out.len = 0;
    source_flush_buf_stdout(&r.out);
    return ferror(stdout) || fflush(stdout) ? 128 : rc;
}
