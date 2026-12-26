#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "show.h"
#include "refs.h"
#include "util.h"
#include "worktree.h"
#include <fnmatch.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool source_net_repo_format(const source_repo *r, source_hash_alg *alg_out);
bool source_list_refs(const source_repo *r, source_hash_alg format, bool reverse,
                      bool (*visit)(void *, const char *, const source_oid *), void *ctx);

typedef struct {
    char **filters, *format;
    int limit, need;
    source_buf out;
    char head[SOURCE_PATH_MAX];
    char name[SOURCE_PATH_MAX];
    source_repo repo;
    source_odb db;
} reader;

static const char kinds[][7] = {"", "commit", "tree", "blob", "tag"};
static const char prefixes[][14] = {"refs/heads/", "refs/remotes/", "refs/tags/", "refs/"};

static SOURCE_COLD bool number(const char *s, int *out) {
    char *end;
    long n = strtol(s, &end, 10);
    *out = (int)n;
    return end != s && !*end && *out == n;
}

static SOURCE_COLD int short_ref(reader *r, const char *name) {
    const char *s = name;
    for (unsigned i = 0; i < 4; i++) {
        const char *shorter = source_strip_key_prefix(name, prefixes[i]);
        if (!shorter)
            continue;
        const char *tail = strrchr(shorter, '/');
        if (i == 1 && tail && !strcmp(tail, "/HEAD"))
            return source_buf_append(&r->out, shorter, (size_t)(tail - shorter));
        s = i < 3 && source_refs_is_ambiguous_name(r->repo.git_dir, r->repo.common_dir, r->db.hash_alg, shorter) ?
            name + 5 : shorter;
        break;
    }
    return source_buf_append_str(&r->out, s);
}

enum { REF_NAME, REF_SHORT, SYM_NAME, SYM_SHORT, HEAD_MARK, OBJ_NAME, OBJ_TYPE, OBJ_SIZE, PARENTS, CONTENTS };

static SOURCE_COLD bool format_ref(reader *r, const char *name, const source_oid *oid) {
    source_buf *out = &r->out;
    char hex[SOURCE_OID_MAX_HEXSZ + 1];
    source_obj_type type = 0;
    size_t size = 0;
    uint8_t *raw = NULL;
    char *body = "";
    bool ok = false;
    if (oid)
        source_oid_to_hex(oid, hex);
    for (char *p = r->format; *p; ) {
        char c = *p++;
        if (c != '%' || *p != '(') {
            if (c == '%') {
                if (*p == '%')
                    p++;
                else if (p[0] && p[1]) {
                    char pair[3] = {p[0], p[1], 0};
                    if (strspn(pair, "0123456789abcdefABCDEF") == 2) {
                        c = (char)strtol(pair, NULL, 16);
                        p += 2;
                    }
                }
            }
            if (oid && source_buf_append_ch(out, c))
                goto done;
            continue;
        }
        char *atom = ++p;
        p = strchr(p, ')');
        if (!p)
            goto done;
        *p = 0;
        int id = source_word_index(atom, "refname\0refname:short\0symref\0symref:short\0HEAD\0objectname\0"
                                         "objecttype\0objectsize\0parent\0contents\0subject\0contents:subject\0");
        int strip = 0;
        if (id < 0) {
            const char *n = source_strip_key_prefix(atom, "refname:strip=");
            if (!n)
                n = source_strip_key_prefix(atom, "refname:lstrip=");
            if (n && number(n, &strip))
                id = REF_NAME;
        }
        *p++ = ')';
        if (id < 0)
            goto done;
        if (!oid) {
            if (id > r->need)
                r->need = id;
            continue;
        }
        if (id >= OBJ_TYPE && !type) {
            if (r->need == OBJ_TYPE ? source_odb_read_header(&r->db, oid, &type) :
                                      source_odb_read(&r->db, oid, &type, &raw, &size))
                goto done;
            if (raw && (type == SOURCE_OBJ_COMMIT || type == SOURCE_OBJ_TAG)) {
                body = strstr((char *)raw, "\n\n");
                if (!body)
                    goto done;
                *body++ = 0;
                body += strspn(body, "\n");
            }
        }
        const char *s = name;
        if (id < HEAD_MARK) {
            if (id >= SYM_NAME) {
                if (!source_read_symref_joined(r->repo.common_dir, name, r->name, sizeof(r->name)))
                    continue;
                s = r->name;
            }
            if (id == REF_SHORT || id == SYM_SHORT) {
                if (short_ref(r, s))
                    goto done;
                continue;
            }
            if (strip < 0) {
                strip++;
                for (const char *q = s; *q; q++)
                    strip += *q == '/';
            }
            while (strip-- > 0 && *s) {
                s += strcspn(s, "/");
                s += *s != 0;
            }
        } else if (id == HEAD_MARK) {
            s = !strcmp(r->head, name) ? "*" : " ";
        } else if (id == OBJ_NAME) {
            s = hex;
        } else if (id == OBJ_TYPE) {
            s = kinds[type];
        } else if (id == OBJ_SIZE) {
            if (source_buf_appendf(out, "%zu", size))
                goto done;
            continue;
        } else if (id == PARENTS) {
            if (type == SOURCE_OBJ_COMMIT) {
                const char *q = (char *)raw, *sep = "";
                while ((q = strstr(q, "\nparent "))) {
                    q += 8;
                    if (source_buf_appendf(out, "%s%.*s", sep, oid->len * 2, q))
                        goto done;
                    sep = " ";
                }
            }
            continue;
        } else if (id == CONTENTS) {
            s = body;
        } else {
            for (s = body; *s; s++) {
                if (*s == '\n' && (!s[1] || s[1] == '\n'))
                    break;
                if (source_buf_append_ch(out, *s == '\n' ? ' ' : *s))
                    goto done;
            }
            continue;
        }
        if (source_buf_append_str(out, s))
            goto done;
    }
    ok = !oid || !source_buf_append_ch(out, '\n');
done:
    free(raw);
    return ok;
}

static SOURCE_COLD bool matches(char **patterns, const char *name) {
    if (!*patterns)
        return true;
    for (; *patterns; patterns++) {
        const char *s = *patterns;
        const char *tail = *s ? source_strip_key_prefix(name, s) : NULL;
        if ((tail && (!*tail || *tail == '/' || tail[-1] == '/')) ||
            !fnmatch(s, name, !strstr(s, "**") ? FNM_PATHNAME : 0))
            return true;
    }
    return false;
}

static bool format_each(void *ctx, const char *name, const source_oid *packed) {
    reader *r = ctx;
    if (!r->limit || !matches(r->filters, name)) return true;
    source_oid oid;
    if (!packed) {
        int rc = source_refs_resolve_ref(r->repo.git_dir, r->repo.common_dir, r->db.hash_alg, name, &oid);
        if (rc) return rc == SOURCE_ERR_NOTFOUND;
        packed = &oid;
    }
    if (r->limit > 0) r->limit--;
    return format_ref(r, name, packed);
}

SOURCE_COLD __attribute__((noinline)) int source_refs_list_main(char **args) {
    reader r = {0};
    bool reverse = false;
    char format[] = "%(objectname) %(objecttype)\t%(refname)";
    r.format = format;
    while (*++args && **args == '-') {
        char *s = *args;
        if (!strncmp(s, "--format=", 9))
            r.format = s + 9;
        else if (!strncmp(s, "--count=", 8)) {
            if (!number(s + 8, &r.limit) || r.limit < 0)
                return -1;
        } else {
            int sort = source_word_index(s, "--sort=refname\0--sort=-refname\0--\0");
            if (sort < 0)
                return -1;
            if (sort == 2) {
                args++;
                goto filters;
            }
            reverse = sort != 0;
        }
    }
    for (char **p = args; *p; p++)
        if (**p == '-') return -1;
filters:
    r.filters = args;
    source_repo *repo = &r.repo;
    source_hash_alg alg = SOURCE_HASH_SHA1;
    if (!format_ref(&r, NULL, NULL) || source_repo_env() ||
        source_repo_discover(NULL, repo) || !source_net_repo_format(repo, &alg))
        return -1;
    r.db.hash_alg = alg;
    bool objects = r.need >= OBJ_TYPE;
    if (objects && source_odb_open(&r.db, repo->common_dir, alg))
        return -1;

    if (!source_read_head_symref(repo->git_dir, r.name, sizeof(r.name), r.head, sizeof(r.head)))
        *r.head = 0;
    if (!r.limit) r.limit = -1;
    bool ok = source_list_refs(repo, alg, reverse, format_each, &r);
    if (objects)
        source_odb_close(&r.db);
    if (ok) source_flush_buf_stdout(&r.out);
    else source_buf_free(&r.out);
    return ferror(stdout) || fflush(stdout) ? 128 : ok ? 0 : -1;
}
