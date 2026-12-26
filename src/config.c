#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "config.h"
#include "util.h"

#include <errno.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    source_config *cfg;
    source_config_extra *extra;
    const char *git_dir;
    const char *logical_git_dir;
    const char *target_branch;
    char *scratch;
    bool in_worktree_cfg;
    bool invalid;
} cfg_parse_ctx;

SOURCE_COLD void source_config_init(source_config *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->index_version = 4;
    cfg->file_mode = true;
    cfg->trust_ctime = true;
    cfg->symlinks = true;
    cfg->auto_include = true;
    cfg->hash_alg = SOURCE_HASH_SHA1;
}

static SOURCE_COLD void reset_cfg_state(source_config *cfg, source_config_extra *extra) {
    source_config_init(cfg);
    if (extra != NULL) {
        memset(extra, 0, sizeof(*extra));
    }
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

static SOURCE_COLD void mark_complex_if(source_config *cfg, source_config_extra *extra) {
    cfg->has_include_if = true;
    if (extra != NULL) {
        extra->has_onbranch_include = true;
    }
}

static SOURCE_COLD __attribute__((noinline)) bool match_dir_glob(const char *pattern, const char *target, bool icase) {
    if (!target || !*target || !*pattern) {
        return false;
    }
    size_t plen = strlen(pattern);
    if (plen + 3 > SOURCE_PATH_MAX) {
        return false;
    }
    if (!icase && pattern[plen - 1] != '/') {
        return source_gitignore_match_path(pattern, target, true, false, false);
    }
    size_t tlen = strlen(target);
    char *mem = malloc(plen + tlen + 4);
    if (mem == NULL) {
        return false;
    }
    memcpy(mem, pattern, plen + 1);
    if (mem[plen - 1] == '/') {
        memcpy(mem + plen, "**", 3);
        plen += 2;
    }
    char *tbuf = mem + plen + 1;
    memcpy(tbuf, target, tlen + 1);
    if (icase) {
        source_ascii_tolower_buf(mem, plen);
        source_ascii_tolower_buf(tbuf, tlen);
    }
    bool ok = source_gitignore_match_path(mem, tbuf, true, false, false);
    free(mem);
    return ok;
}

static SOURCE_COLD __attribute__((noinline)) bool gitdir_pattern_matches(
    const char *base_file,
    const char *pattern,
    const cfg_parse_ctx *ctx,
    bool icase
) {
    if (!*pattern) return false;
    char *buf = ctx->scratch;
    size_t prefix = 0;
    if (pattern[0] == '.' && pattern[1] == '/') {
        if (!base_file || source_path_realpath(base_file, buf, SOURCE_PATH_MAX)) return false;
        char *slash = strrchr(buf, '/');
        if (!slash) return false;
        slash[1] = 0;
        prefix = (size_t)(slash + 1 - buf);
        pattern += 2;
    } else if (pattern[0] == '~' && pattern[1] == '/') {
        if (!source_resolve_tilde_path(pattern, NULL, true, buf, SOURCE_PATH_MAX)) return false;
        pattern = buf;
    } else if (*pattern != '/') {
        snprintf(buf, SOURCE_PATH_MAX, "**/%s", pattern);
        pattern = buf;
    }
    for (int k = 0; k < 2; k++) {
        const char *gd = k ? ctx->logical_git_dir : ctx->git_dir;
        if (!gd || !*gd) continue;
        if (prefix && !(icase ? source_str_prefix_ci(gd, buf) : !strncmp(gd, buf, prefix))) continue;
        if (!*pattern || match_dir_glob(pattern, gd + prefix, icase)) return true;
    }
    return false;
}

static void parse_config_file(const char *path, cfg_parse_ctx *ctx, int depth);

static SOURCE_COLD void include_config_path(const char *base_file, const char *val, cfg_parse_ctx *ctx, int depth) {
    if (val == NULL || val[0] == '\0') {
        return;
    }
    char *p = malloc(SOURCE_PATH_MAX);
    const char *base = base_file && *base_file && !source_path_dirname(base_file, ctx->scratch, SOURCE_PATH_MAX)
        ? ctx->scratch : NULL;
    if (p && source_resolve_tilde_path(val, base, false, p, SOURCE_PATH_MAX))
        parse_config_file(p, ctx, depth + 1);
    else
        ctx->invalid = true;
    free(p);
}

#define CFG_KEYS(X) \
    X(4, "worktree", "", offsetof(source_config_extra, has_worktree), 0x85) \
    X(4, "bare", "", offsetof(source_config, is_bare), 2) \
    X(4, "ignorecase", "", offsetof(source_config, ignore_case), 2) \
    X(4, "filemode", "", offsetof(source_config, file_mode), 2) \
    X(4, "trustctime", "", offsetof(source_config, trust_ctime), 2) \
    X(4, "symlinks", "", offsetof(source_config, symlinks), 2) \
    X(4, "sparsecheckout", "", offsetof(source_config, sparse_checkout), 2) \
    X(4, "sparsecheckoutcone", "", offsetof(source_config, sparse_checkout_cone), 2) \
    X(4, "fsmonitor", "", offsetof(source_config, has_fsmonitor), 1) \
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
    int sec = source_word_index_ci(section,
        "include\0includeif\0hook\0remote\0core\0extensions\0worktree\0index\0"
        "source\0branch\0checkout\0attr\0user\0committer\0filter\0");
    if (sec == 14) {
        if (val && *val && source_word_index_ci(key, "clean\0smudge\0process\0") >= 0)
            cfg->has_content_filter = true;
        return;
    }
    if (sec < 0 || (sec >= 4 && *subsection != '\0')) {
        return;
    }
    if (sec <= 1) {
        bool rel_inc = depth == 0 && ctx->in_worktree_cfg && extra != NULL && val != NULL && val[0] != '\0' &&
                       !source_path_is_abs_or_tilde(val);
        bool is_path = source_str_eq_ci(key, "path");
        bool do_inc = sec == 0;
        size_t sub_len = strlen(subsection);
        if (sec == 0) {
            if (rel_inc && is_path) extra->has_worktree_rel_include = true;
        } else if (sub_len >= SOURCE_PATH_MAX - 8 ||
                   source_has_complex_wildmatch(subsection, sub_len, false)) {
        complex_include_if:
            mark_complex_if(cfg, extra);
        } else if (source_str_prefix_ci(subsection, "onbranch:")) {
            if (subsection[9] == '/') {
                goto complex_include_if;
            }
            if (extra != NULL) {
                extra->has_onbranch_include = true;
                if (rel_inc) {
                    extra->has_worktree_rel_include = true;
                }
            }
            do_inc = match_dir_glob(subsection + 9, ctx->target_branch, false);
        } else if (source_str_prefix_ci(subsection, "gitdir") &&
                   (subsection[6] == ':' || source_str_prefix_ci(subsection + 6, "/i:"))) {
            bool icase = subsection[6] == '/';
            const char *gpat = subsection + (icase ? 9 : 7);
            const char *home = (gpat[0] == '~' && gpat[1] == '/') ? getenv("HOME") : NULL;
            size_t hlen = home != NULL ? strlen(home) : 0;
            if ((icase && strchr(gpat, '[') != NULL) ||
                (home != NULL && (hlen == 0 || home[hlen - 1] == '/' ||
                                  source_has_complex_wildmatch(home, hlen, icase)))) {
                goto complex_include_if;
            }
            if (extra != NULL) {
                extra->has_gitdir_include = true;
                if (rel_inc || (depth == 0 && ctx->in_worktree_cfg && gpat[0] == '.' && gpat[1] == '/')) {
                    extra->has_worktree_rel_include = true;
                }
            }
            do_inc = gitdir_pattern_matches(base_file, gpat, ctx, icase);
        } else {
            cfg->has_include_if = true;
        }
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
        } else if (extra != NULL && *subsection != '\0') {
            if (strchr(subsection, '/') != NULL) {
                extra->has_custom_fetch = true;
            } else if (source_str_eq_ci(key, "fetch") && val != NULL) {
                size_t rlen = strlen(subsection);
                size_t cl = extra->configured_remotes_len;
                if (!source_lines_contain(extra->configured_remotes, cl, subsection, rlen)) {
                    if (cl + rlen + 1 < sizeof(extra->configured_remotes)) {
                        char *cr = extra->configured_remotes + cl;
                        memcpy(cr, subsection, rlen);
                        cr[rlen] = '\n';
                        cr[rlen + 1] = '\0';
                        extra->configured_remotes_len = cl + rlen + 1;
                    } else {
                        extra->has_custom_fetch = true;
                    }
                }
                const char *fv = val[0] == '+' ? val + 1 : val;
                if (strncmp(fv, "refs/heads/*:refs/remotes/", 26) != 0 ||
                    strncmp(fv + 26, subsection, rlen) != 0 ||
                    strcmp(fv + 26 + rlen, "/*") != 0) {
                    extra->has_custom_fetch = true;
                }
            }
        }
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

static SOURCE_COLD void apply_dotted_kv(cfg_parse_ctx *ctx, char *key, const char *value) {
    char *first = strchr(key, '.');
    if (!first) return;
    char *last = strrchr(first, '.');
    *first = 0;
    *last = 0;
    apply_config_kv(ctx, NULL, 0, key, first == last ? "" : first + 1, last + 1, value);
}

static SOURCE_COLD void parse_config_file(const char *path, cfg_parse_ctx *ctx, int depth) {
    if (!path || !*path) return;
    uint8_t *raw;
    size_t len;
    int rc = source_read_entire_file(path, &raw, &len);
    if (rc == SOURCE_ERR_NOTFOUND) return;
    if (rc || depth > 10) goto invalid;

    char *p = (char *)raw, *end = p + len;
    if (len >= 3 && !memcmp(p, "\xef\xbb\xbf", 3)) p += 3;
    const char *section = "", *sub = "";
    while (p < end) {
        p += strspn(p, " \t\r\n");
        if (p == end) break;
        if (*p == '[') {
            section = ++p;
            while (p < end && *p != ']' && *p != ' ' && *p != '\t' && *p != '\n') p++;
            char *stop = p;
            sub = "";
            if (*p != ']') {
                p += strspn(p, " \t");
                if (*p != '"') goto invalid;
                sub = ++p;
                char *dst = p;
                while (p < end && *p != '"' && *p != '\n') {
                    if (*p == '\\' && p + 1 < end) p++;
                    *dst++ = *p++;
                }
                if (*p != '"') goto invalid;
                p++;
                *dst = 0;
            }
            if (*p != ']') goto invalid;
            p++;
            *stop = 0;
            continue;
        }

        char *key = p, *dst = p;
        while (p < end && *p != '=' && *p != '\n' && *p != '#' && *p != ';') {
            char ch = *p++;
            if (ch != ' ' && ch != '\t' && ch != '\r') *dst++ = ch;
        }
        char *value = NULL, *keep = NULL;
        if (*p == '=') {
            p++;
            p += strspn(p, " \t");
            value = p;
            char *write = p;
            keep = p;
            bool quoted = false;
            while (p < end && *p != '\n' && (quoted || (*p != '#' && *p != ';'))) {
                char ch = *p++;
                if (ch == '"') {
                    quoted = !quoted;
                    continue;
                }
                if (ch == '\r') continue;
                if (ch == '\\') {
                    if (p == end) goto invalid;
                    ch = *p++;
                    if (ch == '\n' || ch == '\r') {
                        if (ch == '\r' && *p == '\n') p++;
                        continue;
                    }
                    static const char escapes[] = "ntb\\\"";
                    const char *ep = strchr(escapes, ch);
                    if (!ch || !ep) goto invalid;
                    ch = "\n\t\b\\\""[ep - escapes];
                } else if (!quoted && (ch == ' ' || ch == '\t')) {
                    *write++ = ch;
                    continue;
                }
                *write++ = ch;
                keep = write;
            }
            if (quoted) goto invalid;
        }
        while (p < end && *p != '\n') p++;
        if (p < end) p++;
        if (keep) *keep = 0;
        *dst = 0;
        if (*section && *key) apply_config_kv(ctx, path, depth, section, sub, key, value);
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
        if (!eq) eq = strchr(key, '=');
        if (eq) *eq++ = 0;
        apply_dotted_kv(ctx, key, eq);
    }
    free(buf);
}

bool source_config_list(source_buf *list) {
    const char *args[] = {"config", "--null", "--list", "--show-origin", NULL};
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
    *value = strchr(key, '\n');
    if (*value)
        *(*value)++ = 0;
    return key;
}

static SOURCE_COLD void load_config_via_git(const char *worktree_dir, cfg_parse_ctx *ctx) {
    source_buf out = {0};
    static const char *const argv_full[] = {"config", "--null", "--list", NULL};
    if (source_run_git_capture(worktree_dir, argv_full, false, &out) == 0) {
        reset_cfg_state(ctx->cfg, ctx->extra);
        for (size_t pos = 0; pos < out.len;) {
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

SOURCE_COLD int source_config_load_target(
    const char *config_git_dir,
    const char *match_git_dir,
    const char *common_dir,
    const char *worktree_dir,
    const char *target_branch,
    source_config *cfg,
    source_config_extra *extra
) {
    reset_cfg_state(cfg, extra);
    bool custom_target = config_git_dir != NULL && match_git_dir != NULL && strcmp(config_git_dir, match_git_dir) != 0;
    char (*pbuf)[SOURCE_PATH_MAX] = malloc(3 * sizeof(*pbuf));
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
        if (pwd != NULL && pwd[0] == '/' && getcwd(tmp_path, SOURCE_PATH_MAX) != NULL &&
            strcmp(pwd, tmp_path) != 0 && stat(pwd, &st_p) == 0 && stat(tmp_path, &st_c) == 0 &&
            st_p.st_dev == st_c.st_dev && st_p.st_ino == st_c.st_ino) {
            if (worktree_dir[0] != '\0' && strcmp(tmp_path, worktree_dir) == 0 &&
                source_path_is_within(worktree_dir, match_git_dir)) {
                if (snprintf(logical_git_dir, SOURCE_PATH_MAX, "%s%s", pwd, match_git_dir + strlen(worktree_dir)) >= SOURCE_PATH_MAX) {
                    logical_git_dir[0] = '\0';
                }
            }
        }
    }
    cfg_parse_ctx ctx = {cfg, extra, match_git_dir, logical_git_dir, target_branch, pbuf[2], false, false};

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
        char *endp = NULL;
        long cnt = strtol(cnt_s, &endp, 10);
        if (endp != NULL && *endp == '\0' && cnt > 0 && cnt <= 4096) {
            for (long idx = 0; idx < cnt; idx++) {
                snprintf(tmp_path, 48, "GIT_CONFIG_%s_%ld", "KEY", idx);
                const char *k = source_getenv_nonempty(tmp_path);
                snprintf(tmp_path, 48, "GIT_CONFIG_%s_%ld", "VALUE", idx);
                const char *v = getenv(tmp_path);
                char *copy = k && v ? strdup(k) : NULL;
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
