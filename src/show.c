#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "show.h"
#include "config.h"
#include "inflate.h"
#include "refs.h"
#include "util.h"
#include "worktree.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { TYPE, EXISTS, SIZE, PRETTY, CHECK, BATCH, SHOW, MEDIUM, RAW, ONELINE, HASH, SUBJECT, HASH_SUBJECT };

typedef struct {
    source_repo repo;
    source_odb db;
    int mode;
} reader;

static const char kinds[][7] = {"", "commit", "tree", "blob", "tag"};

static void print_name(const unsigned char *name) {
    const unsigned char *p = name;
    while (*p >= 32 && *p < 127 && *p != '"' && *p != '\\')
        p++;
    if (!*p) {
        puts((const char *)name);
        return;
    }
    putchar('"');
    for (; *name; name++) {
        int c = *name;
        if (c >= 7 && c <= 13)
            printf("\\%c", "abtnvfr"[c - 7]);
        else if (c < 32 || c >= 127)
            printf("\\%03o", (unsigned)c);
        else {
            if (c == '"' || c == '\\')
                putchar('\\');
            putchar(c);
        }
    }
    puts("\"");
}

static bool tree(const uint8_t *p, size_t len, source_oid *oid, const char **path, bool show) {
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
        if (path) {
            if (strncmp(*path, (const char *)name, n) || ((*path)[n] && (!dir || (*path)[n] != '/')))
                continue;
            *path += n + ((*path)[n] == '/');
            return true;
        }
        if (show) {
            printf("%s%s\n", name, dir ? "/" : "");
        } else {
            char hex[SOURCE_OID_MAX_HEXSZ + 1];
            source_oid_to_hex(oid, hex);
            printf("%06o %s %s\t", mode, dir ? "tree" : mode == 0160000 ? "commit" : "blob", hex);
            print_name(name);
        }
    }
    return !path;
}

static bool resolve(reader *r, const char *rev, size_t n, source_oid *oid) {
    source_hash_alg alg = r->db.hash_alg;
    if (!source_oid_from_hex(rev, n, alg, oid))
        return true;
    char name[SOURCE_PATH_MAX];
    if (!n || n >= sizeof(name))
        return false;
    memcpy(name, rev, n);
    name[n] = 0;
    const char *git = r->repo.git_dir, *common = r->repo.common_dir;
    if (source_word_index(name, "HEAD\0@\0") >= 0)
        return !source_refs_read_head(git, common, alg, oid, NULL, 0);
    if (!source_refs_is_valid_branch_name(name))
        return false;
    if (!strncmp(name, "refs/", 5) && !source_refs_resolve_ref(git, common, alg, name, oid))
        return true;
    for (const char *prefix = "refs/\0refs/tags/\0refs/heads/\0refs/remotes/\0"; *prefix; prefix += strlen(prefix) + 1) {
        char ref[SOURCE_PATH_MAX];
        if (!source_path_join(ref, sizeof(ref), prefix, name) && !source_refs_resolve_ref(git, common, alg, ref, oid))
            return true;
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

static bool loose_check(source_odb *db, const source_oid *oid) {
    char hex[SOURCE_OID_MAX_HEXSZ + 1], file[SOURCE_PATH_MAX];
    source_oid_to_hex(oid, hex);
    if (snprintf(file, sizeof(file), "%s/%.2s/%s", db->objects_dir, hex, hex + 2) >= SOURCE_PATH_MAX)
        return false;
    uint8_t input[512], header[32];
    ssize_t n = source_read_prefix(file, input, sizeof(input));
    size_t len;
    if (n <= 0 || source_zlib_inflate_prefix(input, (size_t)n, header, sizeof(header), &len) ||
        !memchr(header, 0, len))
        return false;
    char *size = (char *)header;
    const char *type = strsep(&size, " ");
    if (!size || !*size || size[strspn(size, "0123456789")] || source_word_index(type, "commit\0tree\0blob\0tag\0") < 0)
        return false;
    printf("%s %s %s\n", hex, type, size);
    return true;
}

static int object(reader *r, const char *rev) {
    int mode = r->mode;
    bool batch = mode == CHECK || mode == BATCH;
    source_odb *db = &r->db;
    source_oid oid;
    size_t n = strcspn(rev, ":^");
    const char *suffix = rev + n;
    bool peel_commit = !strncmp(suffix, "^{commit}", 9);
    if (peel_commit)
        suffix += 9;
    bool peel_tree = !strncmp(suffix, "^{tree}", 7);
    if (peel_tree)
        suffix += 7;
    const char *path = *suffix == ':' ? suffix + 1 : NULL;
    if (!batch && ((*suffix && !path) || !n || memchr(rev, '~', n)))
        return -1;
    bool found = resolve(r, rev, n, &oid);
    if (!found || (*suffix && !path))
        goto missing;
    bool need_tree = peel_tree || path;
    if (path && !strncmp(path, "./", 2))
        path += 2;
    source_obj_type type;
    uint8_t *data = NULL;
    size_t len = 0;
    int depth = 0;
    for (;;) {
        bool final = !need_tree && !peel_commit;
        if (final && mode == CHECK && !db->pack_count && loose_check(db, &oid))
            return 0;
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
        if (type == SOURCE_OBJ_TAG && ++depth <= 16) {
            ok = source_refs_take_oid(db, &p, &len, "object ", &oid);
        } else if (type == SOURCE_OBJ_COMMIT && ++depth <= 16) {
            if (!need_tree)
                break;
            peel_commit = false;
            ok = source_refs_take_oid(db, &p, &len, "tree ", &oid);
        } else if (type == SOURCE_OBJ_TREE && !peel_commit) {
            if (!path || !*path)
                break;
            ok = tree(p, len, &oid, &path, false);
            need_tree = *path != 0;
        } else {
            if (peel_tree || peel_commit)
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
            if (!tree(data, len, &oid, NULL, mode >= SHOW))
                rc = 128;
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

static int options(char **args, const char **rev) {
    if (!strcmp(*args, "cat-file")) {
        if (!args[1])
            return -1;
        int mode = source_word_index(args[1], "-t\0-e\0-s\0-p\0--batch-check\0--batch\0");
        *rev = args[2];
        if (*rev ? mode >= CHECK || args[3] || **rev == '-' : mode < CHECK)
            return -1;
        return mode;
    }
    if (strcmp(*args, "show"))
        return -1;
    bool quiet = false;
    int mode = MEDIUM;
    for (args++; *args; args++) {
        if (source_word_index(*args, "-s\0--no-patch\0") >= 0)
            quiet = true;
        else if (!strncmp(*args, "--format=", 9)) {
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

int source_show_main(char **args) {
    const char *rev = NULL;
    reader r;
    r.mode = options(args, &rev);
    source_repo *repo = &r.repo;
    source_config cfg;
    if (r.mode < 0 || source_repo_env() || source_repo_discover(NULL, repo) ||
        source_config_load(repo->git_dir, repo->common_dir, NULL, NULL, &cfg, NULL) || cfg.has_reftable ||
        source_odb_prepare(&r.db, repo->common_dir, cfg.hash_alg))
        return -1;
    int rc = 0;
    struct stat st;
    if ((getenv("GIT_ALTERNATE_OBJECT_DIRECTORIES") || source_joined_stat(r.db.objects_dir, "info/alternates", &st, true)) &&
        source_odb_index(&r.db)) {
        rc = -1;
    } else if (rev) {
        rc = object(&r, rev);
    } else {
        char *line = NULL;
        size_t cap = 0;
        ssize_t len;
        while ((len = getline(&line, &cap, stdin)) >= 0) {
            if (len && line[len - 1] == '\n') {
                line[--len] = 0;
                if (len && line[len - 1] == '\r')
                    line[len - 1] = 0;
            }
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
    return ferror(stdout) || fflush(stdout) ? 128 : rc;
}
