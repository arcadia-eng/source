#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "config.h"
#include "sync.h"
#include "refs.h"
#include "worktree.h"
#include "util.h"
#include <errno.h>
#include <fcntl.h>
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

enum { ERROR, UNCHANGED, FETCHED, DELEGATE };
typedef struct {
    uint64_t generation, started, finished;
    int32_t status, outcome;
    char oid[65];
    uint8_t reserved[7];
} Result;
typedef struct {
    char branch[1024];
    bool short_name;
} Query;
static Query query;
static source_repo repo;
static source_hash_alg alg;
static char *remote, *url, *tracking, *head, *result_path;
static char **fetch_args;
static bool no_write, no_tags, json;
static char *host, *port, *command, *control;
static int lock_fd, head_fd;
static uint64_t start;

static source_arena arena;
static source_buf config_output;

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
static void digest(char *out, const char *s) {
    if (source_sha256_hex(s, strlen(s), out))
        exit(1);
}
enum { ATTEMPT_MS = 30000, ATTEMPTS = 2, REPLY_MS = ATTEMPTS * ATTEMPT_MS + 5000 };
static uint64_t attempt_deadline;

static uint64_t deadline_ms(unsigned ms) { return now() + (uint64_t)ms * 1000000; }
static bool receive(int fd, void *data, size_t size, uint64_t deadline) {
    char *p = data;
    while (size) {
        struct pollfd f = {fd, POLLIN, 0};
        uint64_t t = now();
        if (t >= deadline || poll(&f, 1, (int)((deadline - t + 999999) / 1000000)) <= 0)
            return false;
        ssize_t n = read(fd, p, size);
        if (n <= 0)
            return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}
static bool send_text(int fd, const char *s) { return !source_write_all(fd, s, strlen(s)); }
static bool packet(int fd, const char *s) {
    char header[5];
    size_t n = strlen(s) + 4;
    if (n > 65520)
        return false;
    snprintf(header, sizeof(header), "%04x", (unsigned)n);
    return send_text(fd, header) && send_text(fd, s);
}
static char line[65521];
static int read_packet(int fd, bool advertisement) {
    char h[5] = {0};
    if (!receive(fd, h, 4, attempt_deadline))
        return -1;
    if (strspn(h, "0123456789abcdefABCDEF") != 4)
        return -2;
    int n = (int)strtol(h, NULL, 16);
    if (n <= 2)
        return n;
    if (n <= 4 || n > 65520)
        return -2;
    n -= 4;
    if (!receive(fd, line, (size_t)n, attempt_deadline))
        return -1;
    if (!advertisement && memchr(line, 0, (size_t)n))
        return -2;
    if (line[n - 1] == '\n')
        n--;
    line[n] = 0;
    return strchr(line, '\n') ? -2 : 4 + n;
}
static bool helper_line(int fd) {
    for (size_t i = 0; i < sizeof(line); i++) {
        if (!receive(fd, line + i, 1, attempt_deadline))
            return false;
        if (line[i] == '\n') {
            line[i] = 0;
            return true;
        }
    }
    return false;
}
static pid_t child;
static int stream;
static int connect_helper(void) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair))
        return -1;
    child = fork();
    if (!child) {
        if (setpgid(0, 0))
            _exit(1);
        dup2(pair[1], 0);
        dup2(pair[1], 1);
        close(pair[0]);
        close(pair[1]);
        signal(SIGPIPE, SIG_DFL);
        if (host) {
            setenv("GIT_PROTOCOL", "version=2", 1);
            char *args[] = {"ssh", "-T", "-oBatchMode=yes", "-oClearAllForwardings=yes",
                            "-oControlMaster=auto", "-oControlPersist=120", control,
                            "-oSendEnv=GIT_PROTOCOL", NULL, NULL, NULL, NULL, NULL};
            size_t i = 8;
            if (port)
                args[i++] = port;
            args[i++] = "--";
            args[i++] = host;
            args[i] = command;
            execvp("ssh", args);
        } else
            execlp("git", "git", "-c", "protocol.version=2",
                   !strncmp(url, "https:", 6) ? "remote-https" : "remote-http", remote, url, (char *)NULL);
        _exit(127);
    }
    if (child > 0)
        setpgid(child, child);
    close(pair[1]);
    stream = pair[0];
    if (child < 0 || fcntl(stream, F_SETFL, O_NONBLOCK))
        return -1;
    if (!host) {
        bool supported = false;
        if (!send_text(stream, "capabilities\n"))
            return -1;
        do {
            if (!helper_line(stream))
                return -1;
            if (eq(line, "stateless-connect"))
                supported = true;
        } while (*line);
        if (!supported)
            return DELEGATE;
        if (!send_text(stream, "stateless-connect git-upload-pack\n") || !helper_line(stream))
            return -1;
        if (*line)
            return DELEGATE;
    }
    return 0;
}
static int advertisement(void) {
    int n = read_packet(stream, true);
    if (n < 0)
        return n;
    if (n != 4 + (int)strlen("version 2") || !eq(line, "version 2"))
        return DELEGATE;
    bool refs = false, match = alg == SOURCE_HASH_SHA1;
    while ((n = read_packet(stream, false)) > 4) {
        if (eq(line, "ls-refs") || !strncmp(line, "ls-refs=", 8))
            refs = true;
        if (!strncmp(line, "object-format=", 14))
            match = eq(line + 14, source_hash_name(alg));
    }
    if (n)
        return n < 0 ? n : -2;
    return refs && match ? 0 : DELEGATE;
}
static bool valid_oid(const char *s) {
    size_t len = source_oid_hexsz(alg);
    return s && strlen(s) == len && strspn(s, "0123456789abcdef") == len && strspn(s, "0") != len;
}
static int lookup(const Query *q, char *oid) {
    if (stream < 0) {
        int rc = connect_helper();
        if (!rc && !host)
            rc = advertisement();
        if (rc)
            return rc;
    }
    char fmt[32], branch[1100], tag[1100], other[1100], prefix[1150];
    snprintf(fmt, sizeof(fmt), "object-format=%s\n", source_hash_name(alg));
    snprintf(branch, sizeof(branch), "refs/heads/%s", q->branch);
    snprintf(tag, sizeof(tag), "refs/tags/%s", q->branch);
    snprintf(other, sizeof(other), "refs/%s", q->branch);
    snprintf(prefix, sizeof(prefix), "ref-prefix %s\n", branch);
    if (!packet(stream, "command=ls-refs\n") || !packet(stream, fmt) || !send_text(stream, "0001") ||
        !packet(stream, "symrefs\n") || !packet(stream, "peel\n") || !packet(stream, prefix))
        return -1;
    if (q->short_name) {
        snprintf(prefix, sizeof(prefix), "ref-prefix %s\n", tag);
        if (!packet(stream, prefix))
            return -1;
        snprintf(prefix, sizeof(prefix), "ref-prefix %s\n", other);
        if (!packet(stream, prefix))
            return -1;
    }
    if (!send_text(stream, "0000"))
        return -1;
    if (host) {
        int rc = advertisement();
        if (rc)
            return rc;
    }
    bool ambiguous = false;
    *oid = 0;
    int n;
    while ((n = read_packet(stream, false)) > 4) {
        char *ref = strchr(line, ' ');
        if (!ref)
            return -2;
        *ref++ = 0;
        if (eq(line, "ERR"))
            return -1;
        if (!valid_oid(line) && !eq(line, "unborn"))
            return -2;
        char *attr = strchr(ref, ' ');
        if (attr)
            *attr = 0;
        if (!*ref)
            return -2;
        if (q->short_name && (eq(ref, tag) || eq(ref, other)))
            ambiguous = true;
        if (eq(ref, branch)) {
            if (*oid || attr || eq(line, "unborn"))
                ambiguous = true;
            else
                strcpy(oid, line);
        }
    }
    if (n)
        return n < 0 ? n : -2;
    if (!host && (n = read_packet(stream, false)) != 2)
        return n < 0 ? n : -2;
    return ambiguous || !*oid ? DELEGATE : UNCHANGED;
}
static void disconnect_helper(void) {
    if (stream >= 0)
        close(stream);
    stream = -1;
    if (child > 0) {
        if (kill(-child, SIGKILL))
            kill(child, SIGKILL);
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR)
            continue;
        child = 0;
    }
}
static int check_tip(const Query *q, char *oid) {
    for (int i = 0; i < ATTEMPTS; i++) {
        attempt_deadline = deadline_ms(ATTEMPT_MS);
        int rc = lookup(q, oid);
        if (host || rc != UNCHANGED)
            disconnect_helper();
        if (rc != -1)
            return rc < 0 ? ERROR : rc;
    }
    return ERROR;
}
static void serve(int listener, const char *dir, const char *path,
                  const struct stat *bound, source_wait *wait_ready) {
    int guard = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (guard < 0)
        _exit(1);
    int timeout = 120000;
    for (;;) {
        int ready = wait_ready(listener, path, bound, NULL, timeout, stream);
        if (ready < 0) {
            disconnect_helper();
            timeout = 0;
            continue;
        }
        if (!ready) {
            if (flock(guard, LOCK_EX))
                break;
            if (!wait_ready(listener, path, bound, NULL, 0, -1)) {
                struct stat st;
                if (!lstat(path, &st) && st.st_dev == bound->st_dev && st.st_ino == bound->st_ino)
                    unlink(path);
                break;
            }
            flock(guard, LOCK_UN);
        }
        int fd = accept(listener, NULL, NULL);
        if (fd < 0)
            break;
        if (!source_peer_ok(fd)) {
            close(fd);
            continue;
        }
        Query q;
        if (receive(fd, &q, sizeof(q), deadline_ms(ATTEMPT_MS)) && !q.branch[sizeof(q.branch) - 1] &&
            !strpbrk(q.branch, "\r\n")) {
            char reply[66] = {0};
            reply[0] = (char)check_tip(&q, reply + 1);
            source_write_all(fd, reply, sizeof(reply));
        }
        close(fd);
        timeout = stream < 0 ? 0 : 120000;
    }
    close(guard);
    disconnect_helper();
}
static char *runtime_dir(void) {
    const char *base = source_getenv_nonempty("XDG_RUNTIME_DIR");
    if (!base)
        base = getenv("TMPDIR");
    if (!base || *base != '/' ||
        strlen(base) + 76 >= sizeof(((struct sockaddr_un *)0)->sun_path))
        base = "/tmp";
    char *dir = str("%s/source-%u", base, (unsigned)getuid());
    return source_private_dir(dir, getuid()) ? dir : NULL;
}
static int broker(const char *key, char *oid) {
    char *dir = runtime_dir();
    if (!dir)
        return ERROR;
    if (host) {
        control = str("-oControlPath=%s/ssh-%.32s", dir, key);
        return check_tip(&query, oid);
    }
    int fd = source_service_connect(dir, str("%.24s", key), serve);
    if (fd < 0)
        return ERROR;
    char reply[66];
    bool ok = !source_write_all(fd, &query, sizeof(query)) &&
              receive(fd, reply, sizeof(reply), deadline_ms(REPLY_MS));
    close(fd);
    if (!ok || reply[65])
        return ERROR;
    if (reply[0] == DELEGATE)
        return DELEGATE;
    if (reply[0] != UNCHANGED || !valid_oid(reply + 1))
        return ERROR;
    strcpy(oid, reply + 1);
    return UNCHANGED;
}

static bool transport(const char *policy, bool custom_ssh) {
    if (strpbrk(url, "\r\n?#"))
        return false;
    if (!strncmp(url, "https://", 8) || !strncmp(url, "http://", 7))
        return !strchr(url, '@');
    const char *allowed = getenv("GIT_ALLOW_PROTOCOL");
    if ((allowed && !strstr(str(":%s:", allowed), ":ssh:")) || (policy && !eq(policy, "always")) ||
        custom_ssh || getenv("GIT_SSH") || getenv("GIT_SSH_COMMAND") || getenv("GIT_SSH_VARIANT"))
        return false;
    bool uri = !strncmp(url, "ssh://", 6);
    if (!uri && strncmp(url, "git@", 4))
        return false;
    const char *begin = url + (uri ? 6 : 0);
    const char *path = strchr(begin, uri ? '/' : ':');
    if (!path)
        return false;
    host = source_arena_strndup(&arena, begin, (size_t)(path - begin));
    if (!host)
        return false;
    if (!uri)
        path++;
    char *colon = strchr(host, ':');
    if (colon) {
        *colon++ = 0;
        if (!*colon || strspn(colon, "0123456789") != strlen(colon))
            return false;
        port = str("-p%s", colon);
    }
    const char *safe = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-";
    if (!*host || *host == '-' || strspn(host, str("%s@", safe)) != strlen(host) || !*path || *path == '-' ||
        strspn(path, str("%s/", safe)) != strlen(path))
        return false;
    command = str("git-upload-pack '%s'", path);
    return true;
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
        execvp("git", fetch_args);
        return 1;
    }
    source_buf output = {0};
    const char *const *args = (const char *const *)(fetch_args + 1);
    int rc = json ? source_run_git_capture(NULL, args, false, &output)
                  : source_run_git(NULL, args, NULL, NULL, NULL, 0);
    source_buf_free(&output);
    if (rc < 0)
        rc = 1;
    if (json)
        printf("{\"outcome\":\"delegated\",\"exit_code\":%d}\n", rc);
    return rc;
}
enum tracking_mode { IGNORE_TRACKING, CHECK_TRACKING, READ_TRACKING };
static bool present(char *oid, enum tracking_mode mode) {
    source_oid id;
    if (mode != IGNORE_TRACKING) {
        char tip[65];
        if (source_refs_resolve_ref(repo.git_dir, repo.common_dir, alg, tracking, &id))
            return false;
        source_oid_to_hex(&id, tip);
        if (source_oid_is_zero(&id) || (mode == CHECK_TRACKING && !eq(tip, oid)))
            return false;
        strcpy(oid, tip);
    } else if (source_oid_from_hex(oid, strlen(oid), alg, &id))
        return false;
    source_odb odb;
    if (source_odb_open(&odb, repo.common_dir, alg))
        return false;
    source_obj_type type;
    bool found = !source_odb_read_header(&odb, &id, &type) && type == SOURCE_OBJ_COMMIT;
    source_odb_close(&odb);
    return found;
}
static bool fetched_oid(char *oid) {
    if (no_write)
        return present(oid, READ_TRACKING);
    uint8_t prefix[sizeof(query.branch) + 96];
    size_t len = source_oid_hexsz(alg);
    char *marker = str("\t\tbranch '%s' of ", query.branch);
    size_t size = len + strlen(marker);
    if (source_read_prefix(head, prefix, size) != (ssize_t)size ||
        memcmp(prefix + len, marker, size - len))
        return false;
    memcpy(oid, prefix, len);
    oid[len] = 0;
    return valid_oid(oid) && present(oid, IGNORE_TRACKING);
}
static int update(Result *r, const char *key) {
    if (!no_write) {
        if (!lock_head() || source_write_file_atomic(head, "", 0, 0666))
            return 1;
        close(head_fd);
        head_fd = -1;
    }
    r->outcome = broker(key, r->oid);
    if (r->outcome == ERROR)
        return 1;
    if (r->outcome == DELEGATE)
        return 0;
    if (present(r->oid, CHECK_TRACKING))
        return 0;
    if (!lock_head())
        return 1;
    r->outcome = FETCHED;
    int rc = source_run_git(NULL, (const char *const *)(fetch_args + 1), NULL, NULL, NULL, 0);
    if (rc)
        return rc < 0 ? 1 : rc;
    return fetched_oid(r->oid) ? 0 : 1;
}
static Result previous(void) {
    Result r = {0};
    int fd = open(result_path, O_RDONLY | O_NOFOLLOW);
    if (fd >= 0) {
        if (read(fd, &r, sizeof(r)) != (ssize_t)sizeof(r) || r.oid[64] || r.outcome < ERROR ||
            r.outcome > DELEGATE)
            r = (Result){0};
        close(fd);
    }
    return r;
}
static int finish(Result r, bool shared) {
    if (r.outcome == DELEGATE)
        return delegate();
    int rc = r.status;
    enum tracking_mode mode = r.outcome == UNCHANGED ? CHECK_TRACKING : IGNORE_TRACKING;
    if (!rc && (!valid_oid(r.oid) || (shared && !present(r.oid, mode))))
        rc = 1;
    if (!rc && !no_write && (shared || r.outcome == UNCHANGED)) {
        if (host) {
            char *begin = url + (!strncmp(url, "ssh://", 6) ? 6 : 0);
            char *at = strrchr(begin, '@');
            if (at)
                memmove(begin, at + 1, strlen(at + 1) + 1);
        }
        size_t len = strlen(url);
        while (len && url[len - 1] == '/')
            url[--len] = 0;
        if (len >= 4 && eq(url + len - 4, ".git"))
            url[len - 4] = 0;
        char *data = str("%s\t\tbranch '%s' of %s\n", r.oid, query.branch, url);
        if (!lock_head() || source_write_file_atomic(head, data, strlen(data), 0666))
            rc = 1;
    }
    if (lock_fd >= 0)
        close(lock_fd);
    if (rc && !json)
        fputs("src fetch failed\n", stderr);
    if (json)
        printf("{\"outcome\":\"%s\",\"shared\":%s,\"exit_status\":%d,\"elapsed_ns\":%llu,\"oid\":\"%s\"}\n",
               rc                       ? "error"
               : r.outcome == UNCHANGED ? "unchanged"
                                        : "fetched",
               shared ? "true" : "false", rc, (unsigned long long)(now() - start), rc ? "" : r.oid);
    return rc;
}
typedef struct {
    char seal[65], auth[65], address[SOURCE_PATH_MAX], paths[16384];
    uint8_t sha256, scoped;
} Snapshot;
static Snapshot snapshot;
static size_t used;
static bool cacheable = true;
static char *worktree_config;

static void remember(const char *path) {
    if (!cacheable || !path || eq(path, "/dev/null"))
        return;
    if (*path != '/') {
        cacheable = false;
        return;
    }
    for (size_t i = 0; i < used; i += strlen(snapshot.paths + i) + 1)
        if (eq(path, snapshot.paths + i))
            return;
    size_t n = strlen(path) + 1;
    if (n >= sizeof(snapshot.paths) - used) {
        cacheable = false;
        return;
    }
    memcpy(snapshot.paths + used, path, n);
    used += n;
}
static void dependency(const char *origin, const char *key, const char *value) {
    const char *file = NULL;
    if (!strncmp(origin, "file:", 5)) {
        file = origin + 5;
        if (*file != '/')
            file = str("%s/%s", repo.top_level, file);
        remember(file);
    } else if (!eq(origin, "command line:"))
        cacheable = false;
    if (!strncmp(key, "includeif.", 10)) {
        if (strncasecmp(key + 10, "gitdir:", 7) && strncasecmp(key + 10, "gitdir/i:", 9))
            cacheable = false;
        snapshot.scoped = 1;
    } else if (!eq(key, "include.path"))
        return;
    if (*value == '/')
        remember(value);
    else if (!strncmp(value, "~/", 2) && getenv("HOME"))
        remember(str("%s/%s", getenv("HOME"), value + 2));
    else if (file && *value && *value != '~' && *value != '%')
        remember(str("%.*s/%s", (int)(strrchr(file, '/') - file), file, value));
    else
        cacheable = false;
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
static bool stamp(source_hash_ctx *ctx, const char *path) {
    struct stat st;
    if (stat(path, &st)) {
        if (errno != ENOENT)
            return false;
        hash_text(ctx, "-");
        return true;
    }
#ifdef __APPLE__
    struct timespec m = st.st_mtimespec, c = st.st_ctimespec;
#else
    struct timespec m = st.st_mtim, c = st.st_ctim;
#endif
    uint64_t fields[] = {(uint64_t)st.st_dev, (uint64_t)st.st_ino, (uint64_t)st.st_size,
                         (uint64_t)m.tv_sec, (uint64_t)m.tv_nsec, (uint64_t)c.tv_sec, (uint64_t)c.tv_nsec};
    source_hash_update(ctx, fields, sizeof(fields));
    return true;
}
static bool seal(source_hash_ctx ctx, char *out) {
    if (!cacheable || snapshot.paths[sizeof(snapshot.paths) - 1])
        return false;
    if (snapshot.scoped)
        hash_text(&ctx, repo.git_dir);
    if (!stamp(&ctx, worktree_config))
        return false;
    source_hash_update(&ctx, (const uint8_t *)&snapshot + sizeof(snapshot.seal),
                      sizeof(snapshot) - sizeof(snapshot.seal));
    for (const char *p = snapshot.paths; *p; p += strlen(p) + 1)
        if (!stamp(&ctx, p))
            return false;
    return hash_end(&ctx, out);
}
static bool configure(source_buf *config, source_hash_ctx ctx) {
    char *prefix = str("remote.%s.", remote);
    size_t len = strlen(prefix);
    char *expected = str("refs/heads/*:refs/remotes/%s/*", remote);
    const char *policy = NULL, *ssh_policy = NULL, *tagopt = NULL;
    bool custom_ssh = false, mapped = false, recurse = false, submodules = false;
    const char *format = "sha1";
    for (size_t pos = 0; pos < config->len;) {
        const char *origin;
        char *value;
        char *key = source_config_next(config, &pos, &origin, &value, &ctx);
        if (!key)
            return false;
        if (!value)
            value = "true";
        dependency(origin, key, value);
        if (!strncmp(key, prefix, len)) {
            const char *name = key + len;
            if (eq(name, "url")) {
                if (url)
                    return false;
                url = value;
            } else if (eq(name, "fetch")) {
                if (!eq(value + (*value == '+'), expected))
                    return false;
                mapped = true;
            } else if (eq(name, "tagopt"))
                tagopt = value;
            else if (eq(name, "insteadof") || eq(name, "uploadpack"))
                return false;
        } else if (!strncmp(key, "url.", 4) && eq(strrchr(key, '.'), ".insteadof"))
            return false;
        else if (eq(key, "fetch.recursesubmodules"))
            recurse = source_parse_git_bool(value, false) != 0;
        else if (eq(key, "submodule.recurse"))
            submodules = source_parse_git_bool(value, false) != 0;
        else if (eq(key, "protocol.ssh.allow"))
            ssh_policy = value;
        else if (eq(key, "protocol.allow"))
            policy = value;
        else if (eq(key, "core.sshcommand") || eq(key, "ssh.variant"))
            custom_ssh = true;
        else if (eq(key, "extensions.objectformat"))
            format = value;
        else if (eq(key, "extensions.refstorage") && !eq(value, "files"))
            return false;
    }
    if (!url || !mapped || recurse || submodules || (!no_tags && eq(tagopt, "--tags")) ||
        (!eq(format, "sha1") && !eq(format, "sha256")))
        return false;
    alg = eq(format, "sha256") ? SOURCE_HASH_SHA256 : SOURCE_HASH_SHA1;
    url = str("%s", url);
    return transport(ssh_policy ? ssh_policy : policy, custom_ssh) && hash_end(&ctx, snapshot.auth);
}
static bool cached(const char *path, source_hash_ctx ctx) {
    char check[65];
    if (source_read_prefix(path, (uint8_t *)&snapshot, sizeof(snapshot)) != (ssize_t)sizeof(snapshot) ||
        snapshot.address[sizeof(snapshot.address) - 1] || snapshot.auth[64] ||
        !seal(ctx, check) || memcmp(snapshot.seal, check, sizeof(check)))
        return false;
    alg = snapshot.sha256 ? SOURCE_HASH_SHA256 : SOURCE_HASH_SHA1;
    url = snapshot.address;
    return transport(NULL, false);
}
static bool load_config(const char *shared, const char *local, source_hash_ctx ctx, source_hash_ctx env) {
    snapshot = (Snapshot){0};
    if (!source_config_list(&config_output))
        return false;
    source_oid first, last;
    if (source_hash_buffer(SOURCE_HASH_SHA256, config_output.data, config_output.len, &first) ||
        !configure(&config_output, env))
        return false;
    if (!cacheable || strlen(url) >= sizeof(snapshot.address))
        return true;
    const char *home = getenv("HOME");
    char xdg[SOURCE_PATH_MAX];
    if (home)
        remember(str("%s/.gitconfig", home));
    if (source_xdg_git_path("config", xdg, sizeof(xdg)))
        remember(xdg);
    remember(getenv("GIT_CONFIG_GLOBAL"));
    remember(getenv("GIT_CONFIG_SYSTEM"));
    remember("/etc/gitconfig");
    remember(str("%s/config", repo.common_dir));
    strcpy(snapshot.address, url);
    snapshot.sha256 = alg == SOURCE_HASH_SHA256;
    char check[65];
    if (!seal(ctx, snapshot.seal))
        return true;
    if (!source_config_list(&config_output) ||
        source_hash_buffer(SOURCE_HASH_SHA256, config_output.data, config_output.len, &last) ||
        !source_oid_eq(&first, &last) || !seal(ctx, check) || !eq(snapshot.seal, check))
        return false;
    source_write_file_atomic(snapshot.scoped ? local : shared, &snapshot, sizeof(snapshot), 0600);
    return true;
}
extern char **environ;
static bool shell_entry(const char *entry) {
    return !strncmp(entry, "PWD=", 4) || !strncmp(entry, "OLDPWD=", 7) || !strncmp(entry, "_=", 2);
}
static bool auth_context(void) {
    source_hash_ctx env;
    source_hash_init(&env, SOURCE_HASH_SHA256, false);
    for (char **e = environ; *e; e++)
        if (!shell_entry(*e))
            hash_text(&env, *e);
    const char *home = getenv("HOME");
    if (home && (!stamp(&env, str("%s/.ssh/config", home)) ||
                 !stamp(&env, str("%s/.ssh/known_hosts", home))))
        return false;
    const char *agent = getenv("SSH_AUTH_SOCK");
    if (agent && !stamp(&env, agent))
        return false;
    source_hash_ctx ctx = env;
    const char *pwd = getenv("PWD");
    hash_text(&ctx, pwd ? pwd : "");
    hash_text(&ctx, repo.common_dir);
    hash_text(&ctx, remote);
    hash_text(&ctx, no_tags ? "no-tags" : "tags");
    char *dir = runtime_dir();
    if (!dir)
        return false;
    worktree_config = str("%s/config.worktree", repo.git_dir);
    struct stat st;
    bool separate = !stat(worktree_config, &st) || errno != ENOENT ||
                    (!eq(repo.git_dir, repo.common_dir) && eq(pwd, repo.top_level));
    char id[65], tree[65];
    digest(id, str("%s/%s/%d", repo.common_dir, remote, no_tags));
    digest(tree, repo.git_dir);
    char *local = str("%s/%s.%s.cfg", dir, id, tree);
    char *shared = separate ? local : str("%s/%s.cfg", dir, id);
    if (!cached(shared, ctx) && (separate || !cached(local, ctx))) {
        int guard = open(str("%s.lock", shared), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (guard < 0)
            return false;
        if (flock(guard, LOCK_EX)) {
            close(guard);
            return false;
        }
        bool ok = cached(shared, ctx) || (!separate && cached(local, ctx)) ||
                  load_config(shared, local, ctx, env);
        close(guard);
        source_buf_free(&config_output);
        if (!ok)
            return false;
    }
    return true;
}
static int coordinate(const char *common) {
    char key[65], request[65];
    if (!auth_context())
        return delegate();
    source_odb odb;
    int rc = source_odb_open(&odb, common, alg);
    if (rc == SOURCE_ERR_UNSUPPORTED)
        return delegate();
    if (rc)
        return finish((Result){.status = 1}, false);
    source_odb_close(&odb);
    digest(key, str("%s\n%s\n%s\n%s\n%s", common, remote, url, source_hash_name(alg), snapshot.auth));
    digest(request, str("%s:%d:%d:%d:%s", key, query.short_name, no_tags, no_write, query.branch));
    char *dir = str("%s/source/fetch", common);
    if (source_mkdir_p(dir, 0700))
        return finish((Result){.status = 1}, false);
    result_path = str("%s/%s.result", dir, request);
    lock_fd = open(str("%s/%s.lock", dir, request), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock_fd < 0)
        return finish((Result){.status = 1}, false);
    Result before = previous();
    if (flock(lock_fd, LOCK_EX | LOCK_NB)) {
        if (errno != EWOULDBLOCK || flock(lock_fd, LOCK_SH))
            return finish((Result){.status = 1}, false);
        Result shared = previous();
        if (shared.generation > before.generation && shared.finished >= start)
            return finish(shared, true);
        if (flock(lock_fd, LOCK_UN) || flock(lock_fd, LOCK_EX))
            return finish((Result){.status = 1}, false);
    }
    Result current = previous();
    if (current.generation > before.generation && current.finished >= start)
        return finish(current, true);
    Result r = {.generation = current.generation + 1, .started = start};
    r.status = update(&r, key);
    r.finished = now();
    if (source_write_file_atomic(result_path, &r, sizeof(r), 0600))
        return finish((Result){.status = 1}, false);
    return finish(r, false);
}
static int run(int argc, char **argv) {
    start = now();
    if (eq(argv[1], "switch"))
        return source_cmd_switch(argc - 1, argv + 1);
    if (!eq(argv[1], "fetch"))
        return 129;
    fetch_args = argv;
    fetch_args[0] = "git";
    int out = 2, count = 0;
    char *ref = NULL;
    bool unsupported = false, end = false;
    for (int i = 2; i < argc; i++) {
        char *a = argv[i];
        if (!end && eq(a, "--json")) {
            json = true;
            continue;
        }
        if (!end && !strncmp(a, "--json=", 7))
            return 129;
        fetch_args[out++] = a;
        if (*a == '-' && !end) {
            if (eq(a, "--no-write-fetch-head"))
                no_write = true;
            else if (eq(a, "--no-tags"))
                no_tags = true;
            else if (!eq(a, "-q") && !eq(a, "--quiet"))
                unsupported = true;
            if (eq(a, "--"))
                end = true;
        } else if (count++ == 0)
            remote = a;
        else
            ref = a;
    }
    fetch_args[out] = NULL;
    if (source_repo_env() || source_repo_discover(NULL, &repo))
        return delegate();
    head = str("%s/FETCH_HEAD", repo.git_dir);
    if (getenv("GIT_CONFIG") || unsupported || count != 2 || strpbrk(remote, "/:@ \t\n"))
        return delegate();
    query.short_name = strncmp(ref, "refs/heads/", 11) != 0;
    if (!query.short_name)
        ref += 11;
    else if (!strncmp(ref, "refs/", 5) || eq(ref, "tag") ||
             !source_oid_from_hex(ref, strlen(ref), SOURCE_HASH_SHA1, NULL) ||
             !source_oid_from_hex(ref, strlen(ref), SOURCE_HASH_SHA256, NULL))
        return delegate();
    if (*ref == '+' || strlen(ref) >= sizeof(query.branch) || strstr(ref, "./") ||
        !source_refs_is_valid_branch_name(ref) || !source_refs_is_valid_branch_name(remote) ||
        getenv("GIT_OBJECT_DIRECTORY"))
        return delegate();
    strcpy(query.branch, ref);
    tracking = str("refs/remotes/%s/%s", remote, ref);
    if (source_read_symref_joined(repo.common_dir, tracking, NULL, 0))
        return delegate();
    signal(SIGPIPE, SIG_IGN);
    return coordinate(repo.common_dir);
}

int source_fetch_main(int argc, char **argv) {
    lock_fd = head_fd = stream = -1;
    arena.default_block_size = 4096;
    int status = run(argc, argv);
    if (head_fd >= 0)
        close(head_fd);
    source_arena_free(&arena);
    return status;
}
