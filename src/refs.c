#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "refs.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

SOURCE_COLD bool source_refs_per_worktree(const char *ref) {
    if (strncmp(ref, "refs/", 5)) return *ref && !ref[strspn(ref, "ABCDEFGHIJKLMNOPQRSTUVWXYZ_")];
    ref += 5;
    return !strncmp(ref, "bisect/", 7) || !strncmp(ref, "worktree/", 9) || !strncmp(ref, "rewritten/", 10);
}

static SOURCE_COLD int resolve_ref_depth(
    const char *git_dir,
    const char *common_dir,
    source_hash_alg alg,
    const char *refname,
    source_oid *oid_out,
    char *symref_out,
    size_t symref_sz,
    bool holder
) {
    if (symref_out && symref_sz) *symref_out = 0;
    char *owned = NULL;
    const char *ref = refname;
    int rc = SOURCE_ERR_FORMAT;
    for (int depth = 0; depth <= 16; depth++) {
        bool per_wt = source_refs_per_worktree(ref);
        char *raw = source_read_ref_alloc(per_wt ? git_dir : common_dir, ref);
        if (raw != NULL) {
            const char *target = source_strip_key_prefix(raw, "ref:");
            if (target != NULL) {
                if (!*target || (holder && strlen(target) >= symref_sz)) {
                    free(raw);
                    break;
                }
                if ((holder || depth == 0) && symref_out != NULL) {
                    source_copy_cstr(symref_out, symref_sz, target);
                }
                free(owned);
                owned = raw;
                ref = target;
                continue;
            }
            size_t len = !strcmp(ref, "FETCH_HEAD") ? strcspn(raw, " \t\n") : strlen(raw);
            if (holder) alg = len == 64 ? SOURCE_HASH_SHA256 : SOURCE_HASH_SHA1;
            rc = source_oid_from_hex(raw, len, alg, oid_out);
            free(raw);
            break;
        }
        int err = errno;
        if (holder) {
            rc = err == ENOENT && (!per_wt || !depth) ? SOURCE_OK : SOURCE_ERR_IO;
        } else if (err != ENOENT && err != ENOTDIR && err != EISDIR) {
            rc = err == ENOMEM ? SOURCE_ERR_NOMEM : SOURCE_ERR_IO;
        } else if (per_wt) {
            rc = SOURCE_ERR_NOTFOUND;
        } else {
            rc = source_scan_packed_refs(common_dir, ref, 0, (int)alg, oid_out);
            if (rc != SOURCE_OK && rc != SOURCE_ERR_FORMAT && rc != SOURCE_ERR_NOMEM) {
                rc = SOURCE_ERR_NOTFOUND;
            }
        }
        break;
    }
    free(owned);
    return rc;
}

SOURCE_COLD int source_refs_read_head(const char *git_dir, const char *common_dir, source_hash_alg alg, source_oid *oid_out, char *symref_out, size_t symref_sz) {
    return resolve_ref_depth(git_dir, common_dir, alg, "HEAD", oid_out, symref_out, symref_sz, false);
}

SOURCE_COLD int source_refs_resolve_ref(const char *git_dir, const char *common_dir, source_hash_alg alg, const char *refname, source_oid *oid_out) {
    return resolve_ref_depth(git_dir, common_dir, alg, refname, oid_out, NULL, 0, false);
}

SOURCE_COLD bool source_refs_take_oid(source_odb *odb, const uint8_t **data, size_t *len, const char *key, source_oid *oid) {
    size_t prefix = strlen(key), hex = source_oid_hexsz(odb->hash_alg), n = prefix + hex;
    if (*len <= n || (*data)[n] != '\n' || memcmp(*data, key, prefix) ||
        source_oid_from_hex((const char *)*data + prefix, hex, odb->hash_alg, oid))
        return false;
    *data += n + 1;
    *len -= n + 1;
    return true;
}

static SOURCE_COLD int peel_to_commit(
    source_odb *odb,
    const source_oid *start_oid,
    source_oid *commit_oid_out,
    source_oid *tree_oid_out,
    source_oid *first_parent_out,
    bool *has_parent_out,
    unsigned limit
) {
    source_oid target;
    for (unsigned depth = 0; depth < limit; depth++) {
        source_obj_type type;
        uint8_t *raw;
        size_t len;
        int rc = source_odb_read(odb, start_oid, &type, &raw, &len);
        if (rc) return rc;
        const uint8_t *p = raw;
        bool tag = type == SOURCE_OBJ_TAG;
        bool ok = tag ? source_refs_take_oid(odb, &p, &len, "object ", &target)
                      : type == SOURCE_OBJ_COMMIT && source_refs_take_oid(odb, &p, &len, "tree ", tree_oid_out);
        bool parent = ok && !tag && len >= 7 && !memcmp(p, "parent ", 7);
        if (parent) ok = source_refs_take_oid(odb, &p, &len, "parent ", first_parent_out);
        free(raw);
        if (!ok) return SOURCE_ERR_FORMAT;
        if (tag) {
            start_oid = &target;
            continue;
        }
        if (has_parent_out) *has_parent_out = parent;
        if (commit_oid_out) *commit_oid_out = *start_oid;
        return SOURCE_OK;
    }
    return SOURCE_ERR_FORMAT;
}

SOURCE_COLD int source_refs_peel_tip(source_odb *odb, source_oid *oid) {
    return peel_to_commit(odb, oid, oid, NULL, NULL, NULL, 2);
}

SOURCE_COLD int source_refs_commit_tree(source_odb *odb, const source_oid *commit_oid, source_oid *tree_oid_out, source_oid *first_parent_out, bool *has_parent_out) {
    return peel_to_commit(odb, commit_oid, NULL, tree_oid_out, first_parent_out, has_parent_out, 16);
}

static SOURCE_COLD int scan_ref_cands(
    const char *git_dir,
    const char *common_dir,
    source_hash_alg alg,
    const char *name,
    source_oid *oid_out,
    char *branch_out,
    size_t branch_sz,
    bool check_ambig
) {
    static const char *const prefixes[6] = {
        "", "refs/", "refs/tags/", "refs/heads/", "refs/remotes/", "refs/remotes/"
    };
    if (!check_ambig) {
        if (source_word_index(name, "HEAD\0@\0") >= 0) {
            return source_refs_read_head(git_dir, common_dir, alg, oid_out, NULL, 0);
        }
        if (source_oid_from_hex(name, strlen(name), alg, oid_out) == SOURCE_OK) {
            return SOURCE_OK;
        }
    }
    char *cand = malloc(SOURCE_PATH_MAX * (branch_out ? 2u : 1u));
    if (!cand) return SOURCE_ERR_NOMEM;
    char *sym = branch_out ? cand + SOURCE_PATH_MAX : NULL;
    int rc = SOURCE_ERR_NOTFOUND;
    for (int i = 0; i < 6; i++) {
        int n = snprintf(cand, SOURCE_PATH_MAX, "%s%s%s", prefixes[i], name, i == 5 ? "/HEAD" : "");
        if (n <= 0 || (size_t)n >= SOURCE_PATH_MAX) {
            rc = SOURCE_ERR_IO;
            break;
        }
        int status = resolve_ref_depth(git_dir, common_dir, alg, cand, oid_out, sym, SOURCE_PATH_MAX, false);
        if (status == SOURCE_ERR_NOMEM || status == SOURCE_ERR_IO) {
            rc = status;
            break;
        }
        if (status) continue;
        if (check_ambig) {
            check_ambig = false;
            continue;
        }
        if (branch_out && !strncmp(cand, "refs/", 5) && strncmp(cand, "refs/tags/", 10)) {
            bool remote = !strncmp(cand, "refs/remotes/", 13) && !strncmp(sym, "refs/remotes/", 13);
            source_copy_cstr(branch_out, branch_sz, remote ? sym : cand);
        }
        rc = SOURCE_OK;
        break;
    }
    free(cand);
    return rc;
}

SOURCE_COLD int source_refs_is_ambiguous_name(const char *git_dir, const char *common_dir, source_hash_alg alg, const char *name) {
    int rc = scan_ref_cands(git_dir, common_dir, alg, name, NULL, NULL, 0, true);
    if (rc == SOURCE_ERR_NOTFOUND) {
        return 0;
    }
    return rc == SOURCE_ERR_IO ? -1 : 1;
}

SOURCE_COLD int source_refs_resolve_commitish(
    const char *git_dir,
    const char *common_dir,
    const char *worktree_dir,
    source_odb *odb,
    const char *spec,
    source_oid *commit_oid_out,
    source_oid *tree_oid_out,
    char *resolved_branch_out,
    size_t resolved_branch_sz
) {
    if (resolved_branch_out != NULL && resolved_branch_sz > 0) {
        resolved_branch_out[0] = '\0';
    }
    const char *tilde = strchr(spec, '~');
    source_oid base_oid;
    if (strchr(spec, '^') == NULL) {
        unsigned long steps = 0;
        char *owned_base = NULL;
        const char *cand_name = NULL;
        if (tilde != NULL) {
            struct stat sh_st;
            size_t base_len = (size_t)(tilde - spec);
            if (!(source_joined_stat(common_dir, "shallow", &sh_st, true) && sh_st.st_size > 0) &&
                base_len > 0 && base_len < SOURCE_PATH_MAX) {
                const char *q = tilde + 1;
                steps = *q == '\0' ? 1 : 0;
                while (*q >= '0' && *q <= '9' && (steps = steps * 10u + (unsigned long)(*q - '0')) <= 100000) {
                    q++;
                }
                if (*q == '\0') {
                    owned_base = source_strdup_n(spec, base_len);
                    cand_name = owned_base;
                }
            }
        } else if (strchr(spec, ':') == NULL && strstr(spec, "@{") == NULL &&
                   strstr(spec, "..") == NULL && !(spec[0] == '@' && spec[1] == '\0')) {
            cand_name = spec;
        }
        int s_rc = cand_name != NULL
            ? scan_ref_cands(git_dir, common_dir, odb->hash_alg, cand_name, &base_oid,
                             tilde == NULL ? resolved_branch_out : NULL, resolved_branch_sz, false)
            : SOURCE_ERR_NOTFOUND;
        free(owned_base);
        if (s_rc == SOURCE_OK) {
            bool has_parent;
            while (!peel_to_commit(odb, &base_oid, steps ? NULL : commit_oid_out, tree_oid_out,
                                   steps ? &base_oid : NULL, &has_parent, 16)) {
                if (!steps) return SOURCE_OK;
                if (!has_parent) return SOURCE_ERR_NOTFOUND;
                steps--;
            }
        }
    }

    if (!worktree_dir) return SOURCE_ERR_NOTFOUND;
    source_buf qbuf = {0}, out = {0};
    int prc = SOURCE_ERR_NOTFOUND;
    if (*spec == ':' || !source_buf_appendf(&qbuf, "%s^{commit}", spec)) {
        const char *argv[] = {"rev-parse", "--verify", "--quiet", qbuf.data ? qbuf.data : spec, NULL};
        if (source_run_git_trimmed(worktree_dir, argv, false, &out))
            prc = source_oid_from_hex(out.data, out.len, odb->hash_alg, &base_oid);
    }
    source_buf_free(&out);
    source_buf_free(&qbuf);
    if (prc != SOURCE_OK) {
        return SOURCE_ERR_NOTFOUND;
    }
    return peel_to_commit(odb, &base_oid, commit_oid_out, tree_oid_out, NULL, NULL, 16);
}

SOURCE_COLD bool source_refs_is_valid_branch_name(const char *branch) {
    if (!branch || *branch == '-' || source_word_index(branch, "HEAD\0@\0") >= 0) return false;
    const char *start = branch;
    for (const char *p = branch;; p++) {
        unsigned char ch = (unsigned char)*p;
        if (!ch || ch == '/') {
            if (start == p || *start == '.' || (p - start >= 5 && !memcmp(p - 5, ".lock", 5))) return false;
            if (!ch) return p[-1] != '.';
            start = p + 1;
        } else if (ch <= ' ' || ch == 127 || strchr("~^:?*[\\", ch) ||
                   (ch == '.' && p[1] == '.') || (ch == '@' && p[1] == '{')) {
            return false;
        }
    }
}

SOURCE_COLD bool source_refs_has_df_conflict(const char *common_dir, const char *full_ref) {
    char *path = source_path_join_alloc(common_dir, full_ref);
    if (path) {
        struct stat st;
        bool conflict = !lstat(path, &st) && S_ISDIR(st.st_mode);
        char *p = path + source_path_trim_len(common_dir);
        if (*p == '/') p++;
        while (!conflict && (p = strchr(p, '/'))) {
            *p = 0;
            conflict = !lstat(path, &st) && !S_ISDIR(st.st_mode);
            *p++ = '/';
        }
        free(path);
        if (conflict) return true;
    }
    return !source_scan_packed_refs(common_dir, full_ref, 1, 0, NULL);
}

static SOURCE_COLD const char *branch_ref(source_buf *buf, const char *name) {
    if (!strncmp(name, "refs/heads/", 11)) return name;
    return source_buf_appendf(buf, "refs/heads/%s", name) ? NULL : buf->data;
}

SOURCE_COLD bool source_refs_branch_exists(const char *common_dir, const char *branch) {
    source_buf b = {0};
    const char *ref = branch_ref(&b, branch);
    if (!ref) ref = branch;
    struct stat st;
    bool ok = (source_joined_stat(common_dir, ref, &st, false) && !S_ISDIR(st.st_mode)) ||
              source_scan_packed_refs(common_dir, ref, 0, 0, NULL) == SOURCE_OK;
    source_buf_free(&b);
    return ok;
}

static SOURCE_COLD bool same_ref(const char *dir, const char *held, const char *requested) {
    if (strcmp(held, requested) == 0) {
        return true;
    }
    if (source_str_eq_ci(held, requested)) {
        if (!source_refs_branch_exists(dir, requested)) {
            held = "HEAD";
            requested = "head";
        }
    } else {
        const unsigned char *p = (const unsigned char *)requested;
        while (*p && *p < 128) p++;
        if (!*p) return false;
    }
    struct stat a, b;
    return source_joined_stat(dir, requested, &a, false) &&
           source_joined_stat(dir, held, &b, false) &&
           a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

static SOURCE_COLD int admin_read_status(void) {
    return errno == 0 || errno == ENOENT || errno == ENOTDIR ? SOURCE_OK : SOURCE_ERR_IO;
}

static SOURCE_COLD int check_gitdir_ref(const char *common_dir, const char *wt_gitdir, const char *full_ref, char *cur) {
    int rc = resolve_ref_depth(wt_gitdir, common_dir, 0, "HEAD", NULL, cur, SOURCE_PATH_MAX, true);
    if (rc != SOURCE_OK) return rc;
    if (same_ref(common_dir, cur, full_ref)) return SOURCE_ERR_EXISTS;
    static const char states[] = "rebase-merge/head-name\0rebase-apply/head-name\0BISECT_START\0";
    for (const char *name = states; *name; name += strlen(name) + 1) {
        char *buf = source_read_joined_trimmed_alloc(wt_gitdir, name);
        if (!buf) {
            if (errno == ENOMEM) return SOURCE_ERR_EXISTS;
            continue;
        }
        source_buf branch = {0};
        bool bisect = !strcmp(name, "BISECT_START");
        const char *ref = bisect && *buf ? branch_ref(&branch, buf) : buf;
        bool held = (!bisect || *buf) && (!ref || same_ref(common_dir, ref, full_ref));
        source_buf_free(&branch);
        free(buf);
        if (held) return SOURCE_ERR_EXISTS;
    }
    uint8_t *raw;
    size_t len;
    rc = source_read_joined_file(wt_gitdir, "rebase-merge/update-refs", &raw, &len);
    if (rc) return rc == SOURCE_ERR_NOMEM ? rc : SOURCE_OK;
    size_t pos = 0, n;
    const uint8_t *line;
    while (source_next_line(raw, len, &pos, &line, &n)) {
        while (n && (line[n - 1] == ' ' || line[n - 1] == '\t')) n--;
        raw[(size_t)(line - raw) + n] = 0;
        const char *ref = (const char *)line;
        if (!strncmp(ref, "update-ref ", 11)) ref += 11;
        if (!strncmp(ref, "refs/", 5) && same_ref(common_dir, ref, full_ref)) {
            rc = SOURCE_ERR_EXISTS;
            break;
        }
    }
    free(raw);
    return rc;
}

static SOURCE_COLD int check_destination(const char *admin, const char *dest, char *root) {
    errno = 0;
    if (!source_resolve_admin_wt_root(admin, 0u, root, SOURCE_PATH_MAX)) {
        return admin_read_status();
    }
    if (strcmp(root, dest) == 0) {
        return SOURCE_ERR_EXISTS;
    }
    struct stat st;
    if (stat(root, &st) == 0) {
        return SOURCE_OK;
    }
    source_canonicalize_path_best(root, root, SOURCE_PATH_MAX);
    if (strcmp(root, dest) == 0) {
        return SOURCE_ERR_EXISTS;
    }
#ifdef __APPLE__
    if (source_str_eq_ci(root, dest) && source_path_step_parent(root, SOURCE_PATH_MAX)) {
        return pathconf(root, _PC_CASE_SENSITIVE) == 0 ? SOURCE_ERR_EXISTS : SOURCE_OK;
    }
#endif
    return SOURCE_OK;
}

SOURCE_COLD int source_refs_check_worktrees(
    const char *common_dir,
    const char *full_ref,
    bool check_main_head,
    const char *dest,
    bool *locked,
    char *holder
) {
    if (holder != NULL) {
        holder[0] = '\0';
    }
    char (*b)[SOURCE_PATH_MAX] = malloc(3 * sizeof(*b));
    if (b == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    if (full_ref != NULL && check_main_head) {
        int rc = check_gitdir_ref(common_dir, common_dir, full_ref, b[2]);
        if (rc != SOURCE_OK) {
            if (rc == SOURCE_ERR_EXISTS && holder != NULL) {
                (void)source_path_dirname(common_dir, holder, SOURCE_PATH_MAX);
            }
            free(b);
            return rc;
        }
    }
    errno = 0;
    DIR *d = source_opendir_joined(common_dir, "worktrees", b[0], SOURCE_PATH_MAX);
    int rc = SOURCE_OK;
    if (d == NULL) {
        rc = errno == ENOENT ? SOURCE_OK : SOURCE_ERR_IO;
    } else {
        const char *name;
        while ((name = source_readdir_joined(d, b[0], b[1], SOURCE_PATH_MAX)) != NULL) {
            if (dest != NULL) {
                rc = check_destination(b[1], dest, b[2]);
                if (rc == SOURCE_ERR_EXISTS && locked != NULL) {
                    *locked = source_joined_stat(b[1], "locked", NULL, false);
                }
                if (rc != SOURCE_OK) {
                    break;
                }
            }
            if (full_ref != NULL) {
                rc = check_gitdir_ref(common_dir, b[1], full_ref, b[2]);
                if (rc == SOURCE_ERR_EXISTS && holder != NULL) {
                    source_copy_cstr(holder, SOURCE_PATH_MAX, name);
                }
                if (rc != SOURCE_OK) {
                    break;
                }
            }
        }
        closedir(d);
    }
    free(b);
    return rc;
}

static SOURCE_COLD void free_lock(source_ref_lock *ref) {
    source_buf_free(&ref->lock);
    free(ref->path);
    ref->path = NULL;
}

SOURCE_COLD int source_refs_finish(source_ref_lock *ref, bool publish) {
    int rc = source_finish_lock(ref->lock.data, ref->path, publish);
    free_lock(ref);
    return rc;
}

SOURCE_COLD int source_refs_stage(source_ref_lock *ref, const char *dir, const char *name, const void *data, size_t len) {
    ref->path = source_path_join_alloc(dir, name);
    if (!ref->path) return SOURCE_ERR_NOMEM;
    int rc = source_mkdir_parent(ref->path);
    if (!rc) rc = source_write_lock(ref->path, data, len, 0666, true, &ref->lock);
    if (rc) free_lock(ref);
    return rc;
}

SOURCE_COLD int source_refs_write_branch(const char *common_dir, const char *full_ref, const source_oid *oid, bool allow_overwrite) {
    if (source_refs_has_df_conflict(common_dir, full_ref) ||
        (!allow_overwrite && source_refs_branch_exists(common_dir, full_ref)))
        return SOURCE_ERR_EXISTS;
    char hex[SOURCE_OID_MAX_HEXSZ + 2];
    source_oid_to_hex(oid, hex);
    size_t len = (size_t)oid->len * 2;
    hex[len++] = '\n';
    source_ref_lock ref = {0};
    int rc = source_refs_stage(&ref, common_dir, full_ref, hex, len);
    if (rc) return rc;
    if (!allow_overwrite && source_refs_branch_exists(common_dir, full_ref)) {
        source_refs_finish(&ref, false);
        return SOURCE_ERR_EXISTS;
    }
    return source_refs_finish(&ref, true);
}

typedef struct {
    const char *dir;
    bool (*visit)(void *, const char *, const source_oid *);
    void *ctx;
    bool local;
    size_t limit;
    char *path;
    char *ref;
} ref_walk;

static bool loose_refs(ref_walk *walk, size_t len, int parent, const char *child) {
    char *ref = walk->ref;
    if (parent == AT_FDCWD || !walk->local) {
        if (source_path_join(walk->path, SOURCE_PATH_MAX, walk->dir, ref)) return false;
        child = walk->path;
    }
    DIR *dir = walk->local ? source_opendir_at(parent, child) : opendir(child);
    if (!dir) return errno == ENOENT && (!walk->local || parent == AT_FDCWD);
    if (parent == AT_FDCWD && walk->local) ref[len++] = '/';
    bool ok = true;
    while (ok) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            ok = !errno;
            break;
        }
        const char *name = entry->d_name;
        if (*name == '.') continue;
        size_t n = strlen(name);
        if (n >= 5 && !strcmp(name + n - 5, ".lock")) continue;
        struct stat st;
        if (len + n + 1 > (walk->limit) ||
            fstatat(dirfd(dir), name, &st, AT_SYMLINK_NOFOLLOW)) {
            ok = false;
            break;
        }
        strcpy(ref + len, name);
        if (S_ISDIR(st.st_mode)) {
            strcpy(ref + len + n, "/");
            ok = loose_refs(walk, len + n + 1, dirfd(dir), name);
        } else {
            ok = S_ISREG(st.st_mode) && walk->visit(walk->ctx, ref, NULL);
        }
    }
    return (!closedir(dir) || walk->local) && ok;
}

bool source_visit_loose_refs(const char *dir, const char *prefix, size_t local_limit,
                             bool (*visit)(void *, const char *, const source_oid *), void *ctx) {
    char path[SOURCE_PATH_MAX], ref[1024];
    size_t len = strlen(prefix);
    if (len >= sizeof ref || local_limit >= sizeof ref) return false;
    ref_walk walk = {.dir = dir, .visit = visit, .ctx = ctx, .local = local_limit != 0,
                     .limit = local_limit ? local_limit : sizeof ref - 1, .path = path, .ref = ref};
    memcpy(ref, prefix, len + 1);
    return loose_refs(&walk, len, AT_FDCWD, NULL);
}

bool source_visit_refs(const source_repo *r, source_hash_alg format, const char *prefix,
                       bool (*visit)(void *, const char *, const source_oid *), void *ctx) {
    if (!source_visit_loose_refs(r->common_dir, prefix, 0, visit, ctx)) return false;
    uint8_t *raw;
    size_t size, hex = source_oid_hexsz(format);
    int rc = source_read_joined_file(r->common_dir, "packed-refs", &raw, &size);
    if (rc) return rc == SOURCE_ERR_NOTFOUND;
    bool ok = !memchr(raw, 0, size);
    char *rest = (char *)raw;
    while (ok && *rest) {
        char *line = strsep(&rest, "\n");
        if (!rest) { ok = false; break; }
        if (*line == '#' || *line == '^') continue;
        source_oid oid;
        ok = strlen(line) > hex && line[hex] == ' ' && !source_oid_from_hex(line, hex, format, &oid);
        if (ok && !strncmp(line + hex + 1, prefix, strlen(prefix))) ok = visit(ctx, line + hex + 1, &oid);
    }
    free(raw);
    return ok;
}
