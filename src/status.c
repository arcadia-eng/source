#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "lane.h"
#include "sync.h"
#include "config.h"
#include "hash.h"
#include "index.h"
#include "tree.h"
#include "util.h"
#include "worktree.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#include <sys/event.h>
#else
#include <sys/inotify.h>
#endif
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

static source_repo repo;
static source_config cfg;
static source_index idx;
static char root[SOURCE_PATH_MAX];

typedef struct Path Path;
struct Path {
    Path *next, *modified, **link, *recheck;
    const source_index_entry *entry;
    size_t slot;
    unsigned refreshed;
    char x, y;
    bool directory, linked;
    char name[];
};

static Path **table, **dirty, *modified;
static Path *links;
static char untracked;
static bool ordered, default_order, native_diff;
static size_t buckets, count, capacity, transient;
static unsigned pass;
static source_arena arena;

static Path **path_bucket(const char *name, size_t len) {
    size_t h = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned c = (unsigned char)name[i];
        if (cfg.ignore_case && c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
        h = h * 131 + c;
    }
    return &table[h % buckets];
}

static Path *lookup_n(const char *name, size_t len, bool create) {
    Path **head = path_bucket(name, len);
    for (Path *p = *head; p; p = p->next)
        if ((!strncmp(p->name, name, len) && !p->name[len]) ||
            (cfg.ignore_case && (p->entry || p->directory) && source_str_eq_ci_n(name, len, p->name)))
            return p;
    if (!create)
        return NULL;
    Path *p = source_arena_alloc(&arena, sizeof(*p) + len + 1, _Alignof(Path));
    if (!p)
        return NULL;
    *p = (Path){.next = *head, .x = ' ', .y = ' '};
    memcpy(p->name, name, len);
    p->name[len] = 0;
    *head = p;
    return p;
}

static Path *lookup(const char *name) { return lookup_n(name, strlen(name), true); }

static bool mark(Path *p, char x, char y) {
    if (!p)
        return false;
    if (p->x == x && p->y == y)
        return true;
    if (p->link) {
        *p->link = p->modified;
        if (p->modified)
            p->modified->link = p->link;
        p->link = NULL;
    }
    if (x != '?' && y != ' ') {
        p->modified = modified;
        if (modified)
            modified->link = &p->modified;
        modified = p;
        p->link = &modified;
    }
    ordered = false;
    if (x == ' ' && y == ' ') {
        if (p->slot) {
            dirty[p->slot - 1] = dirty[--count];
            dirty[p->slot - 1]->slot = p->slot;
            p->slot = 0;
        }
    } else if (!p->slot) {
        if (!source_vec_grow((void **)&dirty, &capacity, count + 1, sizeof(*dirty), 32))
            return false;
        dirty[count++] = p;
        p->slot = count;
    }
    p->x = x;
    p->y = y;
    return true;
}

static void clear_snapshot(void) {
    source_index_free(&idx);
    source_arena_free(&arena);
    modified = links = NULL;
    free(table);
    table = NULL;
    free(dirty);
    dirty = NULL;
    count = capacity = 0;
}

typedef struct Stamp Stamp;
struct Stamp {
    Stamp *next;
    struct stat st;
    char path[];
};
static Stamp *stamps;

static const char *remember(const char *dir, const char *name) {
    char path[SOURCE_PATH_MAX];
    if (!source_path_join_rel(dir, name, path, sizeof(path)))
        return NULL;
    for (Stamp *s = stamps; s; s = s->next)
        if (!strcmp(s->path, path))
            return s->path;
    Stamp *s = source_arena_alloc(&arena, sizeof(*s) + strlen(path) + 1, _Alignof(Stamp));
    if (!s)
        return NULL;
    *s = (Stamp){.next = stamps};
    strcpy(s->path, path);
    if (stat(path, &s->st) && errno != ENOENT)
        return NULL;
    stamps = s;
    return s->path;
}

static bool current(void) {
    for (Stamp *s = stamps; s; s = s->next) {
        struct stat st = {0}, *old = &s->st;
        if (stat(s->path, &st) && errno != ENOENT)
            return false;
        if (S_ISDIR(old->st_mode) && st.st_dev == old->st_dev && st.st_ino == old->st_ino)
            continue;
        if (st.st_dev != old->st_dev || st.st_ino != old->st_ino || st.st_size != old->st_size ||
            st.st_mtime != old->st_mtime || st.st_ctime != old->st_ctime)
            return false;
#ifdef __APPLE__
        if (st.st_mtimespec.tv_nsec != old->st_mtimespec.tv_nsec ||
            st.st_ctimespec.tv_nsec != old->st_ctimespec.tv_nsec)
            return false;
#else
        if (st.st_mtim.tv_nsec != old->st_mtim.tv_nsec || st.st_ctim.tv_nsec != old->st_ctim.tv_nsec)
            return false;
#endif
    }
    return true;
}

static bool raw_attributes(const char *path) {
    struct stat st;
    if (lstat(path, &st))
        return errno == ENOENT;
    uint8_t *data;
    size_t len;
    if (!S_ISREG(st.st_mode) || source_read_entire_file(path, &data, &len))
        return false;
    const char *text = (const char *)data;
    if (strstr(text, "diff") || strstr(text, "binary") || source_attr_blob_rules(data, len, false))
        native_diff = false;
    bool ok = !memchr(data, 0, len) && !strstr(text, "working-tree-encoding") &&
              !strstr(text, "filter=") && !strstr(text, "eol=");
    free(data);
    return ok;
}

static const char *remember_config_path(const char *dir, const char *value) {
    if (!strncmp(value, "~/", 2)) {
        const char *home = source_getenv_nonempty("HOME");
        return home ? remember(home, value + 2) : NULL;
    }
    if (*value == '~' || !strncmp(value, "%(prefix)/", 10))
        return NULL;
    return remember(dir, value);
}

static bool remember_origin(const char *origin, const char *key, const char *value) {
    if (strncmp(origin, "file:", 5))
        return !strcmp(origin, "command line:");
    const char *path = remember(root, origin + 5);
    if (!path)
        return false;
    bool include = !strcmp(key, "include.path") ||
                   (!strncmp(key, "includeif.", 10) && !strcmp(strrchr(key, '.'), ".path"));
    if (!include || !value || !*value)
        return true;
    char dir[SOURCE_PATH_MAX];
    return !source_path_dirname(path, dir, sizeof(dir)) && remember_config_path(dir, value);
}

static bool default_patch_option(const char *key, const char *value) {
    if (!strncmp(key, "diff.", 5)) {
        if (!strcmp(key, "diff.algorithm"))
            return value && (source_str_eq_ci(value, "default") || source_str_eq_ci(value, "myers"));
        static const char *const moved[] = {"no", "default", "plain", "blocks", "zebra", "dimmed-zebra"};
        return !strcmp(key, "diff.colormoved") && value &&
               source_str_index(value, moved, sizeof(moved) / sizeof(*moved), true) >= 0;
    }
    if (!strcmp(key, "color.ui") || !strcmp(key, "color.diff"))
        return value && (source_str_eq_ci(value, "auto") || source_str_eq_ci(value, "never") ||
                         !source_parse_git_bool(value, false));
    if (!strcmp(key, "core.bigfilethreshold"))
        return false;
    if (!strcmp(key, "core.abbrev"))
        return value && source_str_eq_ci(value, "auto");
    if (!strcmp(key, "core.quotepath"))
        return source_config_parse_bool(value, false);
    return true;
}

static bool parse_config(source_buf *list) {
    source_config_init(&cfg);
    untracked = 'm';
    default_order = true;
    const char *excludes = NULL;
    bool attributes = false;
    for (size_t i = 0; i < list->len;) {
        const char *origin;
        char *value;
        char *key = source_config_next(list, &i, &origin, &value, NULL);
        if (!key || !remember_origin(origin, key, value))
            return false;
        if (!default_patch_option(key, value))
            native_diff = false;
        if (!strcmp(key, "core.filemode"))
            cfg.file_mode = source_config_parse_bool(value, true);
        else if (!strcmp(key, "core.ignorecase"))
            cfg.ignore_case = source_config_parse_bool(value, true);
        else if (!strcmp(key, "core.sparsecheckout"))
            cfg.sparse_checkout = source_config_parse_bool(value, true);
        else if (!strcmp(key, "core.autocrlf"))
            cfg.autocrlf = source_config_parse_bool(value, true);
        else if (!strcmp(key, "core.fsmonitor"))
            cfg.has_fsmonitor = source_config_parse_bool(value, true);
        else if (!strcmp(key, "core.excludesfile"))
            excludes = value;
        else if (!strcmp(key, "core.attributesfile"))
            attributes = value && *value;
        else if (!strcmp(key, "extensions.refstorage"))
            cfg.has_reftable = !value || !source_str_eq_ci(value, "files");
        else if (!strcmp(key, "extensions.objectformat")) {
            if (!value || (!source_str_eq_ci(value, "sha1") && !source_str_eq_ci(value, "sha256")))
                return false;
            cfg.hash_alg = source_str_eq_ci(value, "sha256") ? SOURCE_HASH_SHA256 : SOURCE_HASH_SHA1;
        } else if (!strcmp(key, "status.showuntrackedfiles")) {
            if (value && !strcmp(value, "all"))
                untracked = 'a';
            else if (value && !strcmp(value, "normal"))
                untracked = 'm';
            else {
                int show = source_parse_git_bool(value, false);
                untracked = show < 0 ? 0 : show ? 'm' : 'n';
            }
        } else if (!strcmp(key, "diff.orderfile"))
            default_order = false;
        else if (!strncmp(key, "filter.", 7) && value && *value) {
            const char *action = strrchr(key, '.') + 1;
            if (!strcmp(action, "clean") || !strcmp(action, "smudge") || !strcmp(action, "process"))
                return false;
        }
    }
    return untracked && !cfg.sparse_checkout && !cfg.autocrlf && !cfg.has_fsmonitor &&
           !cfg.has_reftable && !attributes && (!excludes || !*excludes || remember_config_path(root, excludes));
}

static bool metadata(void) {
    const char *git = repo.git_dir, *common = repo.common_dir, *home = getenv("HOME");
    char ref[SOURCE_PATH_MAX], branch[SOURCE_PATH_MAX], file[SOURCE_PATH_MAX];
    struct stat st;
    const char *attrs = remember(common, "info/attributes");
    if (!attrs || !raw_attributes(attrs) || !raw_attributes(".gitattributes") ||
        !remember(git, "HEAD") || !remember(git, "config.worktree") || !remember(common, "config") ||
        !remember(common, "packed-refs") || !remember(common, "info/exclude") ||
        !remember(root, ".git") || !remember(root, ".gitignore") || (home && !remember(home, ".gitconfig")) ||
        (source_joined_stat(common, "reftable", &st, true) && S_ISDIR(st.st_mode)))
        return false;
    if (source_read_head_symref(git, branch, sizeof(branch), ref, sizeof(ref)) && !remember(common, ref))
        return false;
    const char *names[] = {"ignore", "attributes", "config"};
    for (size_t i = 0; i < 3; i++)
        if (source_xdg_git_path(names[i], file, sizeof(file)) &&
            (!remember(root, file) || (i == 1 && !raw_attributes(file))))
            return false;
    source_buf list = {0};
    Stamp *before = stamps;
    bool patch_allowed = native_diff;
    bool ok = source_config_list(&list) && parse_config(&list);
    if (ok && stamps != before) {
        before = stamps;
        native_diff = patch_allowed;
        ok = source_config_list(&list) && parse_config(&list) && stamps == before && current();
    }
    source_buf_free(&list);
    return ok;
}

static void track_links(Path *p, const struct stat *st) {
    if (st->st_nlink > 1 && !p->linked) {
        p->linked = true;
        p->recheck = links;
        links = p;
    }
}

static bool snapshot(void) {
    clear_snapshot();
    stamps = NULL;
    native_diff = true;
    if (source_repo_discover(NULL, &repo) || strcmp(repo.top_level, root))
        return false;
    const char *index_path = remember(repo.git_dir, "index");
    if (!index_path || !metadata() || source_index_read(index_path, cfg.hash_alg, &idx) ||
        idx.has_split_or_sparse || idx.has_unmerged)
        return false;
    buckets = idx.count * 2 + 1021;
    table = calloc(buckets, sizeof(*table));
    if (!table)
        return false;
    for (size_t i = 0; i < idx.count; i++) {
        source_index_entry *e = &idx.entries[i];
        if (e->mode == 0160000 || e->ext_flags || (e->flags & SOURCE_CE_VALID))
            return false;
        Path *p = lookup(e->path);
        if (!p || p->entry)
            return false;
        p->entry = e;
        struct stat st;
        if (!lstat(e->path, &st))
            track_links(p, &st);
        else {
            const char *base = strrchr(e->path, '/');
            if (errno != ENOENT || !strcmp(base ? base + 1 : e->path, ".gitattributes"))
                return false;
        }
        for (const char *s = strchr(p->name, '/'); s; s = strchr(s + 1, '/')) {
            Path *parent = lookup_n(p->name, (size_t)(s + 1 - p->name), true);
            if (!parent)
                return false;
            if (!parent->directory) {
                char path[SOURCE_PATH_MAX];
                if (source_path_join(path, sizeof(path), parent->name, ".gitattributes") ||
                    !raw_attributes(path))
                    return false;
                parent->directory = true;
            }
        }
    }
    const char *args[] = {"--no-optional-locks", "status", "--porcelain=v1", "-z", "-uall", NULL};
    source_buf b = {0};
    bool ok = !source_run_git_capture(NULL, args, true, &b);
    for (size_t i = 0; ok && i < b.len;) {
        char *r = b.data + i;
        size_t n = strlen(r);
        if (n < 4 || strchr("RC", r[0]) || strchr("RC", r[1])) {
            ok = false;
            break;
        }
        Path *p = lookup(r + 3);
        ok = p && !p->slot && mark(p, r[0], r[1]);
        if (ok && r[0] == '?' && r[n - 1] == '/')
            ok = remember(p->name, ".git") != NULL;
        i += n + 1;
    }
    transient = pass = 0;
    source_buf_free(&b);
    return ok;
}

static pthread_mutex_t lock;
static source_buf pending;
static bool lost, rebuild;

void status_event(const char *path, int directory) {
    if (path && !strncmp(path, ".git/", 5))
        return;
    const char *base = path ? strrchr(path, '/') : NULL;
    pthread_mutex_lock(&lock);
    if (!path || pending.len > 8388608)
        lost = true;
    else if (directory || !strcmp(base ? base + 1 : path, ".git") || strstr(path, ".gitignore") ||
             strstr(path, ".gitattributes"))
        rebuild = true;
    else if (!rebuild && source_buf_append(&pending, path, strlen(path) + 1))
        lost = true;
    pthread_mutex_unlock(&lock);
}

static bool refresh(Path *p, source_buf *unknown) {
    if (!p)
        return false;
    if (p->refreshed == pass)
        return true;
    if (!p->refreshed && !p->entry && p->x == ' ')
        transient++;
    p->refreshed = pass;
    const char *name = p->name;
    struct stat st;
    if (!p->entry && p->x != ' ' && p->x != '?')
        return false;
    if (lstat(name, &st)) {
        if (errno != ENOENT)
            return false;
        return mark(p, p->entry ? p->x : ' ', p->entry ? 'D' : ' ');
    }
    if (!p->entry) {
        if (S_ISDIR(st.st_mode))
            return false;
        if (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode))
            return mark(p, ' ', ' ');
        return *name != ':' && !source_buf_append(unknown, name, strlen(name) + 1) && mark(p, '?', '?');
    }
    const source_index_entry *e = p->entry;
    if (!S_ISREG(st.st_mode) || (e->mode & 0170000) != 0100000)
        return false;
    track_links(p, &st);
    if (st.st_mtime < idx.index_mtime.tv_sec && source_index_entry_matches_stat(e, &st, true, true) &&
        (e->file_size || source_oid_is_empty_blob(&e->oid)))
        return mark(p, p->x, ' ');
    bool changed = cfg.file_mode && ((e->mode ^ st.st_mode) & 0100);
    if (!changed) {
        int fd = open(name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0)
            return false;
        source_oid oid;
        int rc = source_hash_file_as_blob(cfg.hash_alg, fd, (uint64_t)st.st_size, false, &oid);
        close(fd);
        if (rc)
            return false;
        changed = !source_oid_eq(&oid, &e->oid);
    }
    return mark(p, p->x, changed ? 'M' : ' ');
}

static bool refresh_event(const char *name, source_buf *unknown, bool *reset) {
    for (const char *s = strchr(name, '/'); s; s = strchr(s + 1, '/')) {
        Path *parent = lookup_n(name, (size_t)(s + 1 - name), false);
        if (parent && parent->x == '?')
            return true;
    }
    Path *p = lookup(name);
    if (cfg.ignore_case && p && !p->entry) {
        size_t len = strlen(name);
        for (Path *q = *path_bucket(name, len); q; q = q->next) {
            if (q != p && q->x == '?' && source_str_eq_ci_n(name, len, q->name)) {
                *reset = true;
                return true;
            }
        }
    }
    return refresh(p, unknown);
}

static bool check_ignored(const source_buf *unknown) {
    const char *args[] = {"check-ignore", "--no-index", "--stdin", "-z", NULL};
    source_buf ignored = {0};
    int rc = source_run_git(NULL, args, &ignored, NULL, unknown->data, unknown->len);
    bool ok = (rc == 0 || rc == 1) && (!ignored.len || !ignored.data[ignored.len - 1]);
    for (size_t i = 0; ok && i < ignored.len; i += strlen(ignored.data + i) + 1)
        ok = mark(lookup(ignored.data + i), ' ', ' ');
    source_buf_free(&ignored);
    return ok;
}

static bool reconcile(void) {
    if (monitor_flush())
        return false;
    pthread_mutex_lock(&lock);
    source_buf events = pending;
    pending = (source_buf){0};
    bool failed = lost, reset = rebuild;
    rebuild = false;
    pthread_mutex_unlock(&lock);
    bool ok = !failed;
    pass++;
    if (ok && (reset || !pass || !current())) {
        ok = snapshot() && current();
    } else if (ok) {
        source_buf unknown = {0};
        for (Path *p = links; ok && p; p = p->recheck)
            ok = refresh(p, &unknown);
        enum { MAX_TRANSIENT = 4096 };
        for (size_t i = 0; ok && !reset && transient < MAX_TRANSIENT && i < events.len;
             i += strlen(events.data + i) + 1)
            ok = refresh_event(events.data + i, &unknown, &reset);
        if (ok && (reset || transient >= MAX_TRANSIENT))
            ok = snapshot();
        else if (ok && unknown.len)
            ok = check_ignored(&unknown);
        source_buf_free(&unknown);
        if (ok && (events.len || links))
            ok = current();
    }
    source_buf_free(&events);
    return ok;
}

static int compare(const void *a, const void *b) {
    const Path *p = *(Path *const *)a, *q = *(Path *const *)b;
    if ((p->x == '?') != (q->x == '?'))
        return p->x == '?' ? 1 : -1;
    return strcmp(p->name, q->name);
}

static bool patch(source_buf *out) {
    enum { MAX_FILES = 16 };
    Path *paths[MAX_FILES];
    const source_index_entry *entries[MAX_FILES];
    size_t n = 0;
    for (Path *p = modified; p; p = p->modified) {
        if (n == MAX_FILES || p->y != 'M' || !p->entry)
            return false;
        paths[n++] = p;
    }
    qsort(paths, n, sizeof(*paths), compare);
    for (size_t i = 0; i < n; i++)
        entries[i] = paths[i]->entry;
    return source_diff_patch(out, repo.common_dir, cfg.hash_alg, entries, n);
}

static bool render(char mode, source_buf *out) {
    if (mode == 'u') {
        if (!modified || (native_diff && patch(out)))
            return true;
        source_buf_reset(out);
        mode = 'd';
    }
    bool names = mode == 'l';
    if (names && modified && modified->modified && !default_order)
        return false;
    if (mode == 'd' || (names && (!modified || !modified->modified))) {
        for (Path *p = modified; p; p = p->modified)
            if (source_buf_append(out, p->name, strlen(p->name) + 1))
                return false;
        return true;
    }
    if (!ordered && count > 1) {
        qsort(dirty, count, sizeof(*dirty), compare);
        for (size_t i = 0; i < count; i++)
            dirty[i]->slot = i + 1;
    }
    ordered = true;
    Path *previous = NULL;
    for (size_t i = 0; i < count; i++) {
        Path *p = dirty[i];
        if (names) {
            if (p->link && source_buf_append(out, p->name, strlen(p->name) + 1))
                return false;
            continue;
        }
        if (p->x == '?') {
            if (!mode)
                mode = untracked;
            if (mode == 'n')
                continue;
            if (mode != 'a') {
                for (const char *s = strchr(p->name, '/'); s; s = strchr(s + 1, '/')) {
                    Path *dir = lookup_n(p->name, (size_t)(s + 1 - p->name), true);
                    if (!dir)
                        return false;
                    if (!dir->directory) {
                        p = dir;
                        break;
                    }
                }
                if (p == previous)
                    continue;
                previous = p;
            }
        }
        for (const unsigned char *s = (const unsigned char *)p->name; *s; s++)
            if (*s <= 32 || *s >= 127 || *s == '"' || *s == '\\')
                return false;
        if (source_buf_appendf(out, "%c%c %s", dirty[i]->x, dirty[i]->y, p->name) ||
            source_buf_append_ch(out, 0))
            return false;
    }
    return true;
}

bool source_private_dir(const char *dir, uid_t owner) {
    struct stat st;
    return (!mkdir(dir, 0700) || errno == EEXIST) && !lstat(dir, &st) &&
           S_ISDIR(st.st_mode) && st.st_uid == owner && !(st.st_mode & 077);
}

bool source_peer_ok(int fd) {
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

static volatile sig_atomic_t stopping;

static void stop_service(int sig) {
    stopping = sig;
}

static bool bound_socket(const char *path, const struct stat *bound) {
    struct stat st;
    return !lstat(path, &st) && st.st_dev == bound->st_dev && st.st_ino == bound->st_ino;
}

static int source_service_wait(int listener, const char *path, const struct stat *bound,
                               const char *watch_dir, int idle_ms, int extra_fd) {
    struct pollfd fds[] = {{listener, POLLIN, 0}, {extra_fd, POLLIN, 0}};
    double deadline = source_now_ms() + idle_ms;
    while (!stopping) {
        double left = deadline - source_now_ms();
        int tick = left >= 200 ? 200 : left > 0 ? (int)left : 0;
        int n = poll(fds, extra_fd < 0 ? 1 : 2, tick);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 || stopping || !bound_socket(path, bound) || (watch_dir && access(watch_dir, F_OK)))
            break;
        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))
            return -1;
        if (fds[0].revents & POLLIN)
            return 1;
        if (n || source_now_ms() >= deadline)
            break;
    }
    return 0;
}

static void serve_status(int listener, const char *runtime, const char *socket_path,
                         const struct stat *bound, source_wait *wait_ready) {
#ifdef __APPLE__
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    signal(SIGPIPE, SIG_IGN);
#ifdef __APPLE__
    int git = open(".git", O_EVTONLY | O_CLOEXEC);
    int removed = kqueue();
    struct kevent event;
    EV_SET(&event, (uintptr_t)git, EVFILT_VNODE, EV_ADD, NOTE_DELETE | NOTE_RENAME, 0, NULL);
    bool watching = git >= 0 && removed >= 0 && !fcntl(removed, F_SETFD, FD_CLOEXEC) &&
                    !kevent(removed, &event, 1, NULL, 0, NULL);
#else
    int removed = inotify_init1(IN_CLOEXEC);
    bool watching = removed >= 0 && inotify_add_watch(removed, ".git", IN_DELETE_SELF | IN_MOVE_SELF) >= 0;
#endif
    bool ready = watching && !monitor_start(root, runtime) && snapshot();
    while (ready && wait_ready(listener, socket_path, bound, root, 300000, removed) > 0) {
        int fd = accept(listener, NULL, NULL);
        if (fd < 0)
            break;
        char mode;
        source_buf out = {0};
        struct timeval timeout = {.tv_sec = 1};
        bool timed = !setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        timeout.tv_sec = 5;
        if (timed && !setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) &&
            source_peer_ok(fd) && read(fd, &mode, 1) == 1) {
            ready = reconcile();
            if (ready && render(mode, &out) && !source_write_all(fd, &out.len, sizeof(out.len)))
                source_write_all(fd, out.data, out.len);
        }
        source_buf_free(&out);
        close(fd);
    }
    if (bound_socket(socket_path, bound))
        unlink(socket_path);
    close(listener);
    close(removed);
#ifdef __APPLE__
    close(git);
#endif
    monitor_stop();
    source_buf_free(&pending);
    clear_snapshot();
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

static int launch(const struct sockaddr_un *addr, const char *runtime, source_service *serve) {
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
        struct sigaction action = {.sa_handler = stop_service};
        sigemptyset(&action.sa_mask);
        if (sigaction(SIGTERM, &action, NULL) || sigaction(SIGINT, &action, NULL))
            _exit(1);
        serve(3, runtime, addr->sun_path, &bound, source_service_wait);
        _exit(0);
    }
    close(listener);
    return pid < 0 ? -1 : 0;
}

int source_service_connect(const char *dir, const char *name, source_service *serve) {
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    if (source_path_join(addr.sun_path, sizeof(addr.sun_path), dir, name))
        return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    bool ok = serve == serve_status && !connect(fd, (struct sockaddr *)&addr, sizeof(addr));
    if (!ok && (serve != serve_status || errno == ENOENT || errno == ECONNREFUSED)) {
        int guard = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (guard >= 0) {
            if (!flock(guard, LOCK_EX)) {
                ok = !connect(fd, (struct sockaddr *)&addr, sizeof(addr));
                if (!ok && (errno == ENOENT || errno == ECONNREFUSED))
                    ok = !launch(&addr, dir, serve) && !connect(fd, (struct sockaddr *)&addr, sizeof(addr));
            }
            close(guard);
        }
    }
    if (ok && source_peer_ok(fd))
        return fd;
    close(fd);
    return -1;
}

static bool query(char mode, source_buf *out) {
    if (!getcwd(root, sizeof(root)) || access(".git", F_OK))
        return false;
    char dir[64], hex[65];
    snprintf(dir, sizeof(dir), "/tmp/source-status-%u", (unsigned)geteuid());
    struct stat st;
    if (!source_private_dir(dir, geteuid()))
        return false;
    source_oid key;
    source_hash_ctx hash;
    source_hash_init(&hash, SOURCE_HASH_SHA256, false);
    const char *identity[] = {"status-v4", root, getenv("HOME"), getenv("XDG_CONFIG_HOME"),
                              getenv("GIT_CONFIG_NOSYSTEM")};
    for (size_t i = 0; i < sizeof(identity) / sizeof(*identity); i++) {
        const char *s = identity[i] ? identity[i] : "";
        source_hash_update(&hash, s, strlen(s) + 1);
    }
    if (stat(".", &st))
        return false;
    source_hash_update(&hash, &st.st_dev, sizeof(st.st_dev));
    source_hash_update(&hash, &st.st_ino, sizeof(st.st_ino));
    if (source_hash_final(&hash, &key))
        return false;
    source_oid_to_hex(&key, hex);
    hex[32] = 0;
    int fd = source_service_connect(dir, hex, serve_status);
    if (fd < 0)
        return false;
    size_t n;
    bool ok = send(fd, &mode, 1, MSG_NOSIGNAL) == 1 &&
              recv(fd, &n, sizeof(n), MSG_WAITALL) == sizeof(n) && n < 67108864;
    if (ok && n)
        ok = !source_buf_reserve(out, n) && recv(fd, out->data, n, MSG_WAITALL) == (ssize_t)n &&
             (!out->data[n - 1] || (mode == 'u' && out->data[n - 1] == '\n'));
    close(fd);
    if (ok)
        out->len = n;
    return ok;
}

static int show_status(source_buf *out, bool json) {
    if (json)
        putchar('[');
    for (size_t i = 0; i < out->len;) {
        char *r = out->data + i;
        size_t n = strlen(r);
        if (n < 4)
            return 1;
        if (!json)
            puts(r);
        else {
            source_buf b = {0};
            source_json_append_escaped(&b, r + 3);
            printf("%s{\"status\":\"%.2s\",\"path\":%s", i ? "," : "", r, b.data);
            if (strchr("RC", r[0]) || strchr("RC", r[1])) {
                i += n + 1;
                if (i >= out->len) {
                    source_buf_free(&b);
                    return 1;
                }
                source_buf_reset(&b);
                source_json_append_escaped(&b, out->data + i);
                printf(",\"from\":%s", b.data);
                n = strlen(out->data + i);
            }
            putchar('}');
            source_buf_free(&b);
        }
        i += n + 1;
    }
    if (json)
        puts("]");
    return ferror(stdout) ? 1 : 0;
}

static int run_diff(char **args, source_buf *out) {
    if (!out->len)
        return 0;
    size_t n = 0;
    bool names = args[1] && !strcmp(args[1], "--name-only");
    for (size_t i = 0; i < out->len; i++) {
        unsigned char c = (unsigned char)out->data[i];
        if (!c)
            n++;
        else if (c < 32 || c >= 127 || c == '"' || c == '\\')
            names = false;
    }
    if (names) {
        for (size_t i = 0; i < out->len; i++)
            if (!out->data[i])
                out->data[i] = '\n';
        return source_write_all(STDOUT_FILENO, out->data, out->len) ? 1 : 0;
    }
    char **v = calloc(n + 7, sizeof(*v));
    if (!v)
        return -1;
    v[0] = "git";
    v[1] = "--no-optional-locks";
    v[2] = "--literal-pathspecs";
    v[3] = "diff";
    size_t j = 4;
    if (args[1])
        v[j++] = args[1];
    v[j++] = "--";
    for (size_t i = 0; i < out->len; i += strlen(out->data + i) + 1)
        v[j++] = out->data + i;
    execvp("git", v);
    free(v);
    return -1;
}

static bool safe_config(void) {
    return !source_env_any("GIT_OBJECT_DIRECTORY\0GIT_ALTERNATE_OBJECT_DIRECTORIES\0GIT_ATTR_SOURCE\0GIT_CONFIG\0"
                           "GIT_CONFIG_GLOBAL\0GIT_CONFIG_SYSTEM\0GIT_CONFIG_PARAMETERS\0") &&
           source_safe_config_keys(false);
}

bool source_safe_config_keys(bool history) {
    const char *count_env = getenv("GIT_CONFIG_COUNT");
    if (!count_env)
        return true;
    long n = strtol(count_env, NULL, 10);
    if (n < 0 || n > 64)
        return false;
    for (long i = 0; i < n; i++) {
        char key[64];
        snprintf(key, sizeof(key), "GIT_CONFIG_KEY_%ld", i);
        const char *s = getenv(key);
        if (history && s && (!strncmp(s, "http.", 5) || !strncmp(s, "credential.", 11)))
            continue;
        if (!s || (strcmp(s, "gc.auto") && strcmp(s, "maintenance.auto")))
            return false;
    }
    return true;
}

int main(int argc, char **argv) {
    arena.default_block_size = 65536;
    if (pthread_mutex_init(&lock, NULL))
        return 128;
    int cmd = 1;
    while (cmd < argc && !strncmp(argv[cmd], "-C", 2))
        cmd += argv[cmd][2] ? 1 : 2;
    if (cmd < argc && !strcmp(argv[cmd], "lane")) {
        static const uint8_t pos[4] = {1, 4, 5, 7};
        const char *q = "-C\0snapshot\0--base\0--json\0";
        if (cmd != 3 || argc != 8 || !argv[2][0])
            return 129;
        for (int k = 0; k < 4; k++, q += strlen(q) + 1)
            if (strcmp(argv[pos[k]], q))
                return 129;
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
    char **args = argv + i;
    if (source_word_index_ci(*args, "rev-list\0log\0merge-base\0") >= 0) {
        int result = source_history_main(args);
        if (result >= 0)
            return result;
        args[-1] = "git";
        execvp("git", args - 1);
        return 127;
    }
    if (strcmp(*args, "status") && strcmp(*args, "diff"))
        return source_fetch_main(argc - i + 1, args - 1);
    args[-1] = "git";
    bool diff = !strcmp(*args, "diff"), json = false, fast = true;
    char mode = diff ? 'd' : 0;
    if (diff && !args[1] && !isatty(STDOUT_FILENO) && !getenv("GIT_EXTERNAL_DIFF") &&
        !getenv("GIT_DIFF_OPTS") && !getenv("GIT_PAGER_IN_USE"))
        mode = 'u';
    for (int j = 1; args[j]; j++) {
        char *s = args[j];
        if (diff) {
            if (j > 1 || (strcmp(s, "--stat") && strcmp(s, "--name-only")))
                fast = false;
            else if (!strcmp(s, "--name-only"))
                mode = 'l';
        } else if (!strcmp(s, "--json"))
            json = true;
        else if (!strcmp(s, "-uno"))
            mode = 'n';
        else if (!strcmp(s, "-uall") || !strcmp(s, "-u"))
            mode = 'a';
        else if (!strcmp(s, "-unormal"))
            mode = 'm';
        else if (strcmp(s, "--short") && strcmp(s, "-s") && strcmp(s, "--porcelain") &&
                 strcmp(s, "--porcelain=v1"))
            fast = false;
    }
    source_buf out = {0};
    if (json && !fast) {
        fputs("src status: --json does not support these options or pathspecs\n", stderr);
        return 129;
    }
    if (diff && getenv("GIT_GLOB_PATHSPECS"))
        fast = false;
    int result = -1;
    if (fast && !source_repo_env() && !getenv("GIT_INDEX_FILE") && safe_config() && query(mode, &out)) {
        if (mode == 'u' && out.len && out.data[out.len - 1] == '\n')
            result = source_write_all(STDOUT_FILENO, out.data, out.len) ? 1 : 0;
        else
            result = diff ? run_diff(args, &out) : show_status(&out, json);
    }
    source_buf_free(&out);
    if (result >= 0)
        return result;
    if (json) {
        const char *v[] = {"status", "--porcelain=v1", "-z",
                           mode == 'n'   ? "-uno"
                           : mode == 'a' ? "-uall"
                           : mode == 'm' ? "-unormal"
                                         : NULL,
                           NULL};
        int rc = source_run_git_capture(NULL, v, false, &out);
        if (!rc)
            rc = show_status(&out, true);
        source_buf_free(&out);
        return rc;
    }
    if (!diff && !args[1])
        execlp("git", "git", "status", "--short", (char *)NULL);
    execvp("git", args - 1);
    return 127;
}
