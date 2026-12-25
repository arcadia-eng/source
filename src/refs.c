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

#if defined(__clang__)
#define SOURCE_REF_COLD __attribute__((cold, minsize))
#else
#define SOURCE_REF_COLD __attribute__((cold))
#endif

static SOURCE_REF_COLD bool is_per_wt_ref(const char *refname) {
    if (strncmp(refname, "refs/", 5) == 0) {
        static const char *const k_wt[3] = {"bisect/", "worktree/", "rewritten/"};
        for (int i = 0; i < 3; i++) {
            if (strncmp(refname + 5, k_wt[i], strlen(k_wt[i])) == 0) {
                return true;
            }
        }
        return false;
    }
    if (refname[0] == '\0') {
        return false;
    }
    for (const char *p = refname; *p != '\0'; p++) {
        if (!((*p >= 'A' && *p <= 'Z') || *p == '_')) {
            return false;
        }
    }
    return true;
}

static SOURCE_REF_COLD int resolve_ref_depth(
    const char *git_dir,
    const char *common_dir,
    source_hash_alg alg,
    const char *refname,
    source_oid *oid_out,
    char *symref_out,
    size_t symref_sz,
    bool holder
) {
    char *owned = NULL;
    const char *ref = refname;
    int rc = SOURCE_ERR_FORMAT;
    for (int depth = 0; depth <= 16; depth++) {
        bool per_wt = is_per_wt_ref(ref);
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

SOURCE_REF_COLD int source_refs_read_head(const char *git_dir, const char *common_dir, source_hash_alg alg, source_oid *oid_out, char *symref_out, size_t symref_sz) {
    if (symref_out != NULL && symref_sz > 0) {
        symref_out[0] = '\0';
    }
    return resolve_ref_depth(git_dir, common_dir, alg, "HEAD", oid_out, symref_out, symref_sz, false);
}

SOURCE_REF_COLD int source_refs_resolve_ref(const char *git_dir, const char *common_dir, source_hash_alg alg, const char *refname, source_oid *oid_out) {
    return resolve_ref_depth(git_dir, common_dir, alg, refname, oid_out, NULL, 0, false);
}

static SOURCE_REF_COLD __attribute__((noinline)) int parse_oid_hdr(
    const uint8_t *line,
    size_t l,
    const char *pref,
    source_hash_alg alg,
    source_oid *out
) {
    size_t plen = strlen(pref);
    size_t hexsz = source_oid_hexsz(alg);
    if (l != plen + hexsz || memcmp(line, pref, plen) != 0) {
        return 0;
    }
    return (out == NULL || source_oid_from_hex((const char *)(line + plen), hexsz, alg, out) == SOURCE_OK) ? 1 : -1;
}

static SOURCE_REF_COLD int peel_to_commit(
    source_odb *odb,
    const source_oid *start_oid,
    source_oid *commit_oid_out,
    source_oid *tree_oid_out,
    source_oid *first_parent_out,
    bool *has_parent_out
) {
    source_oid cur = *start_oid;
    for (int depth = 0; depth < 16; depth++) {
        source_obj_type otype = SOURCE_OBJ_NONE;
        uint8_t *data = NULL;
        size_t len = 0;
        int rc = source_odb_read(odb, &cur, &otype, &data, &len);
        if (rc != SOURCE_OK) {
            return rc;
        }
        if (otype != SOURCE_OBJ_COMMIT && otype != SOURCE_OBJ_TAG) {
            free(data);
            return SOURCE_ERR_FORMAT;
        }
        bool found = false;
        bool got_parent = false;
        size_t pos = 0;
        while (pos < len) {
            const uint8_t *line = data + pos;
            const uint8_t *nl = memchr(line, '\n', len - pos);
            size_t l = nl != NULL ? (size_t)(nl - line) : (len - pos);
            pos += l + (nl != NULL ? 1u : 0u);
            if (l == 0) {
                break;
            }
            int r = !found
                ? parse_oid_hdr(line, l, otype == SOURCE_OBJ_TAG ? "object " : "tree ",
                                odb->hash_alg, otype == SOURCE_OBJ_TAG ? &cur : tree_oid_out)
                : 0;
            if (r != 0) {
                found = r > 0;
                if (r < 0 || otype == SOURCE_OBJ_TAG) {
                    break;
                }
            } else if (otype == SOURCE_OBJ_COMMIT && !got_parent) {
                r = parse_oid_hdr(line, l, "parent ", odb->hash_alg, first_parent_out);
                if (r < 0) {
                    found = false;
                    break;
                }
                got_parent = r > 0;
            }
        }
        free(data);
        if (!found) {
            return SOURCE_ERR_FORMAT;
        }
        if (otype == SOURCE_OBJ_COMMIT) {
            if (has_parent_out != NULL) {
                *has_parent_out = got_parent;
            }
            if (commit_oid_out != NULL) {
                *commit_oid_out = cur;
            }
            return SOURCE_OK;
        }
    }
    return SOURCE_ERR_FORMAT;
}

SOURCE_REF_COLD int source_refs_commit_tree(source_odb *odb, const source_oid *commit_oid, source_oid *tree_oid_out, source_oid *first_parent_out, bool *has_parent_out) {
    return peel_to_commit(odb, commit_oid, NULL, tree_oid_out, first_parent_out, has_parent_out);
}

static SOURCE_REF_COLD int scan_ref_cands(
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
        if (strcmp(name, "HEAD") == 0 || (name[0] == '@' && name[1] == '\0')) {
            return source_refs_read_head(git_dir, common_dir, alg, oid_out, NULL, 0);
        }
        if (source_oid_from_hex(name, strlen(name), alg, oid_out) == SOURCE_OK) {
            return SOURCE_OK;
        }
    }
    char *mem = malloc(SOURCE_PATH_MAX * (check_ambig ? 1u : 2u));
    if (mem == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    char *cand = mem;
    char *sym = check_ambig ? NULL : mem + SOURCE_PATH_MAX;
    int found = 0;
    int rc = SOURCE_ERR_NOTFOUND;
    for (int i = 0; i < 6; i++) {
        int n = snprintf(cand, SOURCE_PATH_MAX, "%s%s%s", prefixes[i], name, i == 5 ? "/HEAD" : "");
        if (n <= 0 || (size_t)n >= SOURCE_PATH_MAX) {
            rc = SOURCE_ERR_IO;
            break;
        }
        if (sym != NULL) {
            sym[0] = '\0';
        }
        int rrc = resolve_ref_depth(git_dir, common_dir, alg, cand, oid_out, sym, SOURCE_PATH_MAX, false);
        if (rrc == SOURCE_OK) {
            if (check_ambig) {
                if (++found > 1) {
                    rc = SOURCE_OK;
                    break;
                }
                continue;
            }
            if (branch_out != NULL && strncmp(cand, "refs/", 5) == 0 && strncmp(cand, "refs/tags/", 10) != 0) {
                const char *out_ref = (strncmp(cand, "refs/remotes/", 13) == 0 &&
                                       strncmp(sym, "refs/remotes/", 13) == 0) ? sym : cand;
                source_copy_cstr(branch_out, branch_sz, out_ref);
            }
            rc = SOURCE_OK;
            break;
        }
        if (rrc == SOURCE_ERR_NOMEM || rrc == SOURCE_ERR_IO) {
            rc = rrc;
            break;
        }
    }
    free(mem);
    return rc;
}

SOURCE_REF_COLD int source_refs_is_ambiguous_name(const char *git_dir, const char *common_dir, source_hash_alg alg, const char *name) {
    int rc = scan_ref_cands(git_dir, common_dir, alg, name, NULL, NULL, 0, true);
    if (rc == SOURCE_ERR_NOTFOUND) {
        return 0;
    }
    return rc == SOURCE_ERR_IO ? -1 : 1;
}

SOURCE_REF_COLD int source_refs_resolve_commitish(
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
            source_oid parent_oid;
            bool has_parent = false;
            for (unsigned long s = 0;; s++) {
                if (peel_to_commit(odb, &base_oid, &base_oid, tree_oid_out, &parent_oid, &has_parent) != SOURCE_OK) {
                    break;
                }
                if (s == steps) {
                    *commit_oid_out = base_oid;
                    return SOURCE_OK;
                }
                if (!has_parent) {
                    return SOURCE_ERR_NOTFOUND;
                }
                base_oid = parent_oid;
            }
        }
    }

    source_buf qbuf = {0};
    const char *q = spec;
    int prc = SOURCE_ERR_NOTFOUND;
    if (spec[0] == ':' ||
        (source_buf_appendf(&qbuf, "%s^{commit}", spec) == SOURCE_OK && (q = qbuf.data) != NULL)) {
        static const char *const k_argv[5] = {"rev-parse", "--verify", "--quiet", NULL, NULL};
        const char *argv[5];
        memcpy(argv, k_argv, sizeof(k_argv));
        argv[3] = q;
        source_buf out = {0};
        if (source_run_git_trimmed(worktree_dir, argv, false, &out)) {
            prc = source_oid_from_hex(out.data, strlen(out.data), odb->hash_alg, &base_oid);
        }
        source_buf_free(&out);
    }
    source_buf_free(&qbuf);
    if (prc != SOURCE_OK) {
        return SOURCE_ERR_NOTFOUND;
    }
    return peel_to_commit(odb, &base_oid, commit_oid_out, tree_oid_out, NULL, NULL);
}

SOURCE_REF_COLD bool source_refs_is_valid_branch_name(const char *branch) {
    if (branch == NULL || branch[0] == '\0' || branch[0] == '-' ||
        (branch[0] == '@' && branch[1] == '\0') || strcmp(branch, "HEAD") == 0) {
        return false;
    }
    size_t len = strlen(branch);
    if (branch[len - 1] == '.') {
        return false;
    }
    size_t comp_start = 0;
    for (size_t i = 0; i <= len; i++) {
        unsigned char c = (unsigned char)branch[i];
        if (c == '\0' || c == '/') {
            size_t clen = i - comp_start;
            if (clen == 0 || branch[comp_start] == '.' ||
                (clen >= 5 && memcmp(branch + i - 5, ".lock", 5) == 0)) {
                return false;
            }
            comp_start = i + 1;
            continue;
        }
        if (c <= 0x20u || c == 0x7fu || strchr("~^:?*[\\", (int)c) != NULL ||
            (c == '.' && branch[i + 1] == '.') ||
            (c == '@' && branch[i + 1] == '{')) {
            return false;
        }
    }
    return true;
}

SOURCE_REF_COLD bool source_refs_has_df_conflict(const char *common_dir, const char *full_ref) {
    char *path = source_path_join_alloc(common_dir, full_ref);
    bool conflict = false;
    if (path != NULL) {
        struct stat st;
        conflict = lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
        size_t base_len = source_path_trim_len(common_dir);
        size_t start = (base_len == 1 && common_dir[0] == '/') ? 1 : base_len + 1;
        for (char *p = path + start; !conflict && *p != '\0'; p++) {
            if (*p == '/') {
                *p = '\0';
                conflict = lstat(path, &st) == 0 && !S_ISDIR(st.st_mode);
                *p = '/';
            }
        }
        free(path);
    }
    return conflict || source_scan_packed_refs(common_dir, full_ref, 1, 0, NULL) == SOURCE_OK;
}

SOURCE_REF_COLD bool source_refs_branch_exists(const char *common_dir, const char *branch) {
    source_buf b = {0};
    const char *ref = branch;
    if (strncmp(branch, "refs/heads/", 11) != 0 && source_buf_appendf(&b, "refs/heads/%s", branch) == SOURCE_OK) {
        ref = b.data;
    }
    struct stat st;
    bool ok = (source_joined_stat(common_dir, ref, &st, false) && !S_ISDIR(st.st_mode)) ||
              source_scan_packed_refs(common_dir, ref, 0, 0, NULL) == SOURCE_OK;
    source_buf_free(&b);
    return ok;
}

static SOURCE_REF_COLD bool same_ref(const char *dir, const char *held, const char *requested) {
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

static SOURCE_REF_COLD int admin_read_status(void) {
    return errno == 0 || errno == ENOENT || errno == ENOTDIR ? SOURCE_OK : SOURCE_ERR_IO;
}

static SOURCE_REF_COLD bool ref_file_matches(const char *common_dir, const char *wt_gitdir, const char *name, const char *full_ref, bool bisect) {
    char *buf = source_read_joined_trimmed_alloc(wt_gitdir, name);
    if (buf == NULL) {
        return errno == ENOMEM;
    }
    bool ok = false;
    if (!bisect || buf[0] != '\0') {
        if (bisect && strncmp(buf, "refs/heads/", 11) != 0) {
            source_buf branch = {0};
            ok = source_buf_appendf(&branch, "refs/heads/%s", buf) != SOURCE_OK ||
                 same_ref(common_dir, branch.data, full_ref);
            source_buf_free(&branch);
        } else {
            ok = same_ref(common_dir, buf, full_ref);
        }
    }
    free(buf);
    return ok;
}

static SOURCE_REF_COLD int check_gitdir_ref(const char *common_dir, const char *wt_gitdir, const char *full_ref, char *cur) {
    cur[0] = 0;
    int rc = resolve_ref_depth(wt_gitdir, common_dir, 0, "HEAD", NULL, cur, SOURCE_PATH_MAX, true);
    if (rc != SOURCE_OK) return rc;
    if (same_ref(common_dir, cur, full_ref)) return SOURCE_ERR_EXISTS;
    if (ref_file_matches(common_dir, wt_gitdir, "rebase-merge/head-name", full_ref, false) ||
        ref_file_matches(common_dir, wt_gitdir, "rebase-apply/head-name", full_ref, false) ||
        ref_file_matches(common_dir, wt_gitdir, "BISECT_START", full_ref, true)) {
        return SOURCE_ERR_EXISTS;
    }
    uint8_t *raw = NULL;
    size_t len = 0;
    int urc = source_read_joined_file(wt_gitdir, "rebase-merge/update-refs", &raw, &len);
    if (urc != SOURCE_OK) {
        return urc == SOURCE_ERR_NOMEM ? urc : SOURCE_OK;
    }
    bool matched = false;
    size_t pos = 0;
    const uint8_t *lp = NULL;
    size_t l = 0;
    while (source_next_line(raw, len, &pos, &lp, &l)) {
        const char *line = (const char *)lp;
        while (l > 0 && (line[l - 1] == ' ' || line[l - 1] == '\t')) {
            l--;
        }
        if (l > 11 && memcmp(line, "update-ref ", 11) == 0) {
            line += 11;
            l -= 11;
        }
        raw[(size_t)(line - (const char *)raw) + l] = '\0';
        if (strncmp(line, "refs/", 5) == 0 && same_ref(common_dir, line, full_ref)) {
            matched = true;
            break;
        }
    }
    free(raw);
    return matched ? SOURCE_ERR_EXISTS : SOURCE_OK;
}

static SOURCE_REF_COLD int check_destination(const char *admin, const char *dest, char *root) {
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

SOURCE_REF_COLD int source_refs_check_worktrees(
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

SOURCE_REF_COLD int source_refs_write_branch(const char *common_dir, const char *full_ref, const source_oid *oid, bool allow_overwrite) {
    if (source_refs_has_df_conflict(common_dir, full_ref) ||
        (!allow_overwrite && source_refs_branch_exists(common_dir, full_ref))) {
        return SOURCE_ERR_EXISTS;
    }
    char *ref_path = source_path_join_alloc(common_dir, full_ref);
    if (ref_path == NULL) {
        return SOURCE_ERR_FORMAT;
    }
    source_buf lock = {0};
    int rc = SOURCE_OK;
    char *slash = strrchr(ref_path, '/');
    if (slash != NULL && slash > ref_path) {
        *slash = '\0';
        rc = source_mkdir_p(ref_path, 0777);
        *slash = '/';
    }
    if (rc != SOURCE_OK) {
        goto done;
    }
    if (source_buf_appendf(&lock, "%s.lock", ref_path) != SOURCE_OK) {
        rc = SOURCE_ERR_FORMAT;
        goto done;
    }
    int fd = open(lock.data, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
    if (fd < 0) {
        rc = SOURCE_ERR_EXISTS;
        goto done;
    }
    char hex[SOURCE_OID_MAX_HEXSZ + 2];
    source_oid_to_hex(oid, hex);
    size_t hlen = (size_t)oid->len * 2;
    hex[hlen++] = '\n';
    rc = source_write_all(fd, hex, hlen);
    if (close(fd) != 0 && rc == SOURCE_OK) {
        rc = SOURCE_ERR_IO;
    }
    if (rc == SOURCE_OK && !allow_overwrite && source_refs_branch_exists(common_dir, full_ref)) {
        rc = SOURCE_ERR_EXISTS;
    }
    if (rc == SOURCE_OK && rename(lock.data, ref_path) != 0) {
        rc = SOURCE_ERR_IO;
    }
    if (rc != SOURCE_OK) {
        unlink(lock.data);
    }
done:
    source_buf_free(&lock);
    free(ref_path);
    return rc;
}
