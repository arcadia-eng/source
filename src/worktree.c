#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "worktree.h"
#include "config.h"
#include "hash.h"
#include "cow.h"
#include "index.h"
#include "odb.h"
#include "refs.h"
#include "tree.h"
#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__clang__)
#define SOURCE_WT_COLD __attribute__((cold, minsize))
#define SOURCE_WT_NOINLINE __attribute__((cold, minsize, noinline))
#else
#define SOURCE_WT_COLD __attribute__((cold))
#define SOURCE_WT_NOINLINE __attribute__((cold, noinline))
#endif

static volatile sig_atomic_t g_source_cancel = 0;

static const char *const k_git_env_vars[4] = {
    "GIT_DIR",
    "GIT_WORK_TREE",
    "GIT_INDEX_FILE",
    "GIT_COMMON_DIR"
};

static const char k_tf[][6] = {"false", "true"};
static SOURCE_WT_NOINLINE void unset_git_env(void) {
    for (size_t i = 0; i < 4; i++) {
        unsetenv(k_git_env_vars[i]);
    }
}

static void source_sig_handler(int sig) {
    g_source_cancel = sig;
}

static SOURCE_WT_NOINLINE __attribute__((format(printf, 1, 2))) int fatal_err(const char *fmt, ...) {
    source_buf b = {0};
    va_list ap;
    va_start(ap, fmt);
    (void)source_buf_vappendf(&b, fmt, ap);
    va_end(ap);
    int rc = source_error(false, b.data != NULL ? b.data : "", 128);
    source_buf_free(&b);
    return rc;
}

static SOURCE_WT_NOINLINE int write_joined_file(const char *dir, const char *name, const void *data, size_t len) {
    char *p = source_path_join_alloc(dir, name);
    if (p == NULL) {
        return SOURCE_ERR_FORMAT;
    }
    int rc = source_write_file_atomic(p, data, len, 0666);
    free(p);
    return rc;
}

static SOURCE_WT_NOINLINE __attribute__((format(printf, 3, 4))) int write_joined_fmt(
    const char *dir,
    const char *name,
    const char *fmt,
    ...
) {
    source_buf b = {0};
    va_list ap;
    va_start(ap, fmt);
    int rc = source_buf_vappendf(&b, fmt, ap);
    va_end(ap);
    if (rc == SOURCE_OK) {
        rc = write_joined_file(dir, name, b.data != NULL ? b.data : "", b.len);
    }
    source_buf_free(&b);
    return rc;
}

static SOURCE_WT_COLD bool is_git_dir(const char *dir) {
    struct stat st;
    return source_joined_stat(dir, "HEAD", &st, true) && S_ISREG(st.st_mode);
}

SOURCE_WT_NOINLINE int source_read_dotgit_gitdir(const char *dir, char *out, size_t out_sz) {
    char *buf = source_read_joined_trimmed_alloc(dir, ".git");
    if (buf == NULL) {
        return 0;
    }
    const char *gd = source_strip_key_prefix(buf, "gitdir:");
    int res = gd == NULL ? 0 : (source_path_join_rel(dir, gd, out, out_sz) ? 1 : -1);
    free(buf);
    return res;
}

static SOURCE_WT_COLD int resolve_common_dir(const char *git_dir, char *common_out, size_t common_sz) {
    char *rel = source_read_joined_trimmed_alloc(git_dir, "commondir");
    if (rel == NULL) {
        return source_path_realpath(git_dir, common_out, common_sz);
    }
    bool ok = source_path_join_rel(git_dir, rel, common_out, common_sz);
    free(rel);
    return ok ? source_path_realpath(common_out, common_out, common_sz) : SOURCE_ERR_FORMAT;
}

static SOURCE_WT_COLD size_t ceiling_prefix_len(const char *cur, char *ent) {
    const char *env = source_getenv_nonempty("GIT_CEILING_DIRECTORIES");
    if (env == NULL) {
        return 0;
    }
    size_t cur_len = strlen(cur);
    size_t best = 0;
    bool resolve_symlinks = true;
    const char *p = env;
    for (;;) {
        const char *sep = strchr(p, ':');
        size_t elen = sep != NULL ? (size_t)(sep - p) : strlen(p);
        if (elen == 0) {
            resolve_symlinks = false;
        } else if (p[0] == '/' && elen < SOURCE_PATH_MAX) {
            memcpy(ent, p, elen);
            ent[elen] = '\0';
            ent[source_path_trim_len(ent)] = '\0';
            if (resolve_symlinks) {
                (void)source_path_realpath(ent, ent, SOURCE_PATH_MAX);
            }
            size_t nlen = source_path_trim_len(ent);
            if (nlen > best && cur_len > nlen && memcmp(cur, ent, nlen) == 0 && (nlen == 1 || cur[nlen] == '/')) {
                best = nlen;
            }
        }
        if (sep == NULL) {
            break;
        }
        p = sep + 1;
    }
    return best;
}

SOURCE_WT_COLD int source_repo_discover(const char *start_dir, source_repo *repo) {
    memset(repo, 0, sizeof(*repo));
    char *cur = repo->git_dir;
    char *dotgit = repo->common_dir;
    if (start_dir != NULL && start_dir[0] != '\0') {
        if (source_path_realpath(start_dir, cur, SOURCE_PATH_MAX) != SOURCE_OK) {
            return SOURCE_ERR_NOTFOUND;
        }
    } else if (getcwd(cur, SOURCE_PATH_MAX) == NULL) {
        return SOURCE_ERR_IO;
    }
    size_t ceil_len = ceiling_prefix_len(cur, dotgit);
    const char *across_env = source_getenv_nonempty("GIT_DISCOVERY_ACROSS_FILESYSTEM");
    bool across_fs = across_env != NULL && source_config_parse_bool(across_env, false);
    struct stat cur_st;
    bool have_dev = !across_fs && stat(cur, &cur_st) == 0;
    dev_t start_dev = have_dev ? cur_st.st_dev : 0;

    for (;;) {
        const char *found_gd = NULL;
        if (source_path_join(dotgit, SOURCE_PATH_MAX, cur, ".git") == SOURCE_OK) {
            struct stat st;
            if (stat(dotgit, &st) == 0) {
                if (S_ISDIR(st.st_mode) && is_git_dir(dotgit)) {
                    found_gd = dotgit;
                } else if (S_ISREG(st.st_mode)) {
                    int gr = source_read_dotgit_gitdir(cur, dotgit, SOURCE_PATH_MAX);
                    if (gr < 0) {
                        return SOURCE_ERR_FORMAT;
                    }
                    if (gr > 0) {
                        found_gd = dotgit;
                    }
                }
                if (found_gd != NULL) {
                    source_copy_cstr(repo->top_level, sizeof(repo->top_level), cur);
                }
            }
        }
        if (found_gd == NULL && is_git_dir(cur)) {
            repo->is_bare = true;
            found_gd = cur;
        }
        if (found_gd != NULL) {
            if (source_path_realpath(found_gd, repo->git_dir, sizeof(repo->git_dir)) != SOURCE_OK) {
                return SOURCE_ERR_IO;
            }
            return resolve_common_dir(repo->git_dir, repo->common_dir, sizeof(repo->common_dir));
        }
        if (!source_path_step_parent(cur, SOURCE_PATH_MAX) ||
            (ceil_len > 0 && strlen(cur) <= ceil_len) ||
            (have_dev && (stat(cur, &cur_st) != 0 || cur_st.st_dev != start_dev))) {
            break;
        }
    }
    repo->git_dir[0] = '\0';
    repo->common_dir[0] = '\0';
    return SOURCE_ERR_NOTFOUND;
}

static SOURCE_WT_NOINLINE bool hook_exists_exec(const char *hooks_path, const char *common_dir, const char *top_level, const char *hook_name, char *path_out) {
    bool ok;
    if (hooks_path[0] != '\0') {
        ok = (hooks_path[0] == '/' || (top_level != NULL && top_level[0] != '\0')) &&
             source_path_join_rel(top_level, hooks_path, path_out, SOURCE_PATH_MAX);
    } else {
        ok = source_path_join(path_out, SOURCE_PATH_MAX, common_dir, "hooks") == SOURCE_OK;
    }
    return ok && source_path_join(path_out, SOURCE_PATH_MAX, path_out, hook_name) == SOURCE_OK && access(path_out, X_OK) == 0;
}

static SOURCE_WT_COLD int run_post_checkout_hook(
    const char *hook_path,
    const char *dest_root,
    source_hash_alg alg,
    const char *new_hex,
    bool redirect_stdout_to_stderr,
    char *zero_hex
) {
    source_oid_zero_hex(alg, zero_hex);
    pid_t pid = fork();
    if (pid < 0) {
        return 127;
    }
    if (pid == 0) {
        if (chdir(dest_root) != 0) {
            _exit(127);
        }
        unset_git_env();
        int devnull = open("/dev/null", O_RDONLY);
        if ((devnull >= 0 && (dup2(devnull, STDIN_FILENO) < 0 || (devnull != STDIN_FILENO && close(devnull) != 0))) ||
            (redirect_stdout_to_stderr && dup2(STDERR_FILENO, STDOUT_FILENO) < 0)) {
            _exit(127);
        }
        char *sh_argv[6] = {(char *)"sh", (char *)hook_path, zero_hex, (char *)new_hex, (char *)"1", NULL};
        execvp(hook_path, sh_argv + 1);
        if (errno == ENOEXEC) {
            execvp("/bin/sh", sh_argv);
        }
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 1);
}

typedef struct {
    const char *src_wt_real;
    const char *dst_wt;
    const source_index *src_idx;
    const source_index *dst_idx;
    const source_pattern_rule *rules;
    size_t rule_count;
    char *rel_buf;
    char *scratch;
    source_buf stdin_buf;
} inc_walk_ctx;

static SOURCE_WT_NOINLINE bool read_safe_symlink(
    int dir_fd,
    const char *path,
    const char *root_real,
    const char *rel,
    char *out
) {
    ssize_t tl = readlinkat(dir_fd, path, out, SOURCE_PATH_MAX - 1);
    if (tl <= 0) {
        return false;
    }
    out[tl] = '\0';
    return source_symlink_within_root(root_real, rel, out);
}

static SOURCE_WT_COLD bool index_contains_path(const source_index *idx, const char *path) {
    if (idx == NULL || idx->count == 0) {
        return false;
    }
    size_t lo = 0;
    size_t hi = idx->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int c = strcmp(idx->entries[mid].path, path);
        if (c == 0) {
            return true;
        }
        if (c < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return false;
}

static SOURCE_WT_COLD void eval_inc_rules(
    const source_pattern_rule *rules,
    size_t rule_count,
    const char *rel,
    bool is_dir,
    bool parent_included,
    int parent_rule_idx,
    bool *included_out,
    int *rule_idx_out
) {
    bool included = parent_included;
    int rule_idx = parent_rule_idx;
    for (size_t r = rule_idx < 0 ? 0 : (size_t)rule_idx; r < rule_count; r++) {
        if (source_gitignore_match_path(rules[r].pat, rel, rules[r].anchored, is_dir, rules[r].dir_only)) {
            included = !rules[r].negated;
            rule_idx = (int)r;
        }
    }
    *included_out = included;
    *rule_idx_out = rule_idx;
}

static SOURCE_WT_COLD bool any_rule_can_descend(const source_pattern_rule *rules, size_t rule_count, const char *dir_rel, int min_rule_idx) {
    for (size_t r = (size_t)(min_rule_idx + 1); r < rule_count; r++) {
        if (!rules[r].negated &&
            source_gitignore_prefix_could_match(rules[r].pat, dir_rel, rules[r].anchored)) {
            return true;
        }
    }
    return false;
}

static SOURCE_WT_NOINLINE bool fstatat_is(int fd, const char *name, mode_t type) {
    struct stat st;
    return fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0 && (type == 0 || (st.st_mode & S_IFMT) == type);
}

static bool joined_lstat(const char *dir, const char *name, char *scratch, struct stat *st) {
    return source_path_join(scratch, SOURCE_PATH_MAX, dir, name) == SOURCE_OK && lstat(scratch, st) == 0;
}

static SOURCE_WT_COLD int walk_include_dir(
    inc_walk_ctx *ctx,
    int dir_fd,
    size_t base_len,
    bool parent_included,
    int parent_rule_idx,
    int depth
) {
    if (depth > 128 ||
        (depth > 0 &&
         (fstatat_is(dir_fd, ".git", 0) ||
          (fstatat_is(dir_fd, "HEAD", S_IFREG) && fstatat_is(dir_fd, "objects", S_IFDIR) &&
           (fstatat_is(dir_fd, "refs", S_IFDIR) || fstatat_is(dir_fd, "reftable", S_IFDIR)))))) {
        close(dir_fd);
        return SOURCE_OK;
    }
    DIR *d = fdopendir(dir_fd);
    if (d == NULL) {
        close(dir_fd);
        return SOURCE_ERR_IO;
    }
    struct dirent *ent;
    int rc = SOURCE_OK;
    while ((ent = readdir(d)) != NULL) {
        if (source_is_dot_dir(ent->d_name) || strcmp(ent->d_name, ".git") == 0) {
            continue;
        }
        size_t nlen = strlen(ent->d_name);
        size_t rel_len = base_len + (base_len > 0 ? 1 : 0) + nlen;
        if (rel_len >= SOURCE_PATH_MAX) {
            continue;
        }
        size_t off = base_len;
        if (off > 0) {
            ctx->rel_buf[off++] = '/';
        }
        memcpy(ctx->rel_buf + off, ent->d_name, nlen + 1);
        const char *rel = ctx->rel_buf;
        struct stat st;
        if (!source_path_is_safe(rel, rel_len) || fstatat(dir_fd, ent->d_name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
            continue;
        }
        bool is_dir = S_ISDIR(st.st_mode);
        if (!is_dir && !S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) {
            continue;
        }
        bool child_inc = false;
        int child_ridx = -1;
        eval_inc_rules(ctx->rules, ctx->rule_count, rel, is_dir, parent_included, parent_rule_idx, &child_inc, &child_ridx);
        if (is_dir) {
            if (child_inc || any_rule_can_descend(ctx->rules, ctx->rule_count, rel, child_ridx)) {
                int sub_fd = openat(dir_fd, ent->d_name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (sub_fd >= 0) {
                    rc = walk_include_dir(ctx, sub_fd, rel_len, child_inc, child_ridx, depth + 1);
                    if (rc != SOURCE_OK) {
                        break;
                    }
                }
            }
            continue;
        }
        struct stat st_dst;
        if (!child_inc || index_contains_path(ctx->src_idx, rel) || index_contains_path(ctx->dst_idx, rel) ||
            strlen(ctx->dst_wt) + 1 + rel_len >= SOURCE_PATH_MAX ||
            joined_lstat(ctx->dst_wt, rel, ctx->scratch, &st_dst)) {
            continue;
        }
        if (S_ISLNK(st.st_mode) && !read_safe_symlink(dir_fd, ent->d_name, ctx->src_wt_real, rel, ctx->scratch)) {
            continue;
        }
        rc = source_buf_append(&ctx->stdin_buf, rel, rel_len + 1);
        if (rc != SOURCE_OK) {
            break;
        }
    }
    ctx->rel_buf[base_len] = '\0';
    closedir(d);
    return rc;
}

static SOURCE_WT_NOINLINE bool read_safe_include_file(const char *src_wt_real, const char *name, char *inc_path, uint8_t **raw_out, size_t *len_out) {
    struct stat st;
    if (source_path_join(inc_path, SOURCE_PATH_MAX, src_wt_real, name) != SOURCE_OK ||
        lstat(inc_path, &st) != 0) {
        return false;
    }
    if (S_ISLNK(st.st_mode) &&
        (source_path_realpath(inc_path, inc_path, SOURCE_PATH_MAX) != SOURCE_OK ||
         !source_path_is_within(src_wt_real, inc_path) ||
         stat(inc_path, &st) != 0)) {
        return false;
    }
    if (!S_ISREG(st.st_mode)) {
        return false;
    }
    return source_read_entire_file(inc_path, raw_out, len_out) == SOURCE_OK;
}

static SOURCE_WT_NOINLINE int apply_include_file(
    const char *src_wt,
    const char *src_git_dir,
    const char *dst_wt,
    const char *dst_git_dir,
    source_hash_alg alg,
    uint64_t *included_out
) {
    *included_out = 0;
    if (src_wt == NULL || src_wt[0] == '\0' || dst_wt == NULL || dst_wt[0] == '\0') {
        return SOURCE_OK;
    }
    char (*b)[SOURCE_PATH_MAX] = malloc(4 * sizeof(*b));
    if (b == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    char *src_wt_real = b[0];
    char *p = b[1];
    char *src_item = b[2];
    char *dst_item = b[3];
    uint8_t *raw = NULL;
    size_t len = 0;
    if (source_path_realpath(src_wt, src_wt_real, SOURCE_PATH_MAX) != SOURCE_OK ||
        (!read_safe_include_file(src_wt_real, ".sourceinclude", p, &raw, &len) &&
         !read_safe_include_file(src_wt_real, ".worktreeinclude", p, &raw, &len))) {
        free(b);
        return SOURCE_OK;
    }
    source_pattern_rule *rules = NULL;
    size_t rule_count = 0;
    int prc = source_parse_pattern_rules(raw, len, 0u, &rules, &rule_count, NULL);
    free(raw);
    bool has_positive = false;
    for (size_t r = 0; prc == SOURCE_OK && r < rule_count; r++) {
        if (!rules[r].negated) {
            has_positive = true;
            break;
        }
    }
    if (prc != SOURCE_OK || !has_positive) {
        source_free_pattern_rules(rules, rule_count);
        free(b);
        return prc;
    }

    source_index idxs[2];
    const char *idx_dirs[2] = {src_git_dir, dst_git_dir};
    memset(idxs, 0, sizeof(idxs));
    for (int ii = 0; ii < 2; ii++) {
        if (idx_dirs[ii] != NULL && idx_dirs[ii][0] != '\0' &&
            source_path_join(p, SOURCE_PATH_MAX, idx_dirs[ii], "index") == SOURCE_OK) {
            (void)source_index_read(p, alg, &idxs[ii]);
        }
    }

    inc_walk_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.src_wt_real = src_wt_real;
    ctx.dst_wt = dst_wt;
    ctx.src_idx = &idxs[0];
    ctx.dst_idx = &idxs[1];
    ctx.rules = rules;
    ctx.rule_count = rule_count;
    ctx.rel_buf = src_item;
    ctx.scratch = dst_item;
    src_item[0] = '\0';

    int root_fd = open(src_wt_real, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root_fd >= 0) {
        (void)walk_include_dir(&ctx, root_fd, 0, false, -1, 0);
    }

    if (ctx.stdin_buf.len > 0) {
        source_buf ci_out = {0};
        static const char *const ci_argv[] = {"check-ignore", "-z", "--stdin", NULL};
        int grc = source_run_git(src_wt_real, ci_argv, &ci_out, NULL, ctx.stdin_buf.data, ctx.stdin_buf.len);
        if (grc == 0 && ci_out.len > 0) {
            for (size_t pos = 0; pos < ci_out.len; ) {
                const char *key = ci_out.data + pos;
                size_t sl = strlen(key);
                pos += sl + 1;
                struct stat st;
                struct stat pst;
                if (sl == 0 ||
                    source_path_join(src_item, SOURCE_PATH_MAX, src_wt_real, key) != SOURCE_OK ||
                    lstat(src_item, &st) != 0 ||
                    source_path_join(dst_item, SOURCE_PATH_MAX, dst_wt, key) != SOURCE_OK ||
                    source_path_dirname(dst_item, p, SOURCE_PATH_MAX) != SOURCE_OK ||
                    source_mkdir_p(p, 0777) != SOURCE_OK ||
                    stat(p, &pst) != 0 || !S_ISDIR(pst.st_mode)) {
                    continue;
                }
                if ((S_ISLNK(st.st_mode) && read_safe_symlink(AT_FDCWD, src_item, src_wt_real, key, p) &&
                     symlinkat(p, AT_FDCWD, dst_item) == 0) ||
                    (S_ISREG(st.st_mode) &&
                     source_cow_clone_file_simple(src_item, dst_item, st.st_mode & 0777u) == SOURCE_OK)) {
                    (*included_out)++;
                }
            }
        }
        source_buf_free(&ci_out);
    }

    source_buf_free(&ctx.stdin_buf);
    for (int ii = 0; ii < 2; ii++) {
        source_index_free(&idxs[ii]);
    }
    source_free_pattern_rules(rules, rule_count);
    free(b);
    return SOURCE_OK;
}

static SOURCE_WT_NOINLINE void try_add_donor(
    source_donor_wt donors[MAX_DONORS],
    size_t *count,
    const char *root,
    const char *idx_dir,
    dev_t dest_dev,
    source_hash_alg alg,
    unsigned flags
) {
    if (*count >= MAX_DONORS) {
        return;
    }
    for (size_t k = 0; k < *count; k++) {
        if (strcmp(donors[k].root_dir, root) == 0) {
            return;
        }
    }
    struct stat st;
    if (stat(root, &st) != 0 || ((flags & 1u) != 0u && !S_ISDIR(st.st_mode)) || st.st_dev != dest_dev) {
        return;
    }
    source_donor_wt *d = &donors[*count];
    bool joined = source_path_join(d->index_path, sizeof(d->index_path), idx_dir, "index") == SOURCE_OK;
    bool loaded = joined && source_index_read(d->index_path, alg, &d->index) == SOURCE_OK;
    if (loaded && (flags & 2u) != 0u && (d->index.has_unmerged || d->index.has_split_or_sparse || d->index.count == 0)) {
        source_index_free(&d->index);
        d->index_path[0] = '\0';
        return;
    }
    if (!loaded && (flags & 4u) == 0u) {
        d->index_path[0] = '\0';
        return;
    }
    source_copy_cstr(d->root_dir, sizeof(d->root_dir), root);
    if (joined) {
        d->dev = st.st_dev;
    } else {
        d->index_path[0] = '\0';
    }
    d->loaded = loaded;
    (*count)++;
}

static SOURCE_WT_COLD size_t load_donors(
    const source_repo *repo,
    const source_config *cfg,
    dev_t dest_dev,
    source_hash_alg alg,
    source_donor_wt donors[MAX_DONORS],
    char *buf,
    char *wts_dir,
    char *wt_root
) {
    size_t count = 0;

    if (!repo->is_bare && repo->top_level[0] != '\0') {
        try_add_donor(donors, &count, repo->top_level, repo->git_dir, dest_dev, alg, 4u);
    }

    struct stat dg_st;
    if (!cfg->is_bare &&
        source_path_dirname(repo->common_dir, buf, SOURCE_PATH_MAX) == SOURCE_OK &&
        source_joined_stat(buf, ".git", &dg_st, false) && S_ISDIR(dg_st.st_mode)) {
        try_add_donor(donors, &count, buf, repo->common_dir, dest_dev, alg, 0u);
    }

    DIR *d = source_opendir_joined(repo->common_dir, "worktrees", wts_dir, SOURCE_PATH_MAX);
    if (d == NULL) {
        return count;
    }
    size_t probes = 0;
    while (count < MAX_DONORS && (count == 0 || probes < 2 * MAX_DONORS) &&
           source_readdir_joined(d, wts_dir, buf, SOURCE_PATH_MAX) != NULL) {
        probes++;
        if (!source_joined_stat(buf, "MERGE_HEAD", NULL, false) &&
            source_resolve_admin_wt_root(buf, 1u | 2u | 8u, wt_root, SOURCE_PATH_MAX)) {
            try_add_donor(donors, &count, wt_root, buf, dest_dev, alg, 1u | (repo->is_bare ? 2u : 0u));
        }
    }
    closedir(d);
    return count;
}

static SOURCE_WT_COLD void free_donors(source_donor_wt *donors, size_t count) {
    for (size_t i = 0; i < count; i++) {
        if (donors[i].loaded) {
            source_index_free(&donors[i].index);
            donors[i].loaded = false;
        }
    }
}

static SOURCE_WT_COLD const char *path_basename_ptr(const char *path) {
    size_t len = source_path_trim_len(path);
    for (size_t i = len; i > 0; i--) {
        if (path[i - 1] == '/') {
            return path + i;
        }
    }
    return path;
}

static SOURCE_WT_COLD int find_or_create_admin_dir(
    const char *common_dir,
    const char *base_name,
    bool create,
    char *admin_dir_out,
    size_t admin_sz
) {
    if (source_path_join(admin_dir_out, admin_sz, common_dir, "worktrees") != SOURCE_OK) {
        admin_dir_out[0] = '\0';
        return SOURCE_ERR_FORMAT;
    }
    if (create && source_mkdir_p(admin_dir_out, 0777) != SOURCE_OK) {
        admin_dir_out[0] = '\0';
        return SOURCE_ERR_IO;
    }
    size_t wlen = source_path_trim_len(admin_dir_out);
    if (wlen + 2 >= admin_sz) {
        admin_dir_out[0] = '\0';
        return SOURCE_ERR_FORMAT;
    }
    admin_dir_out[wlen++] = '/';
    char *cb = admin_dir_out + wlen;
    size_t avail = admin_sz - wlen;
    size_t cap = avail < 256 ? avail : 256;
    size_t out_l = 0;
    char prev = '\0';
    for (size_t i = 0; base_name[i] != '\0'; i++) {
        unsigned char c = (unsigned char)base_name[i];
        if (c == '/' || (c == '.' && prev == '.')) {
            continue;
        }
        if (out_l + 1 >= cap) {
            if (avail < 256) {
                admin_dir_out[0] = '\0';
                return SOURCE_ERR_FORMAT;
            }
            break;
        }
        char out_c = (char)c;
        if (c <= 0x20u || c == 0x7fu || strchr("~^:?*[\\", (int)c) != NULL ||
            (c == '{' && prev == '@') || (c == '.' && out_l == 0)) {
            out_c = '-';
        }
        cb[out_l++] = out_c;
        prev = (char)c;
    }
    while (out_l >= 5 && memcmp(cb + out_l - 5, ".lock", 5) == 0) {
        out_l -= 5;
    }
    if (out_l == 0) {
        cb[out_l++] = '-';
    }
    cb[out_l] = '\0';
    size_t base_len = wlen + out_l;
    for (unsigned suffix = 0; suffix < 10000; suffix++) {
        if (suffix > 0) {
            int n = snprintf(admin_dir_out + base_len, admin_sz - base_len, "%u", suffix);
            if (n < 0 || (size_t)n >= admin_sz - base_len) {
                admin_dir_out[0] = '\0';
                return SOURCE_ERR_FORMAT;
            }
        }
        if (create) {
            if (mkdirat(AT_FDCWD, admin_dir_out, 0777) == 0) {
                return SOURCE_OK;
            }
            if (errno != EEXIST) {
                admin_dir_out[0] = '\0';
                return SOURCE_ERR_IO;
            }
        } else {
            struct stat st;
            if (lstat(admin_dir_out, &st) != 0) {
                return SOURCE_OK;
            }
        }
    }
    admin_dir_out[0] = '\0';
    return SOURCE_ERR_EXISTS;
}

static SOURCE_WT_COLD void extract_commit_subject(source_odb *odb, const source_oid *commit_oid, char *subj_out, size_t subj_sz) {
    subj_out[0] = '\0';
    source_obj_type otype = SOURCE_OBJ_NONE;
    uint8_t *data = NULL;
    size_t len = 0;
    if (source_odb_read(odb, commit_oid, &otype, &data, &len) != SOURCE_OK || otype != SOURCE_OBJ_COMMIT) {
        free(data);
        return;
    }
    const char *sep = strstr((const char *)data, "\n\n");
    if (sep != NULL) {
        sep += 2;
        const char *nl = strchr(sep, '\n');
        size_t slen = nl != NULL ? (size_t)(nl - sep) : strlen(sep);
        if (slen >= subj_sz) {
            slen = subj_sz - 1;
        }
        memcpy(subj_out, sep, slen);
        subj_out[slen] = '\0';
    }
    free(data);
}

static SOURCE_WT_NOINLINE int append_reflog_entry(
    const char *log_file,
    source_hash_alg alg,
    const source_oid *old_oid,
    const char *nhex,
    const char *msg,
    char *tmp
) {
    if (source_path_dirname(log_file, tmp, SOURCE_PATH_MAX) != SOURCE_OK ||
        source_mkdir_p(tmp, 0777) != SOURCE_OK) {
        return SOURCE_ERR_IO;
    }
    char ohex[SOURCE_OID_MAX_HEXSZ + 1];
    if (old_oid != NULL) {
        source_oid_to_hex(old_oid, ohex);
    } else {
        source_oid_zero_hex(alg, ohex);
    }
    int n = snprintf(tmp, 768, "%s %s source <source@localhost> %ld +0000\t%s\n", ohex, nhex, (long)time(NULL), msg);
    if (n < 0 || n >= 768) {
        return SOURCE_ERR_FORMAT;
    }
    int fd = open(log_file, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0666);
    if (fd < 0) {
        return SOURCE_ERR_IO;
    }
    int rc = source_write_all(fd, tmp, (size_t)n);
    if (close(fd) != 0 && rc == SOURCE_OK) {
        rc = SOURCE_ERR_IO;
    }
    return rc;
}

static SOURCE_WT_COLD int run_attr_checkout_hybrid(
    const char *wt_git_dir,
    const char *dest_root,
    source_plan *plan,
    char *scratch
) {
    source_buf stdin_paths = {0};
    for (size_t i = 0; i < plan->count; i++) {
        if (plan->entries[i].action == SOURCE_ACT_ATTR_CHECKOUT) {
            if (source_buf_append(&stdin_paths, plan->entries[i].path, plan->entries[i].path_len + 1) != SOURCE_OK) {
                source_buf_free(&stdin_paths);
                return SOURCE_ERR_NOMEM;
            }
        }
    }
    if (stdin_paths.len == 0) {
        source_buf_free(&stdin_paths);
        return SOURCE_OK;
    }
    const char *argv[] = {"--git-dir", wt_git_dir, "--work-tree", dest_root, "checkout-index", "-f", "--stdin", "-z", NULL};
    int rc = source_run_git(dest_root, argv, NULL, NULL, stdin_paths.data, stdin_paths.len);
    source_buf_free(&stdin_paths);
    if (rc != 0) {
        return SOURCE_ERR_IO;
    }
    for (size_t i = 0; i < plan->count; i++) {
        source_target_entry *te = &plan->entries[i];
        if (te->action == SOURCE_ACT_ATTR_CHECKOUT &&
            joined_lstat(dest_root, te->path, scratch, &te->out_stat)) {
            te->has_stat = true;
        }
    }
    return SOURCE_OK;
}

static SOURCE_WT_NOINLINE int write_plan_index(
    const char *index_path,
    int index_version,
    source_hash_alg alg,
    const source_plan *plan
) {
    source_index_entry *out = plan->count > 0 ? calloc(plan->count, sizeof(source_index_entry)) : NULL;
    if (plan->count > 0 && out == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    for (size_t i = 0; i < plan->count; i++) {
        const source_target_entry *te = &plan->entries[i];
        source_index_entry *e = &out[i];
        e->mode = te->mode;
        e->oid = te->oid;
        e->path = te->path;
        e->path_len = te->path_len;
        if (te->action == SOURCE_ACT_SKIP_SPARSE) {
            e->ext_flags = SOURCE_CE_EXT_SKIP_WORKTREE;
        } else if (te->has_stat) {
            source_index_entry_set_stat(e, &te->out_stat);
            if (te->mode == 0160000u) {
                e->file_size = 0;
            }
        }
    }
    int rc = source_index_write(index_path, index_version, alg, out, plan->count, true);
    free(out);
    return rc;
}

_Static_assert(offsetof(source_stats, included_entries) - offsetof(source_stats, cloned_files) == 10 * sizeof(uint64_t), "stats u64 layout");
_Static_assert(offsetof(source_stats, ms_total) - offsetof(source_stats, ms_preflight) == 5 * sizeof(double), "stats double layout");

static SOURCE_WT_COLD const char *read_checkout_head(const char *dest_abs, char *hex) {
    static const char *const argv[] = {
        "--no-lazy-fetch", "--git-dir=.git", "for-each-ref", "--include-root-refs",
        "--format=%(objecttype) %(objectname)", "HEAD", NULL
    };
    source_buf out = {0};
    source_oid oid;
    const char *algorithm = NULL;
    if (source_run_git_trimmed(dest_abs, argv, true, &out) && strncmp(out.data, "commit ", 7) == 0) {
        size_t len = out.len - 7;
        source_hash_alg alg = len == SOURCE_OID_MAX_HEXSZ ? SOURCE_HASH_SHA256 : SOURCE_HASH_SHA1;
        if (source_oid_from_hex(out.data + 7, len, alg, &oid) == SOURCE_OK && !source_oid_is_zero(&oid)) {
            source_oid_to_hex(&oid, hex);
            algorithm = source_hash_name(alg);
        }
    }
    source_buf_free(&out);
    return algorithm;
}

static SOURCE_WT_NOINLINE void emit_json_result(
    const char *dest_abs,
    const char *commit_hex,
    const char *branch_name,
    bool detached,
    const source_stats *stats,
    const char *backend
) {
    source_buf j = {0};
    source_json_append_kv(&j, "{\"ok\":true,\"backend\":", backend);
    source_json_append_kv(&j, ",\"path\":", dest_abs);
    char head[SOURCE_OID_MAX_HEXSZ + 1];
    const char *algorithm = read_checkout_head(dest_abs, head);
    if (algorithm != NULL) {
        (void)source_buf_appendf(&j, ",\"checkout\":{\"head\":\"%s\",\"algorithm\":\"%s\"}", head, algorithm);
    } else if (commit_hex == NULL) {
        static const char *const argv[] = {"--git-dir=.git", "rev-parse", "--show-object-format", NULL};
        source_buf format = {0};
        bool sha256 = source_run_git_trimmed(dest_abs, argv, true, &format) && strcmp(format.data, "sha256") == 0;
        source_buf_free(&format);
        source_oid_zero_hex(sha256 ? SOURCE_HASH_SHA256 : SOURCE_HASH_SHA1, head);
    }
    source_json_append_kv(&j, ",\"commit\":", commit_hex != NULL ? commit_hex : head);
    source_json_append_kv(&j, ",\"branch\":", (detached || branch_name[0] == '\0') ? NULL : branch_name);
    (void)source_buf_appendf(
        &j, ",\"detached\":%s,\"cloned_files\":%" PRIu64 ",\"dir_cloned_subtrees\":%" PRIu64
        ",\"oid_donor_matches\":%" PRIu64 ",\"dedup_cloned_files\":%" PRIu64
        ",\"materialized_files\":%" PRIu64 ",\"symlink_files\":%" PRIu64
        ",\"gitlink_entries\":%" PRIu64 ",\"attr_fallback_files\":%" PRIu64
        ",\"zero_byte_files\":%" PRIu64 ",\"skipped_sparse_files\":%" PRIu64 ",\"included_entries\":%" PRIu64,
        k_tf[detached], stats->cloned_files, stats->dir_cloned_subtrees,
        stats->oid_donor_matches, stats->dedup_cloned_files, stats->materialized_files,
        stats->symlink_files, stats->gitlink_entries, stats->attr_fallback_files,
        stats->zero_byte_files, stats->skipped_sparse_files, stats->included_entries
    );
    source_json_append_kv(&j, ",\"fallback_reason\":", stats->fallback_reason[0] == '\0' ? NULL : stats->fallback_reason);
    (void)source_buf_appendf(
        &j, ",\"timings_ms\":{\"preflight\":%.3f,\"plan\":%.3f,\"register\":%.3f,"
        "\"materialize\":%.3f,\"index\":%.3f,\"total\":%.3f}}\n",
        stats->ms_preflight, stats->ms_plan, stats->ms_register,
        stats->ms_materialize, stats->ms_index, stats->ms_total
    );
    source_flush_buf_stdout(&j);
}

static SOURCE_WT_COLD bool has_git_env_override(void) {
    for (size_t i = 0; i < 4; i++) {
        if (source_getenv_nonempty(k_git_env_vars[i]) != NULL) {
            return true;
        }
    }
    return false;
}

static SOURCE_WT_COLD int is_ambiguous_start_point(
    const char *git_dir,
    const char *common_dir,
    source_hash_alg alg,
    const char *spec
) {
    if (spec == NULL || spec[0] == '\0' ||
        strcmp(spec, "HEAD") == 0 || strcmp(spec, "@") == 0 ||
        strncmp(spec, "refs/", 5) == 0 ||
        strstr(spec, "@{") != NULL ||
        strstr(spec, "..") != NULL) {
        return 0;
    }
    source_oid oid;
    if (source_oid_from_hex(spec, strlen(spec), alg, &oid) == SOURCE_OK) {
        return 0;
    }
    return source_refs_is_ambiguous_name(git_dir, common_dir, alg, spec);
}

static SOURCE_WT_COLD bool has_dwim_remote_branch(const char *repo_cwd, const char *branch, const char *default_remote) {
    if (branch == NULL || branch[0] == '\0' || branch[0] == '/' || strncmp(branch, "refs/", 5) == 0) {
        return false;
    }
    source_buf out = {0};
    static const char *const argv[] = {"for-each-ref", "--format=%(refname)", "refs/remotes", NULL};
    int matches = 0;
    bool default_matched = false;
    if (source_run_git_trimmed(repo_cwd, argv, false, &out)) {
        size_t blen = strlen(branch);
        size_t dlen = default_remote != NULL ? strlen(default_remote) : 0;
        size_t i = 0;
        const uint8_t *lp = NULL;
        size_t l = 0;
        while (source_next_line((const uint8_t *)out.data, out.len, &i, &lp, &l)) {
            const char *line = (const char *)lp;
            const char *slash = (l > 13 && memcmp(line, "refs/remotes/", 13) == 0) ? memchr(line + 13, '/', l - 13) : NULL;
            if (slash != NULL && (size_t)((line + l) - (slash + 1)) == blen && memcmp(slash + 1, branch, blen) == 0) {
                matches++;
                default_matched = default_matched ||
                    (dlen > 0 && (size_t)(slash - (line + 13)) == dlen && memcmp(line + 13, default_remote, dlen) == 0);
            }
        }
    }
    source_buf_free(&out);
    return matches == 1 || default_matched;
}

static SOURCE_WT_COLD void copy_worktree_config_filtered(const char *src_path, const char *dst_path) {
    uint8_t *raw = NULL;
    size_t len = 0;
    if (source_read_entire_file(src_path, &raw, &len) != SOURCE_OK) {
        return;
    }
    int wrc = source_write_file_atomic(dst_path, raw, len, 0666);
    free(raw);
    if (wrc != SOURCE_OK) {
        return;
    }
    const char *argv[7] = {"config", "--file", dst_path, "--unset-all", "core.worktree", NULL, NULL};
    (void)source_run_git_capture(NULL, argv, false, NULL);
    source_buf out = {0};
    argv[3] = "--type=bool";
    argv[4] = "--get";
    argv[5] = "core.bare";
    if (source_run_git_trimmed(NULL, argv, false, &out) && strncmp(out.data, "true", 4) == 0) {
        argv[3] = "--unset-all";
        argv[4] = "core.bare";
        argv[5] = NULL;
        (void)source_run_git_capture(NULL, argv, false, NULL);
    }
    source_buf_free(&out);
}

static SOURCE_WT_COLD int open_wt_lock(const char *common_dir, char *path, bool dry) {
    if (source_path_join(path, SOURCE_PATH_MAX, common_dir, "source-worktree.lock") != SOURCE_OK) {
        path[0] = 0;
        errno = ENAMETOOLONG;
        return -1;
    }
    return open(path, (dry ? O_RDONLY : O_RDWR | O_CREAT) | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0666);
}

static SOURCE_WT_COLD bool record_wt_lock(int fd, char *buf, const char *target) {
    struct stat st;
    if (fstat(fd, &st) != 0) {
        return false;
    }
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1) {
        errno = EINVAL;
        return false;
    }
    int len = snprintf(buf, SOURCE_PATH_MAX, "pid=%d started=%lld target=%.4000s\n",
                       (int)getpid(), (long long)time(NULL), target);
    return len > 0 && len < SOURCE_PATH_MAX && ftruncate(fd, 0) == 0 && pwrite(fd, buf, (size_t)len, 0) == len;
}

static SOURCE_WT_COLD ssize_t prune_read(int admin, const char *name, char *out, size_t cap, struct stat *st) {
    int fd = openat(admin, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        return errno == ENOENT ? 0 : -1;
    }
    ssize_t n = -1;
    if (fstat(fd, st) == 0 && S_ISREG(st->st_mode) && st->st_size > 0 &&
        (uintmax_t)st->st_size < cap && read(fd, out, cap) == st->st_size) {
        n = (ssize_t)st->st_size;
    }
    close(fd);
    return n;
}

static SOURCE_WT_COLD bool same_entry(int parent, const char *name, const struct stat *expected) {
    struct stat st;
    return fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW) == 0 &&
           st.st_dev == expected->st_dev && st.st_ino == expected->st_ino &&
           (S_ISDIR(st.st_mode) || (st.st_size == expected->st_size && st.st_mtime == expected->st_mtime));
}

static SOURCE_WT_COLD bool missing_destination(DIR *admin, bool *incomplete) {
    char raw[SOURCE_PATH_MAX];
    struct stat st;
    int fd = dirfd(admin);
    ssize_t n = prune_read(fd, "gitdir", raw, sizeof(raw), &st);
    *incomplete = n == 0;
    if (*incomplete) {
        struct dirent *ent;
        errno = 0;
        while ((ent = readdir(admin)) != NULL) {
            if (!source_is_dot_dir(ent->d_name) && strcmp(ent->d_name, "locked") != 0) {
                return false;
            }
        }
        return errno == 0;
    }
    if (n < 0 || memchr(raw, 0, (size_t)n)) {
        return false;
    }
    raw[n] = 0;
    source_trim_ws_end(raw);
    struct stat dest;
    return strcmp(path_basename_ptr(raw), ".git") == 0 && source_path_step_parent(raw, sizeof(raw)) &&
           fstatat(fd, raw, &dest, AT_SYMLINK_NOFOLLOW) != 0 && (errno == ENOENT || errno == ENOTDIR) &&
           same_entry(fd, "gitdir", &st);
}

static SOURCE_WT_COLD bool stale_initializing(int fd, time_t cutoff) {
    char raw[16];
    struct stat lock;
    ssize_t n = prune_read(fd, "locked", raw, sizeof(raw), &lock);
    return (n == 12 || n == 13) && memcmp(raw, "initializing\n", (size_t)n) == 0 &&
           lock.st_mtime < cutoff && same_entry(fd, "locked", &lock);
}

static SOURCE_WT_COLD int prune_initializing(
    int parent, const char *name, DIR *admin, time_t cutoff, bool dry, bool verbose
) {
    int fd = dirfd(admin);
    struct stat st;
    bool incomplete;
    if (!fstatat_is(fd, "locked", S_IFREG) || fstat(fd, &st) != 0 ||
        !missing_destination(admin, &incomplete) || !stale_initializing(fd, cutoff) ||
        !same_entry(parent, name, &st)) {
        return 0;
    }
    if (!dry) {
        int rc = incomplete ? unlinkat(fd, "locked", 0) : source_empty_dir(admin);
        if (rc != 0 || !same_entry(parent, name, &st) || unlinkat(parent, name, AT_REMOVEDIR) != 0) {
            return fatal_err("cannot remove worktrees/%s", name);
        }
    }
    if (dry || verbose) {
        fprintf(stderr, "Removing worktrees/%s: stale initializing lock and missing directory\n", name);
    }
    return 0;
}

SOURCE_WT_COLD int source_cmd_prune(char **argv, bool dry, bool verbose, const char *expire) {
    char path[SOURCE_PATH_MAX];
    source_buf info = {0};
    int rc = 0;
    int guard = -1;
    argv[0] = "worktree";
    bool disabled = source_str_eq_ci(expire, "never") || source_str_eq_ci(expire, "false");
    const char *args[] = {"rev-parse", disabled ? "--max-age=0" : path, "--git-common-dir", NULL};
    if ((!disabled && snprintf(path, sizeof(path), "--since=%s", expire) >= SOURCE_PATH_MAX) ||
        source_run_git_capture(NULL, args, true, &info) != 0 || !info.len ||
        info.data[info.len - 1] != '\n' || strncmp(info.data, "--max-age=", 10) != 0) {
        source_buf_free(&info);
        return source_run_git(NULL, (const char *const *)argv, NULL, NULL, NULL, 0);
    }
    info.data[info.len - 1] = 0;
    char *end;
    time_t cutoff = (time_t)strtoll(info.data + 10, &end, 10);
    const char *common = end + 1;
    if (*end != '\n' || !*common) {
        rc = 1;
        goto done;
    }
    if (g_source_cancel) {
        rc = 1;
        goto done;
    }
    guard = open_wt_lock(common, path, dry);
    if ((guard < 0 && !(dry && errno == ENOENT)) ||
        (guard >= 0 && flock(guard, LOCK_EX | LOCK_NB) != 0)) {
        if (errno == EWOULDBLOCK) {
            if (dry || verbose) {
                fputs("Skipping prune: worktree registration busy\n", stderr);
            }
        } else {
            rc = fatal_err("cannot lock worktree registration");
        }
        goto done;
    }
    if (!dry && !record_wt_lock(guard, path, "prune")) {
        rc = fatal_err("cannot record worktree registration lock");
        goto done;
    }
    rc = source_run_git(NULL, (const char *const *)argv, NULL, NULL, NULL, 0);
    if (rc || cutoff <= 0) {
        goto done;
    }
    if (source_str_eq_ci(expire, "now")) {
        cutoff++;
    }
    if (source_path_join(path, sizeof(path), common, "worktrees") != SOURCE_OK) {
        goto done;
    }
    DIR *d = source_opendir_at(AT_FDCWD, path);
    if (d != NULL) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            const char *name = ent->d_name;
            if (source_is_dot_dir(name)) {
                continue;
            }
            DIR *admin = source_opendir_at(dirfd(d), name);
            if (admin == NULL) {
                continue;
            }
            rc = prune_initializing(dirfd(d), name, admin, cutoff, dry, verbose);
            closedir(admin);
            if (rc) {
                break;
            }
        }
        closedir(d);
    }
done:
    if (guard >= 0) {
        close(guard);
    }
    source_buf_free(&info);
    return rc;
}

static SOURCE_WT_NOINLINE int find_existing_ancestor_dir(const char *path, char *out, size_t out_sz, struct stat *st_out) {
    size_t len = strlen(path);
    if (len + 1 > out_sz) {
        return SOURCE_ERR_FORMAT;
    }
    memmove(out, path, len + 1);
    for (;;) {
        if (stat(out, st_out) == 0) {
            return S_ISDIR(st_out->st_mode) ? SOURCE_OK : SOURCE_ERR_IO;
        }
        if (!source_path_step_parent(out, out_sz)) {
            return SOURCE_ERR_NOTFOUND;
        }
    }
}

static SOURCE_WT_NOINLINE void emit_json_error(const char *backend, int exit_code, const char *reason, const char *err) {
    source_buf j = {0};
    (void)source_buf_appendf(&j, "{\"ok\":false,\"backend\":\"%s\",\"exit_code\":%d", backend, exit_code);
    source_json_append_kv(&j, ",\"fallback_reason\":", reason);
    source_json_append_kv(&j, ",\"error\":", err != NULL ? err : "");
    (void)source_buf_append_str(&j, "}\n");
    source_flush_buf_stdout(&j);
}

static SOURCE_WT_NOINLINE int add_error(bool json, const char *reason, const char *msg) {
    if (json) {
        emit_json_error("source", 128, reason, msg);
        return 128;
    }
    return source_error(false, msg != NULL ? msg : "", 128);
}

SOURCE_WT_NOINLINE int source_refuse_require_cow(bool json_out, const char *reason) {
    source_buf b = {0};
    (void)source_buf_appendf(&b, "--require-cow: refusing fallback to git worktree add (%s)", reason);
    (void)add_error(json_out, reason, b.data);
    source_buf_free(&b);
    return 128;
}

static SOURCE_WT_NOINLINE int delegate_git_worktree_add(const source_add_opts *opts, const char *reason, double t_start) {
    if (opts->require_cow) {
        return source_refuse_require_cow(opts->json_output, reason);
    }
    const char **argv = malloc(((size_t)opts->orig_argc + 2) * sizeof(const char *));
    if (argv == NULL) {
        return 1;
    }
    size_t k = 0;
    argv[k++] = "worktree";
    static const char *const k_strip[6] = {"--json", "--include", "--no-include", "--require-cow", "--verify", "--index-version"};
    for (int i = 1; i < opts->orig_argc; i++) {
        const char *a = opts->orig_argv[i];
        int idx = source_str_index(a, k_strip, 6, false);
        if (idx >= 0) {
            i += idx >= 4;
            continue;
        }
        bool eq_opt = false;
        for (int j = 4; j < 6; j++) {
            size_t sl = strlen(k_strip[j]);
            if (strncmp(a, k_strip[j], sl) == 0 && a[sl] == '=') {
                eq_opt = true;
            }
        }
        if (!eq_opt) {
            argv[k++] = a;
        }
    }
    argv[k] = NULL;
    if (!opts->json_output) {
        source_exec_git_worktree((int)k, (char **)argv);
    }
    source_buf out_b = {0}, err_b = {0};
    int rc = source_run_git(NULL, argv, &out_b, &err_b, NULL, 0);
    free(argv);
    if (rc != 0) {
        emit_json_error("git", rc, reason, err_b.len > 0 ? err_b.data : "git worktree add failed");
    } else {
        struct {
            source_stats st;
            char dest_buf[SOURCE_PATH_MAX];
        } *dj = calloc(1, sizeof(*dj));
        if (dj != NULL) {
            dj->st.ms_total = source_now_ms() - t_start;
            source_copy_cstr(dj->st.fallback_reason, sizeof(dj->st.fallback_reason), reason);
            const char *dest_abs =
                source_path_realpath(opts->dest_path, dj->dest_buf, sizeof(dj->dest_buf)) == SOURCE_OK
                    ? dj->dest_buf : opts->dest_path;
            unset_git_env();
            static const char *const sym_argv[] = {"symbolic-ref", "--short", "-q", "HEAD", NULL};
            bool is_detached = !source_run_git_trimmed(dest_abs, sym_argv, false, &out_b);
            emit_json_result(dest_abs, NULL, is_detached ? "" : out_b.data, is_detached, &dj->st, "git");
            free(dj);
        }
    }
    source_buf_free(&err_b);
    source_buf_free(&out_b);
    return rc;
}

static SOURCE_WT_COLD bool is_prev_branch_syntax(const char *s) {
    return s != NULL && (strcmp(s, "-") == 0 || strstr(s, "@{") != NULL);
}

static SOURCE_WT_COLD const char *preflight_delegate_reason(const source_add_opts *opts) {
    if (has_git_env_override()) {
        return "git_env_override";
    }
    if (source_getenv_nonempty("GIT_ATTR_SOURCE") != NULL) {
        return "attr_source";
    }
    if (opts->no_checkout || opts->orphan || opts->tracking_explicit) {
        return "flag_delegated";
    }
    if (is_prev_branch_syntax(opts->commit_ish)) {
        return "prev_branch_syntax";
    }
    if (is_prev_branch_syntax(opts->new_branch)) {
        return "prev_branch_target";
    }
    return NULL;
}

static SOURCE_WT_NOINLINE const char *config_delegate_reason(
    const source_config *cfg,
    const source_config_extra *extra,
    const char *common_dir,
    const char *repo_cwd,
    bool target_mode,
    char *scratch
) {
    static const struct {
        uint16_t off;
        uint8_t is_extra;
        char reason[sizeof("worktree_rel_include")];
    } k_flags[8] = {
        {(uint16_t)offsetof(source_config, has_promisor), 0, "promisor_repo"},
        {(uint16_t)offsetof(source_config, has_config_hooks), 0, "config_hooks"},
        {(uint16_t)offsetof(source_config, has_reftable), 0, "reftable_repo"},
        {(uint16_t)offsetof(source_config_extra, shared_repository), 1, "shared_repository"},
        {(uint16_t)offsetof(source_config_extra, has_attr_tree), 1, "attr_tree"},
        {(uint16_t)offsetof(source_config_extra, ignore_stat), 1, "ignore_stat"},
        {(uint16_t)offsetof(source_config_extra, has_invalid_config), 1, "invalid_config"},
        {(uint16_t)offsetof(source_config_extra, has_worktree_rel_include), 1, "worktree_rel_include"}
    };
    const char *r = NULL;
    for (size_t i = 0; i < 8; i++) {
        const char *base = k_flags[i].is_extra ? (const char *)extra : (const char *)cfg;
        if (*(const bool *)(base + k_flags[i].off)) {
            r = k_flags[i].reason;
            break;
        }
    }
    if (r == NULL && cfg->has_include_if &&
        (target_mode || extra->has_onbranch_include || extra->has_gitdir_include)) {
        r = "include_if_onbranch";
    } else if (r == NULL &&
               (hook_exists_exec(cfg->hooks_path, common_dir, repo_cwd, "post-index-change", scratch) ||
                hook_exists_exec(cfg->hooks_path, common_dir, repo_cwd, "reference-transaction", scratch))) {
        r = "hook_delegated";
    }
    return (target_mode && r != NULL) ? "branch_config_delegated" : r;
}

static SOURCE_WT_COLD void set_cancel_signals(bool install, struct sigaction old_sa[3]) {
    static const int sigs[3] = {SIGINT, SIGTERM, SIGHUP};
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = source_sig_handler;
    if (install) {
        g_source_cancel = 0;
    }
    for (int i = 0; i < 3; i++) {
        sigaction(sigs[i], install ? &sa : &old_sa[i], install ? &old_sa[i] : NULL);
    }
}

static SOURCE_WT_COLD int propagate_cancel(void) {
    int sig = (int)g_source_cancel;
    raise(sig);
    return 128 + sig;
}

static SOURCE_WT_NOINLINE bool join_branch_reflog_path(
    const char *common_dir,
    const char *target_full_ref,
    char *out,
    size_t out_sz
) {
    int n = snprintf(out, out_sz, "%s/logs/%s", common_dir, target_full_ref);
    return n > 0 && (size_t)n < out_sz;
}

static SOURCE_WT_COLD bool reflog_path_writable(
    const char *full_log,
    bool log_exists,
    const struct stat *log_st,
    char *dir
) {
    if (log_exists) {
        return S_ISREG(log_st->st_mode) && access(full_log, W_OK) == 0;
    }
    struct stat anc_st;
    return source_path_dirname(full_log, dir, SOURCE_PATH_MAX) == SOURCE_OK &&
           find_existing_ancestor_dir(dir, dir, SOURCE_PATH_MAX, &anc_st) == SOURCE_OK &&
           access(dir, W_OK) == 0;
}

typedef struct {
    union {
        struct {
            const char *repo_cwd;
            const char *common_dir;
            const char *git_dir;
            const char *cleanup_del_reason;
            size_t donor_count;
            int fail_exit_code;
            bool branch_created;
            bool branch_reset;
            bool dest_created;
            bool admin_created;
            bool relative;
            bool detach;
            bool create_new_branch;
            bool overwrite_branch;
            bool check_admin_change;
            bool src_has_gitdir;
            char target_hex[SOURCE_OID_MAX_HEXSZ + 1];
            source_stats stats;
            source_plan plan;
            source_cow_probe_result probe;
            source_oid head_commit;
            source_oid head_tree;
            source_oid target_commit;
            source_oid target_tree;
            source_config_extra cfg_extra;
            source_config cfg;
            source_repo repo;
        };
        char hdr_pad[7 * SOURCE_PATH_MAX];
    };
    char dest_abs[SOURCE_PATH_MAX];
    union {
        char dest_parent[SOURCE_PATH_MAX];
        char admin_dir[SOURCE_PATH_MAX];
    };
    char target_full_ref[SOURCE_PATH_MAX];
    char target_short_branch[SOURCE_PATH_MAX];
    char resolved_branch_ref[SOURCE_PATH_MAX];
    char planned_admin[SOURCE_PATH_MAX];
    char source_head_full_ref[SOURCE_PATH_MAX];
    char scratch[SOURCE_PATH_MAX];
    char scratch2[SOURCE_PATH_MAX];
    char src_hooks_path[SOURCE_PATH_MAX];
    source_odb odb;
    source_donor_wt donors[MAX_DONORS];
} add_ctx;

_Static_assert(offsetof(add_ctx, cfg.hash_alg) < SOURCE_PATH_MAX, "add_ctx cfg scalars exceed 4096");
_Static_assert(offsetof(add_ctx, dest_abs) == 7 * SOURCE_PATH_MAX, "add_ctx path slots not 4K aligned");

static SOURCE_WT_NOINLINE bool branch_moved_fallback(add_ctx *a) {
    if (a->detach || a->create_new_branch || a->target_full_ref[0] == '\0') {
        return false;
    }
    source_oid cur_branch_oid;
    if (source_refs_resolve_ref(a->git_dir, a->common_dir, a->cfg.hash_alg, a->target_full_ref, &cur_branch_oid) != SOURCE_OK ||
        !source_oid_eq(&cur_branch_oid, &a->target_commit)) {
        a->cleanup_del_reason = "branch_moved_concurrently";
        return true;
    }
    return false;
}

static SOURCE_WT_COLD bool admin_dir_changed(add_ctx *a) {
    if (a->check_admin_change && a->planned_admin[0] != '\0' && strcmp(a->admin_dir, a->planned_admin) != 0) {
        a->cleanup_del_reason = "admin_dir_changed";
        return true;
    }
    return false;
}

static SOURCE_WT_NOINLINE int check_registration(add_ctx *a, const source_add_opts *opts, bool preflight) {
    bool branch = !a->detach && a->target_full_ref[0] != '\0';
    if (preflight && branch && source_read_symref_joined(a->common_dir, a->target_full_ref, NULL, 0)) {
        a->cleanup_del_reason = "symref_branch";
        return SOURCE_ERR_FALLBACK;
    }
    if (a->create_new_branch) {
        if (preflight && source_refs_has_df_conflict(a->common_dir, a->target_full_ref)) {
            (void)fatal_err("cannot lock ref '%s': ref conflict", a->target_full_ref);
            return SOURCE_ERR_EXISTS;
        }
        if (!a->overwrite_branch && source_refs_branch_exists(a->common_dir, a->target_full_ref)) {
            (void)fatal_err("a branch named '%s' already exists", a->target_short_branch);
            return SOURCE_ERR_EXISTS;
        }
    }
    const char *dest = a->dest_abs;
    if (preflight) {
        source_canonicalize_path_best(dest, a->scratch2, SOURCE_PATH_MAX);
        dest = a->scratch2;
    }
    const char *ref = branch && (a->overwrite_branch || opts->force == 0) ? a->target_full_ref : NULL;
    bool locked = false;
    int rc = source_refs_check_worktrees(a->common_dir, ref, !a->cfg.is_bare, dest, &locked, a->scratch);
    if (rc == SOURCE_OK) {
        return rc;
    }
    if (rc != SOURCE_ERR_EXISTS) {
        (void)fatal_err("cannot check worktree registrations");
    } else if (a->scratch[0] != '\0') {
        (void)fatal_err(
            "%s'%s' %sused by worktree at '%s'",
            a->overwrite_branch ? "cannot force update the branch " : "",
            a->target_short_branch,
            a->overwrite_branch ? "" : "is already ",
            a->scratch
        );
    } else if (!preflight) {
        (void)fatal_err("'%s' is already registered as a worktree", opts->dest_path);
    } else if (opts->force >= (locked ? 2 : 1)) {
        a->cleanup_del_reason = "missing_registered_worktree";
        return SOURCE_ERR_FALLBACK;
    } else {
        (void)fatal_err(
            "'%s' is a missing but %s worktree;\nuse 'add %s' to override, or %s'prune' or 'remove' to clear",
            opts->dest_path,
            locked ? "locked" : "already registered",
            locked ? "-f -f" : "-f",
            locked ? "'unlock' and " : ""
        );
    }
    return rc;
}

static SOURCE_WT_COLD long read_wt_holder(int fd, long long *started) {
    char info[128] = {0};
    if (pread(fd, info, sizeof(info) - 1, 0) <= 0 || strncmp(info, "pid=", 4) != 0) {
        return 0;
    }
    char *end;
    errno = 0;
    long pid = strtol(info + 4, &end, 10);
    if (pid <= 0 || pid > INT_MAX || errno != 0 ||
        (*end != '\0' && *end != ' ' && *end != '\n' && *end != '\r' && *end != '\t')) {
        return 0;
    }
    (void)sscanf(end, " started=%10lld", started);
    return pid;
}

static SOURCE_WT_COLD int acquire_wt_lock(add_ctx *a, bool json) {
    source_buf error = {0};
    int fd = open_wt_lock(a->common_dir, a->scratch, false);
    const char *path = a->scratch[0] ? a->scratch : a->common_dir;
    double start = source_now_ms();
    double progress = start;
    long holder = 0;
    long long holder_started = 0;
    int delay = 2;
    while (fd >= 0 && !g_source_cancel) {
        if (flock(fd, LOCK_EX | LOCK_NB) == 0) {
            if (!record_wt_lock(fd, a->scratch2, a->dest_abs)) {
                break;
            }
            return fd;
        }
        if (errno != EWOULDBLOCK && errno != EINTR) {
            break;
        }
        long long started = 0;
        long pid = read_wt_holder(fd, &started);
        double observed = source_now_ms();
        if (pid != 0) {
            if (holder != 0 && (pid != holder || started != holder_started)) {
                progress = observed;
            }
            holder = pid;
            holder_started = started;
        }
        double waited = observed - start;
        if (observed - progress >= 5000 || waited >= 30000) {
            (void)source_buf_appendf(&error, "cannot lock worktree registration at %s after %.0f ms", path, waited);
            if (pid != 0) {
                bool alive = kill((pid_t)pid, 0) == 0 || errno == EPERM;
                (void)source_buf_appendf(&error, "; holder pid=%ld (%s)", pid, alive ? "alive" : "stale");
                long long now = (long long)time(NULL);
                if (started > 0 && started <= now) {
                    (void)source_buf_appendf(&error, " age=%llds", now - started);
                }
            } else {
                (void)source_buf_append_str(&error, "; holder unknown");
            }
            break;
        }
        (void)poll(NULL, 0, delay);
        if (delay < 8) {
            delay *= 2;
        }
    }
    if (!g_source_cancel) {
        if (error.len == 0) {
            (void)source_buf_appendf(&error, "cannot lock worktree registration at %s: %s", path, strerror(errno));
        }
        a->fail_exit_code = add_error(json, NULL, error.data);
    }
    source_buf_free(&error);
    if (fd >= 0) {
        close(fd);
    }
    return -1;
}

static SOURCE_WT_COLD bool target_tree_has_delegated_hook(const source_config *cfg, const source_plan *plan) {
    const char *hp = cfg->hooks_path;
    if (hp[0] == '\0' || hp[0] == '/') {
        return false;
    }
    while (hp[0] == '.' && hp[1] == '/') {
        hp += 2;
    }
    size_t hlen = strlen(hp);
    while (hlen > 0 && hp[hlen - 1] == '/') {
        hlen--;
    }
    if (hlen == 1 && hp[0] == '.') {
        hlen = 0;
    }
    static const char *const names[2] = {"post-index-change", "reference-transaction"};
    for (size_t pi = 0; pi < plan->count; pi++) {
        const source_target_entry *pe = &plan->entries[pi];
        if ((pe->mode & 0111u) == 0 && !S_ISLNK(pe->mode)) {
            continue;
        }
        size_t mlen = pe->path_len < hlen ? pe->path_len : hlen;
        if (mlen > 0 && memcmp(pe->path, hp, mlen) != 0) {
            continue;
        }
        if (hlen == 0 || (pe->path_len > hlen && pe->path[hlen] == '/')) {
            if (source_str_index(pe->path + (hlen > 0 ? hlen + 1 : 0), names, 2, false) >= 0) {
                return true;
            }
        } else if (S_ISLNK(pe->mode) && pe->path_len > 0 && (pe->path_len == hlen || hp[pe->path_len] == '/')) {
            return true;
        }
    }
    return false;
}

static SOURCE_WT_COLD int register_worktree_git(add_ctx *a, const source_add_opts *opts) {
    const char *reg_argv[24];
    size_t rk = 0;
    reg_argv[rk++] = "worktree";
    reg_argv[rk++] = "add";
    reg_argv[rk++] = "--no-checkout";
    if (opts->quiet || opts->json_output) {
        reg_argv[rk++] = "-q";
    }
    if (opts->relative_paths_explicit) {
        reg_argv[rk++] = "--relative-paths";
    }
    if (opts->force > 0) {
        reg_argv[rk++] = "-f";
        if (opts->force > 1) {
            reg_argv[rk++] = "-f";
        }
    }
    if (opts->lock) {
        reg_argv[rk++] = "--lock";
        if (opts->lock_reason != NULL) {
            reg_argv[rk++] = "--reason";
            reg_argv[rk++] = opts->lock_reason;
        }
    }
    if (a->detach) {
        reg_argv[rk++] = "--detach";
    } else {
        reg_argv[rk++] = "--no-guess-remote";
        if (a->create_new_branch) {
            reg_argv[rk++] = a->overwrite_branch ? "-B" : "-b";
            reg_argv[rk++] = a->target_short_branch;
        }
    }
    reg_argv[rk++] = "--";
    reg_argv[rk++] = a->dest_abs;
    reg_argv[rk++] = (a->detach || a->create_new_branch) ? a->target_hex : a->target_short_branch;
    reg_argv[rk] = NULL;
    int grc = source_run_git_capture(a->repo_cwd, reg_argv, false, NULL);
    if (grc != 0) {
        a->fail_exit_code = grc;
        return SOURCE_ERR_GENERIC;
    }
    a->dest_created = true;
    a->branch_created = a->create_new_branch && !a->overwrite_branch;
    a->branch_reset = a->overwrite_branch;
    if (source_read_dotgit_gitdir(a->dest_abs, a->admin_dir, sizeof(a->admin_dir)) <= 0 ||
        source_path_realpath(a->admin_dir, a->admin_dir, sizeof(a->admin_dir)) != SOURCE_OK) {
        return SOURCE_ERR_IO;
    }
    a->admin_created = true;
    if (admin_dir_changed(a) || branch_moved_fallback(a)) {
        return SOURCE_ERR_FALLBACK;
    }
    return SOURCE_OK;
}

static SOURCE_WT_COLD int register_worktree_native(add_ctx *a, const source_add_opts *opts) {
    int rc = check_registration(a, opts, false);
    if (rc != SOURCE_OK) {
        a->fail_exit_code = 128;
        return rc;
    }

    const char *bname = path_basename_ptr(a->dest_abs);
    if (find_or_create_admin_dir(a->common_dir, bname, true, a->admin_dir, sizeof(a->admin_dir)) != SOURCE_OK) {
        return SOURCE_ERR_IO;
    }
    a->admin_created = true;
    if (admin_dir_changed(a)) {
        return SOURCE_ERR_FALLBACK;
    }

    if (write_joined_file(a->admin_dir, "locked", "initializing\n", 13) != SOURCE_OK ||
        mkdirat(AT_FDCWD, a->dest_abs, 0777) != 0) {
        return SOURCE_ERR_IO;
    }
    a->dest_created = true;

    if (write_joined_file(a->admin_dir, "commondir", "../..\n", 6) != SOURCE_OK ||
        write_joined_fmt(a->dest_abs, ".git", "gitdir: %s\n", a->admin_dir) != SOURCE_OK) {
        return SOURCE_ERR_IO;
    }

    if (a->create_new_branch) {
        source_oid old_branch_oid;
        bool had_old_branch = a->overwrite_branch &&
            source_refs_resolve_ref(a->git_dir, a->common_dir, a->cfg.hash_alg, a->target_full_ref, &old_branch_oid) == SOURCE_OK;
        char *full_log = a->scratch;
        bool need_log = false;
        if (join_branch_reflog_path(a->common_dir, a->target_full_ref, full_log, SOURCE_PATH_MAX)) {
            struct stat log_st;
            bool log_exists = stat(full_log, &log_st) == 0;
            bool want_log = log_exists || (a->cfg_extra.log_all_ref_updates_explicit
                ? a->cfg_extra.log_all_ref_updates
                : !a->repo.is_bare);
            need_log = want_log && (!had_old_branch || !source_oid_eq(&old_branch_oid, &a->target_commit));
            if (need_log && !reflog_path_writable(full_log, log_exists, &log_st, a->scratch2)) {
                a->cleanup_del_reason = "reflog_unwritable";
                return SOURCE_ERR_FALLBACK;
            }
        }
        if (source_refs_write_branch(a->common_dir, a->target_full_ref, &a->target_commit, a->overwrite_branch) != SOURCE_OK) {
            a->fail_exit_code = fatal_err("a branch named '%s' already exists", a->target_short_branch);
            return SOURCE_ERR_EXISTS;
        }
        a->branch_created = !had_old_branch;
        a->branch_reset = had_old_branch;
        if (need_log) {
            const char *from_desc = opts->commit_ish != NULL ? opts->commit_ish : "HEAD";
            snprintf(a->scratch2, 512, "branch: %s %s", had_old_branch ? "Reset to" : "Created from", from_desc);
            if (append_reflog_entry(full_log, a->cfg.hash_alg, had_old_branch ? &old_branch_oid : NULL, a->target_hex, a->scratch2, a->planned_admin) != SOURCE_OK) {
                if (had_old_branch) {
                    (void)source_refs_write_branch(a->common_dir, a->target_full_ref, &old_branch_oid, true);
                }
                return SOURCE_ERR_IO;
            }
        }
    }

    rc = write_joined_fmt(
        a->admin_dir,
        "HEAD",
        a->detach ? "%s\n" : "ref: %s\n",
        a->detach ? a->target_hex : a->target_full_ref);
    return rc == SOURCE_OK ? write_joined_fmt(a->admin_dir, "gitdir", "%s/.git\n", a->dest_abs) : rc;
}

static SOURCE_WT_COLD int initialize_worktree_native(add_ctx *a) {
    if (branch_moved_fallback(a)) {
        return SOURCE_ERR_FALLBACK;
    }

    if ((!a->cfg_extra.log_all_ref_updates_explicit || a->cfg_extra.log_all_ref_updates) &&
        source_path_join(a->scratch, SOURCE_PATH_MAX, a->admin_dir, "logs/HEAD") == SOURCE_OK) {
        (void)append_reflog_entry(a->scratch, a->cfg.hash_alg, NULL, a->target_hex, "reset: moving to HEAD", a->scratch2);
    }

    if (a->cfg.worktree_config &&
        source_path_join(a->scratch, SOURCE_PATH_MAX, a->git_dir, "config.worktree") == SOURCE_OK &&
        source_path_join(a->scratch2, SOURCE_PATH_MAX, a->admin_dir, "config.worktree") == SOURCE_OK) {
        copy_worktree_config_filtered(a->scratch, a->scratch2);
    }
    if (a->cfg.sparse_checkout) {
        uint8_t *sc_raw = NULL;
        size_t sc_len = 0;
        if (source_read_joined_file(a->git_dir, "info/sparse-checkout", &sc_raw, &sc_len) != SOURCE_OK) {
            (void)source_read_joined_file(a->common_dir, "info/sparse-checkout", &sc_raw, &sc_len);
        }
        if (sc_raw != NULL) {
            if (source_path_join(a->scratch, SOURCE_PATH_MAX, a->admin_dir, "info") == SOURCE_OK &&
                source_mkdir_p(a->scratch, 0777) == SOURCE_OK) {
                (void)write_joined_file(a->scratch, "sparse-checkout", sc_raw, sc_len);
            }
            free(sc_raw);
        }
    }
    return SOURCE_OK;
}

static SOURCE_WT_COLD const char *upstream_ref_for_new_branch(const add_ctx *a, const source_add_opts *opts) {
    const char *up_ref = a->resolved_branch_ref;
    if (up_ref[0] == '\0' &&
        (opts->commit_ish == NULL || strcmp(opts->commit_ish, "HEAD") == 0 || strcmp(opts->commit_ish, "@") == 0) &&
        strncmp(a->source_head_full_ref, "refs/heads/", 11) == 0) {
        up_ref = a->source_head_full_ref;
    }
    const char *rslash = strncmp(up_ref, "refs/remotes/", 13) == 0 ? strchr(up_ref + 13, '/') : NULL;
    bool is_remote = rslash != NULL && source_lines_contain(
        a->cfg_extra.configured_remotes,
        a->cfg_extra.configured_remotes_len,
        up_ref + 13,
        (size_t)(rslash - (up_ref + 13))
    );
    source_auto_setup_merge m = a->cfg_extra.auto_setup_merge;
    bool ok = (m == SOURCE_ASM_TRUE && is_remote) ||
              (m == SOURCE_ASM_ALWAYS && (is_remote || strncmp(up_ref, "refs/heads/", 11) == 0)) ||
              (m == SOURCE_ASM_SIMPLE && is_remote && strcmp(rslash + 1, a->target_short_branch) == 0);
    return ok ? up_ref : NULL;
}

static SOURCE_WT_COLD int run_set_upstream(
    const char *repo_cwd,
    const char *up_ref,
    const char *target_short_branch
) {
    const char *up_argv[] = {"branch", "-q", "--set-upstream-to", up_ref, target_short_branch, NULL};
    return source_run_git_capture(repo_cwd, up_argv, false, NULL);
}

static SOURCE_WT_COLD void finalize_worktree_lock(const char *admin_dir, const source_add_opts *opts) {
    if (!opts->lock) {
        (void)source_joined_unlink(admin_dir, "locked");
        return;
    }
    if (opts->lock_reason == NULL || opts->lock_reason[0] == '\0') {
        (void)write_joined_file(admin_dir, "locked", "", 0);
    } else {
        (void)write_joined_fmt(admin_dir, "locked", "%s\n", opts->lock_reason);
    }
}

static SOURCE_WT_COLD void emit_add_summary(add_ctx *a, const source_add_opts *opts, int hook_rc) {
    if (opts->json_output) {
        if (hook_rc != 0) {
            emit_json_error("source", hook_rc, NULL, "post-checkout hook failed");
        } else {
            emit_json_result(a->dest_abs, a->target_hex, a->target_short_branch, a->detach, &a->stats, "source");
        }
    } else if (!opts->quiet) {
        extract_commit_subject(&a->odb, &a->target_commit, a->scratch, 256);
        fprintf(
            stderr,
            "Preparing worktree (%s%.*s%s)\nHEAD is now at %.7s %s\n",
            a->detach ? "detached HEAD " : (a->create_new_branch ? "new branch '" : "checking out '"),
            a->detach ? 7 : (int)strlen(a->target_short_branch),
            a->detach ? a->target_hex : a->target_short_branch,
            a->detach ? "" : "'",
            a->target_hex,
            a->scratch
        );
    }
}

static SOURCE_WT_NOINLINE double stamp_ms(double *prev) {
    double now = source_now_ms();
    double dt = now - *prev;
    *prev = now;
    return dt;
}

SOURCE_WT_COLD int source_cmd_add(const source_add_opts *opts) {
    double t_start = opts->json_output ? source_now_ms() : 0;
    double t_prev = t_start;
    source_bump_nofile();

    if (opts->dest_path == NULL || opts->dest_path[0] == '\0') {
        return fatal_err("missing worktree path");
    }
    if (opts->detach && opts->new_branch != NULL) {
        return fatal_err("options '-b', '-B', and '--detach' cannot be used together");
    }
    const char *del_reason = preflight_delegate_reason(opts);
    if (del_reason != NULL) {
        return delegate_git_worktree_add(opts, del_reason, t_start);
    }

    add_ctx *a = calloc(1, sizeof(*a));
    if (a == NULL) {
        return 1;
    }
    int ret = 128;
    bool odb_open = false;
    bool plan_built = false;

    if (source_repo_discover(NULL, &a->repo) != SOURCE_OK) {
        ret = fatal_err("not a git repository (or any of the parent directories): .git");
        goto out;
    }

    a->common_dir = a->repo.common_dir;
    a->git_dir = a->repo.git_dir;
    const char *repo_cwd = a->repo.is_bare ? a->git_dir : a->repo.top_level;
    a->repo_cwd = repo_cwd;

    (void)source_read_head_symref(
        a->git_dir,
        a->scratch,
        sizeof(a->scratch),
        a->source_head_full_ref,
        sizeof(a->source_head_full_ref)
    );

    (void)source_config_load(
        a->git_dir,
        a->common_dir,
        repo_cwd,
        a->scratch[0] != '\0' ? a->scratch : NULL,
        &a->cfg,
        &a->cfg_extra
    );
    del_reason = config_delegate_reason(&a->cfg, &a->cfg_extra, a->common_dir, repo_cwd, false, a->scratch);
    if (del_reason != NULL) {
        goto do_delegate;
    }
    const char *src_hooks = a->cfg.hooks_path;
    a->src_has_gitdir = a->cfg_extra.has_gitdir_include;

    if (source_path_make_abs(opts->dest_path, a->dest_abs, sizeof(a->dest_abs)) != SOURCE_OK) {
        ret = fatal_err("invalid destination path");
        goto out;
    }

    struct stat dst_st;
    if (lstat(a->dest_abs, &dst_st) == 0) {
        del_reason = "existing_destination";
        goto do_delegate;
    }

    if (source_path_dirname(a->dest_abs, a->dest_parent, sizeof(a->dest_parent)) != SOURCE_OK) {
        ret = fatal_err("invalid destination parent");
        goto out;
    }

    struct stat dest_parent_st;
    if (find_existing_ancestor_dir(a->dest_parent, a->scratch, sizeof(a->scratch), &dest_parent_st) != SOURCE_OK) {
        del_reason = "dest_parent_stat";
        goto do_delegate;
    }

    a->donor_count = load_donors(&a->repo, &a->cfg, dest_parent_st.st_dev, a->cfg.hash_alg, a->donors, a->scratch2, a->target_full_ref, a->resolved_branch_ref);
    a->target_full_ref[0] = '\0';
    a->resolved_branch_ref[0] = '\0';
    if (a->repo.is_bare && a->donor_count == 0) {
        del_reason = "bare_repo_no_donor";
        goto do_delegate;
    }

    const char *probe_donor_dir = a->donor_count > 0 ? a->donors[0].root_dir : repo_cwd;
#if defined(__APPLE__)
    if (!source_cow_probe_fast(probe_donor_dir, a->scratch, &a->probe)) {
        (void)source_cow_probe(probe_donor_dir, a->scratch, &a->probe);
    }
#else
    (void)source_cow_probe_add(probe_donor_dir, a->scratch, &a->probe);
#endif
    const char *allow_copy = getenv("SOURCE_ALLOW_COPY_FALLBACK");
    if (!a->probe.supported && (opts->require_cow || !(allow_copy != NULL && strcmp(allow_copy, "1") == 0))) {
        del_reason = a->probe.detail[0] != '\0' ? a->probe.detail : "cow_unsupported";
        goto do_delegate;
    }

    a->relative = opts->relative_paths_explicit ? opts->relative_paths_value : a->cfg.relative_worktrees;

    if (opts->json_output) {
        a->stats.ms_preflight = stamp_ms(&t_prev);
    }

    if (source_odb_open(&a->odb, a->common_dir, a->cfg.hash_alg) != SOURCE_OK) {
        del_reason = "odb_open_failed";
        goto do_delegate;
    }
    odb_open = true;

    if (a->odb.has_promisor_pack) {
        del_reason = "promisor_repo";
        goto do_delegate;
    }

    bool have_head = false;
    if (source_refs_read_head(a->git_dir, a->common_dir, a->cfg.hash_alg, &a->head_commit, NULL, 0) == SOURCE_OK &&
        source_refs_commit_tree(&a->odb, &a->head_commit, &a->head_tree, NULL, NULL) == SOURCE_OK) {
        have_head = true;
    }

    a->detach = opts->detach;
    const char *spec = opts->commit_ish != NULL ? opts->commit_ish : "HEAD";

    if (!have_head && !a->detach && opts->commit_ish == NULL) {
        del_reason = "unborn_head";
        goto do_delegate;
    }

    const char *branch_src = NULL;
    if (opts->new_branch != NULL) {
        a->detach = false;
        a->create_new_branch = true;
        a->overwrite_branch = opts->force_branch;
        branch_src = opts->new_branch;
    } else if (!a->detach && opts->commit_ish == NULL) {
        branch_src = path_basename_ptr(a->dest_abs);
    } else if (!a->detach && opts->commit_ish != NULL &&
               strncmp(opts->commit_ish, "refs/", 5) != 0 &&
               source_refs_branch_exists(a->common_dir, opts->commit_ish)) {
        branch_src = opts->commit_ish;
    }
    if (branch_src != NULL) {
        source_copy_cstr(a->target_short_branch, sizeof(a->target_short_branch), branch_src);
        snprintf(a->target_full_ref, sizeof(a->target_full_ref), "refs/heads/%s", branch_src);
        if (opts->new_branch == NULL) {
            if (opts->commit_ish != NULL || source_refs_branch_exists(a->common_dir, a->target_full_ref)) {
                a->create_new_branch = false;
                spec = a->target_full_ref;
            } else if (a->cfg_extra.guess_remote) {
                del_reason = "guess_remote";
                goto do_delegate;
            } else {
                a->create_new_branch = true;
                spec = "HEAD";
            }
        }
    }

    if (a->create_new_branch && !source_refs_is_valid_branch_name(a->target_short_branch)) {
        ret = fatal_err("'%s' is not a valid branch name", a->target_short_branch);
        goto out;
    }
    if (opts->new_branch != NULL && opts->commit_ish != NULL) {
        int amb = is_ambiguous_start_point(a->git_dir, a->common_dir, a->cfg.hash_alg, opts->commit_ish);
        if (amb > 0) {
            (void)fatal_err("ambiguous object name: '%s'", opts->commit_ish);
            ret = 255;
            goto out;
        }
        if (amb < 0) {
            del_reason = "ref_fallback";
            goto do_delegate;
        }
    }

    if (source_refs_resolve_commitish(
            a->git_dir,
            a->common_dir,
            repo_cwd,
            &a->odb,
            spec,
            &a->target_commit,
            &a->target_tree,
            a->resolved_branch_ref,
            sizeof(a->resolved_branch_ref)) != SOURCE_OK) {
        if (opts->new_branch == NULL && !a->detach && opts->commit_ish != NULL &&
            (a->cfg_extra.has_custom_fetch ||
             has_dwim_remote_branch(repo_cwd, opts->commit_ish, a->cfg_extra.default_remote))) {
            del_reason = "guess_remote";
            goto do_delegate;
        }
        ret = fatal_err("invalid reference: %s", spec);
        goto out;
    }
    source_oid_to_hex(&a->target_commit, a->target_hex);

    if (opts->new_branch == NULL && !a->detach && opts->commit_ish != NULL && a->target_full_ref[0] == '\0') {
        if (strncmp(a->resolved_branch_ref, "refs/heads/", 11) == 0 &&
            strcmp(a->resolved_branch_ref + 11, opts->commit_ish) == 0) {
            source_copy_cstr(a->target_full_ref, sizeof(a->target_full_ref), a->resolved_branch_ref);
            source_copy_cstr(a->target_short_branch, sizeof(a->target_short_branch), a->resolved_branch_ref + 11);
        } else {
            a->detach = true;
        }
    }

    const char *up_ref = NULL;
    if (a->create_new_branch) {
        if (a->cfg_extra.auto_setup_merge == SOURCE_ASM_INHERIT) {
            del_reason = "auto_setup_merge_inherit";
            goto do_delegate;
        }
        if (a->cfg_extra.has_custom_fetch && a->cfg_extra.auto_setup_merge != SOURCE_ASM_FALSE) {
            del_reason = "custom_fetch_tracking";
            goto do_delegate;
        }
        up_ref = upstream_ref_for_new_branch(a, opts);
        if (up_ref != NULL && source_joined_stat(a->common_dir, "config.lock", NULL, false)) {
            del_reason = "config_locked";
            goto do_delegate;
        }
    }

    if (a->cfg_extra.has_onbranch_include || a->cfg_extra.has_gitdir_include) {
        source_copy_cstr(a->src_hooks_path, sizeof(a->src_hooks_path), a->cfg.hooks_path);
        src_hooks = a->src_hooks_path;
        const char *match_gd = a->git_dir;
        if (find_or_create_admin_dir(a->common_dir, path_basename_ptr(a->dest_abs), false, a->planned_admin, sizeof(a->planned_admin)) == SOURCE_OK) {
            match_gd = a->planned_admin;
        }
        (void)source_config_load_target(
            a->git_dir,
            match_gd,
            a->common_dir,
            repo_cwd,
            (!a->detach && a->target_short_branch[0] != '\0') ? a->target_short_branch : NULL,
            &a->cfg,
            &a->cfg_extra
        );
        del_reason = config_delegate_reason(&a->cfg, &a->cfg_extra, a->common_dir, repo_cwd, true, a->scratch);
        if (del_reason != NULL) {
            goto do_delegate;
        }
    }

    int brc = check_registration(a, opts, true);
    if (brc != SOURCE_OK) {
        del_reason = a->cleanup_del_reason;
        goto out;
    }

    int rc = source_plan_build(
        &a->cfg,
        &a->odb,
        a->common_dir,
        a->git_dir,
        repo_cwd,
        have_head ? &a->head_tree : NULL,
        &a->target_commit,
        &a->target_tree,
        a->donors,
        a->donor_count,
        &a->plan
    );
    if (rc != SOURCE_OK) {
        del_reason = "plan_build_fallback";
        goto do_delegate;
    }
    plan_built = true;

    if (target_tree_has_delegated_hook(&a->cfg, &a->plan)) {
        del_reason = "target_tree_hook";
        goto do_delegate;
    }

    if (source_mkdir_p(a->dest_parent, 0777) != SOURCE_OK) {
        ret = fatal_err("could not create parent directory '%s'", a->dest_parent);
        goto out;
    }

    if (source_path_realpath(a->dest_parent, a->dest_parent, sizeof(a->dest_parent)) == SOURCE_OK &&
        source_path_join(a->scratch, sizeof(a->scratch), a->dest_parent, path_basename_ptr(a->dest_abs)) == SOURCE_OK) {
        source_copy_cstr(a->dest_abs, sizeof(a->dest_abs), a->scratch);
    }

    if (opts->json_output) {
        a->stats.ms_plan = stamp_ms(&t_prev);
    }

    struct sigaction old_sa[3];
    set_cancel_signals(true, old_sa);

    a->cleanup_del_reason = "materialize_fallback";
    a->check_admin_change = a->src_has_gitdir || a->cfg_extra.has_gitdir_include;
    a->admin_dir[0] = '\0';

    int lock_fd = -1;
    if (!a->relative) {
        lock_fd = acquire_wt_lock(a, opts->json_output);
        if (lock_fd < 0) {
            goto cleanup_fail;
        }
    }
    rc = a->relative ? register_worktree_git(a, opts) : register_worktree_native(a, opts);
    if (rc != SOURCE_OK || g_source_cancel) {
        goto cleanup_fail;
    }
    if (lock_fd >= 0) {
        close(lock_fd);
        lock_fd = -1;
        rc = initialize_worktree_native(a);
        if (rc != SOURCE_OK || g_source_cancel) {
            goto cleanup_fail;
        }
    }

    (void)write_joined_fmt(a->admin_dir, "ORIG_HEAD", "%s\n", a->target_hex);

    if (up_ref != NULL) {
        int uprc = run_set_upstream(repo_cwd, up_ref, a->target_short_branch);
        if (uprc != 0) {
            a->fail_exit_code = uprc > 0 ? uprc : 128;
            rc = SOURCE_ERR_IO;
            goto cleanup_fail;
        }
    }

    if (opts->json_output) {
        a->stats.ms_register = stamp_ms(&t_prev);
    }

    rc = source_cow_materialize(
        &a->cfg,
        opts,
        &a->odb,
        a->donors,
        a->donor_count,
        a->dest_abs,
        &a->plan,
        &a->stats,
        &g_source_cancel
    );
    if (rc != SOURCE_OK || g_source_cancel != 0) {
        goto cleanup_fail;
    }

    if (opts->json_output) {
        a->stats.ms_materialize = stamp_ms(&t_prev);
    }

    int index_ver = opts->index_version_override != 0
        ? opts->index_version_override
        : (a->cfg.index_version_explicit ? a->cfg.index_version : 4);

    if (source_path_join(a->scratch, sizeof(a->scratch), a->admin_dir, "index") != SOURCE_OK) {
        rc = SOURCE_ERR_FORMAT;
        goto cleanup_fail;
    }

    for (int pass = 0; ; pass++) {
        rc = write_plan_index(a->scratch, index_ver, a->cfg.hash_alg, &a->plan);
        if (rc != SOURCE_OK || g_source_cancel) {
            goto cleanup_fail;
        }
        if (pass > 0 || a->plan.attr_checkout_count == 0) {
            break;
        }
        rc = run_attr_checkout_hybrid(a->admin_dir, a->dest_abs, &a->plan, a->scratch2);
        if (rc != SOURCE_OK || g_source_cancel) {
            goto cleanup_fail;
        }
    }

    if (branch_moved_fallback(a)) {
        rc = SOURCE_ERR_FALLBACK;
        goto cleanup_fail;
    }

    if (opts->json_output) {
        a->stats.ms_index = stamp_ms(&t_prev);
    }

    if (g_source_cancel) {
        goto cleanup_fail;
    }
    if (!a->relative) {
        finalize_worktree_lock(a->admin_dir, opts);
    }

    bool do_include = opts->include_explicit ? opts->include_ignored : a->cfg.auto_include;
    if (do_include && !a->repo.is_bare && a->repo.top_level[0] != '\0') {
        (void)apply_include_file(a->repo.top_level, a->git_dir, a->dest_abs, a->admin_dir, a->cfg.hash_alg, &a->stats.included_entries);
    }

    int hook_rc = 0;
    if (hook_exists_exec(src_hooks, a->common_dir, repo_cwd, "post-checkout", a->scratch)) {
        hook_rc = run_post_checkout_hook(a->scratch, a->dest_abs, a->cfg.hash_alg, a->target_hex, opts->json_output, a->scratch2);
    }

    set_cancel_signals(false, old_sa);
    if (g_source_cancel) {
        ret = propagate_cancel();
        goto out;
    }
    if (opts->json_output) {
        a->stats.ms_total = source_now_ms() - t_start;
    }
    emit_add_summary(a, opts, hook_rc);
    ret = hook_rc;
    goto out;

cleanup_fail:
    bool branch_delete_failed = false;
    if (a->branch_created && a->target_full_ref[0] != '\0') {
        const char *argv[] = {"update-ref", "--no-deref", "-d", a->target_full_ref, a->target_hex, NULL};
        branch_delete_failed = source_run_git_capture(a->repo_cwd, argv, true, NULL) != 0;
    }
    if (a->dest_created) {
        (void)source_rm_rf(a->dest_abs);
    }
    if (a->admin_created && a->admin_dir[0] != '\0') {
        (void)source_rm_rf(a->admin_dir);
    }
    if (lock_fd >= 0) {
        close(lock_fd);
    }
    set_cancel_signals(false, old_sa);

    if (g_source_cancel) {
        ret = propagate_cancel();
        goto out;
    }
    if (a->fail_exit_code != 0) {
        ret = a->fail_exit_code;
        goto out;
    }
    if (rc == SOURCE_ERR_NOTFOUND || rc == SOURCE_ERR_FORMAT || a->branch_reset || branch_delete_failed) {
        ret = add_error(opts->json_output, NULL, "failed to materialize worktree");
        goto out;
    }
    del_reason = a->cleanup_del_reason;

do_delegate:
out:
    if (plan_built) {
        source_plan_free(&a->plan);
    }
    free_donors(a->donors, a->donor_count);
    if (odb_open) {
        source_odb_close(&a->odb);
    }
    if (del_reason != NULL) {
        ret = delegate_git_worktree_add(opts, del_reason, t_start);
    }
    free(a);
    return ret;
}
SOURCE_WT_COLD int source_cmd_include(const char *dest_wt_path, bool json_output) {
    struct {
        source_config cfg;
        char dest_abs[SOURCE_PATH_MAX];
        source_repo repo;
        source_repo dest_repo;
    } *w = calloc(1, sizeof(*w));
    if (w == NULL) {
        return 1;
    }
    int rc = 0;
    if (source_repo_discover(NULL, &w->repo) != SOURCE_OK || w->repo.is_bare) {
        rc = fatal_err("not in a git worktree");
    } else if (source_path_realpath(dest_wt_path, w->dest_abs, sizeof(w->dest_abs)) != SOURCE_OK) {
        rc = fatal_err("destination path '%s' does not exist", dest_wt_path);
    } else {
        (void)source_config_load(w->repo.git_dir, w->repo.common_dir, w->repo.top_level, NULL, &w->cfg, NULL);
        const char *dest_git_dir =
            (source_repo_discover(w->dest_abs, &w->dest_repo) == SOURCE_OK && !w->dest_repo.is_bare)
                ? w->dest_repo.git_dir : NULL;
        uint64_t count = 0;
        (void)apply_include_file(w->repo.top_level, w->repo.git_dir, w->dest_abs, dest_git_dir, w->cfg.hash_alg, &count);
        if (json_output) {
            source_buf j = {0};
            source_json_append_kv(&j, "{\"ok\":true,\"path\":", w->dest_abs);
            (void)source_buf_appendf(&j, ",\"included_entries\":%llu}\n", (unsigned long long)count);
            source_flush_buf_stdout(&j);
        } else {
            printf("Cloned %llu ignored cache entries into %s\n", (unsigned long long)count, w->dest_abs);
        }
    }
    free(w);
    return rc;
}

SOURCE_WT_COLD int source_cmd_doctor(bool json_output) {
    source_bump_nofile();
    struct {
        source_cow_probe_result probe;
        source_config cfg;
        char cwd[SOURCE_PATH_MAX];
        source_repo repo;
    } *d = calloc(1, sizeof(*d));
    if (d == NULL || getcwd(d->cwd, sizeof(d->cwd)) == NULL) {
        free(d);
        return 1;
    }
    bool in_repo = source_repo_discover(d->cwd, &d->repo) == SOURCE_OK;
    if (in_repo) {
        (void)source_config_load(d->repo.git_dir, d->repo.common_dir, d->repo.is_bare ? d->repo.git_dir : d->repo.top_level, NULL, &d->cfg, NULL);
    }
    const char *probe_dir = (in_repo && !d->repo.is_bare) ? d->repo.top_level : d->cwd;
    (void)source_cow_probe(probe_dir, probe_dir, &d->probe);
    int idx_ver = d->cfg.index_version_explicit ? d->cfg.index_version : 4;
    const char *obj_fmt = source_hash_name(d->cfg.hash_alg);

    static const char k_yn[][4] = {"no", "yes"};
    if (json_output) {
        source_buf j = {0};
        (void)source_buf_appendf(&j, "{\"version\":\"" SOURCE_VERSION "\",\"cow_supported\":%s", k_tf[d->probe.supported]);
        source_json_append_kv(&j, ",\"filesystem\":", d->probe.fs_type);
        (void)source_buf_appendf(
            &j,
            ",\"extent_shared_verified\":%s,\"case_sensitive\":%s,\"rlimit_nofile\":%ld,"
            "\"in_git_repo\":%s,\"index_version_default\":%d,\"object_format\":\"%s\"",
            k_tf[d->probe.extent_shared_verified],
            k_tf[d->probe.case_sensitive],
            d->probe.rlimit_nofile,
            k_tf[in_repo],
            idx_ver,
            obj_fmt
        );
        source_json_append_kv(&j, ",\"detail\":", d->probe.detail);
        (void)source_buf_append_str(&j, "}\n");
        source_flush_buf_stdout(&j);
    } else {
        printf(
            "src " SOURCE_VERSION "\n"
            "filesystem:       %s\n"
            "cow_supported:    %s (%s)\n"
            "extent_verified:  %s\n"
            "case_sensitive:   %s\n"
            "rlimit_nofile:    %ld\n"
            "index_version:    %d%s\n",
            d->probe.fs_type,
            k_yn[d->probe.supported],
            d->probe.detail,
            k_yn[d->probe.extent_shared_verified],
            k_yn[d->probe.case_sensitive],
            d->probe.rlimit_nofile,
            idx_ver,
            d->cfg.index_version_explicit ? " (configured)" : " (default v4)"
        );
        if (in_repo) {
            printf("object_format:    %s\n", obj_fmt);
        }
    }
    free(d);
    return 0;
}
