#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "clone.h"
#include "lane.h"
#include "config.h"
#include "fetch_refs.h"
#include "push.h"
#include "pack_index.h"
#include "show.h"
#include "util.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

bool source_fetch_is_shallow(const source_oid *oid);
bool source_fetch_publish_shallow(void);
bool source_is_ancestor(source_odb *odb, const source_oid *old, const source_oid *tip);
bool source_push_core(const char *key, const char *value);
bool source_net_branch_ref(const char *name);
bool source_net_tag_ref(const char *name);
bool source_net_ref(const char *name);
void source_push_included(source_push_remote *t, const char **refspec);
int source_push_defaults(source_push_remote *t, bool tracking_lease, bool upstream_opt, const char **implicit);
bool source_visit_loose_refs(const char *dir, const char *prefix, size_t local_limit,
                             bool (*visit)(void *, const char *, const source_oid *), void *ctx);
bool source_list_refs(const source_repo *r, source_hash_alg format, bool reverse,
                      bool (*visit)(void *, const char *, const source_oid *), void *ctx);
bool source_visit_refs(const source_repo *r, source_hash_alg format, const char *prefix,
                       bool (*visit)(void *, const char *, const source_oid *), void *ctx);

enum { ERROR, UNCHANGED, FETCHED, DELEGATE };
typedef struct {
    uint64_t finished;
    int32_t status, outcome;
    char oid[65];
    uint8_t reserved[7];
} Result;

typedef struct advertised {
    struct advertised *next;
    char *name;
    source_oid oid, peeled;
    bool selected;
} advertised;

typedef struct {
    char *branch, *tag, *destination;
    bool force;
    advertised *match;
} selection;

typedef struct {
    source_oid *ids;
    size_t len, cap;
} oid_list;

static source_repo repo;
static source_hash_alg alg;
static source_net_url endpoint;
static source_packet_reader reader;
static source_odb odb;
static source_fetch_ref_update *updates;
static size_t count, capacity;
static selection *wanted;
static size_t nwanted;
static advertised *tags;
static char *remote, *url, *merge_ref, *head, *result_path;
static const char *mapping, *pattern, *tracking_map;
static bool force, map_force, tag_pattern, prune_tags, prune;
static enum { DEFAULT, ENABLE, DISABLE } prune_option;
bool source_fetch_append;
extern const char *source_fetch_user[2];
const char *source_clone_filter;
static char **git_args, **patterns;
static bool list_heads, list_tags, refs_only, symref, exit_code;
static enum { FOLLOW_TAGS, NO_TAGS, ALL_TAGS } tag_mode;
bool source_hooks_disabled;
static bool empty_refmap, no_write, json, quiet, log_refs, unshallow, supports_shallow;
static int depth;
static struct stat shallow_stat;
static char *shallow_path;
static oid_list shallow, removed;
static int lock_fd, head_fd;
static uint64_t start;
static source_arena arena;
static source_buf request, result;

static uint64_t now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}
static char *str(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static char *str(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    char *s = n < 0 ? NULL : source_arena_alloc(&arena, (size_t)n + 1, 1);
    if (!s)
        exit(1);
    va_start(ap, fmt);
    vsnprintf(s, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return s;
}

static bool eq(const char *a, const char *b) { return a && b && !strcmp(a, b); }

bool source_net_branch_ref(const char *name) {
    return !strncmp(name, "refs/heads/", 11);
}

bool source_net_tag_ref(const char *name) {
    return !strncmp(name, "refs/tags/", 10);
}

bool source_net_ref(const char *name) {
    return !strncmp(name, "refs/", 5);
}

static bool safe_pair(const char *key, const char *value) {
    if (!key || !value) return false;
    int k = source_word_index_ci(key, "core.hooksPath\0gc.auto\0maintenance.auto\0core.lockfilePid\0core.fsmonitor\0core.quotepath\0");
    switch (k) {
    case 0:
        if (!eq(value, "/dev/null")) return false;
        source_hooks_disabled = true;
        return true;
    case 1: return eq(value, "0");
    case 2: return source_str_eq_ci(value, "false");
    case 3: return source_word_index_ci(value, "0\0" "1\0true\0false\0") >= 0;
    case 4: case 5: return (!*value && k == 4) || source_word_index_ci(value, "0\0false\0no\0off\0") >= 0;
    default: return false;
    }
}

static SOURCE_COLD const char *config_env(char *buf, const char *field, long i) {
    snprintf(buf, 48, "GIT_CONFIG_%s_%ld", field, i);
    return getenv(buf);
}

static bool safe_config(void) {
    const char *n = getenv("GIT_CONFIG_COUNT");
    if (n && (!*n || n[strspn(n, "0123456789")])) return false;
    long total = n ? strtol(n, NULL, 10) : 0;
    if (total > 64) return false;
    char buf[48];
    for (long i = 0; i < total; i++) {
        const char *key = config_env(buf, "KEY", i);
        if (!safe_pair(key, config_env(buf, "VALUE", i))) return false;
    }
    const char *params = getenv("GIT_CONFIG_PARAMETERS");
    while (params && *params) {
        size_t len = strcspn(params, " \t");
        if (++total > 64 || len < 4 || *params != '\'' || params[len - 1] != '\'') return false;
        char *key = source_arena_strndup(&arena, params + 1, len - 2);
        char *value = key ? strchr(key, '=') : NULL;
        if (!value) return false;
        *value++ = 0;
        if (value > key + 2 && value[-2] == '\'' && *value == '\'') {
            value[-2] = 0;
            value++;
        }
        if (!safe_pair(key, value)) return false;
        params += len;
        params += strspn(params, " \t");
    }
    return true;
}

static bool private_dir(const char *dir) {
    struct stat st;
    if (lstat(dir, &st)) {
        if (errno != ENOENT || (mkdir(dir, 0700) && errno != EEXIST) || lstat(dir, &st))
            return false;
    }
    return S_ISDIR(st.st_mode) && st.st_uid == getuid() && !(st.st_mode & 077);
}

static bool peer_ok(int fd) {
    if (fcntl(fd, F_SETFD, FD_CLOEXEC))
        return false;
#ifdef __linux__
    struct ucred peer;
    socklen_t len = sizeof(peer);
    return !getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) && len == sizeof(peer) &&
           peer.uid == geteuid();
#else
    uid_t uid;
    gid_t gid;
    return !getpeereid(fd, &uid, &gid) && uid == geteuid();
#endif
}

static bool runtime_dir(char *dir, size_t cap) {
    const char *base = source_getenv_nonempty("XDG_RUNTIME_DIR");
    if (!base)
        base = getenv("TMPDIR");
    if (!base || *base != '/' ||
        strlen(base) + 76 >= sizeof(((struct sockaddr_un *)0)->sun_path))
        base = "/tmp";
    return (size_t)snprintf(dir, cap, "%s/source-%u", base, (unsigned)getuid()) < cap && private_dir(dir);
}
static bool lock_head(void) {
    if (no_write)
        return true;
    head_fd = open(repo.git_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    return head_fd >= 0 && !flock(head_fd, LOCK_EX);
}
static int delegate(void) {
    if (head && !lock_head())
        return 1;
    signal(SIGPIPE, SIG_DFL);
    if (!json && head_fd < 0) {
        execvp("git", git_args);
        return 1;
    }
    source_buf output = {0};
    const char *const *args = (const char *const *)(git_args + 1);
    int rc = source_run_git(NULL, args, json ? &output : NULL, NULL, NULL, 0);
    source_buf_free(&output);
    if (rc < 0)
        rc = 1;
    if (json)
        printf("{\"outcome\":\"delegated\",\"exit_code\":%d}\n", rc);
    return rc;
}
static void hash_text(source_hash_ctx *ctx, const char *s) {
    source_hash_update(ctx, s, strlen(s) + 1);
}
static bool hash_end(source_hash_ctx *ctx, char *out) {
    source_oid oid;
    if (source_hash_final(ctx, &oid))
        return false;
    source_oid_to_hex(&oid, out);
    return true;
}
extern char **environ;
static bool shell_entry(const char *entry) {
    return !strncmp(entry, "PWD=", 4) || !strncmp(entry, "OLDPWD=", 7) || !strncmp(entry, "_=", 2);
}

typedef struct url_rule {
    struct url_rule *next;
    const char *prefix, *base;
} url_rule;

static url_rule *rules;
static char *branch_remote, *spec;
static bool custom_ssh;

typedef struct push_remote push_remote;
struct push_remote {
    push_remote *next;
    const char *name, *url;
};

typedef struct {
    const char *upstream, *merge, *mapped;
    bool tracking_lease;
    push_remote *remotes;
    bool current, configured;
} push_defaults;

typedef struct {
    push_defaults *push;
    source_arena *storage;
    source_hash_ctx *fetch_key;
    const char *name, *branch, *git_dir;
    char *address;
    source_hash_alg format;
    bool local_clone, collect, has_include;
    int global_prune, remote_prune;
    char **names;
    size_t len, cap;
} remote_config;

static bool config_file(remote_config *cfg, const char *path, FILE *out, unsigned level);

static bool gitdir_condition(const char *condition, const char *path, const char *git_dir, bool *active) {
    if (!condition) return false;
    bool fold = source_str_prefix_ci(condition, "gitdir/i:");
    if (!fold && !source_str_prefix_ci(condition, "gitdir:")) return false;
    const char *match = condition + (fold ? 9 : 7);
    if (!*match || strpbrk(match, "\\[") || (*match == '~' && match[1] != '/') || !strncmp(match, "%(", 2)) return false;
    char base[SOURCE_PATH_MAX], glob[SOURCE_PATH_MAX];
    const char *prefix = "**";
    if (!strncmp(match, "./", 2)) {
        if (source_path_realpath(path, base, sizeof base) || source_path_dirname(base, base, sizeof base) ||
            strpbrk(base, "*?[\\")) return false;
        prefix = base;
        match += 2;
    }
    if (!source_resolve_tilde_path(match, prefix, true, glob, sizeof glob)) return false;
    size_t n = strlen(glob);
    if (!n || source_has_complex_wildmatch(glob, n, fold)) return false;
    if (glob[n - 1] == '/') {
        if (n + 3 > sizeof glob) return false;
        memcpy(glob + n, "**", 3);
    }
    if (fold) {
        source_ascii_tolower_buf(glob, n);
        source_copy_cstr(base, sizeof base, git_dir);
        source_ascii_tolower_buf(base, strlen(base));
        git_dir = base;
    }
    *active = source_gitignore_match_path(glob, git_dir, true, false, false);
    return true;
}

static bool config_tail(const char *s) {
    char c = s[strspn(s, " \t")];
    return !c || c == '#' || c == ';';
}

static char *config_string(char *value) {
    if (*value == '"') {
        char *end = strchr(++value, '"');
        if (!end || !config_tail(end + 1)) return NULL;
        *end = 0;
    } else {
        value[strcspn(value, "#;")] = 0;
        source_trim_ws_end(value);
        if (strchr(value, '"')) return NULL;
    }
    return *value && !strchr(value, '\\') ? value : NULL;
}

static bool include_config(remote_config *cfg, const char *path, char *value, unsigned level) {
    value = config_string(value);
    if (level >= 8 || !value || (*value == '~' && value[1] != '/') || !strncmp(value, "%(", 2)) return false;
    char base[SOURCE_PATH_MAX], file[SOURCE_PATH_MAX];
    return !source_path_dirname(path, base, sizeof base) &&
           source_resolve_tilde_path(value, base, true, file, sizeof file) && config_file(cfg, file, NULL, level + 1);
}

enum {
    REMOTE, BRANCH, CORE, EXTENSIONS, FETCH, CREDENTIAL, USER, INIT, PULL,
    INCLUDE, INCLUDE_IF, UPLOADPACK, TRANSFER, HOOK, PUSH, URL
};

#define CONFIG_KEYS(X) \
    X(refstorage) X(worktreeconfig) X(receivepack) X(mirror) X(push) X(pushdefault) X(pushremote) X(sshcommand) X(pushurl) \
    X(url) X(fetch) X(prune) X(tagopt) X(uploadpack) X(serveroption) X(remote) X(merge) X(default) X(objectformat) \
    X(name) X(email) X(logallrefupdates) X(hiderefs) X(promisor) X(repositoryformatversion) X(insteadof) X(path) \
    X(helper) X(username) X(usehttppath) X(signingkey) X(editor) X(pager) X(quotepath) X(defaultbranch) X(ff) X(rebase)

#define KEY_ID(name) KEY_##name,
#define KEY_NAME(name) #name "\0"
enum { CONFIG_KEYS(KEY_ID) };
static const char config_keys[] = CONFIG_KEYS(KEY_NAME);
static const unsigned char included_section[] = {
    [KEY_prune] = FETCH, [KEY_name] = USER, [KEY_email] = USER, [KEY_signingkey] = USER,
    [KEY_helper] = CREDENTIAL, [KEY_username] = CREDENTIAL, [KEY_usehttppath] = CREDENTIAL,
    [KEY_editor] = CORE, [KEY_pager] = CORE, [KEY_quotepath] = CORE, [KEY_defaultbranch] = INIT,
    [KEY_ff] = PULL, [KEY_rebase] = PULL
};

static bool push_setting(remote_config *cfg, int section, const char *sub, int key, char *value) {
    push_defaults *d = cfg->push;
    if (section < 0 || (section > EXTENSIONS && section != PUSH)) return true;
    if (*value == '"') {
        char *end = strrchr(++value, '"');
        if (!end || end[1]) return false;
        *end = 0;
    }
    if (strpbrk(value, "\"#;")) return false;
    if (section == PUSH) {
        int mode = source_word_index_ci(value, "simple\0current\0");
        if (sub || key != KEY_default || mode < 0) return false;
        d->configured = true;
        d->current = mode == 1;
    } else if (section == EXTENSIONS) {
        if (key != KEY_objectformat || !source_str_eq_ci(value, "sha256")) return false;
        cfg->format = SOURCE_HASH_SHA256;
    } else if (section == BRANCH && sub && !strcmp(sub, cfg->branch)) {
        if (key == KEY_remote) d->upstream = value;
        if (key == KEY_merge) {
            if (d->merge) return false;
            d->merge = value;
        }
    } else if (section == REMOTE && d->tracking_lease && key == KEY_fetch) {
        if (!sub || !*sub) return false;
        if (cfg->name && strcmp(cfg->name, sub)) return true;
        char refmap[1024];
        if (d->mapped || (size_t)snprintf(refmap, sizeof refmap, "refs/heads/*:refs/remotes/%s/*", sub) >= sizeof refmap ||
            strcmp(value + (*value == '+'), refmap)) return false;
        d->mapped = sub;
    } else if (section == REMOTE && key == KEY_url) {
        if (!sub || !*sub || !*value) return false;
        push_remote *r = source_arena_alloc(cfg->storage, sizeof *r, _Alignof(push_remote));
        if (!r) return false;
        *r = (push_remote){d->remotes, sub, value};
        d->remotes = r;
    }
    return true;
}

static bool config_lines(remote_config *cfg, char *data, const char *raw, FILE *out, const char *path, unsigned level) {
    bool include = false, active = true, pushing = cfg->push != NULL;
    int section = -1;
    char *subsection = NULL, *rest = data;
    const char *keep = raw;
    while (rest && *rest) {
        char *start_line = strsep(&rest, "\n");
        if (!pushing && (unsigned char)*start_line == 0xef) return false;
        char *p = start_line + strspn(start_line, " \t");
        source_trim_ws_end(p);
        if (!*p || *p == '#' || *p == ';') continue;
        if (pushing ? strchr(p, '\\') != NULL : p[strlen(p) - 1] == '\\') return false;
        if (*p == '[') {
            char *name = ++p;
            char *end = strchr(p, ']');
            if (!end || (pushing ? end[1] : !config_tail(end + 1))) return false;
            *end = 0;
            p += strcspn(p, " \t.");
            if (*p == '.') return false;
            subsection = NULL;
            if (*p) {
                *p++ = 0;
                p += strspn(p, " \t");
                if (!*p && pushing) return false;
            }
            if (*p) {
                if (*p != '"') return false;
                subsection = ++p;
                char *quote = strchr(p, '"');
                if (!quote || quote[1]) return false;
                *quote = 0;
            }
            section = source_word_index_ci(name, "remote\0branch\0core\0extensions\0fetch\0credential\0user\0init\0pull\0"
                                                 "include\0includeif\0uploadpack\0transfer\0hook\0push\0url\0http\0protocol\0submodule\0");
            include = section == INCLUDE || section == INCLUDE_IF;
            if (pushing) {
                if (include || section == HOOK || section >= URL) return false;
                continue;
            }
            active = true;
            if (section == INCLUDE_IF) {
                if (patterns && !*cfg->git_dir) active = false;
                else if (!out && !gitdir_condition(subsection, path, cfg->git_dir, &active)) return false;
            } else if (section == INCLUDE) {
                if (subsection) return false;
            } else if (patterns) {
                if (section > URL) return false;
            } else if (level) {
                if (section < CORE || section > PULL || section == EXTENSIONS ||
                    (subsection && section != CREDENTIAL)) return false;
            } else if (section >= (cfg->fetch_key ? URL : HOOK)) return false;
            continue;
        }
        char *value = strchr(p, '=');
        if (!value && (pushing || include || section == BRANCH)) return false;
        if (value) {
            *value++ = 0;
            source_trim_ws_end(p);
            value += strspn(value, " \t");
        } else value = "true";
        int key = source_word_index_ci(p, config_keys);
        if (include) {
            cfg->has_include = true;
            if (key != KEY_path ||
                (!out && active && !include_config(cfg, path, value, level))) return false;
            continue;
        }
        if (patterns && section == URL) {
            if (key == KEY_insteadof) {
                url_rule *rule = source_arena_alloc(&arena, sizeof(*rule), _Alignof(url_rule));
                value = config_string(value);
                if (!rule || !subsection || !value) return false;
                *rule = (url_rule){rules, value, subsection};
                rules = rule;
            }
            continue;
        }
        if (level && !patterns && (key < 0 || included_section[key] != section)) return false;
        if (cfg->collect) {
            if (section == REMOTE && subsection && key == KEY_url) {
                if (!source_refs_is_valid_branch_name(subsection) ||
                    !source_vec_grow((void **)&cfg->names, &cfg->cap, cfg->len + 1, sizeof(char *), 4)) return false;
                cfg->names[cfg->len++] = subsection;
            }
            continue;
        }
        if (cfg->local_clone && section != EXTENSIONS) {
            if (((section == UPLOADPACK || section == TRANSFER) && (!patterns || key == KEY_hiderefs)) ||
                key == KEY_promisor ||
                (key == KEY_repositoryformatversion && !eq(value, "0") && !eq(value, "1"))) return false;
            continue;
        }
        if (!cfg->fetch_key && !cfg->local_clone && !patterns) {
            if (section == CORE && !source_push_core(p, value)) return false;
            if (key >= (int)pushing && key <= KEY_pushurl) return false;
            if (pushing) {
                if (!push_setting(cfg, section, subsection, key, value)) return false;
                continue;
            }
        }
        if (section == REMOTE && eq(subsection, cfg->name)) {
            if (patterns) {
                if (key == KEY_uploadpack || key == KEY_serveroption) return false;
                if (key != KEY_url || cfg->address) continue;
                value = config_string(value);
                if (!value) return false;
            } else if (strpbrk(value, "\\\"#;")) return false;
            if (key == KEY_url) {
                if (cfg->address || !*value) return false;
                cfg->address = value;
            } else if (!cfg->fetch_key) continue;
            else if (key == KEY_fetch) {
                if (empty_refmap) continue;
                if (spec) return false;
                map_force = *value == '+';
                spec = value + map_force;
            } else if (key == KEY_prune) {
                int flag = source_parse_git_bool(value, false);
                if (flag < 0) return false;
                cfg->remote_prune = flag ? ENABLE : DISABLE;
            } else if (key == KEY_tagopt && eq(value, "--no-tags")) {
                if (tag_mode == FOLLOW_TAGS) tag_mode = NO_TAGS;
            } else if (key != KEY_pushurl) return false;
        } else if (section == BRANCH && eq(subsection, cfg->branch)) {
            if (key != KEY_remote && (key != KEY_merge || patterns)) continue;
            if (out) {
                size_t n = (size_t)(raw + (start_line - data) - keep);
                if (fwrite(keep, 1, n, out) != n) return false;
                keep = raw + (rest ? rest - data : (ptrdiff_t)strlen(raw));
            } else {
                value = config_string(value);
                if (!value || (key == KEY_merge && !cfg->fetch_key && merge_ref)) return false;
                if (key == KEY_remote) branch_remote = value;
                else merge_ref = value;
            }
        } else if (section == EXTENSIONS) {
            if (key == KEY_objectformat && eq(value, "sha256")) cfg->format = SOURCE_HASH_SHA256;
            else if (key != KEY_refstorage || !eq(value, "files")) return false;
        } else if (patterns) {
            if (section == CORE && key == KEY_sshcommand) custom_ssh = true;
        } else if (!cfg->fetch_key) continue;
        else if (section == USER && !subsection) {
            if (key == KEY_name || key == KEY_email) {
                value = config_string(value);
                if (!value || strlen(value) >= 256) return false;
                source_fetch_user[key == KEY_email] = value;
            }
        } else if (section == FETCH) {
            int flag = source_parse_git_bool(value, false);
            if (key == KEY_prune && flag >= 0) cfg->global_prune = flag ? ENABLE : DISABLE;
            else if (flag) return false;
        }
        else if (section == CORE) {
            if (key == KEY_sshcommand) custom_ssh = true;
            if (key == KEY_logallrefupdates) log_refs = source_parse_git_bool(value, false) != 0;
        }
    }
    return !out || fputs(keep, out) >= 0;
}

static bool config_file(remote_config *cfg, const char *path, FILE *out, unsigned level) {
    uint8_t *raw;
    size_t len;
    int rc = source_read_entire_file(path, &raw, &len);
    if (rc) return !out && rc == SOURCE_ERR_NOTFOUND;
    if (cfg->fetch_key) hash_text(cfg->fetch_key, (char *)raw);
    char *data = out ? source_strdup_n((char *)raw, len) : source_arena_strndup(cfg->storage, (char *)raw, len);
    bool ok = data && strlen(data) == len && config_lines(cfg, data, (char *)raw, out, path, level);
    if (out) free(data);
    free(raw);
    return ok;
}

bool source_net_repo_format(const source_repo *r, source_hash_alg *alg_out);
bool source_net_repo_format(const source_repo *r, source_hash_alg *alg_out) {
    if (source_joined_stat(r->common_dir, "reftable", NULL, false) ||
        source_joined_stat(r->git_dir, "reftable", NULL, false))
        return false;
    remote_config cfg = {.storage = &arena, .format = SOURCE_HASH_SHA1, .local_clone = true, .git_dir = r->git_dir};
    char path[SOURCE_PATH_MAX];
    if (source_path_join(path, sizeof path, r->common_dir, "config") || !config_file(&cfg, path, NULL, 0))
        return false;
    *alg_out = cfg.format;
    return true;
}

static bool read_config(remote_config *cfg, const char *dir) {
    const char *system = getenv("GIT_CONFIG_SYSTEM"), *global = getenv("GIT_CONFIG_GLOBAL"), *home = getenv("HOME");
    const char *nosys = getenv("GIT_CONFIG_NOSYSTEM");
    char buf[SOURCE_PATH_MAX];
    cfg->format = SOURCE_HASH_SHA1;
    if ((!nosys || !source_config_parse_bool(nosys, false)) &&
        !config_file(cfg, system ? system : "/etc/gitconfig", NULL, 0)) return false;
    if (global) {
        if (!config_file(cfg, global, NULL, 0)) return false;
    } else if ((source_xdg_git_path("config", buf, sizeof buf) && !config_file(cfg, buf, NULL, 0)) ||
               (home && (source_path_join(buf, sizeof buf, home, ".gitconfig") || !config_file(cfg, buf, NULL, 0)))) return false;
    return !dir || (!source_path_join(buf, sizeof buf, dir, "config") && config_file(cfg, buf, NULL, 0));
}

static bool push_url(source_push_remote *target, const char *address) {
    if (address) {
        if (!source_refs_is_valid_branch_name(target->name)) return false;
    } else {
        address = target->name;
        if (!strpbrk(address, ":/")) return false;
        target->name = NULL;
    }
    if (source_net_parse_url(address, &target->url)) return false;
    target->url.receive_pack = true;
    return true;
}

bool source_push_prepare(source_push_remote *target) {
    source_repo *r = &target->repo;
    char path[SOURCE_PATH_MAX];
    remote_config cfg = {.storage = &target->storage, .name = target->name, .git_dir = r->git_dir};
    if (!read_config(&cfg, r->common_dir)) return false;
    target->alg = cfg.format;
    if (!push_url(target, cfg.address)) return false;
    if (target->url.scheme == SOURCE_NET_SSH) {
        if (!runtime_dir(path, sizeof path) || source_path_join(target->control, sizeof target->control, path, "ssh-%C"))
            return false;
    }
    return true;
}

int source_push_defaults(source_push_remote *t, bool tracking_lease, bool upstream_opt, const char **implicit) {
    char path[SOURCE_PATH_MAX], branch[512];
    if (!source_read_head_symref(t->repo.git_dir, branch, sizeof branch, NULL, 0) && implicit) return SOURCE_ERR_FALLBACK;
    push_defaults cfg = {.tracking_lease = tracking_lease};
    remote_config config = {.storage = &t->storage, .name = t->name, .branch = branch, .push = &cfg};
    if (!read_config(&config, t->repo.common_dir)) return SOURCE_ERR_FALLBACK;
    t->alg = config.format;
    const char *upstream = cfg.upstream ? cfg.upstream : cfg.remotes && !cfg.remotes->next ? cfg.remotes->name : "origin";
    if (!t->name) t->name = upstream;
    if (tracking_lease && (!cfg.mapped || strcmp(cfg.mapped, t->name))) return SOURCE_ERR_FALLBACK;
    if (implicit && !cfg.current && !strcmp(t->name, upstream) &&
        (!cfg.merge || !source_net_branch_ref(cfg.merge) || strcmp(cfg.merge + 11, branch)))
        return source_error(json, "Current branch has no matching upstream", 1);
    if (implicit) {
        if (!source_refs_is_valid_branch_name(branch) || source_path_join(path, sizeof path, "refs/heads/", branch)) return SOURCE_ERR_FALLBACK;
        *implicit = source_arena_strndup(&t->storage, path, strlen(path));
        if (!*implicit) return 1;
    }
    if (!cfg.configured) return source_push_prepare(t) ? 0 : SOURCE_ERR_FALLBACK;
    if (upstream_opt) return SOURCE_ERR_FALLBACK;
    const char *address = NULL;
    for (push_remote *r = cfg.remotes; r; r = r->next) {
        if (strcmp(r->name, t->name)) continue;
        if (address) return SOURCE_ERR_FALLBACK;
        address = r->url;
    }
    return push_url(t, address) ? 0 : SOURCE_ERR_FALLBACK;
}

typedef struct {
    const char *name;
    source_ref_lock lock;
} stale_ref;

static int compare_stale(const void *a, const void *b) {
    return strcmp(((const stale_ref *)a)->name, ((const stale_ref *)b)->name);
}

static bool prune_tracking(FILE *out, const char *path, const stale_ref *drop, size_t n) {
    FILE *in = fopen(path, "r");
    if (!in) return false;
    bool skip = false;
    char *text = NULL;
    size_t cap = 0;
    ssize_t len;
    while ((len = getline(&text, &cap, in)) > 0) {
        if (strlen(text) != (size_t)len) break;
        if (skip && *text == '^') continue;
        char *ref = strchr(text, ' ');
        if (text[len - 1] != '\n') break;
        text[len - 1] = 0;
        skip = ref && *text != '#' && bsearch(&(stale_ref){.name = ref + 1}, drop, n, sizeof *drop, compare_stale);
        text[len - 1] = '\n';
        if (!skip && fputs(text, out) < 0) break;
    }
    bool ok = len < 0 && feof(in) && !ferror(in);
    free(text);
    fclose(in);
    return ok;
}

static bool rewrite(const char *dir, const stale_ref *drop, size_t n, const char *branch, const char *config) {
    source_ref_lock lock = {0};
    if (source_refs_stage(&lock, dir, branch ? "config" : "packed-refs", NULL, 0)) return false;
    FILE *out = fopen(lock.lock.data, "w");
    struct stat st;
    bool ok = out && !lstat(lock.path, &st) && S_ISREG(st.st_mode) && !fchmod(fileno(out), st.st_mode & 0777);
    if (ok && branch) {
        remote_config cfg = {.branch = branch};
        ok = config_file(&cfg, lock.path, out, 0) && fputs(config, out) >= 0;
    } else if (ok) ok = prune_tracking(out, lock.path, drop, n);
    if (ok && (fflush(out) || fsync(fileno(out)))) ok = false;
    if (out && fclose(out)) ok = false;
    return !source_refs_finish(&lock, ok) && ok;
}

bool source_push_track(source_push_remote *target, const char *tracking, const source_oid *tip,
                       const char *branch, const char *merge) {
    if (!*tracking) return true;
    const char *dir = target->repo.common_dir;
    if (!source_oid_is_zero(tip)) {
        if (source_refs_write_branch(dir, tracking, tip, true)) return false;
        return !branch || rewrite(dir, NULL, 0, branch,
            str("\n[branch \"%s\"]\n\tremote = %s\n\tmerge = \"%s\"\n", branch, target->name, merge));
    }
    source_ref_lock lock = {0};
    if (source_refs_has_df_conflict(dir, tracking) || source_refs_stage(&lock, dir, tracking, NULL, 0)) return false;
    int rc = source_scan_packed_refs(dir, tracking, 0, (int)target->alg, NULL);
    bool ok = (rc == SOURCE_ERR_NOTFOUND || (!rc && rewrite(dir, &(stale_ref){.name = tracking}, 1, NULL, NULL))) &&
              (!unlink(lock.path) || errno == ENOENT);
    source_refs_finish(&lock, false);
    return ok;
}

static void hash_environment(source_hash_ctx *ctx) {
    source_hash_init(ctx, SOURCE_HASH_SHA256, false);
    for (char **e = environ; *e; e++) if (!shell_entry(*e)) hash_text(ctx, *e);
}

static bool parse_endpoint(const char *address) {
    if (!source_net_parse_url(address, &endpoint)) return true;
    struct stat st;
    if (!address || *address == '-' || strstr(address, "://") || strlen(address) >= SOURCE_PATH_MAX ||
        strpbrk(address, "\r\n") || stat(address, &st) || !S_ISDIR(st.st_mode)) return false;
    endpoint = (source_net_url){.url = address, .path = address, .scheme = SOURCE_NET_LOCAL};
    return true;
}

static const char *wildcard_prefix(char *dst) {
    size_t len = strlen(dst);
    if (len <= 15 || strncmp(dst, "refs/remotes/", 13) || strcmp(dst + len - 2, "/*")) return NULL;
    dst[len - 1] = 'x';
    if (!source_refs_is_valid_branch_name(dst)) return NULL;
    dst[len - 1] = 0;
    return dst;
}

static bool resolve_remote(remote_config *cfg, const char *dir) {
    static char current[512];
    if (dir && (!patterns || !remote)) source_read_head_symref(repo.git_dir, current, sizeof current, NULL, 0);
    cfg->branch = current;
    if (!remote) {
        if (*current && !(patterns ? read_config(cfg, dir) : config_file(cfg, str("%s/config", dir), NULL, 0))) return false;
        remote = branch_remote ? branch_remote : "origin";
        if (!patterns && !source_refs_is_valid_branch_name(remote)) return false;
        cfg->name = remote;
    }
    if (cfg->fetch_key) hash_text(cfg->fetch_key, remote);
    if (!read_config(cfg, dir)) return false;
    url = cfg->address;
    return true;
}

static bool remote_endpoint(void) {
    return parse_endpoint(url) && (endpoint.scheme != SOURCE_NET_SSH ||
           (!custom_ssh && !source_env_any("GIT_SSH\0GIT_SSH_COMMAND\0GIT_SSH_VARIANT\0")));
}

static bool configure(char *key) {
    if (source_env_any("GIT_OBJECT_DIRECTORY\0"
                       "GIT_ALLOW_PROTOCOL\0GIT_PROTOCOL_FROM_USER\0GIT_SHALLOW_FILE\0") ||
        source_joined_stat(repo.common_dir, "modules", NULL, false) ||
        source_joined_stat(repo.common_dir, "reftable", NULL, false)) return false;
    source_hash_ctx ctx;
    hash_environment(&ctx);
    hash_text(&ctx, repo.common_dir);
    remote_config cfg = {.storage = &arena, .fetch_key = &ctx, .name = remote, .git_dir = repo.git_dir};
    if (!resolve_remote(&cfg, repo.common_dir)) return false;
    alg = cfg.format;
    if (!eq(branch_remote, remote)) merge_ref = NULL;
    prune = prune_option == ENABLE || (prune_option == DEFAULT &&
            (cfg.remote_prune ? cfg.remote_prune : cfg.global_prune) == ENABLE);
    prune_tags = tag_pattern || (prune_tags && !nwanted && !pattern);
    if (prune_tags) tag_mode = ALL_TAGS;
    if (url && !spec && (repo.is_bare || nwanted || pattern || tag_pattern)) {
        if (!nwanted) merge_ref = "HEAD";
    } else if (url) {
        if (!spec || !source_net_branch_ref(spec)) return false;
        char *colon = strchr(spec, ':');
        if (!colon) return false;
        *colon = 0;
        if (eq(spec + 11, "*")) {
            mapping = wildcard_prefix(colon + 1);
            if (!mapping) return false;
            spec = NULL;
        } else {
            mapping = str("refs/remotes/%s/", remote);
            if (!eq(colon + 1, str("%s%s", mapping, spec + 11)) ||
                !source_refs_is_valid_branch_name(spec + 11)) return false;
        }
    } else {
        if ((!nwanted && !pattern && !tag_pattern) || !strpbrk(remote, "/:")) return false;
        url = remote;
    }
    if (pattern || tag_pattern) {
        if (pattern && !eq(pattern, mapping) && !spec) tracking_map = mapping;
        mapping = pattern;
        spec = NULL;
    }
    return remote_endpoint() && hash_end(&ctx, key);
}

enum { TIMEOUT = 60000 };

static bool receive(int fd, void *data, size_t size) {
    char *p = data;
    while (size) {
        struct pollfd f = {fd, POLLIN, 0};
        if (poll(&f, 1, TIMEOUT + 5000) <= 0) return false;
        ssize_t n = read(fd, p, size);
        if (n <= 0) return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

static int frame(void *ctx, const uint8_t *data, size_t len) {
    int fd = *(int *)ctx;
    return source_write_all(fd, &len, sizeof(len)) || (len && source_write_all(fd, data, len));
}

static int save_advert(void *ctx, const uint8_t *data, size_t size) {
    source_buf *b = ctx;
    return b->len + size > 32768 || source_buf_append(b, data, size);
}

static bool exchange(int fd, source_buf *advert) {
    if (!reader.conn || source_clone_filter) {
        if (!reader.conn && source_net_connect(&reader.conn, &endpoint, NULL, TIMEOUT)) return false;
        source_buf_reset(advert);
        if (source_net_http(reader.conn, NULL, save_advert, advert, TIMEOUT)) return false;
    }
    if (!advert->len || frame(&fd, (uint8_t *)advert->data, advert->len) || frame(&fd, NULL, 0)) return false;
    size_t n;
    while (receive(fd, &n, sizeof(n))) {
        source_buf_reset(&request);
        if (n > 67108864 || source_buf_reserve(&request, n) || !receive(fd, request.data, n)) return false;
        request.len = n;
        if (source_net_http(reader.conn, &request, frame, &fd, TIMEOUT) || frame(&fd, NULL, 0)) return false;
    }
    return true;
}

static bool bound_socket(const char *path, const struct stat *bound) {
    struct stat st;
    return !lstat(path, &st) && st.st_dev == bound->st_dev && st.st_ino == bound->st_ino;
}

static void serve(int listener, const char *dir, const char *path, const struct stat *bound) {
    int guard = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (guard < 0) _exit(1);
    source_buf advert = {0};
    struct pollfd ready = {listener, POLLIN, 0};
    double deadline = source_now_ms() + 120000;
    while (bound_socket(path, bound)) {
        int n = poll(&ready, 1, 200);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) break;
        if (!n) {
            if (source_now_ms() < deadline) continue;
            if (flock(guard, LOCK_EX)) break;
            if (poll(&ready, 1, 0) <= 0) {
                if (bound_socket(path, bound)) unlink(path);
                break;
            }
            flock(guard, LOCK_UN);
        }
        int fd = accept(listener, NULL, NULL);
        if (fd < 0) break;
        if (peer_ok(fd) && !exchange(fd, &advert)) {
            source_net_close(reader.conn);
            reader.conn = NULL;
        }
        close(fd);
        deadline = source_now_ms() + 120000;
    }
    close(guard);
    source_net_close(reader.conn);
}

static void close_inherited(void) {
#ifdef __linux__
    if (close_range(4, ~0U, 0))
        _exit(1);
#else
    DIR *dir = opendir("/dev/fd");
    if (!dir)
        _exit(1);
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry)
            break;
        int fd = atoi(entry->d_name);
        if (fd > 3 && fd != dirfd(dir))
            close(fd);
    }
    if (errno || closedir(dir))
        _exit(1);
#endif
}

static int launch(const struct sockaddr_un *addr, const char *runtime) {
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listener < 0)
        return -1;
    unlink(addr->sun_path);
    struct stat bound;
    if (bind(listener, (const struct sockaddr *)addr, sizeof(*addr)) ||
        lstat(addr->sun_path, &bound) || listen(listener, 64)) {
        close(listener);
        return -1;
    }
    pid_t pid = fork();
    if (!pid) {
        if (setsid() < 0 || dup2(listener, 3) < 0 || fcntl(3, F_SETFD, FD_CLOEXEC))
            _exit(1);
        close_inherited();
        int null = open("/dev/null", O_RDWR);
        for (int i = 0; i < 3; i++)
            if (dup2(null, i) < 0)
                _exit(1);
        if (null > 3)
            close(null);
        serve(3, runtime, addr->sun_path, &bound);
        _exit(0);
    }
    close(listener);
    return pid < 0 ? -1 : 0;
}

static int connect_http(const char *dir, const char *name) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (source_path_join(addr.sun_path, sizeof addr.sun_path, dir, name)) return -1;
    int guard = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (guard < 0) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    bool ok = false;
    if (fd >= 0 && !flock(guard, LOCK_EX)) {
        ok = !connect(fd, (struct sockaddr *)&addr, sizeof addr);
        if (!ok && (errno == ENOENT || errno == ECONNREFUSED))
            ok = !launch(&addr, dir) && !connect(fd, (struct sockaddr *)&addr, sizeof addr);
    }
    close(guard);
    if (ok && peer_ok(fd)) return fd;
    if (fd >= 0) close(fd);
    return -1;
}

static bool connect_remote(const char *key) {
    char dir[sizeof(((struct sockaddr_un *)0)->sun_path)];
    if (!runtime_dir(dir, sizeof dir)) return false;
    if (endpoint.scheme > SOURCE_NET_HTTPS)
        return !source_net_connect(&reader.conn, &endpoint, str("%s/ssh-%.32s", dir, key), TIMEOUT);
    reader.peer = connect_http(dir, str("%s-%.24s", source_clone_filter ? "filter" : "fetch", key));
    return reader.peer >= 0;
}

static int collect(void *ctx, const uint8_t *data, size_t size) {
    return source_buf_append(ctx, data, size);
}

bool source_receive_request(source_packet_reader *r, const source_buf *post, int timeout_ms) {
    source_buf_reset(&r->body);
    if (source_net_http(r->conn, post, collect, &r->body, timeout_ms)) return false;
    r->pos = 0;
    r->end = r->body.len;
    return r->end != 0;
}

static bool take(source_packet_reader *r, void *dst, size_t n) {
    while (n) {
        if (r->pos == r->end) {
            r->pos = 0;
            if (r->body.data) return false;
            if (r->conn) {
                ssize_t got = source_net_stream_read(r->conn, r->input, sizeof r->input, TIMEOUT);
                if (got <= 0) return false;
                r->end = (size_t)got;
            } else if (!receive(r->peer, &r->end, sizeof r->end) || !r->end || r->end > sizeof r->input ||
                       !receive(r->peer, r->input, r->end)) return false;
        }
        size_t part = r->end - r->pos < n ? r->end - r->pos : n;
        memcpy(dst, (r->body.data ? r->body.data : r->input) + r->pos, part);
        r->pos += part;
        n -= part;
        dst = (char *)dst + part;
    }
    return true;
}

static bool response_end(void) {
    size_t n;
    return reader.conn || (reader.pos == reader.end && receive(reader.peer, &n, sizeof(n)) && !n);
}

int source_read_packet(source_packet_reader *r, char *data) {
    char h[5] = {0};
    if (!take(r, h, 4) || strspn(h, "0123456789abcdefABCDEF") != 4) return -1;
    int n = (int)strtol(h, NULL, 16);
    if (n <= 2) return n;
    if (n <= 4 || n > 65520 || !take(r, data, (size_t)n - 4)) return -1;
    data[n - 4] = 0;
    return n;
}

static char line[65521];
static int packet(bool binary) {
    int n = source_read_packet(&reader, line);
    if (!binary && n > 4) {
        int len = n - 4;
        if (line[len - 1] == '\n') len--;
        line[len] = 0;
        if (strcspn(line, "\r\n") != (size_t)len) return -1;
    }
    return n;
}

static bool format_advertised;
static int advertisement(void) {
    int n = packet(true);
    if (n == 30 && !memcmp(line, "# service=git-upload-pack\n", 26) && !packet(false)) n = packet(true);
    return n;
}

static int capabilities(int n, bool cloning) {
    if (n < 0) return ERROR;
    if (n != 14 || memcmp(line, "version 2\n", 10)) return DELEGATE;
    bool refs = false, fetch = false, filter = false, match = alg == SOURCE_HASH_SHA1;
    while ((n = packet(false)) > 4) {
        char *value = strchr(line, '=');
        if (value) *value++ = 0;
        int k = source_word_index(line, "ls-refs\0fetch\0object-format\0");
        if (!k) refs = true;
        else if (k == 1) {
            fetch = true;
            while (value) {
                const char *feature = strsep(&value, " ");
                if (eq(feature, "shallow")) supports_shallow = true;
                if (eq(feature, "filter")) filter = true;
            }
        } else if (k == 2) {
            format_advertised = true;
            if (cloning && eq(value, "sha256")) alg = SOURCE_HASH_SHA256;
            match = eq(value, source_hash_name(alg));
        }
    }
    if (n || !response_end()) return ERROR;
    if ((depth || shallow.len) && !supports_shallow) return DELEGATE;
    if (source_clone_filter && !filter) return DELEGATE;
    return refs && (fetch || patterns) && match ? UNCHANGED : DELEGATE;
}

static void emit(const char *prefix, const char *value) {
    size_t n = strlen(prefix) + strlen(value) + 5;
    if (n > 65520 || source_buf_appendf(&request, "%04x%s%s\n", (unsigned)n, prefix, value)) exit(1);
}

static void command(const char *name) {
    source_buf_reset(&request);
    emit("command=", name);
    if (format_advertised) emit("object-format=", source_hash_name(alg));
    if (source_buf_append_str(&request, "0001")) exit(1);
}

static bool send_command(void) {
    if (source_buf_append_str(&request, "0000")) return false;
    if (reader.body.data) return source_receive_request(&reader, &request, TIMEOUT);
    if (reader.conn) return !source_net_stream_write(reader.conn, request.data, request.len, TIMEOUT);
    return !frame(&reader.peer, (uint8_t *)request.data, request.len);
}

static char *split_ref(int n, bool v2, char **attr) {
    char *name = strchr(line, ' ');
    if (!name) return NULL;
    *name++ = 0;
    char *p = v2 ? strchr(name, ' ') : memchr(name, 0, (size_t)(line + n - 4 - name));
    if (p) *p++ = 0;
    *attr = p;
    if (!v2) source_trim_ws_end(name);
    return name;
}

static bool matches(const char *name) {
    if ((list_heads || list_tags) && !(list_heads && source_net_branch_ref(name)) &&
        !(list_tags && source_net_tag_ref(name))) return false;
    if (refs_only && (!source_net_ref(name) || strstr(name, "^{}"))) return false;
    for (char **p = patterns; *p; p++) {
        const char *part = name;
        do {
            if (!fnmatch(*p, part, 0)) return true;
            part = strchr(part, '/');
            if (!part) break;
            part++;
        } while (*part);
    }
    return !*patterns;
}

static void print_ref(const char *name, const char *hex, const char *target) {
    if (!matches(name)) return;
    if (symref && target) printf("ref: %s\t%s\n", target, name);
    printf("%s\t%s\n", hex, name);
    count++;
}

static bool print_remote_refs(int n, bool v2) {
    if (!v2 && n == 14 && eq(line, "version 1\n")) n = packet(true);
    for (; n > 4; n = packet(false)) {
        char *attr, *name = split_ref(n, v2, &attr);
        if (!name) return false;
        if (eq(line, "shallow")) continue;
        if (!v2) alg = strlen(line) == 64 ? SOURCE_HASH_SHA256 : SOURCE_HASH_SHA1;
        if (source_oid_from_hex(line, strlen(line), alg, NULL)) return false;
        if (eq(name, "capabilities^{}")) continue;
        const char *target = NULL, *peel = NULL;
        while (attr) {
            char *field = strsep(&attr, " \n");
            if (!strncmp(field, "peeled:", 7)) peel = field + 7;
            if (!strncmp(field, "symref-target:", 14)) target = field + 14;
            if (!strncmp(field, "symref=HEAD:", 12)) target = field + 12;
        }
        print_ref(name, line, target);
        if (peel && !refs_only) {
            if (source_oid_from_hex(peel, strlen(peel), alg, NULL)) return false;
            print_ref(str("%s^{}", name), peel, NULL);
        }
    }
    return !n && response_end();
}

static bool listed(const advertised *ref, bool store_tag, const char *destination) {
    const char *name = ref->name;
    bool is_tag = source_net_tag_ref(name);
    if (!source_vec_grow((void **)&updates, &capacity, count + 1, sizeof(*updates), 8)) return false;
    source_fetch_ref_update *u = &updates[count];
    *u = (source_fetch_ref_update){.new_oid = ref->oid, .is_tag = is_tag,
                                   .not_for_merge = store_tag ? !tag_pattern : !nwanted && !pattern && !eq(name, merge_ref)};
    strcpy(u->remote_ref, name);
    if (destination) strcpy(u->local_ref, destination);
    else if (store_tag) strcpy(u->local_ref, name);
    else if (!is_tag && !ref->selected && mapping && (!spec || eq(name, spec))) {
        if ((size_t)snprintf(u->local_ref, sizeof u->local_ref, "%s%s", mapping, name + 11) >= sizeof u->local_ref) return false;
    }
    if (*u->local_ref) {
        if (source_read_symref_joined(repo.common_dir, u->local_ref, NULL, 0)) return false;
        int rc = source_refs_resolve_ref(repo.git_dir, repo.common_dir, alg, u->local_ref, &u->old_oid);
        if (rc && rc != SOURCE_ERR_NOTFOUND) return false;
        u->has_old = !rc;
        if (store_tag && u->has_old) {
            if (tag_mode != ALL_TAGS) return true;
            if (!force && !source_oid_eq(&u->old_oid, &u->new_oid)) return false;
        }
    }
    count++;
    return true;
}

static bool list_tracking(advertised *ref, const char *prefix, const char *existing) {
    const char *tracking = str("%s%s", prefix, ref->name + 11);
    if (eq(tracking, existing)) return true;
    if (strlen(tracking) >= sizeof updates->local_ref || !listed(ref, false, tracking)) return false;
    updates[count - 1].remote_ref[0] = 0;
    return true;
}

static bool list_refs(source_clone *c) {
    command("ls-refs");
    bool single = c && c->single && c->branch;
    if (patterns || (c && !single)) emit("symrefs", "");
    if (c && !single) {
        emit("unborn", "");
        emit("ref-prefix ", "HEAD");
    }
    emit("peel", "");
    if (patterns) {
        if (list_heads) emit("ref-prefix ", "refs/heads/");
        if (list_tags) emit("ref-prefix ", "refs/tags/");
        return send_command() && print_remote_refs(packet(false), true);
    }
    bool follow = tag_mode == ALL_TAGS || (mapping && !nwanted && tag_mode == FOLLOW_TAGS);
    if (follow) emit("ref-prefix ", "refs/tags/");
    bool bare_head = !c && !mapping && !nwanted;
    if (!nwanted && !tag_pattern) emit("ref-prefix ", bare_head ? "HEAD" : spec ? spec : "refs/heads/");
    for (size_t i = 0; i < nwanted; i++) {
        emit("ref-prefix ", wanted[i].branch);
        if (!follow && wanted[i].tag) emit("ref-prefix ", wanted[i].tag);
    }
    if (!send_command()) return false;
    advertised **tail = &tags, *heads = NULL, **last = &heads;
    int n;
    while ((n = packet(false)) > 4) {
        char *attr, *name = split_ref(n, true, &attr);
        if (!name) return false;
        if (c && eq(name, "HEAD") && attr) {
            attr[strcspn(attr, " ")] = 0;
            const char *target = source_strip_key_prefix(attr, "symref-target:refs/heads/");
            if (target && source_refs_is_valid_branch_name(target)) c->head = str("%s", target);
            continue;
        }
        bool is_tag = source_net_tag_ref(name);
        bool is_head = bare_head && eq(name, "HEAD");
        if (!is_tag && !is_head && (bare_head || !source_net_branch_ref(name))) continue;
        advertised *ref = source_arena_alloc(&arena, sizeof(*ref), _Alignof(advertised));
        if (!ref || strlen(name) >= sizeof(updates->remote_ref) || (!is_head && !source_refs_is_valid_branch_name(name))) return false;
        *ref = (advertised){.name = str("%s", name)};
        if (source_oid_from_hex(line, strlen(line), alg, &ref->oid) || source_oid_is_zero(&ref->oid)) return false;
        if (attr && !strncmp(attr, "peeled:", 7) &&
            source_oid_from_hex(attr + 7, strcspn(attr + 7, " "), alg, &ref->peeled)) return false;
        for (size_t i = 0; i < nwanted; i++) {
            selection *s = &wanted[i];
            if (eq(name, s->tag) || (!s->match && eq(name, s->branch))) s->match = ref;
        }
        if (is_tag && follow) {
            source_oid old;
            if (tag_mode == FOLLOW_TAGS && !source_refs_resolve_ref(repo.git_dir, repo.common_dir, alg, name, &old) &&
                !source_read_symref_joined(repo.common_dir, name, NULL, 0)) continue;
            *tail = ref;
            tail = &ref->next;
        } else if (!is_tag && !nwanted && (!spec || eq(name, spec))) {
            if (heads && !pattern && eq(name, merge_ref)) {
                ref->next = heads;
                heads = ref;
            } else {
                *last = ref;
                last = &ref->next;
            }
        }
    }
    if (n || !response_end()) return false;
    for (size_t i = 0; i < nwanted; i++) {
        advertised *match = wanted[i].match;
        if (!match || !listed(match, false, wanted[i].destination)) return false;
        if (!wanted[i].destination || eq(wanted[i].destination, match->name)) match->selected = true;
    }
    for (size_t i = 0; mapping && i < nwanted; i++) {
        advertised *match = wanted[i].match;
        if (match->selected || !source_net_branch_ref(match->name) || (spec && !eq(spec, match->name))) continue;
        match->selected = true;
        if (!list_tracking(match, mapping, updates[i].local_ref)) return false;
    }
    if (c) {
        if (!c->branch) c->branch = c->head;
        if (!source_refs_is_valid_branch_name(c->branch) || strpbrk(c->branch, "\"#;")) return false;
        if (c->single) spec = str("refs/heads/%s", c->branch);
    }
    for (advertised *ref = heads; ref; ref = ref->next) {
        if (spec && !eq(spec, ref->name)) continue;
        if (!listed(ref, false, NULL)) return false;
        if (tracking_map && !list_tracking(ref, tracking_map, NULL)) return false;
    }
    if (!c && spec && !nwanted && !count) return false;
    if (single && !count) {
        for (advertised **p = &tags; *p; p = &(*p)->next) {
            advertised *tag = *p;
            if (!eq(tag->name + 10, c->branch)) continue;
            *p = tag->next;
            return listed(tag, true, NULL);
        }
        return false;
    }
    return true;
}

typedef struct {
    const char *name, *target;
    source_oid oid;
    bool packed;
} local_ref;

typedef struct {
    local_ref *refs;
    size_t len, cap;
    bool remote;
} local_list;

static bool collect_ref(void *ctx, const char *name, const source_oid *packed) {
    local_list *list = ctx;
    if (!list->remote && !source_refs_is_valid_branch_name(name)) return true;
    if (!source_vec_grow((void **)&list->refs, &list->cap, list->len + 1, sizeof(local_ref), 16)) return false;
    local_ref *r = list->refs + list->len;
    *r = (local_ref){.name = str("%s", name), .packed = packed != NULL};
    if (packed) r->oid = *packed;
    else if (list->remote) {
        char target[SOURCE_PATH_MAX];
        int rc;
        if (eq(name, "HEAD")) {
            rc = source_refs_read_head(repo.git_dir, repo.common_dir, alg, &r->oid, target, sizeof target);
            if (rc == SOURCE_ERR_NOTFOUND) return true;
        } else {
            rc = source_refs_resolve_ref(repo.git_dir, repo.common_dir, alg, name, &r->oid);
            if (!symref || !source_read_symref_joined(repo.common_dir, name, target, sizeof target)) *target = 0;
        }
        if (rc) return false;
        if (*target) r->target = str("%s", target);
    }
    list->len++;
    return true;
}

static bool reverse_names;

static int local_order(const void *a, const void *b) {
    const local_ref *x = a, *y = b;
    int order = reverse_names ? strcmp(y->name, x->name) : strcmp(x->name, y->name);
    return order ? order : x->packed - y->packed;
}

static bool peel_local(source_oid *oid) {
    if (!*odb.objects_dir && source_odb_open(&odb, repo.common_dir, alg)) return false;
    for (unsigned i = 0; i < 32; i++) {
        source_obj_type type;
        if (source_odb_read_header(&odb, oid, &type)) return false;
        if (type != SOURCE_OBJ_TAG) return i != 0;
        uint8_t *raw;
        size_t len;
        if (source_odb_read(&odb, oid, &type, &raw, &len)) return false;
        const uint8_t *p = raw;
        bool ok = source_refs_take_oid(&odb, &p, &len, "object ", oid);
        free(raw);
        if (!ok) return false;
    }
    return false;
}

static bool local_listing(void) {
    char path[SOURCE_PATH_MAX];
    struct stat st;
    if (source_path_realpath(endpoint.path, path, sizeof path) || source_repo_discover(path, &repo) ||
        !eq(path, repo.is_bare ? repo.git_dir : repo.top_level) || !eq(repo.git_dir, repo.common_dir) ||
        stat(repo.git_dir, &st) || st.st_uid != geteuid() ||
        !source_joined_stat(repo.git_dir, "objects", &st, false) || !S_ISDIR(st.st_mode) ||
        !source_joined_stat(repo.git_dir, "refs", &st, false) || !S_ISDIR(st.st_mode) ||
        source_joined_stat(repo.git_dir, "reftable", NULL, false)) return false;
    remote_config cfg = {.storage = &arena, .local_clone = true, .git_dir = repo.git_dir};
    if (!read_config(&cfg, repo.common_dir)) return false;
    alg = cfg.format;
    return source_list_refs(&repo, alg, false, NULL, NULL);
}

bool source_list_refs(const source_repo *r, source_hash_alg format, bool reverse,
                      bool (*visit)(void *, const char *, const source_oid *), void *ctx) {
    local_list list = {.remote = !visit};
    bool ok = (visit ? eq(r->git_dir, r->common_dir) || source_visit_loose_refs(r->git_dir, "refs/", 0, collect_ref, &list)
                     : collect_ref(&list, "HEAD", NULL)) && source_visit_refs(r, format, "refs/", collect_ref, &list);
    if (ok && list.len) {
        reverse_names = reverse;
        qsort(list.refs, list.len, sizeof(local_ref), local_order);
        for (size_t i = 0; ok && i < list.len; i++) {
            local_ref *ref = list.refs + i;
            if (i && eq(ref->name, ref[-1].name)) continue;
            if (visit) {
                ok = visit(ctx, ref->name, ref->packed ? &ref->oid : NULL);
                continue;
            }
            char hex[65];
            source_oid_to_hex(&ref->oid, hex);
            print_ref(ref->name, hex, ref->target);
            if (refs_only) continue;
            const char *peeled = str("%s^{}", ref->name);
            if (matches(peeled) && peel_local(&ref->oid)) {
                source_oid_to_hex(&ref->oid, hex);
                print_ref(peeled, hex, NULL);
            }
        }
    }
    free(list.refs);
    return ok;
}

static int ls_remote(char **args) {
    while (*args && **args == '-') {
        int k = source_word_index(*args++, "--\0--heads\0-h\0--tags\0-t\0--refs\0--symref\0--exit-code\0-q\0--quiet\0");
        if (k < 0) return delegate();
        if (!k) break;
        if (k <= 2) list_heads = true;
        else if (k <= 4) list_tags = true;
        else if (k == 5) refs_only = true;
        else if (k == 6) symref = true;
        else if (k == 7) exit_code = true;
        else quiet = true;
    }
    bool implicit = !*args;
    if (!implicit) remote = *args++;
    patterns = args;
    if (source_repo_env() || source_env_any("GIT_ALLOW_PROTOCOL\0GIT_PROTOCOL_FROM_USER\0GIT_NAMESPACE\0")) return delegate();
    int rc = source_repo_discover(NULL, &repo);
    if (rc && rc != SOURCE_ERR_NOTFOUND) return delegate();
    remote_config cfg = {.storage = &arena, .name = remote, .git_dir = rc ? "" : repo.git_dir};
    if (!resolve_remote(&cfg, rc ? NULL : repo.common_dir) || (implicit && !url)) return delegate();
    if (!url) url = remote;
    size_t best = 0;
    const char *base = NULL;
    for (url_rule *r = rules; r; r = r->next) {
        size_t len = strlen(r->prefix);
        if (len >= best && !strncmp(url, r->prefix, len)) {
            best = len;
            base = r->base;
        }
    }
    if (base) url = str("%s%s", base, url + best);
    if (!remote_endpoint()) return delegate();
    if (endpoint.scheme == SOURCE_NET_LOCAL) {
        if (endpoint.path != url && strchr(endpoint.path, '%')) {
            char *path = str("%s", endpoint.path), *dst = path;
            for (const char *p = path; *p; p++) {
                if (*p == '%' && p[1] && p[2]) {
                    char pair[3] = {p[1], p[2]};
                    if (strspn(pair, "0123456789abcdefABCDEF") == 2) {
                        *dst++ = (char)strtol(pair, NULL, 16);
                        p += 2;
                        continue;
                    }
                }
                *dst++ = *p;
            }
            *dst = 0;
            endpoint.path = path;
        }
        if (local_listing()) goto done;
    }
    signal(SIGPIPE, SIG_IGN);
    bool http = endpoint.scheme <= SOURCE_NET_HTTPS;
    if (source_net_connect(&reader.conn, &endpoint, NULL, TIMEOUT) ||
        (http && !source_receive_request(&reader, NULL, TIMEOUT))) return 128;
    alg = SOURCE_HASH_SHA1;
    int n = advertisement();
    if (n < 0 && endpoint.scheme == SOURCE_NET_LOCAL) {
        fputs("fatal: Could not read from remote repository.\n\nPlease make sure you have the correct access rights\n"
              "and the repository exists.\n", stderr);
        return 128;
    }
    bool v2 = n == 14 && eq(line, "version 2\n");
    if (v2) {
        if (capabilities(n, true) != UNCHANGED || !list_refs(NULL)) return 128;
    } else if (!print_remote_refs(n, false)) return 128;
done:
    if (implicit && !quiet) fprintf(stderr, "From %s\n", url);
    return exit_code && !count ? 2 : 0;
}

static void emit_oid(const char *prefix, const source_oid *oid) {
    char hex[65];
    source_oid_to_hex(oid, hex);
    emit(prefix, hex);
}

static int compare_oid(const void *a, const void *b) {
    return source_oid_cmp(a, b);
}

static bool add_boundary(oid_list *list, const char *hex, size_t len) {
    source_oid oid;
    if (source_oid_from_hex(hex, len, alg, &oid) || source_oid_is_zero(&oid) ||
        !source_vec_grow((void **)&list->ids, &list->cap, list->len + 1, sizeof oid, 8)) return false;
    list->ids[list->len++] = oid;
    return true;
}

static void sort_boundaries(oid_list *list) {
    if (list->len < 2) return;
    qsort(list->ids, list->len, sizeof(source_oid), compare_oid);
    size_t n = 1;
    for (size_t i = 1; i < list->len; i++)
        if (!source_oid_eq(list->ids + i, list->ids + n - 1)) list->ids[n++] = list->ids[i];
    list->len = n;
}

bool source_fetch_is_shallow(const source_oid *oid) {
    return shallow.len && bsearch(oid, shallow.ids, shallow.len, sizeof *oid, compare_oid);
}

static bool read_shallow(void) {
    shallow_path = str("%s/shallow", repo.common_dir);
    if (lstat(shallow_path, &shallow_stat)) return errno == ENOENT && !unshallow;
    uint8_t *raw;
    size_t len, pos = 0, n;
    const uint8_t *p;
    if (!S_ISREG(shallow_stat.st_mode) || source_read_entire_file(shallow_path, &raw, &len)) return false;
    bool ok = true;
    while (ok && source_next_line(raw, len, &pos, &p, &n))
        ok = add_boundary(&shallow, (const char *)p, n);
    free(raw);
    sort_boundaries(&shallow);
    return ok && (shallow.len || !unshallow);
}

static bool shallow_info(void) {
    int n;
    size_t old = shallow.len;
    while ((n = packet(false)) > 4) {
        if (!depth) return false;
        if (!strncmp(line, "shallow ", 8)) {
            if (!add_boundary(&shallow, line + 8, strlen(line + 8))) return false;
        } else if (!strncmp(line, "unshallow ", 10)) {
            if (!add_boundary(&removed, line + 10, strlen(line + 10)) || !old ||
                !bsearch(removed.ids + removed.len - 1, shallow.ids, old, sizeof(source_oid), compare_oid)) return false;
        } else return false;
    }
    if (n != 1) return false;
    sort_boundaries(&shallow);
    sort_boundaries(&removed);
    size_t keep = 0, drop = 0;
    for (size_t i = 0; i < shallow.len; i++) {
        if (drop < removed.len && source_oid_eq(shallow.ids + i, removed.ids + drop)) drop++;
        else shallow.ids[keep++] = shallow.ids[i];
    }
    shallow.len = keep;
    return true;
}

bool source_fetch_publish_shallow(void) {
    if (!depth || (!shallow.len && !removed.len)) return true;
    for (size_t i = 0; i < removed.len; i++) {
        source_fetch_ref_update root = {.new_oid = removed.ids[i]};
        if (source_fetch_verify_connectivity(&odb, &root, 1)) return false;
    }
    source_buf data = {0}, lock = {0};
    bool ok = true;
    for (size_t i = 0; ok && i < shallow.len; i++) {
        source_obj_type type;
        char hex[65];
        source_oid_to_hex(shallow.ids + i, hex);
        ok = !source_odb_read_header(&odb, shallow.ids + i, &type) && type == SOURCE_OBJ_COMMIT &&
             !source_buf_appendf(&data, "%s\n", hex);
    }
    if (ok && !source_write_lock(shallow_path, data.data, data.len, 0644, true, &lock)) {
        struct stat st;
        ok = lstat(shallow_path, &st) ? errno == ENOENT && !shallow_stat.st_ino
                                     : source_stat_matches(&st, &shallow_stat, false);
        if (ok && !data.len) ok = !unlink(shallow_path);
        if (source_finish_lock(lock.data, shallow_path, ok && data.len)) ok = false;
    } else ok = false;
    source_buf_free(&lock);
    source_buf_free(&data);
    return ok;
}

static bool receive_pack(void) {
    source_oid haves[64];
    size_t tips = 0;
    if (*repo.git_dir && source_fetch_collect_haves(&repo, &odb, alg, updates->local_ref, haves, 64, &tips)) return false;
    for (size_t i = 0; i < tips; i++) emit_oid("have ", haves + i);
    emit("done", "");
    if (!send_command()) return false;
    int n = packet(false);
    if (n > 4 && eq(line, "acknowledgments")) {
        while ((n = packet(false)) > 4) {}
        if (n == 1) n = packet(false);
    }
    if (n > 4 && eq(line, "shallow-info")) {
        if (!shallow_info()) return false;
        n = packet(false);
    }
    source_pack_writer *writer;
    if (n <= 4 || !eq(line, "packfile") || source_pack_writer_begin(&writer, odb.objects_dir, alg)) return false;
    while ((n = packet(true)) > 4) {
        size_t len = (size_t)n - 5;
        if (line[0] == 1) {
            if (source_pack_writer_feed(writer, (uint8_t *)line + 1, len)) break;
        } else {
            if (!quiet && !json) fwrite(line + 1, 1, len, stderr);
            if (line[0] != 2) break;
        }
    }
    if (n || !response_end()) {
        source_pack_writer_abort(writer);
        return false;
    }
    source_oid pack;
    uint32_t objects = 0;
    if (source_pack_writer_finish(writer, &odb, &pack, &objects)) return false;
    if (source_clone_filter && objects) {
        char hex[SOURCE_OID_MAX_HEXSZ + 1];
        source_oid_to_hex(&pack, hex);
        if (source_write_file_atomic(str("%s/pack/pack-%s.promisor", odb.objects_dir, hex), "", 0, 0666)) return false;
    }
    source_odb_close(&odb);
    return !source_odb_open(&odb, repo.common_dir, alg);
}

static bool have_object(const source_oid *oid) {
    source_obj_type type;
    return !source_odb_read_header(&odb, oid, &type);
}

static bool download(Result *r, size_t first, advertised *follow, bool deepen) {
    bool need_pack = false;
    for (size_t i = first; i < count; i++) {
        source_fetch_ref_update *u = updates + i;
        if (deepen || !have_object(&u->new_oid)) {
            if (!need_pack) {
                command("fetch");
                emit("ofs-delta", "");
                emit("thin-pack", "");
                if (quiet || json) emit("no-progress", "");
                if (follow) emit("include-tag", "");
                if (source_clone_filter) emit("filter ", source_clone_filter);
                for (size_t j = 0; j < shallow.len; j++) emit_oid("shallow ", shallow.ids + j);
                if (deepen) emit("deepen ", str("%d", depth));
                need_pack = true;
            }
            emit_oid("want ", &u->new_oid);
        }
        if (need_pack || !u->has_old || !source_oid_eq(&u->new_oid, &u->old_oid)) r->outcome = FETCHED;
    }
    if (!need_pack) return true;
    for (advertised *t = follow; t; t = t->next) {
        if (t->peeled.len && have_object(&t->peeled) && !have_object(&t->oid))
            emit_oid("want ", &t->oid);
    }
    return receive_pack();
}

typedef struct {
    const char **keep;
    stale_ref *drop;
    size_t len, cap;
    bool packed;
} prune_plan;

static int compare_name(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static bool stale(void *ctx, const char *name, const source_oid *packed) {
    prune_plan *plan = ctx;
    const char *dir = repo.common_dir;
    if (count && bsearch(&name, plan->keep, count, sizeof name, compare_name)) return true;
    if (!source_refs_is_valid_branch_name(name)) return false;
    if (packed) {
        plan->packed = true;
        if (source_joined_stat(dir, name, NULL, false)) return true;
    } else if (source_read_symref_joined(dir, name, NULL, 0)) return true;
    source_oid old, current;
    if (packed) old = *packed;
    else if (source_refs_resolve_ref(repo.git_dir, dir, alg, name, &old)) return false;
    if (source_refs_has_df_conflict(dir, name) ||
        !source_vec_grow((void **)&plan->drop, &plan->cap, plan->len + 1, sizeof(stale_ref), 8)) return false;
    stale_ref *ref = &plan->drop[plan->len];
    *ref = (stale_ref){.name = str("%s", name)};
    if (source_refs_stage(&ref->lock, dir, name, NULL, 0)) return false;
    plan->len++;
    return !source_read_symref_joined(dir, name, NULL, 0) &&
           !source_refs_resolve_ref(repo.git_dir, dir, alg, name, &current) && source_oid_eq(&old, &current);
}

static bool plan_prune(prune_plan *plan) {
    if (!prune || nwanted) return true;
    if (count) {
        plan->keep = calloc(count, sizeof(*plan->keep));
        if (!plan->keep) return false;
        for (size_t i = 0; i < count; i++) plan->keep[i] = updates[i].local_ref;
        qsort(plan->keep, count, sizeof(*plan->keep), compare_name);
    }
    return (!mapping || spec || source_visit_refs(&repo, alg, mapping, stale, plan)) &&
           (!prune_tags || source_visit_refs(&repo, alg, "refs/tags/", stale, plan));
}

static void remove_parents(char *path, size_t limit) {
    char *slash;
    while ((slash = strrchr(path, '/')) && (size_t)(slash - path) >= limit) {
        *slash = 0;
        if (rmdir(path)) break;
    }
}

static bool finish_prune(prune_plan *plan, bool ok) {
    const char *dir = repo.common_dir;
    if (ok && plan->packed && plan->len) {
        qsort(plan->drop, plan->len, sizeof(*plan->drop), compare_stale);
        ok = rewrite(dir, plan->drop, plan->len, NULL, NULL);
    }
    for (size_t i = 0; i < plan->len; i++) {
        stale_ref *ref = plan->drop + i;
        char *path = str("%s/%s", dir, ref->name);
        size_t limit = strlen(dir) + 1 + (source_net_tag_ref(ref->name) ? 10 : 13);
        if (ok && unlink(path) && errno != ENOENT) ok = false;
        if (ok) {
            char *log = str("logs/%s", ref->name);
            char *full = str("%s/%s", dir, log);
            if (!source_refs_has_df_conflict(dir, log) && !unlink(full)) remove_parents(full, limit + 5);
        }
        if (source_refs_finish(&ref->lock, false)) ok = false;
        remove_parents(path, limit);
    }
    free(plan->keep);
    free(plan->drop);
    return ok;
}

static int transfer_refs(Result *r, const char *key, source_clone *c) {
    if (!read_shallow() || !connect_remote(key)) return 1;
    r->outcome = capabilities(advertisement(), c != NULL);
    if (r->outcome == DELEGATE) return 0;
    if (r->outcome == ERROR || (c && source_odb_open(&odb, repo.common_dir, alg)) || !list_refs(c)) return 1;
    size_t branches = count;
    if (tag_mode != ALL_TAGS && !download(r, 0, tags, depth != 0)) return 1;
    for (advertised *t = tags; t; t = t->next) {
        if (t->selected) continue;
        if (tag_mode != ALL_TAGS && !have_object(t->peeled.len ? &t->peeled : &t->oid)) continue;
        if (!listed(t, true, NULL)) return 1;
    }
    if (!download(r, tag_mode == ALL_TAGS ? 0 : branches, NULL, tag_mode == ALL_TAGS && depth)) return 1;
    if (r->outcome == FETCHED && source_fetch_verify_connectivity(&odb, updates, count)) return 1;
    if (c) {
        if (!source_fetch_publish_shallow()) return 1;
        c->refs = updates;
        c->count = count;
        c->odb = &odb;
        return 0;
    }
    if (count) source_oid_to_hex(&updates->new_oid, r->oid);
    bool rejected = false;
    for (size_t i = 0; !force && i < count; i++) {
        source_fetch_ref_update *u = &updates[i];
        bool forced = i < nwanted && wanted[i].destination ? wanted[i].force : map_force && (!pattern || !*u->remote_ref);
        if (!forced && *u->local_ref && u->has_old && !source_oid_eq(&u->old_oid, &u->new_oid) &&
            (source_net_tag_ref(u->local_ref) || !source_is_ancestor(&odb, &u->old_oid, &u->new_oid))) {
            u->local_ref[0] = 0;
            rejected = true;
        }
    }
    prune_plan plan = {0};
    bool ok = lock_head() && (rejected || plan_prune(&plan)) &&
              !source_fetch_publish_refs(&repo, alg, remote, url, updates, count, no_write, log_refs, &result);
    if (plan.len) r->outcome = FETCHED;
    return !finish_prune(&plan, ok && !rejected);
}

int source_clone_fetch(source_clone *c) {
    if (!c->single && endpoint.scheme == SOURCE_NET_LOCAL && endpoint.path == endpoint.url) {
        if (source_env_any("GIT_OBJECT_DIRECTORY\0GIT_ALTERNATE_OBJECT_DIRECTORIES\0GIT_SHALLOW_FILE\0GIT_ALLOW_PROTOCOL\0"))
            return SOURCE_ERR_FALLBACK;
        const char *git = endpoint.path;
        if (source_joined_stat(git, ".git", NULL, false)) git = str("%s/.git", git);
        struct stat st;
        if (lstat(git, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || source_repo_env() ||
            source_joined_stat(endpoint.path, ".gitmodules", NULL, false)) return SOURCE_ERR_FALLBACK;
        for (const char *p = "shallow\0modules\0reftable\0commondir\0objects/info/alternates\0objects/info/http-alternates\0";
             *p; p += strlen(p) + 1)
            if (source_joined_stat(git, p, NULL, false) || errno != ENOENT) return SOURCE_ERR_FALLBACK;
        for (const char *p = "refs\0HEAD\0packed-refs\0"; *p; p += strlen(p) + 1) {
            if (!source_joined_stat(git, p, &st, false)) {
                if (eq(p, "packed-refs") && errno == ENOENT) continue;
                return SOURCE_ERR_FALLBACK;
            }
            if (eq(p, "refs") ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)) return SOURCE_ERR_FALLBACK;
        }
        if (source_path_realpath(git, repo.git_dir, sizeof repo.git_dir)) return SOURCE_ERR_FALLBACK;
        remote_config cfg = {.storage = &arena, .format = SOURCE_HASH_SHA1, .local_clone = true, .git_dir = repo.git_dir};
        if (!source_joined_stat(git, "config", &st, false) || !S_ISREG(st.st_mode) ||
            !config_file(&cfg, str("%s/config", git), NULL, 0)) return SOURCE_ERR_FALLBACK;
        c->odb = &odb;
        int rc = source_clone_local(c, git, repo.common_dir, cfg.format);
        updates = c->refs;
        return rc;
    }
    alg = SOURCE_HASH_SHA1;
    tag_mode = c->single ? FOLLOW_TAGS : ALL_TAGS;
    if (c->single) mapping = c->tracking;
    source_hash_ctx ctx;
    char key[65];
    hash_environment(&ctx);
    hash_text(&ctx, endpoint.url);
    Result r = {0};
    if (!hash_end(&ctx, key) || transfer_refs(&r, key, c)) return -1;
    return r.outcome == DELEGATE ? SOURCE_ERR_FALLBACK : 0;
}

static bool clear_head(void) {
    if (!no_write) {
        if (!lock_head() || source_write_file_atomic(head, "", 0, 0666)) return false;
        close(head_fd);
        head_fd = -1;
    }
    return true;
}

static int update(Result *r, const char *key) {
    if (!source_fetch_append && !clear_head()) return 1;
    return transfer_refs(r, key, NULL);
}

static Result summary;

static bool reusable(void) {
    int fd = open(result_path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return false;
    bool ok = read(fd, &summary, sizeof summary) == sizeof summary && !summary.oid[64] &&
              summary.outcome >= ERROR && summary.outcome <= DELEGATE &&
              summary.finished >= start && summary.finished <= now();
    close(fd);
    return ok;
}
static int finish(int rc, bool shared) {
    if (summary.outcome == DELEGATE && !rc) return delegate();
    if (!rc && shared && !no_write) {
        uint8_t *raw;
        size_t len;
        if (source_read_entire_file(result_path, &raw, &len) || len < sizeof summary || memcmp(raw, &summary, sizeof summary) ||
            !lock_head() || source_write_file_atomic(head, raw + sizeof summary, len - sizeof summary, 0666)) rc = 1;
        free(raw);
    }
    if (lock_fd >= 0)
        close(lock_fd);
    if (rc && !json)
        fputs("src fetch failed\n", stderr);
    if (json)
        printf("{\"outcome\":\"%s\",\"shared\":%s,\"exit_status\":%d,\"elapsed_ns\":%llu,\"oid\":\"%s\"}\n",
               rc ? "error" : summary.outcome == UNCHANGED ? "unchanged" : "fetched",
               shared ? "true" : "false", rc, (unsigned long long)(now() - start), rc ? "" : summary.oid);
    return rc;
}
static int coordinate(const char *common) {
    char key[65], id[65];
    if (!configure(key)) return delegate();
    source_hash_ctx ctx;
    source_hash_init(&ctx, SOURCE_HASH_SHA256, false);
    hash_text(&ctx, str("%s:%d:%d:%d:%d:%s", key, tag_mode, no_write, depth, unshallow,
                        !nwanted && merge_ref ? merge_ref : ""));
    hash_text(&ctx, empty_refmap ? "--refmap=" : "");
    if (source_fetch_append) hash_text(&ctx, "--all");
    hash_text(&ctx, str("%d:%d:%d:%d:%s", prune, prune_tags, force, tag_pattern, pattern ? pattern : ""));
    for (size_t i = 0; i < nwanted; i++) {
        hash_text(&ctx, wanted[i].force ? "+" : "");
        hash_text(&ctx, wanted[i].destination ? wanted[i].destination : "");
        hash_text(&ctx, wanted[i].branch);
        hash_text(&ctx, wanted[i].tag ? wanted[i].tag : "");
    }
    if (!hash_end(&ctx, id)) return 1;
    char *dir = str("%s/source/fetch", common);
    if (source_mkdir_p(dir, 0700))
        return finish(1, false);
    result_path = str("%s/%s.result", dir, id);
    lock_fd = open(str("%s/%s.lock", dir, id), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock_fd < 0)
        return finish(1, false);
    if (flock(lock_fd, LOCK_EX)) return finish(1, false);
    if (!source_fetch_append && reusable()) return finish(summary.status, true);
    int rc = source_odb_open(&odb, common, alg);
    if (rc == SOURCE_ERR_UNSUPPORTED || odb.has_promisor_pack) {
        close(lock_fd);
        return delegate();
    }
    if (rc) return finish(1, false);
    summary = (Result){0};
    if (source_buf_append(&result, &summary, sizeof summary)) return finish(1, false);
    summary.status = update(&summary, key);
    summary.finished = now();
    memcpy(result.data, &summary, sizeof summary);
    if (source_write_file_atomic(result_path, result.data, result.len, 0600))
        return finish(1, false);
    return finish(summary.status, false);
}
static int fetch_all(void) {
    source_hash_ctx ctx;
    source_hash_init(&ctx, SOURCE_HASH_SHA256, false);
    remote_config cfg = {.storage = &arena, .fetch_key = &ctx, .collect = true, .git_dir = repo.git_dir};
    if (!read_config(&cfg, repo.common_dir)) {
        free(cfg.names);
        return delegate();
    }
    if (!clear_head()) {
        free(cfg.names);
        return 1;
    }
    int rc = 0;
    for (size_t i = 0; i < cfg.len; i++) {
        pid_t child = fork();
        if (!child) {
            remote = cfg.names[i];
            free(cfg.names);
            size_t n = 0;
            while (git_args[n]) n++;
            char **args = source_arena_alloc(&arena, (n + 2) * sizeof(*args), _Alignof(char *));
            if (!args) return 1;
            for (size_t k = 0; k < n; k++) args[k] = eq(git_args[k], "--all") ? "--append" : git_args[k];
            args[n] = remote;
            args[n + 1] = NULL;
            git_args = args;
            return coordinate(repo.common_dir);
        }
        int status;
        pid_t done;
        if (child < 0) {
            rc = 1;
            continue;
        }
        do done = waitpid(child, &status, 0); while (done < 0 && errno == EINTR);
        if (done < 0 || !WIFEXITED(status) || WEXITSTATUS(status)) rc = 1;
    }
    free(cfg.names);
    return rc;
}

static const char *clone_destination(const char *dest, bool bare) {
    if (!dest) {
        const char *p = endpoint.path;
        size_t n = source_path_trim_len(p);
        if (n >= 4 && !memcmp(p + n - 4, ".git", 4)) n -= 4;
        while (n && p[n - 1] == '/') n--;
        size_t pos = n;
        while (pos && p[pos - 1] != '/') pos--;
        if (pos == n || n - pos + sizeof ".git" > SOURCE_PATH_MAX) return NULL;
        dest = str("%.*s%s", (int)(n - pos), p + pos, bare ? ".git" : "");
    }
    char absolute[SOURCE_PATH_MAX];
    if (!*dest || source_path_make_abs(dest, absolute, sizeof absolute)) return NULL;
    source_canonicalize_path_best(absolute, repo.git_dir, sizeof repo.git_dir);
    if (!bare && source_path_join(repo.git_dir, sizeof repo.git_dir, repo.git_dir, ".git")) return NULL;
    remote_config cfg = {.storage = &arena, .git_dir = repo.git_dir};
    return read_config(&cfg, NULL) ? dest : NULL;
}

void source_push_included(source_push_remote *t, const char **refspec) {
    char branch[512], ref[sizeof branch + 11];
    remote_config cfg = {.storage = &t->storage, .git_dir = t->repo.git_dir, .branch = branch};
    if (source_read_head_symref(t->repo.git_dir, branch, sizeof branch, ref, sizeof ref) &&
        read_config(&cfg, t->repo.common_dir) && cfg.has_include && source_refs_is_valid_branch_name(branch_remote) &&
        !strpbrk(branch_remote, "/\"#;") && (!t->name || eq(t->name, branch_remote)) && (!refspec || eq(ref, merge_ref))) {
        t->name = branch_remote;
        if (refspec) *refspec = merge_ref;
    }
}

static int run(int argc, char **argv) {
    start = now();
    int cmd = source_word_index(argv[1], "clone\0push\0fetch\0ls-remote\0");
    if (cmd < 0) return 129;
    bool cloning = !cmd, pushing = cmd == 1;
    git_args = argv;
    argv[0] = "git";
    if (cmd == 3) return getenv("GIT_CONFIG") || !safe_config() ? delegate() : ls_remote(argv + 2);
    int out = 2;
    source_clone c = {.origin = "origin"};
    const char *dest = NULL;
    if (!cloning && !pushing) {
        wanted = calloc((size_t)argc, sizeof(*wanted));
        if (!wanted) return 1;
    }
    bool unsupported = false, options_done = false;
    for (int i = 2; i < argc; i++) {
        char *a = argv[i];
        if (!options_done && eq(a, "--json")) {
            json = true;
            continue;
        }
        if (!options_done && !strncmp(a, "--json=", 7)) return 129;
        git_args[out++] = a;
        if (pushing) {
            if (eq(a, "--")) options_done = true;
            continue;
        }
        if (*a == '-' && !options_done) {
            char *value = strchr(a, '=');
            if (value) *value = 0;
            int k = source_word_index(a, "--depth\0--filter\0--origin\0--branch\0-o\0-b\0");
            if (value) *value++ = '=';
            if ((k == 0 || (cloning && k > 0)) && (!value || k < 4)) {
                if (!value) {
                    if (i + 1 == argc) {
                        if (k == 0 || k == 2 || k == 4) return 129;
                        unsupported = true;
                        continue;
                    }
                    value = git_args[out++] = argv[++i];
                }
                if (!k) {
                    long n = strtol(value, NULL, 10);
                    if (unshallow || n < 1 || n > INT_MAX || value[strspn(value, "0123456789")]) return 129;
                    depth = (int)n;
                    c.single = true;
                } else if (k == 1) {
                    if (source_clone_filter || source_word_index(value, "blob:none\0tree:0\0") < 0) unsupported = true;
                    source_clone_filter = value;
                } else if (k == 2 || k == 4) {
                    if (!source_refs_is_valid_branch_name(value) || strpbrk(value, "\"#;"))
                        return source_error(json, "Invalid remote name", 128);
                    c.origin = value;
                } else c.branch = value;
            } else if (eq(a, "--")) options_done = true;
            else if (eq(a, "-q") || eq(a, "--quiet")) quiet = true;
            else if (cloning) {
                switch (source_word_index(a, "--bare\0-n\0--no-checkout\0--single-branch\0")) {
                case 0: c.bare = true; break;
                case 1: case 2: c.skip = true; break;
                case 3: c.single = true; break;
                default: unsupported = true;
                }
            } else {
                switch (source_word_index(a, "--no-write-fetch-head\0--no-recurse-submodules\0--refmap=\0--all\0-f\0--force\0"
                                            "-p\0--prune\0--no-prune\0-P\0--prune-tags\0--no-tags\0--tags\0--unshallow\0")) {
                case 0: no_write = true; break;
                case 1: break;
                case 2: empty_refmap = true; break;
                case 3: source_fetch_append = true; break;
                case 4: case 5: force = true; break;
                case 6: case 7: prune_option = ENABLE; break;
                case 8: prune_option = DISABLE; break;
                case 9: case 10: prune_tags = true; break;
                case 11: tag_mode = NO_TAGS; break;
                case 12: tag_mode = ALL_TAGS; break;
                case 13:
                    if (depth) return 129;
                    unshallow = true;
                    depth = INT_MAX;
                    break;
                default: unsupported = true;
                }
            }
        } else if (!remote) remote = a;
        else if (!cloning) wanted[nwanted++].branch = a;
        else if (!dest) dest = a;
        else unsupported = true;
    }
    git_args[out] = NULL;
    if (getenv("GIT_CONFIG") || !safe_config()) return delegate();
    if (pushing) {
        int rc = source_cmd_push(out - 1, argv + 1, json);
        return rc == SOURCE_ERR_FALLBACK ? delegate() : rc;
    }
    signal(SIGPIPE, SIG_IGN);
    if (cloning) {
        if (unsupported || !remote || !parse_endpoint(remote) ||
            (source_clone_filter && ((!c.skip && !c.bare) || endpoint.scheme == SOURCE_NET_LOCAL)) ||
            !(dest = clone_destination(dest, c.bare))) return delegate();
        c.json = json;
        c.tracking = str("refs/remotes/%s/", c.origin);
        int rc = source_cmd_clone(&c, &endpoint, dest, repo.common_dir);
        return rc == SOURCE_ERR_FALLBACK ? delegate() : rc;
    }
    if (source_repo_env() || source_repo_discover(NULL, &repo))
        return delegate();
    head = str("%s/FETCH_HEAD", repo.git_dir);
    if (unsupported || (empty_refmap && !nwanted)) return delegate();
    if (source_fetch_append) {
        if (remote) return source_error(json, "Cannot specify a remote with --all", 128);
        return fetch_all();
    }
    if (remote && (strpbrk(remote, " \t\r\n") ||
                   (!strpbrk(remote, "/:") && !source_refs_is_valid_branch_name(remote)))) return delegate();
    for (size_t i = 0; i < nwanted; i++) {
        selection *s = &wanted[i];
        char *ref = s->branch;
        char *colon = strchr(ref, ':');
        if (colon) {
            s->force = *ref == '+';
            ref += s->force;
            s->destination = colon + 1;
            if (nwanted == 1 && !strncmp(ref, "refs/heads/*:", 13)) {
                pattern = wildcard_prefix(str("%s", s->destination));
                if (!pattern) return delegate();
                force |= s->force;
                nwanted = 0;
                break;
            }
            if (nwanted == 1 && eq(ref, "refs/tags/*:refs/tags/*")) {
                tag_pattern = true;
                force |= s->force;
                nwanted = 0;
                break;
            }
            if (!source_net_ref(s->destination) ||
                strlen(s->destination) >= sizeof updates->local_ref || !source_refs_is_valid_branch_name(s->destination))
                return delegate();
            bool branch_dest = source_net_branch_ref(s->destination);
            if (branch_dest) {
                char current[512];
                if (source_joined_stat(repo.common_dir, "worktrees", NULL, false) ||
                    (!repo.is_bare && source_read_symref_joined(repo.git_dir, "HEAD", current, sizeof current) &&
                     eq(current, s->destination))) return delegate();
            }
            ref = source_arena_strndup(&arena, ref, (size_t)(colon - ref));
            if (!ref) return 1;
            if (source_net_tag_ref(ref)) {
                if (strlen(ref) >= sizeof updates->remote_ref || !source_refs_is_valid_branch_name(ref) || branch_dest) return delegate();
                s->branch = ref;
                continue;
            }
        }
        if (source_net_branch_ref(ref)) ref += 11;
        else {
            if (source_net_ref(ref) || source_word_index(ref, "tag\0HEAD\0") >= 0 ||
                !source_oid_from_hex(ref, strlen(ref), SOURCE_HASH_SHA1, NULL) ||
                !source_oid_from_hex(ref, strlen(ref), SOURCE_HASH_SHA256, NULL)) return delegate();
            wanted[i].tag = str("refs/tags/%s", ref);
        }
        if (*ref == '+' || strlen(ref) > 500 || !source_refs_is_valid_branch_name(ref)) return delegate();
        wanted[i].branch = str("refs/heads/%s", ref);
    }
    return coordinate(repo.common_dir);
}

int main(int argc, char **argv) {
    int cmd = 1;
    while (cmd < argc && !strncmp(argv[cmd], "-C", 2)) cmd += argv[cmd][2] ? 1 : 2;
    if (cmd < argc && !strcmp(argv[cmd], "lane")) {
        static const uint8_t pos[4] = {1, 4, 5, 7};
        const char *q = "-C\0snapshot\0--base\0--json\0";
        if (cmd != 3 || argc != 8 || !argv[2][0]) return 129;
        for (int k = 0; k < 4; k++, q += strlen(q) + 1)
            if (strcmp(argv[pos[k]], q)) return 129;
        return source_cmd_lane(argv[2], argv[6]);
    }
    int i = 1;
    while (i < cmd) {
        const char *dir = argv[i] + 2;
        if (!*dir)
            dir = argv[++i];
        if (!dir)
            return 129;
        if (*dir && chdir(dir)) {
            fprintf(stderr, "fatal: cannot change to '%s': %s\n", dir, strerror(errno));
            return 128;
        }
        i++;
    }
    if (i >= argc)
        return 129;
    argc -= i - 1;
    argv += i - 1;
    arena.default_block_size = 4096;
    if (!strcmp(argv[1], "for-each-ref")) {
        int rc = getenv("GIT_CONFIG") || !safe_config() ? -1 : source_refs_list_main(argv + 1);
        source_arena_free(&arena);
        if (rc >= 0) return rc;
        argv[0] = "git";
        execvp("git", argv);
        return 127;
    }
    lock_fd = head_fd = reader.peer = -1;
    int status = run(argc, argv);
    if (head_fd >= 0) close(head_fd);
    if (reader.peer >= 0) close(reader.peer);
    source_net_close(reader.conn);
    if (odb.objects_dir[0]) source_odb_close(&odb);
    source_buf_free(&request);
    source_buf_free(&result);
    source_buf_free(&reader.body);
    free(wanted);
    free(updates);
    free(shallow.ids);
    free(removed.ids);
    source_arena_free(&arena);
    return status;
}
