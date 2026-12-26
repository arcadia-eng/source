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
#include "util.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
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
const char *source_clone_filter;
static char **git_args;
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
static bool safe_pair(const char *key, const char *value) {
    if (!key || !value) return false;
    if (source_str_eq_ci(key, "core.hooksPath")) {
        if (!eq(value, "/dev/null")) return false;
        source_hooks_disabled = true;
        return true;
    }
    if (source_str_eq_ci(key, "gc.auto")) return eq(value, "0");
    if (source_str_eq_ci(key, "maintenance.auto")) return source_str_eq_ci(value, "false");
    if (source_str_eq_ci(key, "core.lockfilePid")) return source_word_index_ci(value, "0\0" "1\0true\0false\0") >= 0;
    bool monitor = source_str_eq_ci(key, "core.fsmonitor");
    if (!*value) return monitor;
    return (monitor || source_str_eq_ci(key, "core.quotepath")) &&
           source_word_index_ci(value, "0\0false\0no\0off\0") >= 0;
}

static bool safe_config(void) {
    const char *n = getenv("GIT_CONFIG_COUNT");
    if (n && (!*n || n[strspn(n, "0123456789")])) return false;
    long total = n ? strtol(n, NULL, 10) : 0;
    if (total > 64) return false;
    for (int i = 0; i < total; i++) {
        char key[32], value[32];
        snprintf(key, sizeof key, "GIT_CONFIG_KEY_%d", i);
        snprintf(value, sizeof value, "GIT_CONFIG_VALUE_%d", i);
        if (!safe_pair(getenv(key), getenv(value))) return false;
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
    int rc = json ? source_run_git_capture(NULL, args, false, &output)
                  : source_run_git(NULL, args, NULL, NULL, NULL, 0);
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

static char *branch_remote, *spec;
static bool custom_ssh;

typedef struct {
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

static char *config_string(char *value) {
    if (*value == '"') {
        char *end = strchr(++value, '"');
        if (!end) return NULL;
        char tail = end[1 + strspn(end + 1, " \t")];
        if (tail && tail != '#' && tail != ';') return NULL;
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

static const char *included_keys(const char *section, const char *subsection) {
    if (source_str_eq_ci(section, "credential")) return "helper\0username\0usehttppath\0";
    if (subsection) return NULL;
    if (source_str_eq_ci(section, "user")) return "name\0email\0signingkey\0";
    if (source_str_eq_ci(section, "core")) return "editor\0pager\0quotepath\0";
    if (source_str_eq_ci(section, "init")) return "defaultbranch\0";
    if (source_str_eq_ci(section, "pull")) return "ff\0rebase\0";
    if (source_str_eq_ci(section, "fetch")) return "prune\0";
    return NULL;
}

static bool config_lines(remote_config *cfg, char *data, const char *raw, FILE *out, const char *path, unsigned level) {
    bool include = false, active = true;
    const char *keys = NULL;
    char *section = "", *subsection = NULL, *rest = data;
    const char *keep = raw;
    while (rest && *rest) {
        char *start_line = rest;
        rest = strchr(start_line, '\n');
        if (rest) *rest++ = 0;
        if ((unsigned char)*start_line == 0xef) return false;
        char *p = start_line + strspn(start_line, " \t");
        source_trim_ws_end(p);
        if (!*p || *p == '#' || *p == ';') continue;
        if (p[strlen(p) - 1] == '\\') return false;
        if (*p == '[') {
            section = ++p;
            char *end = strchr(p, ']');
            if (!end) return false;
            char tail = end[1 + strspn(end + 1, " \t")];
            if (tail && tail != '#' && tail != ';') return false;
            *end = 0;
            p += strcspn(p, " \t.");
            if (*p == '.') return false;
            if (*p) *p++ = 0;
            subsection = NULL;
            p += strspn(p, " \t");
            if (*p) {
                if (*p != '"') return false;
                subsection = ++p;
                char *quote = strchr(p, '"');
                if (!quote || quote[1]) return false;
                *quote = 0;
            }
            include = source_str_eq_ci(section, "includeif");
            active = true;
            if (include) {
                if (!out && !gitdir_condition(subsection, path, cfg->git_dir, &active)) return false;
            } else if (source_str_eq_ci(section, "include")) {
                if (subsection) return false;
                include = true;
            } else if (level) {
                keys = included_keys(section, subsection);
                if (!keys) return false;
            } else if (source_word_index_ci(section, "url\0http\0protocol\0submodule\0") >= 0 ||
                (!cfg->fetch_key && source_word_index_ci(section, "hook\0push\0") >= 0)) return false;
            continue;
        }
        char *value = strchr(p, '=');
        if (!value && (include || source_str_eq_ci(section, "branch"))) return false;
        if (value) {
            *value++ = 0;
            source_trim_ws_end(p);
            value += strspn(value, " \t");
        } else value = "true";
        if (include) {
            cfg->has_include = true;
            if (!source_str_eq_ci(p, "path") ||
                (!out && active && !include_config(cfg, path, value, level))) return false;
            continue;
        }
        if (level && (!keys || source_word_index_ci(p, keys) < 0)) return false;
        if (cfg->collect) {
            if (source_str_eq_ci(section, "remote") && subsection && source_str_eq_ci(p, "url")) {
                if (!source_refs_is_valid_branch_name(subsection) ||
                    !source_vec_grow((void **)&cfg->names, &cfg->cap, cfg->len + 1, sizeof(char *), 4)) return false;
                cfg->names[cfg->len++] = subsection;
            }
            continue;
        }
        if (cfg->local_clone && !source_str_eq_ci(section, "extensions")) {
            if (source_word_index_ci(section, "uploadpack\0transfer\0") >= 0 || source_str_eq_ci(p, "promisor") ||
                (source_str_eq_ci(p, "repositoryformatversion") && !eq(value, "0") && !eq(value, "1"))) return false;
            continue;
        }
        if (!cfg->fetch_key && !cfg->local_clone && source_str_eq_ci(section, "core") && !source_push_core(p, value)) return false;
        if (!cfg->fetch_key && !cfg->local_clone && source_word_index_ci(p, "refstorage\0worktreeconfig\0pushurl\0receivepack\0mirror\0"
                                                "push\0pushdefault\0pushremote\0sshcommand\0") >= 0) return false;
        if (source_str_eq_ci(section, "remote") && eq(subsection, cfg->name)) {
            if (strpbrk(value, "\\\"#;")) return false;
            if (source_str_eq_ci(p, "url")) {
                if (cfg->address || !*value) return false;
                cfg->address = value;
            } else if (!cfg->fetch_key) continue;
            else if (source_str_eq_ci(p, "fetch")) {
                if (empty_refmap) continue;
                if (spec) return false;
                map_force = *value == '+';
                spec = value + map_force;
            } else if (source_str_eq_ci(p, "prune")) {
                int flag = source_parse_git_bool(value, false);
                if (flag < 0) return false;
                cfg->remote_prune = flag ? ENABLE : DISABLE;
            } else if (source_str_eq_ci(p, "tagopt") && eq(value, "--no-tags")) {
                if (tag_mode == FOLLOW_TAGS) tag_mode = NO_TAGS;
            } else if (!source_str_eq_ci(p, "pushurl")) return false;
        } else if (source_str_eq_ci(section, "branch") && eq(subsection, cfg->branch)) {
            int k = source_word_index_ci(p, "remote\0merge\0");
            if (out && k >= 0) {
                size_t n = (size_t)(raw + (start_line - data) - keep);
                if (fwrite(keep, 1, n, out) != n) return false;
                keep = raw + (rest ? rest - data : (ptrdiff_t)strlen(raw));
            } else if (k >= 0) {
                value = config_string(value);
                if (!value || (k == 1 && !cfg->fetch_key && merge_ref)) return false;
                if (k == 0) branch_remote = value;
                else merge_ref = value;
            }
        } else if (source_str_eq_ci(section, "extensions")) {
            if (source_str_eq_ci(p, "objectformat") && eq(value, "sha256")) cfg->format = SOURCE_HASH_SHA256;
            else if (!source_str_eq_ci(p, "refstorage") || !eq(value, "files")) return false;
        } else if (!cfg->fetch_key) continue;
        else if (source_str_eq_ci(section, "fetch")) {
            int flag = source_parse_git_bool(value, false);
            if (source_str_eq_ci(p, "prune") && flag >= 0) cfg->global_prune = flag ? ENABLE : DISABLE;
            else if (flag) return false;
        }
        else if (source_str_eq_ci(section, "core")) {
            if (source_str_eq_ci(p, "sshcommand")) custom_ssh = true;
            if (source_str_eq_ci(p, "logallrefupdates")) log_refs = source_parse_git_bool(value, false) != 0;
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

bool source_push_prepare(source_push_remote *target) {
    source_repo *r = &target->repo;
    char path[SOURCE_PATH_MAX];
    remote_config cfg = {.storage = &target->storage, .name = target->name, .git_dir = r->git_dir};
    if (!read_config(&cfg, r->common_dir)) return false;
    target->alg = cfg.format;
    if (cfg.address) {
        if (!source_refs_is_valid_branch_name(target->name)) return false;
    } else {
        if (!strpbrk(target->name, ":/")) return false;
        target->name = NULL;
    }
    if (source_net_parse_url(cfg.address ? cfg.address : cfg.name, &target->url)) return false;
    target->url.receive_pack = true;
    if (target->url.scheme == SOURCE_NET_SSH) {
        if (!runtime_dir(path, sizeof path) || source_path_join(target->control, sizeof target->control, path, "ssh-%C"))
            return false;
    }
    return true;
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

static bool configure(char *key) {
    if (source_env_any("GIT_OBJECT_DIRECTORY\0"
                       "GIT_ALLOW_PROTOCOL\0GIT_PROTOCOL_FROM_USER\0GIT_SHALLOW_FILE\0") ||
        source_joined_stat(repo.common_dir, "modules", NULL, false) ||
        source_joined_stat(repo.common_dir, "reftable", NULL, false)) return false;
    source_hash_ctx ctx;
    hash_environment(&ctx);
    hash_text(&ctx, repo.common_dir);
    char current[512] = {0};
    source_read_head_symref(repo.git_dir, current, sizeof current, NULL, 0);
    remote_config cfg = {.storage = &arena, .fetch_key = &ctx, .name = remote, .branch = current, .git_dir = repo.git_dir};
    if (!remote) {
        if (*current && !config_file(&cfg, str("%s/config", repo.common_dir), NULL, 0)) return false;
        remote = branch_remote ? branch_remote : "origin";
        if (!source_refs_is_valid_branch_name(remote)) return false;
        cfg.name = remote;
    }
    hash_text(&ctx, remote);
    if (!read_config(&cfg, repo.common_dir)) return false;
    alg = cfg.format;
    url = cfg.address;
    if (!eq(branch_remote, remote)) merge_ref = NULL;
    prune = prune_option == ENABLE || (prune_option == DEFAULT &&
            (cfg.remote_prune ? cfg.remote_prune : cfg.global_prune) == ENABLE);
    prune_tags = tag_pattern || (prune_tags && !nwanted && !pattern);
    if (prune_tags) tag_mode = ALL_TAGS;
    if (url && !spec && (repo.is_bare || nwanted || pattern || tag_pattern)) {
        if (!nwanted) merge_ref = "HEAD";
    } else if (url) {
        if (!spec || strncmp(spec, "refs/heads/", 11)) return false;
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
    if (!parse_endpoint(url)) return false;
    if (endpoint.scheme == SOURCE_NET_SSH && (custom_ssh || source_env_any("GIT_SSH\0GIT_SSH_COMMAND\0GIT_SSH_VARIANT\0")))
        return false;
    return hash_end(&ctx, key);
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
static int capabilities(bool cloning) {
    int n = packet(true);
    if (n == 30 && !memcmp(line, "# service=git-upload-pack\n", 26) && !packet(false)) n = packet(true);
    if (n < 0) return ERROR;
    if (n != 14 || memcmp(line, "version 2\n", 10)) return DELEGATE;
    bool refs = false, fetch = false, filter = false, match = alg == SOURCE_HASH_SHA1;
    while ((n = packet(false)) > 4) {
        char *value = strchr(line, '=');
        if (value) *value++ = 0;
        if (eq(line, "ls-refs")) refs = true;
        if (eq(line, "fetch")) {
            fetch = true;
            while (value) {
                const char *feature = strsep(&value, " ");
                if (eq(feature, "shallow")) supports_shallow = true;
                if (eq(feature, "filter")) filter = true;
            }
        }
        if (eq(line, "object-format")) {
            format_advertised = true;
            if (cloning && eq(value, "sha256")) alg = SOURCE_HASH_SHA256;
            match = eq(value, source_hash_name(alg));
        }
    }
    if (n || !response_end()) return ERROR;
    if ((depth || shallow.len) && !supports_shallow) return DELEGATE;
    if (source_clone_filter && !filter) return DELEGATE;
    return refs && fetch && match ? UNCHANGED : DELEGATE;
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
    if (reader.conn) return !source_net_stream_write(reader.conn, request.data, request.len, TIMEOUT);
    return !frame(&reader.peer, (uint8_t *)request.data, request.len);
}

static bool listed(const advertised *ref, bool store_tag, const char *destination) {
    const char *name = ref->name;
    bool is_tag = !strncmp(name, "refs/tags/", 10);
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

static bool list_refs(source_clone *c) {
    command("ls-refs");
    bool single = c && c->single && c->branch;
    if (c && !single) {
        emit("symrefs", "");
        emit("unborn", "");
        emit("ref-prefix ", "HEAD");
    }
    emit("peel", "");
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
        char *name = strchr(line, ' ');
        if (!name) return false;
        *name++ = 0;
        char *attr = strchr(name, ' ');
        if (attr) *attr++ = 0;
        if (c && eq(name, "HEAD") && attr) {
            attr[strcspn(attr, " ")] = 0;
            const char *target = source_strip_key_prefix(attr, "symref-target:refs/heads/");
            if (target && source_refs_is_valid_branch_name(target)) c->head = str("%s", target);
            continue;
        }
        bool is_tag = !strncmp(name, "refs/tags/", 10);
        bool is_head = bare_head && eq(name, "HEAD");
        if (!is_tag && !is_head && (bare_head || strncmp(name, "refs/heads/", 11))) continue;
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
        if (match->selected || strncmp(match->name, "refs/heads/", 11) || (spec && !eq(spec, match->name))) continue;
        match->selected = true;
        const char *tracking = str("%s%s", mapping, match->name + 11);
        if (eq(tracking, updates[i].local_ref)) continue;
        if (strlen(tracking) >= sizeof updates->local_ref || !listed(match, false, tracking)) return false;
        updates[count - 1].remote_ref[0] = 0;
    }
    if (c) {
        if (!c->branch) c->branch = c->head;
        if (!source_refs_is_valid_branch_name(c->branch) || strpbrk(c->branch, "\"#;")) return false;
        if (c->single) spec = str("refs/heads/%s", c->branch);
    }
    for (advertised *ref = heads; ref; ref = ref->next) {
        if (spec && !eq(spec, ref->name)) continue;
        if (!listed(ref, false, NULL)) return false;
        if (tracking_map) {
            const char *tracking = str("%s%s", tracking_map, ref->name + 11);
            if (strlen(tracking) >= sizeof updates->local_ref || !listed(ref, false, tracking)) return false;
            updates[count - 1].remote_ref[0] = 0;
        }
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
        size_t limit = strlen(dir) + 1 + (!strncmp(ref->name, "refs/tags/", 10) ? 10 : 13);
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
    r->outcome = capabilities(c != NULL);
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
            (!strncmp(u->local_ref, "refs/tags/", 10) || !source_is_ancestor(&odb, &u->old_oid, &u->new_oid))) {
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

static bool clone_config(const char *dest, bool bare) {
    if (!dest) {
        const char *p = endpoint.path;
        size_t n = source_path_trim_len(p);
        if (n >= 4 && !memcmp(p + n - 4, ".git", 4)) n -= 4;
        while (n && p[n - 1] == '/') n--;
        size_t pos = n;
        while (pos && p[pos - 1] != '/') pos--;
        if (pos == n) return false;
        dest = str("%.*s%s", (int)(n - pos), p + pos, bare ? ".git" : "");
    }
    char absolute[SOURCE_PATH_MAX];
    if (!*dest || source_path_make_abs(dest, absolute, sizeof absolute)) return false;
    source_canonicalize_path_best(absolute, repo.git_dir, sizeof repo.git_dir);
    if (!bare && source_path_join(repo.git_dir, sizeof repo.git_dir, repo.git_dir, ".git")) return false;
    remote_config cfg = {.storage = &arena, .git_dir = repo.git_dir};
    return read_config(&cfg, NULL);
}

static int push_command(int argc, char **argv) {
    char *name = NULL;
    bool group = false;
    for (int i = 1; i < argc; i++) {
        char *arg = argv[i];
        if (eq(arg, "--all") || eq(arg, "--tags")) group = true;
        else if (*arg != '-' && !name) name = arg;
        else if (source_word_index(arg, "--quiet\0-q\0--dry-run\0-n\0--force\0-f\0--atomic\0--porcelain\0") < 0)
            return source_cmd_push(argc, argv, json);
    }
    char branch[512], ref[sizeof branch + 11];
    remote_config cfg = {.storage = &arena, .git_dir = repo.git_dir, .branch = branch};
    if (!(group && name) && !source_repo_env() && !source_repo_discover(NULL, &repo) &&
        source_read_head_symref(repo.git_dir, branch, sizeof branch, ref, sizeof ref) &&
        read_config(&cfg, repo.common_dir) && cfg.has_include && source_refs_is_valid_branch_name(branch_remote) &&
        !strpbrk(branch_remote, "/\"#;") && (!name || eq(name, branch_remote)) && (group || eq(ref, merge_ref))) {
        char **args = source_arena_alloc(&arena, ((size_t)argc + 2) * sizeof *args, _Alignof(char *));
        if (!args) return SOURCE_ERR_FALLBACK;
        memcpy(args, argv, (size_t)argc * sizeof *args);
        if (!name) args[argc++] = branch_remote;
        if (!group) args[argc++] = ref;
        argv = args;
    }
    return source_cmd_push(argc, argv, json);
}

static int run(int argc, char **argv) {
    start = now();
    bool cloning = eq(argv[1], "clone"), pushing = eq(argv[1], "push");
    if (!cloning && !pushing && !eq(argv[1], "fetch")) return 129;
    git_args = argv;
    argv[0] = "git";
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
            if (eq(a, "-q") || eq(a, "--quiet")) quiet = true;
            else if (eq(a, "--")) options_done = true;
            else if (eq(a, "--depth") || !strncmp(a, "--depth=", 8)) {
                const char *value = a + 8;
                if (eq(a, "--depth")) {
                    if (i + 1 == argc) return 129;
                    value = git_args[out++] = argv[++i];
                }
                long n = strtol(value, NULL, 10);
                if (unshallow || n < 1 || n > INT_MAX || value[strspn(value, "0123456789")]) return 129;
                depth = (int)n;
                c.single = true;
            } else if (!cloning && eq(a, "--unshallow")) {
                if (depth) return 129;
                unshallow = true;
                depth = INT_MAX;
            } else if (cloning && (eq(a, "--filter") || !strncmp(a, "--filter=", 9))) {
                const char *value = a + 8;
                if (*value) value++;
                else if (i + 1 < argc) value = git_args[out++] = argv[++i];
                if (source_clone_filter || (!eq(value, "blob:none") && !eq(value, "tree:0"))) unsupported = true;
                source_clone_filter = value;
            } else if (cloning && !strncmp(a, "--branch=", 9)) c.branch = a + 9;
            else if (cloning && (eq(a, "-o") || eq(a, "--origin") || !strncmp(a, "--origin=", 9))) {
                if (!strchr(a, '=')) {
                    if (i + 1 == argc) return 129;
                    c.origin = git_args[out++] = argv[++i];
                } else c.origin = a + 9;
                if (!source_refs_is_valid_branch_name(c.origin) || strpbrk(c.origin, "\"#;"))
                    return source_error(json, "Invalid remote name", 128);
            } else if (cloning) {
                switch (source_word_index(a, "--bare\0-n\0--no-checkout\0--single-branch\0-b\0--branch\0")) {
                case 0: c.bare = true; break;
                case 1: case 2: c.skip = true; break;
                case 3: c.single = true; break;
                case 4: case 5:
                    if (i + 1 == argc) unsupported = true;
                    else c.branch = git_args[out++] = argv[++i];
                    break;
                default: unsupported = true;
                }
            } else if (eq(a, "--no-write-fetch-head")) no_write = true;
            else if (eq(a, "--no-recurse-submodules")) continue;
            else if (eq(a, "--refmap=")) empty_refmap = true;
            else if (eq(a, "--all")) source_fetch_append = true;
            else if (eq(a, "-f") || eq(a, "--force")) force = true;
            else if (eq(a, "-p") || eq(a, "--prune")) prune_option = ENABLE;
            else if (eq(a, "--no-prune")) prune_option = DISABLE;
            else if (eq(a, "-P") || eq(a, "--prune-tags")) prune_tags = true;
            else if (eq(a, "--no-tags")) tag_mode = NO_TAGS;
            else if (eq(a, "--tags")) tag_mode = ALL_TAGS;
            else unsupported = true;
        } else if (!remote) remote = a;
        else if (!cloning) wanted[nwanted++].branch = a;
        else if (!dest) dest = a;
        else unsupported = true;
    }
    git_args[out] = NULL;
    if (getenv("GIT_CONFIG") || !safe_config()) return delegate();
    if (pushing) {
        int rc = push_command(out - 1, argv + 1);
        return rc == SOURCE_ERR_FALLBACK ? delegate() : rc;
    }
    signal(SIGPIPE, SIG_IGN);
    if (cloning) {
        if (unsupported || !remote || !parse_endpoint(remote) ||
            (source_clone_filter && ((!c.skip && !c.bare) || endpoint.scheme == SOURCE_NET_LOCAL)) ||
            !clone_config(dest, c.bare)) return delegate();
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
            if (strncmp(s->destination, "refs/", 5) ||
                strlen(s->destination) >= sizeof updates->local_ref || !source_refs_is_valid_branch_name(s->destination))
                return delegate();
            if (!strncmp(s->destination, "refs/heads/", 11)) {
                char current[512];
                if (source_joined_stat(repo.common_dir, "worktrees", NULL, false) ||
                    (!repo.is_bare && source_read_symref_joined(repo.git_dir, "HEAD", current, sizeof current) &&
                     eq(current, s->destination))) return delegate();
            }
            ref = source_arena_strndup(&arena, ref, (size_t)(colon - ref));
            if (!ref) return 1;
            if (!strncmp(ref, "refs/tags/", 10)) {
                if (strlen(ref) >= sizeof updates->remote_ref || !source_refs_is_valid_branch_name(ref) ||
                    !strncmp(s->destination, "refs/heads/", 11)) return delegate();
                s->branch = ref;
                continue;
            }
        }
        if (!strncmp(ref, "refs/heads/", 11)) ref += 11;
        else {
            if (!strncmp(ref, "refs/", 5) || eq(ref, "tag") || eq(ref, "HEAD") ||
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
    while (i < argc && !strncmp(argv[i], "-C", 2)) {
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
    lock_fd = head_fd = reader.peer = -1;
    arena.default_block_size = 4096;
    int status = run(argc, argv);
    if (head_fd >= 0) close(head_fd);
    if (reader.peer >= 0) close(reader.peer);
    source_net_close(reader.conn);
    if (odb.objects_dir[0]) source_odb_close(&odb);
    source_buf_free(&request);
    source_buf_free(&result);
    free(wanted);
    free(updates);
    free(shallow.ids);
    free(removed.ids);
    source_arena_free(&arena);
    return status;
}
