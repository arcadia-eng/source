#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "config.h"
#include "util.h"

#include <pwd.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    source_config *cfg;
    source_config_extra *extra;
    const char *git_dir;
    const char *logical_git_dir;
    const char *target_branch;
    char (*scratch)[SOURCE_PATH_MAX];
    bool in_worktree_cfg;
    bool invalid;
    source_config_visit *visit;
} cfg_parse_ctx;

SOURCE_COLD __attribute__((noinline)) void source_config_init(source_config *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->index_version = 4;
    cfg->file_mode = true;
    cfg->quote_path = true;
    cfg->trust_ctime = true;
    cfg->symlinks = true;
    cfg->auto_include = true;
    cfg->hash_alg = SOURCE_HASH_SHA1;
}

static SOURCE_COLD void reset_cfg_state(source_config *cfg, source_config_extra *extra) {
    source_config_init(cfg);
    if (extra) *extra = (source_config_extra){.clean_require_force = true};
}

static SOURCE_COLD bool parse_cfg_bool(const char *v, bool fallback, source_config_extra *extra) {
    int r = source_parse_git_bool(v, false);
    if (r < 0) {
        if (extra != NULL) {
            extra->has_invalid_config = true;
        }
        return fallback;
    }
    return r != 0;
}

SOURCE_COLD bool source_config_parse_bool(const char *v, bool fallback) {
    return parse_cfg_bool(v, fallback, NULL);
}

static SOURCE_COLD bool include_matches(cfg_parse_ctx *ctx, const char *base_file, const char *sub,
                                        bool worktree, bool relative) {
    source_config_extra *extra = ctx->extra;
    size_t n = strlen(sub);
    if (n >= SOURCE_PATH_MAX - 8 || source_has_complex_wildmatch(sub, n, false)) goto complex;
    char *buf = ctx->scratch[0];
    char *glob = ctx->scratch[1];
    size_t prefix = 0;
    bool branch = source_str_prefix_ci(sub, "onbranch:");
    bool icase = false;
    const char *pattern;
    if (branch) {
        pattern = sub + 9;
        if (*pattern == '/') goto complex;
        if (extra) extra->has_onbranch_include = true;
        if (relative) extra->has_worktree_rel_include = true;
    } else {
        icase = source_str_prefix_ci(sub, "gitdir/i:");
        if (!icase && !source_str_prefix_ci(sub, "gitdir:")) {
            ctx->cfg->has_include_if = true;
            return false;
        }
        pattern = sub + (icase ? 9 : 7);
        if (icase && strchr(pattern, '[')) goto complex;
        bool local = pattern[0] == '.' && pattern[1] == '/';
        bool tilde = pattern[0] == '~' && pattern[1] == '/';
        if (tilde) {
            const char *home = getenv("HOME");
            if (home) {
                size_t len = strlen(home);
                if (!len || home[len - 1] == '/' || source_has_complex_wildmatch(home, len, icase)) goto complex;
            }
        }
        if (extra) extra->has_gitdir_include = true;
        if (local && worktree) relative = true;
        if (relative) extra->has_worktree_rel_include = true;
        if (!*pattern) return false;
        if (local) {
            if (!base_file || source_path_realpath(base_file, buf, SOURCE_PATH_MAX)) return false;
            char *slash = strrchr(buf, '/');
            if (!slash) return false;
            slash[1] = 0;
            prefix = (size_t)(slash + 1 - buf);
            pattern += 2;
        } else if (tilde) {
            if (!source_resolve_tilde_path(pattern, NULL, true, buf, SOURCE_PATH_MAX)) return false;
            pattern = buf;
        } else if (*pattern != '/') {
            snprintf(buf, SOURCE_PATH_MAX, "**/%s", pattern);
            pattern = buf;
        }
    }
    n = strlen(pattern);
    if (n + 3 > SOURCE_PATH_MAX || (!n && !prefix)) return false;
    memcpy(glob, pattern, n + 1);
    if (n && glob[n - 1] == '/') memcpy(glob + n, "**", 3);
    if (icase) source_ascii_tolower_buf(glob, n);
    const char *target = branch ? ctx->target_branch : ctx->git_dir;
    const char *next = branch ? NULL : ctx->logical_git_dir;
    for (; target; target = next, next = NULL) {
        if (prefix && !(icase ? source_str_prefix_ci(target, buf) : !strncmp(target, buf, prefix))) continue;
        if (!n) return true;
        target += prefix;
        if (!*target) continue;
        char *lower = NULL;
        if (icase) {
            lower = strdup(target);
            if (!lower) return false;
            source_ascii_tolower_buf(lower, strlen(lower));
            target = lower;
        }
        bool ok = source_gitignore_match_path(glob, target, true, false, false);
        free(lower);
        if (ok) return true;
    }
    return false;
complex:
    ctx->cfg->has_include_if = true;
    if (extra) extra->has_onbranch_include = true;
    return false;
}

static void parse_config_file(const char *path, cfg_parse_ctx *ctx, int depth);

static SOURCE_COLD void include_config_path(const char *base_file, const char *val, cfg_parse_ctx *ctx, int depth) {
    if (val == NULL || val[0] == '\0') {
        return;
    }
    char *p = malloc(SOURCE_PATH_MAX);
    const char *base = base_file && !source_path_dirname(base_file, ctx->scratch[0], SOURCE_PATH_MAX)
        ? ctx->scratch[0] : NULL;
    if (p && source_resolve_tilde_path(val, base, false, p, SOURCE_PATH_MAX))
        parse_config_file(p, ctx, depth + 1);
    else
        ctx->invalid = true;
    free(p);
}

#define CFG_KEYS(X) \
    X(15, "requireforce", "", offsetof(source_config_extra, clean_require_force), 0x82) \
    X(4, "worktree", "", offsetof(source_config_extra, has_worktree), 0x85) \
    X(4, "bare", "", offsetof(source_config, is_bare), 2) \
    X(4, "quotepath", "", offsetof(source_config, quote_path), 2) \
    X(4, "ignorecase", "", offsetof(source_config, ignore_case), 2) \
    X(4, "filemode", "", offsetof(source_config, file_mode), 2) \
    X(4, "trustctime", "", offsetof(source_config, trust_ctime), 2) \
    X(4, "symlinks", "", offsetof(source_config, symlinks), 2) \
    X(4, "sparsecheckout", "", offsetof(source_config, sparse_checkout), 2) \
    X(4, "sparsecheckoutcone", "", offsetof(source_config, sparse_checkout_cone), 2) \
    X(4, "fsmonitor", "", offsetof(source_config, has_fsmonitor), 1) \
    X(4, "splitindex", "", offsetof(source_config_extra, split_index), 0x80) \
    X(4, "ignorestat", "", offsetof(source_config_extra, ignore_stat), 0x80) \
    X(5, "worktreeconfig", "", offsetof(source_config, worktree_config), 0) \
    X(6, "userelativepaths", "", offsetof(source_config, relative_worktrees), 0) \
    X(6, "guessremote", "", offsetof(source_config_extra, guess_remote), 0x80) \
    X(8, "autoinclude", "", offsetof(source_config, auto_include), 0x22) \
    X(4, "hookspath", "", offsetof(source_config, hooks_path), 3) \
    X(4, "attributesfile", "", offsetof(source_config, attributes_file), 3) \
    X(4, "excludesfile", "", offsetof(source_config, excludes_file), 3) \
    X(4, "autocrlf", "input", offsetof(source_config, autocrlf), 11) \
    X(4, "eol", "crlf", offsetof(source_config, eol_crlf), 4) \
    X(4, "repositoryformatversion", "", offsetof(source_config_extra, repository_version), 0x8c) \
    X(4, "fsync", "", offsetof(source_config_extra, fsync_refs), 0x85) \
    X(4, "logallrefupdates", "always", offsetof(source_config_extra, log_all_ref_updates), 0xc1) \
    X(4, "sharedrepository", "umask", offsetof(source_config_extra, shared_repository), 0xa1) \
    X(5, "partialclone", "", offsetof(source_config, has_promisor), 5) \
    X(5, "objectformat", "sha256", 0, 6) \
    X(5, "refstorage", "reftable", offsetof(source_config, has_reftable), 4) \
    X(7, "version", "", 0, 7) \
    X(9, "autosetupmerge", "", 0, 0x88) \
    X(10, "defaultremote", "", 0, 0x89) \
    X(11, "tree", "", offsetof(source_config_extra, has_attr_tree), 0x8a) \
    X(12, "name", "", offsetof(source_config_extra, user_name), 0x8c) \
    X(12, "email", "", offsetof(source_config_extra, user_email), 0x8c) \
    X(13, "name", "", offsetof(source_config_extra, needs_git_ident), 0x85) \
    X(13, "email", "", offsetof(source_config_extra, needs_git_ident), 0x85)

typedef struct {
    uint16_t off;
    uint8_t sec;
    uint8_t kind;
    uint8_t key_len;
    uint8_t stride;
} cfg_key_ent;

#define CFG_NAMES(sec, key, lit, off, kind) key "\0" lit "\0"
#define CFG_ENTRY(sec, key, lit, off, kind) {off, sec, kind, sizeof(key), sizeof(key) + sizeof(lit)},
static const char cfg_names[] = CFG_KEYS(CFG_NAMES);
static const cfg_key_ent cfg_keys[] = {CFG_KEYS(CFG_ENTRY)};
#undef CFG_NAMES
#undef CFG_ENTRY
#undef CFG_KEYS

static SOURCE_COLD void apply_config_kv(
    cfg_parse_ctx *ctx,
    const char *base_file,
    int depth,
    const char *section,
    const char *subsection,
    const char *key,
    const char *val
) {
    source_config *cfg = ctx->cfg;
    source_config_extra *extra = ctx->extra;
    if (ctx->visit) {
        if (!ctx->visit(section, subsection, key, val)) ctx->invalid = true;
        if (!cfg) return;
    }
    int sec = source_word_index_ci(section,
        "include\0includeif\0hook\0remote\0core\0extensions\0worktree\0index\0"
        "source\0branch\0checkout\0attr\0user\0committer\0filter\0clean\0");
    if (sec == 14) {
        if (val && *val && source_word_index_ci(key, "clean\0smudge\0process\0") >= 0)
            cfg->has_content_filter = true;
        return;
    }
    if (sec < 0 || (sec >= 4 && *subsection != '\0')) {
        return;
    }
    if (sec <= 1) {
        bool worktree = depth == 0 && ctx->in_worktree_cfg && extra;
        bool relative = worktree && val && *val && !source_path_is_abs_or_tilde(val);
        bool is_path = source_str_eq_ci(key, "path");
        bool do_inc = !sec || include_matches(ctx, base_file, subsection, worktree, relative);
        if (!sec && is_path && relative) extra->has_worktree_rel_include = true;
        if (do_inc && is_path) {
            include_config_path(base_file, val, ctx, depth);
        }
        return;
    }
    if (sec == 2) {
        cfg->has_config_hooks = true;
        return;
    }
    if (sec == 3) {
        if (source_str_eq_ci(key, "promisor") && source_config_parse_bool(val, false)) {
            cfg->has_promisor = true;
            return;
        }
        if (!extra || !*subsection) return;
        if (strchr(subsection, '/')) goto custom;
        if (!val || !source_str_eq_ci(key, "fetch")) return;
        size_t n = strlen(subsection);
        size_t used = extra->configured_remotes_len;
        char *names = extra->configured_remotes;
        if (!source_lines_contain(names, used, subsection, n)) {
            if (used + n + 1 >= sizeof(extra->configured_remotes)) goto custom;
            memcpy(names + used, subsection, n);
            memcpy(names + used + n, "\n", 2);
            extra->configured_remotes_len = used + n + 1;
        }
        if (*val == '+') val++;
        snprintf(ctx->scratch[0], SOURCE_PATH_MAX, "refs/heads/*:refs/remotes/%s/*", subsection);
        if (!strcmp(val, ctx->scratch[0])) return;
    custom:
        extra->has_custom_fetch = true;
        return;
    }
    const char *name = cfg_names;
    const cfg_key_ent *e = cfg_keys;
    for (; *name; e++) {
        if (e->sec == sec && source_str_eq_ci(key, name)) {
            break;
        }
        name += e->stride;
    }
    if (!*name) {
        if (extra && sec == 5) extra->unsupported_ref_config = true;
        return;
    }
    const char *lit = name + e->key_len;
    bool to_extra = (e->kind & 0x80u) != 0u;
    if (to_extra && extra == NULL) {
        return;
    }
    char *dst = (char *)(to_extra ? (void *)extra : (void *)cfg) + e->off;
    uint8_t kind = (uint8_t)(e->kind & 0x1fu);
    bool match = *lit && val && source_str_eq_ci(val, lit);
    if (kind <= 2) {
        bool *bd = (bool *)dst;
        bool no_err = (e->kind & 0x20u) != 0u;
        if ((e->kind & 0x40u) != 0u) {
            extra->log_all_ref_updates_explicit = true;
            extra->log_always = match;
        }
        *bd = match ? !no_err
            : parse_cfg_bool(val, kind == 2 ? *bd : (kind != 0), no_err ? NULL : extra);
    } else if (kind == 3) {
        if (!source_resolve_tilde_path(val, NULL, false, dst, SOURCE_PATH_MAX)) {
            dst[0] = '\0';
            if (dst == cfg->hooks_path) cfg->has_config_hooks = true;
        }
    } else if (kind == 4) {
        *(bool *)dst = match;
    } else if (kind == 5) {
        *(bool *)dst = true;
    } else if (kind == 6) {
        cfg->hash_alg = match ? SOURCE_HASH_SHA256 : SOURCE_HASH_SHA1;
    } else if (kind == 7) {
        if (val != NULL) {
            int iv = (int)strtol(val, NULL, 10);
            if (iv >= 2 && iv <= 4) {
                cfg->index_version = iv;
                cfg->index_version_explicit = true;
            }
        }
    } else if (kind == 8) {
        int ai = val ? source_word_index_ci(val, "always\0simple\0inherit\0") : -1;
        extra->auto_setup_merge = ai >= 0 ? (source_auto_setup_merge)(SOURCE_ASM_ALWAYS + ai)
            : (parse_cfg_bool(val, true, extra) ? SOURCE_ASM_TRUE : SOURCE_ASM_FALSE);
    } else if (kind == 9) {
        if (val != NULL) {
            source_copy_cstr(extra->default_remote, sizeof(extra->default_remote), val);
        }
    } else if (kind == 10) {
        *(bool *)dst = val != NULL && val[0] != '\0';
    } else if (kind == 11) {
        cfg->autocrlf_input = match;
        cfg->autocrlf = !cfg->autocrlf_input && parse_cfg_bool(val, false, extra);
    } else if (kind == 12) {
        if (!val || !*val || strlen(val) >= sizeof(extra->user_name)) extra->needs_git_ident = true;
        else strcpy(dst, val);
    }
}

static SOURCE_COLD char *split(char *s, char delim) {
    char *tail = strchr(s, delim);
    if (tail) *tail++ = 0;
    return tail;
}

static SOURCE_COLD void apply_dotted_kv(cfg_parse_ctx *ctx, char *key, const char *value) {
    char *name = strrchr(key, '.');
    if (!name) return;
    *name++ = 0;
    const char *sub = split(key, '.');
    apply_config_kv(ctx, NULL, 0, key, sub ? sub : "", name, value);
}

SOURCE_COLD __attribute__((noinline)) bool source_config_read(source_config_cursor *it) {
    char *p = it->next;
    for (;;) {
        p += strspn(p, " \t\r\n");
        if (!*p) {
            it->key = NULL;
            return true;
        }
        if (*p == '[') {
            it->section = ++p;
            while ((*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') || (*p >= '0' && *p <= '9') || *p == '-' || *p == '.') p++;
            if (p == it->section) return false;
            char *stop = p;
            it->sub = NULL;
            if (*p == ' ' || *p == '\t') {
                p += strspn(p, " \t");
                if (*p != '"') return false;
                it->sub = ++p;
                char *dst = p;
                while (*p && *p != '"' && *p != '\n') {
                    if (*p == '\\' && p[1]) p++;
                    *dst++ = *p++;
                }
                if (*p != '"') return false;
                p++;
                *dst = 0;
            }
            if (*p != ']') return false;
            p++;
            *stop = 0;
            continue;
        }

        char *key = p, *value = NULL, *dst = p, *keep = p;
        bool quoted = false;
        while (*p && *p != '\n' && (quoted || (*p != '#' && *p != ';'))) {
            char ch = *p++;
            if (ch == '\r') continue;
            if (!quoted && (ch == ' ' || ch == '\t')) {
                if (value) *dst++ = ch;
                else {
                    p += strspn(p, " \t");
                    if (!strchr("=#;\r\n", *p)) return false;
                }
                continue;
            }
            if (!value) {
                if (ch == '=') {
                    *dst = 0;
                    p += strspn(p, " \t");
                    value = dst = keep = p;
                    continue;
                }
            } else if (ch == '"') {
                quoted = !quoted;
                continue;
            } else if (ch == '\\') {
                ch = *p++;
                if (ch == '\n' || ch == '\r') {
                    if (ch == '\r' && *p == '\n') p++;
                    continue;
                }
                static const char escapes[] = "ntb\\\"";
                const char *ep = strchr(escapes, ch);
                if (!ch || !ep) return false;
                ch = "\n\t\b\\\""[ep - escapes];
            }
            *dst++ = ch;
            keep = dst;
        }
        if (quoted) return false;
        if (*p != '\n') p += strcspn(p, "\n");
        if (*p) p++;
        *keep = 0;
        if (!*key) continue;
        if ((unsigned)((*key | 32) - 'a') >= 26) return false;
        it->next = p;
        it->key = key;
        it->value = value;
        return true;
    }
}

static SOURCE_COLD void parse_config_file(const char *path, cfg_parse_ctx *ctx, int depth) {
    if (!path || !*path) return;
    uint8_t *raw;
    size_t len;
    int rc = source_read_entire_file(path, &raw, &len);
    if (rc == SOURCE_ERR_NOTFOUND) return;
    if (rc || depth > 10 || memchr(raw, 0, len)) goto invalid;

    char *p = (char *)raw;
    if (len >= 3 && !memcmp(p, "\xef\xbb\xbf", 3)) p += 3;
    source_config_cursor it = {.next = p, .section = ""};
    for (;;) {
        if (!source_config_read(&it)) goto invalid;
        if (!it.key) break;
        apply_config_kv(ctx, path, depth, it.section, it.sub ? it.sub : "", it.key, it.value);
    }
    free(raw);
    return;
invalid:
    ctx->invalid = true;
    free(raw);
}

static SOURCE_COLD void apply_config_parameters(const char *params, cfg_parse_ctx *ctx) {
    char *buf = strdup(params);
    if (!buf) {
        ctx->invalid = true;
        return;
    }
    char *p = buf;
    while (*p) {
        p += strspn(p, " \t");
        char *key = p, *dst = p, *eq = NULL;
        bool quoted = false;
        while (*p && (quoted || (*p != ' ' && *p != '\t'))) {
            char ch = *p++;
            if (ch == '\'') {
                quoted = !quoted;
                continue;
            }
            if (!quoted && ch == '\\' && *p) ch = *p++;
            else if (!quoted && ch == '=' && !eq) eq = dst;
            *dst++ = ch;
        }
        if (*p) p++;
        *dst = 0;
        if (eq) *eq++ = 0;
        else eq = split(key, '=');
        apply_dotted_kv(ctx, key, eq);
    }
    free(buf);
}

bool source_config_list(source_buf *list) {
    static const char *const args[] = {"config", "--null", "--list", "--show-origin", NULL};
    source_buf_reset(list);
    return !source_run_git_capture(NULL, args, true, list);
}

char *source_config_next(const source_buf *list, size_t *pos, const char **origin, char **value, source_hash_ctx *auth) {
    if (*pos >= list->len || list->data[list->len - 1])
        return NULL;
    if (origin) {
        *origin = list->data + *pos;
        *pos += strlen(*origin) + 1;
        if (*pos >= list->len)
            return NULL;
    }
    char *key = list->data + *pos;
    size_t size = strlen(key) + 1;
    *pos += size;
    if (auth)
        source_hash_update(auth, key, size);
    *value = split(key, '\n');
    return key;
}

static SOURCE_COLD void load_config_via_git(const char *worktree_dir, cfg_parse_ctx *ctx) {
    source_buf out = {0};
    static const char *const argv_full[] = {"config", "--null", "--list", NULL};
    if (source_run_git_capture(worktree_dir, argv_full, false, &out) == 0) {
        reset_cfg_state(ctx->cfg, ctx->extra);
        for (size_t pos = 0;;) {
            char *value;
            char *key = source_config_next(&out, &pos, NULL, &value, NULL);
            if (!key)
                break;
            apply_dotted_kv(ctx, key, value);
        }
    } else {
        ctx->invalid = true;
    }
    source_buf_free(&out);
}

static SOURCE_COLD __attribute__((noinline)) void parse_joined_config_file(const char *dir, const char *rel, cfg_parse_ctx *ctx) {
    if (dir != NULL && dir[0] != '\0') {
        char *path = source_path_join_alloc(dir, rel);
        if (path != NULL) {
            parse_config_file(path, ctx, 0);
            free(path);
        }
    }
}

static SOURCE_COLD __attribute__((noinline)) const char *config_env(char *buf, const char *field, long i) {
    snprintf(buf, 48, "GIT_CONFIG_%s_%ld", field, i);
    return getenv(buf);
}

static SOURCE_COLD int load_config(
    const char *config_git_dir,
    const char *match_git_dir,
    const char *common_dir,
    const char *worktree_dir,
    const char *target_branch,
    source_config *cfg,
    source_config_extra *extra, source_config_visit *visit
) {
    reset_cfg_state(cfg, extra);
    bool custom_target = config_git_dir != NULL && match_git_dir != NULL && strcmp(config_git_dir, match_git_dir) != 0;
    char (*pbuf)[SOURCE_PATH_MAX] = malloc(4 * sizeof(*pbuf));
    if (pbuf == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    char *logical_git_dir = pbuf[0];
    char *tmp_path = pbuf[1];
    logical_git_dir[0] = '\0';
    if (!custom_target && worktree_dir != NULL && match_git_dir != NULL) {
        const char *pwd = getenv("PWD");
        struct stat st_p;
        struct stat st_c;
        if (pwd && pwd[0] == '/' && strcmp(pwd, worktree_dir) && getcwd(tmp_path, SOURCE_PATH_MAX) &&
            !strcmp(tmp_path, worktree_dir) && source_path_is_within(worktree_dir, match_git_dir) &&
            !stat(pwd, &st_p) && !stat(tmp_path, &st_c) &&
            st_p.st_dev == st_c.st_dev && st_p.st_ino == st_c.st_ino &&
            snprintf(logical_git_dir, SOURCE_PATH_MAX, "%s%s", pwd, match_git_dir + strlen(worktree_dir)) >= SOURCE_PATH_MAX)
            logical_git_dir[0] = 0;
    }
    cfg_parse_ctx ctx = {cfg, extra, match_git_dir, logical_git_dir, target_branch, pbuf + 2, false, false, visit};

    const char *nosystem = source_getenv_nonempty("GIT_CONFIG_NOSYSTEM");
    if (nosystem == NULL || !source_config_parse_bool(nosystem, false)) {
        const char *sys_override = getenv("GIT_CONFIG_SYSTEM");
        parse_config_file(sys_override != NULL ? sys_override : "/etc/gitconfig", &ctx, 0);
    }

    const char *global_override = getenv("GIT_CONFIG_GLOBAL");
    if (global_override != NULL) {
        parse_config_file(global_override, &ctx, 0);
    } else {
        if (source_xdg_git_path("config", tmp_path, SOURCE_PATH_MAX)) {
            parse_config_file(tmp_path, &ctx, 0);
        }
        parse_joined_config_file(getenv("HOME"), ".gitconfig", &ctx);
    }
    parse_joined_config_file(common_dir, "config", &ctx);
    bool common_bare = cfg->is_bare;
    if (cfg->worktree_config) {
        ctx.in_worktree_cfg = true;
        parse_joined_config_file(config_git_dir, "config.worktree", &ctx);
        ctx.in_worktree_cfg = false;
    }
    const char *cnt_s = source_getenv_nonempty("GIT_CONFIG_COUNT");
    if (cnt_s != NULL) {
        char *endp;
        long cnt = strtol(cnt_s, &endp, 10);
        if (*endp == '\0' && cnt > 0 && cnt <= 4096) {
            for (long idx = 0; idx < cnt; idx++) {
                const char *k = config_env(tmp_path, "KEY", idx);
                const char *v = config_env(tmp_path, "VALUE", idx);
                char *copy = k && *k && v ? strdup(k) : NULL;
                if (copy) {
                    apply_dotted_kv(&ctx, copy, v);
                    free(copy);
                } else {
                    ctx.invalid = true;
                }
            }
        }
    }
    const char *cfg_params = source_getenv_nonempty("GIT_CONFIG_PARAMETERS");
    if (cfg_params != NULL) {
        apply_config_parameters(cfg_params, &ctx);
    }
    if (cfg->has_include_if && worktree_dir != NULL && !custom_target &&
        !(extra != NULL && extra->has_onbranch_include)) {
        load_config_via_git(worktree_dir, &ctx);
    }
    if (extra) extra->common_bare = common_bare;
    struct stat st_r;
    if (!cfg->has_reftable && source_joined_stat(common_dir, "reftable", &st_r, true) && S_ISDIR(st_r.st_mode)) {
        cfg->has_reftable = true;
    }
    free(pbuf);
    if (ctx.invalid) {
        if (extra) extra->has_invalid_config = true;
        return SOURCE_ERR_FORMAT;
    }
    return SOURCE_OK;
}

SOURCE_COLD int source_config_load_target(
    const char *config_git_dir,
    const char *match_git_dir,
    const char *common_dir,
    const char *worktree_dir,
    const char *target_branch,
    source_config *cfg,
    source_config_extra *extra
) {
    return load_config(config_git_dir, match_git_dir, common_dir, worktree_dir, target_branch, cfg, extra, NULL);
}

int source_config_scan(const char *git_dir, const char *common_dir, source_config *cfg, source_config_extra *extra,
                       const char *branch, const char *only, source_config_visit *visit) {
    if (!only) return load_config(git_dir, git_dir, common_dir, NULL, branch, cfg, extra, visit);
    cfg_parse_ctx ctx = {.visit = visit};
    parse_config_file(only, &ctx, 0);
    return ctx.invalid ? SOURCE_ERR_FORMAT : SOURCE_OK;
}

SOURCE_COLD int source_config_load(
    const char *git_dir,
    const char *common_dir,
    const char *worktree_dir,
    const char *target_branch,
    source_config *cfg,
    source_config_extra *extra
) {
    return source_config_load_target(git_dir, git_dir, common_dir, worktree_dir, target_branch, cfg, extra);
}

bool source_ident_date(source_buf *out, const char *date, time_t now) {
    struct tm tm = {0};
    time_t t = now;
    long offset;
    const char *zone = "";
    bool calendar = false;
    if (date && *date && strcmp(date, "now")) {
        const char *p = date + (*date == '@');
        size_t digits = strspn(p, "0123456789");
        if (digits && (digits >= 9 || *date == '@') && (!p[digits] || p[digits] == ' ')) {
            if (digits > 11) return false;
            t = (time_t)strtoll(p, NULL, 10);
            zone = p + digits;
        } else {
            if (strlen(date) == 10 && localtime_r(&now, &tm)) zone = strptime(date, "%Y-%m-%d", &tm);
            else {
                zone = strptime(date, "%Y-%m-%dT%H:%M:%S", &tm);
                if (!zone) zone = strptime(date, "%Y-%m-%d %H:%M:%S", &tm);
                if (!zone) zone = strptime(date, "%Y-%m-%dT%H:%M", &tm);
                if (!zone) zone = strptime(date, "%Y-%m-%d %H:%M", &tm);
            }
            if (!zone) zone = strptime(date, "%a, %d %b %Y %H:%M:%S", &tm);
            if (!zone) return false;
            calendar = true;
            tm.tm_isdst = -1;
        }
        while (*zone == ' ') zone++;
    }
    if (*zone) {
        offset = 0;
        if (strcmp(zone, "Z") && strcmp(zone, "UTC") && strcmp(zone, "GMT")) {
            if (*zone != '+' && *zone != '-') return false;
            const char *h = zone + 1;
            if (strspn(h, "0123456789") < 2) return false;
            const char *m = h + 2 + (h[2] == ':');
            if (strspn(m, "0123456789") != 2 || m[2]) return false;
            long hours = (h[0] - '0') * 10 + h[1] - '0', minutes = strtol(m, NULL, 10);
            if (hours > 23 || minutes > 59) return false;
            offset = (hours * 60 + minutes) * (*zone == '-' ? -1 : 1);
        }
        if (calendar) t = timegm(&tm) - offset * 60;
    } else {
        if (calendar) t = mktime(&tm);
        if (!localtime_r(&t, &tm)) return false;
        offset = tm.tm_gmtoff / 60;
    }
    return t >= 0 && !source_buf_appendf(out, "%lld %c%02ld%02ld", (long long)t, offset < 0 ? '-' : '+',
                                         labs(offset) / 60, labs(offset) % 60);
}

bool source_reflog_ident(const source_config_extra *cfg, source_buf *b) {
    const char *name = getenv("GIT_COMMITTER_NAME"), *email = getenv("GIT_COMMITTER_EMAIL");
    if (!name) name = cfg->user_name;
    if (!email) email = cfg->user_email[0] ? cfg->user_email : getenv("EMAIL");
    char generated[512];
    if (!*name || !email || !*email) {
        struct passwd *pw = getpwuid(getuid());
        char host[256];
        if (!pw || gethostname(host, sizeof(host))) return false;
        if (!*name) name = *pw->pw_gecos ? pw->pw_gecos : pw->pw_name;
        if (!email || !*email) {
            snprintf(generated, sizeof(generated), "%s@%s%s", pw->pw_name, host, strchr(host, '.') ? "" : ".(none)");
            email = generated;
        }
    }
    if (strpbrk(name, "<>\r\n") || strpbrk(email, "<>\r\n")) return false;
    return !source_buf_appendf(b, "%s <%s> ", name, email) &&
           source_ident_date(b, getenv("GIT_COMMITTER_DATE"), time(NULL));
}

bool source_committer_ident(const source_config_extra *cfg, source_buf *ident) {
    const char *name = getenv("GIT_COMMITTER_NAME");
    const char *email = getenv("GIT_COMMITTER_EMAIL");
    if (!name) name = cfg->user_name;
    if (!email) email = cfg->user_email[0] ? cfg->user_email : getenv("EMAIL");
    time_t now;
    struct tm local;
    char zone[8];
    if (!cfg->needs_git_ident && !getenv("GIT_COMMITTER_DATE") && *name && email && *email &&
        !strpbrk(name, "<>\r\n") && !strpbrk(email, "<>\r\n") &&
        (now = time(NULL)) != (time_t)-1 && localtime_r(&now, &local) && strftime(zone, sizeof(zone), "%z", &local))
        return !source_buf_appendf(ident, "%s <%s> %lld %s", name, email, (long long)now, zone);
    const char *args[] = {"var", "GIT_COMMITTER_IDENT", NULL};
    return source_run_git_trimmed(NULL, args, false, ident);
}
