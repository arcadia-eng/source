#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#include "net.h"
#include "util.h"

#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

struct source_net_conn {
    int fd;
    pid_t child;
    void *tls;
    double until;
    short want;
    bool reused, finished, approved;
    const char *service;
    source_buf credentials;
    char *auth;
    source_net_url url;
    char redirected[SOURCE_PATH_MAX];
};

#define NAME_CHARS "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_."

static bool copy_part(char *out, size_t cap, const char *start, const char *end, const char *allowed) {
    size_t n = (size_t)(end - start);
    if (!n || n >= cap || *start == '-') return false;
    memcpy(out, start, n);
    out[n] = 0;
    return !allowed || !out[strspn(out, allowed)];
}

static bool safe_path(const char *path) {
    return *path && *path != '-' && !path[strspn(path, NAME_CHARS "/")];
}

int source_net_parse_url(const char *url, source_net_url *u) {
    if (!url || !u || !*url || *url == '-') return SOURCE_ERR_FORMAT;
    const char *end = url;
    for (; *end; end++) {
        if ((unsigned char)*end <= 32 || *end == 127 || *end == '?' || *end == '#') return SOURCE_ERR_FORMAT;
    }
    if (end - url >= SOURCE_PATH_MAX) return SOURCE_ERR_FORMAT;
    *u = (source_net_url){.url = url};
    const char *p = strstr(url, "://");
    bool scp = !p && url[strcspn(url, ":/")] == ':';
    if (scp || source_str_prefix_ci(url, "ssh://")) u->scheme = SOURCE_NET_SSH;
    else if (source_str_prefix_ci(url, "https://")) u->scheme = SOURCE_NET_HTTPS;
    else if (source_str_prefix_ci(url, "http://")) u->scheme = SOURCE_NET_HTTP;
    else {
        if (p && !source_str_prefix_ci(url, "file:///")) return SOURCE_ERR_FORMAT;
        u->scheme = SOURCE_NET_LOCAL;
        u->path = p ? p + 3 : url;
        return SOURCE_OK;
    }
    p = scp ? url : p + 3;
    u->authority = p;
    const char *path = strchr(p, scp ? ':' : '/');
    if (!path) path = end;
    const char *at = memchr(p, '@', (size_t)(path - p));
    if (at) {
        if (u->scheme != SOURCE_NET_SSH || !copy_part(u->user, sizeof u->user, p, at, NAME_CHARS))
            return SOURCE_ERR_FORMAT;
        p = at + 1;
    }
    const char *port;
    if (*p == '[') {
        struct in6_addr ip;
        port = strchr(++p, ']');
        if (!port || port >= path || !copy_part(u->host, sizeof u->host, p, port, NULL) ||
            inet_pton(AF_INET6, u->host, &ip) != 1) return SOURCE_ERR_FORMAT;
        ++port;
    } else {
        port = p + strcspn(p, ":/");
        if (!copy_part(u->host, sizeof u->host, p, port, NAME_CHARS)) return SOURCE_ERR_FORMAT;
    }
    if (port == path) strcpy(u->port, u->scheme == SOURCE_NET_HTTP ? "80" : u->scheme == SOURCE_NET_HTTPS ? "443" : "");
    else {
        if (*port != ':' || !copy_part(u->port, sizeof u->port, port + 1, path, "0123456789")) return SOURCE_ERR_FORMAT;
        unsigned long num = strtoul(u->port, NULL, 10);
        if (!num || num > 65535) return SOURCE_ERR_FORMAT;
        snprintf(u->port, sizeof u->port, "%lu", num);
    }
    path += scp;
    if (u->scheme == SOURCE_NET_SSH && !safe_path(path)) return SOURCE_ERR_FORMAT;
    u->path = path;
    return SOURCE_OK;
}

static double deadline(int ms) {
    return ms < 0 ? 0 : ms == 0 ? -1 : source_now_ms() + ms;
}

static int ready(int fd, short events, double until) {
    struct pollfd p = {.fd = fd, .events = events};
    for (;;) {
        double left = until - source_now_ms();
        int rc = until != 0 && left <= 0 ? 0 : poll(&p, 1, until == 0 ? -1 : (int)left);
        if (rc > 0) return 0;
        if (!rc) errno = ETIMEDOUT;
        if (errno != EINTR) return -1;
    }
}

static int configure(int fd, bool nonblock) {
    return fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || (nonblock && fcntl(fd, F_SETFL, O_NONBLOCK) < 0);
}

static bool channel(int pair[2]) {
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return false;
    if (!configure(pair[0], true) && !configure(pair[1], false)) return true;
    close(pair[0]);
    close(pair[1]);
    return false;
}

struct lookup {
    char host[256], port[16];
    struct addrinfo *addresses;
    int notify;
    atomic_bool released;
};

static void release_lookup(struct lookup *job) {
    if (atomic_exchange(&job->released, true)) {
        if (job->addresses) freeaddrinfo(job->addresses);
        free(job);
    }
}

static void *resolve(void *arg) {
    struct lookup *job = arg;
    struct addrinfo hints = {.ai_socktype = SOCK_STREAM, .ai_flags = AI_NUMERICSERV};
    if (getaddrinfo(job->host, job->port, &hints, &job->addresses)) job->addresses = NULL;
    int fd = job->notify;
    release_lookup(job);
    close(fd);
    return NULL;
}

static int dial(const source_net_url *u, double until) {
    int pair[2];
    if (!channel(pair)) return -1;
    struct lookup *job = calloc(1, sizeof *job);
    pthread_t tid;
    if (job) {
        strcpy(job->host, u->host);
        strcpy(job->port, u->port);
        job->notify = pair[1];
    }
    if (!job || pthread_create(&tid, NULL, resolve, job)) {
        close(pair[0]);
        close(pair[1]);
        free(job);
        return -1;
    }
    pthread_detach(tid);
    int rc = ready(pair[0], POLLIN, until);
    close(pair[0]);
    int fd = -1;
    if (!rc && atomic_load(&job->released)) {
        for (struct addrinfo *a = job->addresses; a; a = a->ai_next) {
            fd = socket(a->ai_family, SOCK_STREAM, 0);
            if (fd < 0) continue;
            int error = 0, one = 1;
            socklen_t len = sizeof error;
            if (!configure(fd, true) && !setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) &&
                (!connect(fd, a->ai_addr, a->ai_addrlen) || (errno == EINPROGRESS && !ready(fd, POLLOUT, until) &&
                 !getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) && !error))) break;
            close(fd);
            fd = -1;
            if (until != 0 && source_now_ms() >= until) break;
        }
    }
    release_lookup(job);
    return fd;
}

#ifdef __APPLE__
typedef int (*read_fn)(const void *, void *, size_t *);
typedef int (*write_fn)(const void *, const void *, size_t *);
#define TLS_FUNCS(X) \
    X(void *, SSLCreateContext, (const void *, int, int)) \
    X(int, SSLSetIOFuncs, (void *, read_fn, write_fn)) \
    X(int, SSLSetConnection, (void *, const void *)) \
    X(int, SSLSetPeerDomainName, (void *, const char *, size_t)) \
    X(int, SSLSetProtocolVersionMin, (void *, int)) \
    X(int, SSLHandshake, (void *)) \
    X(int, SSLRead, (void *, void *, size_t, size_t *)) \
    X(int, SSLWrite, (void *, const void *, size_t, size_t *)) \
    X(int, SSLClose, (void *)) \
    X(void, CFRelease, (const void *))
#else
#define TLS_FUNCS(X) \
    X(const void *, TLS_client_method, (void)) \
    X(void *, SSL_CTX_new, (const void *)) \
    X(int, SSL_CTX_set_default_verify_paths, (void *)) \
    X(void, SSL_CTX_set_verify, (void *, int, int (*)(int, void *))) \
    X(void *, SSL_new, (void *)) \
    X(int, SSL_set_fd, (void *, int)) \
    X(long, SSL_ctrl, (void *, int, long, void *)) \
    X(int, SSL_set1_host, (void *, const char *)) \
    X(void *, SSL_get0_param, (void *)) \
    X(int, X509_VERIFY_PARAM_set1_ip_asc, (void *, const char *)) \
    X(int, SSL_connect, (void *)) \
    X(int, SSL_read, (void *, void *, int)) \
    X(int, SSL_write, (void *, const void *, int)) \
    X(int, SSL_get_error, (const void *, int)) \
    X(int, SSL_shutdown, (void *)) \
    X(void, SSL_free, (void *)) \
    X(void, SSL_CTX_free, (void *)) \
    X(void, ERR_clear_error, (void))
#endif

struct tls_api {
#define DECLARE(result, name, args) result (*name) args;
    TLS_FUNCS(DECLARE)
};

static _Atomic(struct tls_api *) api;

static struct tls_api *load_tls(void) {
    struct tls_api *a = api;
    if (a) return a;
    int flags = RTLD_LAZY | RTLD_LOCAL;
#ifdef __APPLE__
    void *lib = dlopen("/System/Library/Frameworks/Security.framework/Security", flags);
#else
    void *lib = dlopen("libssl.so.3", flags);
#endif
    a = malloc(sizeof *a);
    if (a && lib) {
#define SYMBOL(result, name, args) #name "\0"
#define OFFSET(result, name, args) offsetof(struct tls_api, name),
        static const char names[] = TLS_FUNCS(SYMBOL);
        static const unsigned char offsets[] = {TLS_FUNCS(OFFSET)};
        const char *name = names;
        void *symbol;
        for (size_t i = 0; i < sizeof offsets; ++i) {
            symbol = dlsym(lib, name);
            if (!symbol) goto fail;
            memcpy((char *)a + offsets[i], &symbol, sizeof symbol);
            name += strlen(name) + 1;
        }
        struct tls_api *empty = NULL;
        if (atomic_compare_exchange_strong(&api, &empty, a)) return a;
    }
fail:
    free(a);
    if (lib) dlclose(lib);
    return api;
}

#ifdef __APPLE__
enum { tls_would_block = -9803, tls_closed = -9805, tls_abort = -9806, tls_12 = 8 };

static int tls_read(const void *ref, void *buf, size_t *len) {
    source_net_conn *c = (source_net_conn *)ref;
    c->want = POLLIN;
    ssize_t n = recv(c->fd, buf, *len, 0);
    size_t requested = *len;
    *len = n < 0 ? 0 : (size_t)n;
    if (!n || (n < 0 && errno != EAGAIN && errno != EINTR)) return tls_abort;
    return *len == requested ? 0 : tls_would_block;
}

static int tls_write(const void *ref, const void *buf, size_t *len);
#endif

static int start_tls(source_net_conn *c, const char *host) {
    struct tls_api *a = load_tls();
    if (!a) return -1;
#ifdef __APPLE__
    void *s = c->tls = a->SSLCreateContext(NULL, 1, 0);
    if (!s || a->SSLSetIOFuncs(s, tls_read, tls_write) || a->SSLSetConnection(s, c) ||
        a->SSLSetPeerDomainName(s, host, strlen(host)) || a->SSLSetProtocolVersionMin(s, tls_12)) return -1;
#else
    void *ctx = a->SSL_CTX_new(a->TLS_client_method());
    if (!ctx) return -1;
    a->SSL_CTX_set_verify(ctx, 1, NULL);
    if (a->SSL_CTX_set_default_verify_paths(ctx) == 1) c->tls = a->SSL_new(ctx);
    a->SSL_CTX_free(ctx);
    void *s = c->tls;
    struct in6_addr ip;
    if (!s || a->SSL_set_fd(s, c->fd) != 1 || a->SSL_ctrl(s, 123, 0x0303, NULL) != 1) return -1;
    if (inet_pton(AF_INET, host, &ip) || inet_pton(AF_INET6, host, &ip)) {
        if (!a->X509_VERIFY_PARAM_set1_ip_asc(a->SSL_get0_param(s), host)) return -1;
    } else if (a->SSL_ctrl(s, 55, 0, (void *)host) != 1 || a->SSL_set1_host(s, host) != 1) return -1;
#endif
    return 0;
}

enum operation { HANDSHAKE, READ_DATA, SHUTDOWN, WRITE_DATA, WRITE_RAW };

static ssize_t transfer(source_net_conn *c, enum operation op, void *buf, size_t len) {
    void *s = op == WRITE_RAW ? NULL : c->tls;
    struct tls_api *a = api;
    bool write_data = op >= WRITE_DATA;
    for (;;) {
        if (op != SHUTDOWN && op != WRITE_RAW && c->until > 0 && source_now_ms() > c->until) {
            errno = ETIMEDOUT;
            return -1;
        }
        c->want = write_data ? POLLOUT : POLLIN;
        if (!s) {
            ssize_t n = write_data ? send(c->fd, buf, len, MSG_NOSIGNAL) : recv(c->fd, buf, len, 0);
            if (n >= 0 || (errno != EAGAIN && errno != EINTR)) return n;
        } else {
#ifdef __APPLE__
            size_t n = 0;
            errno = 0;
            int rc = op == HANDSHAKE ? a->SSLHandshake(s) : op == SHUTDOWN ? a->SSLClose(s) :
                write_data ? a->SSLWrite(s, buf, len, &n) : a->SSLRead(s, buf, len, &n);
            if (n || !rc || (op == READ_DATA && rc == tls_closed)) return (ssize_t)n;
            if (rc != tls_would_block) {
                if (errno != ETIMEDOUT) errno = rc == tls_abort || rc == tls_closed ? ECONNRESET : EIO;
                return -1;
            }
#else
            sigset_t mask, old;
            sigemptyset(&mask);
            sigaddset(&mask, SIGPIPE);
            pthread_sigmask(SIG_BLOCK, &mask, &old);
            a->ERR_clear_error();
            int count = len > INT_MAX ? INT_MAX : (int)len;
            int rc = op == HANDSHAKE ? a->SSL_connect(s) : op == SHUTDOWN ? a->SSL_shutdown(s) :
                write_data ? a->SSL_write(s, buf, count) : a->SSL_read(s, buf, count);
            int error = rc > 0 ? 0 : a->SSL_get_error(s, rc);
            if (!sigismember(&old, SIGPIPE)) sigtimedwait(&mask, NULL, &(struct timespec){0});
            pthread_sigmask(SIG_SETMASK, &old, NULL);
            if (!error) return rc;
            if (op == READ_DATA && error == 6) return 0;
            if (error != 2 && error != 3) {
                errno = ECONNRESET;
                return -1;
            }
            c->want = error == 2 ? POLLIN : POLLOUT;
#endif
        }
        if (op == SHUTDOWN || ready(c->fd, c->want, c->until)) return -1;
    }
}

static void disconnect(source_net_conn *c) {
    int saved = errno;
    if (c->tls) {
        struct tls_api *a = api;
        double until = c->until;
        c->until = 1;
        transfer(c, SHUTDOWN, NULL, 0);
        c->until = until;
#ifdef __APPLE__
        a->CFRelease(c->tls);
#else
        a->SSL_free(c->tls);
#endif
        c->tls = NULL;
    }
    if (c->fd >= 0) close(c->fd);
    c->fd = -1;
    c->reused = false;
    errno = saved;
}

static int open_http(source_net_conn *c, const source_net_url *u) {
    c->fd = dial(u, c->until);
    if (c->fd < 0 || (u->scheme == SOURCE_NET_HTTPS &&
        (start_tls(c, u->host) || transfer(c, HANDSHAKE, NULL, 0) < 0))) return SOURCE_ERR_IO;
    return SOURCE_OK;
}

static const char receive_pack[] = "git-receive-pack";

static int spawn_stream(source_net_conn *c, const char *control) {
    const source_net_url *u = &c->url;
    int pair[2];
    if (!channel(pair)) return SOURCE_ERR_IO;
    if (u->receive_pack) {
        int size = 131072;
        setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof size);
        setsockopt(pair[1], SOL_SOCKET, SO_RCVBUF, &size, sizeof size);
    }
    c->child = fork();
    if (!c->child) {
        close(pair[0]);
        if (setpgid(0, 0) || dup2(pair[1], STDIN_FILENO) < 0 || dup2(pair[1], STDOUT_FILENO) < 0 ||
            (u->receive_pack ? unsetenv("GIT_PROTOCOL") : setenv("GIT_PROTOCOL", "version=2", 1))) _exit(127);
        if (pair[1] > STDOUT_FILENO) close(pair[1]);
        if (u->scheme == SOURCE_NET_LOCAL) {
            execl(u->receive_pack ? "/usr/bin/git-receive-pack" : "/usr/bin/git-upload-pack",
                  c->service, u->path, (char *)NULL);
            _exit(127);
        }
        char *args[18] = {"ssh", "-T", "-oBatchMode=yes", "-oClearAllForwardings=yes", "-oControlMaster=auto",
                          "-oControlPersist=120", "-S", (char *)(control && *control ? control : "none")};
        int i = 8;
        if (!u->receive_pack) args[i++] = "-oSendEnv=GIT_PROTOCOL";
        if (*u->user) {
            args[i++] = "-l";
            args[i++] = (char *)u->user;
        }
        if (*u->port) {
            args[i++] = "-p";
            args[i++] = (char *)u->port;
        }
        args[i++] = "--";
        args[i++] = (char *)u->host;
        args[i++] = (char *)c->service;
        args[i] = (char *)u->path;
        execvp("ssh", args);
        _exit(127);
    }
    close(pair[1]);
    if (c->child <= 0) {
        close(pair[0]);
        return SOURCE_ERR_IO;
    }
    setpgid(c->child, c->child);
    c->fd = pair[0];
    return SOURCE_OK;
}

int source_net_connect(source_net_conn **out, const source_net_url *u, const char *control, int timeout_ms) {
    *out = NULL;
    if (control && (strlen(control) >= SOURCE_PATH_MAX || strpbrk(control, "\r\n"))) return SOURCE_ERR_FORMAT;
    if (u->scheme == SOURCE_NET_SSH && !safe_path(u->path)) return SOURCE_ERR_FORMAT;
    source_net_conn *c = calloc(1, sizeof *c);
    if (!c) return SOURCE_ERR_NOMEM;
    c->fd = -1;
    c->url = *u;
    c->service = u->receive_pack ? receive_pack : "git-upload-pack";
    c->until = deadline(timeout_ms);
    int rc = u->scheme <= SOURCE_NET_HTTPS ? open_http(c, u) : spawn_stream(c, control);
    if (rc) source_net_close(c);
    else *out = c;
    return rc;
}

void source_net_close(source_net_conn *c) {
    if (!c) return;
    disconnect(c);
    if (c->child > 0) {
        if (!c->finished) kill(-c->child, SIGKILL);
        while (waitpid(c->child, NULL, 0) < 0 && errno == EINTR) {}
    }
    source_buf_free(&c->credentials);
    free(c->auth);
    free(c);
}

void source_net_finish(source_net_conn *c) {
    if (c && c->child > 0) {
        char byte;
        shutdown(c->fd, SHUT_WR);
        c->finished = transfer(c, READ_DATA, &byte, 1) == 0;
    }
    source_net_close(c);
}

static int send_all(source_net_conn *c, const void *buf, size_t len, enum operation op) {
    while (len) {
        ssize_t n = transfer(c, op, (void *)buf, len);
        if (n <= 0) return SOURCE_ERR_IO;
        buf = (const char *)buf + n;
        len -= (size_t)n;
    }
    return SOURCE_OK;
}

#ifdef __APPLE__
static int tls_write(const void *ref, const void *buf, size_t *len) {
    if (!send_all((source_net_conn *)ref, buf, *len, WRITE_RAW)) return 0;
    *len = 0;
    return tls_abort;
}
#endif

int source_net_stream_write(source_net_conn *c, const void *buf, size_t len, int timeout_ms) {
    c->until = deadline(timeout_ms);
    return send_all(c, buf, len, WRITE_DATA);
}

ssize_t source_net_stream_read(source_net_conn *c, void *buf, size_t cap, int timeout_ms) {
    c->until = deadline(timeout_ms);
    return transfer(c, READ_DATA, buf, cap);
}

typedef int (*sink_fn)(void *, const uint8_t *, size_t);

static const char discovery[] = "/info/refs?service=";

static int send_request(source_net_conn *c, const source_buf *request, bool expect) {
    const source_net_url *u = &c->url;
    source_buf b = {0};
    int rc = SOURCE_ERR_NOMEM;
    bool inline_body = request && !expect && request->len <= 16384;
    if (!source_buf_appendf(&b, "%s %.*s%s%s HTTP/1.1\r\nHost: %.*s\r\nUser-Agent: git/source\r\n"
                            "%sConnection: keep-alive\r\n%s",
                            request ? "POST" : "GET", (int)source_path_trim_len(u->path), u->path,
                            request ? "/" : discovery, c->service,
                            (int)(u->path - u->authority), u->authority,
                            c->service == receive_pack ? "" : "Git-Protocol: version=2\r\n", c->auth ? c->auth : "") &&
        (!request || !source_buf_appendf(&b, "Content-Type: application/x-%s-request\r\nContent-Length: %zu\r\n",
                                         c->service, request->len)) &&
        !source_buf_append_str(&b, expect ? "Expect: 100-continue\r\n\r\n" : "\r\n") &&
        (!inline_body || !source_buf_append(&b, request->data, request->len))) {
        rc = send_all(c, b.data, b.len, WRITE_DATA);
        if (!rc && request && !expect && !inline_body) rc = send_all(c, request->data, request->len, WRITE_DATA);
    }
    source_buf_free(&b);
    return rc;
}

struct response {
    size_t pos, end;
    uint64_t length;
    bool close, started;
    enum { TO_EOF, SIZED, CHUNKED } body;
    char location[SOURCE_PATH_MAX];
    char data[16384];
};

static int fill(source_net_conn *c, struct response *b) {
    if (b->pos) {
        b->end -= b->pos;
        memmove(b->data, b->data + b->pos, b->end);
        b->pos = 0;
    }
    if (b->end == sizeof b->data) return -1;
    ssize_t n = transfer(c, READ_DATA, b->data + b->end, sizeof b->data - b->end);
    if (n <= 0) {
        if (!n) errno = ECONNRESET;
        return (int)n;
    }
    b->started = true;
    b->end += (size_t)n;
    return 1;
}

static char *line(source_net_conn *c, struct response *b) {
    for (;;) {
        char *start = b->data + b->pos;
        char *lf = memchr(start, '\n', b->end - b->pos);
        if (lf) {
            if (lf == start || lf[-1] != '\r' || memchr(start, 0, (size_t)(lf - start))) return NULL;
            lf[-1] = 0;
            b->pos = (size_t)(lf + 1 - b->data);
            return start;
        }
        if (fill(c, b) <= 0) return NULL;
    }
}

static bool number(const char *s, int base, uint64_t *n) {
    char *end;
    if (*s == '-' || *s == '+') return false;
    errno = 0;
    *n = strtoull(s, &end, base);
    return !errno && end != s && (!*end || (base == 16 && *end == ';'));
}

static int read_headers(source_net_conn *c, struct response *b, const source_buf *pending) {
    for (;;) {
        char *s = line(c, b);
        if (!s || (strncmp(s, "HTTP/1.1 ", 9) && strncmp(s, "HTTP/1.0 ", 9)) ||
            strspn(s + 9, "0123456789") != 3 || (s[12] && s[12] != ' ')) return -1;
        int status = atoi(s + 9);
        if (status < 100 || status == 101) return -1;
        b->close = s[7] == '0';
        while ((s = line(c, b)) && *s) {
            char *value = strchr(s, ':');
            if (!value) return -1;
            *value++ = 0;
            value += strspn(value, " \t");
            source_trim_ws_end(value);
            if (status < 200) continue;
            switch (source_word_index_ci(s, "Content-Length\0Transfer-Encoding\0Connection\0Location\0")) {
            case 0:
                if (b->body || !number(value, 10, &b->length)) return -1;
                b->body = SIZED;
                break;
            case 1:
                if (b->body || strcasecmp(value, "chunked")) return -1;
                b->body = CHUNKED;
                break;
            case 2: {
                char *next;
                for (char *token = strtok_r(value, ", \t", &next); token; token = strtok_r(NULL, ", \t", &next))
                    if (!strcasecmp(token, "close")) b->close = true;
                break;
            }
            case 3:
                if (*b->location || strlen(value) >= sizeof b->location) return -1;
                strcpy(b->location, value);
                break;
            }
        }
        if (!s) return -1;
        if (status >= 200) return status;
        if (status == 100 && pending) {
            if (send_all(c, pending->data, pending->len, WRITE_DATA)) return -1;
            pending = NULL;
        }
    }
}

static int read_body(source_net_conn *c, struct response *b, sink_fn sink, void *ctx) {
    if (b->body == TO_EOF) {
        b->close = true;
        b->length = UINT64_MAX;
    }
    for (;;) {
        char *s;
        if (b->body == CHUNKED) {
            s = line(c, b);
            if (!s || !number(s, 16, &b->length)) return SOURCE_ERR_IO;
            if (!b->length) {
                do s = line(c, b); while (s && *s);
                return s ? SOURCE_OK : SOURCE_ERR_IO;
            }
        }
        while (b->length) {
            if (b->pos == b->end) {
                int rc = fill(c, b);
                if (rc <= 0) return !rc && b->body == TO_EOF ? SOURCE_OK : SOURCE_ERR_IO;
            }
            size_t n = b->end - b->pos;
            if (n > b->length) n = (size_t)b->length;
            if (sink) {
                int rc = sink(ctx, (uint8_t *)b->data + b->pos, n);
                if (rc) return rc;
            }
            b->pos += n;
            b->length -= n;
        }
        if (b->body != CHUNKED) return SOURCE_OK;
        s = line(c, b);
        if (!s || *s) return SOURCE_ERR_IO;
    }
}

static const char *credential_field(const char *data, const char *key) {
    size_t n = strlen(key);
    for (const char *p = data; p; ) {
        if (!strncmp(p, key, n)) return p + n;
        p = strchr(p, '\n');
        if (p) p++;
    }
    return NULL;
}

static bool authenticate(source_net_conn *c, struct response *b) {
    const char *args[] = {"credential", "fill", NULL};
    int n = snprintf(b->data, sizeof b->data, "url=%s\n\n", c->url.url);
    if ((size_t)n >= sizeof b->data) return false;
    source_buf *credentials = &c->credentials;
    if (source_run_git(NULL, args, credentials, NULL, b->data, (size_t)n) || !credentials->len) return false;
    const char *user = credential_field(credentials->data, "username=");
    const char *pass = credential_field(credentials->data, "password=");
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static const char prefix[] = "Authorization: Basic ";
    if (!user || !pass || credentials->len > (SIZE_MAX - sizeof prefix - 2) / 2) return false;
    c->auth = malloc(sizeof prefix + 2 * credentials->len + 2);
    if (!c->auth) return false;
    char *out = stpcpy(c->auth, prefix);
    const char *parts[] = {user, ":", pass};
    unsigned bits = 0, pending = 0;
    for (size_t i = 0; i < 3; i++) {
        for (const char *p = parts[i]; *p && *p != '\n'; p++) {
            bits = bits << 8 | (unsigned char)*p;
            pending += 8;
            while (pending >= 6) {
                pending -= 6;
                *out++ = alphabet[(bits >> pending) & 63];
            }
        }
    }
    if (pending) {
        *out++ = alphabet[(bits << (6 - pending)) & 63];
        if (pending == 2) *out++ = '=';
        *out++ = '=';
    }
    strcpy(out, "\r\n");
    return true;
}

static bool redirect(source_net_conn *c, char *location) {
    source_net_url *u = &c->url;
    char *suffix = strstr(location, discovery);
    if (!suffix || strcmp(suffix + sizeof discovery - 1, c->service)) return false;
    size_t prefix = 0;
    if (*location == '/') {
        const char *end = location[1] == '/' ? u->authority - 2 : u->path;
        prefix = (size_t)(end - u->url);
    }
    *suffix = 0;
    if (prefix + strlen(location) >= sizeof c->redirected) return false;
    memmove(c->redirected, u->url, prefix);
    strcpy(c->redirected + prefix, location);
    source_net_scheme scheme = u->scheme;
    if (source_net_parse_url(c->redirected, u) || u->scheme > SOURCE_NET_HTTPS || u->scheme < scheme) return false;
    free(c->auth);
    c->auth = NULL;
    source_buf_reset(&c->credentials);
    c->approved = false;
    return true;
}

int source_net_http(source_net_conn *c, const source_buf *request, sink_fn consume, void *context, int timeout_ms) {
    c->until = deadline(timeout_ms);
    unsigned hops = 0;
    for (;;) {
        if (c->fd < 0 && open_http(c, &c->url)) return SOURCE_ERR_IO;
        struct response b = {0};
        bool expect = c->reused && request && c->service == receive_pack;
        int code = send_request(c, request, expect) ? -1 : read_headers(c, &b, expect ? request : NULL);
        if (code < 0) {
            if (!c->reused || b.started || (errno != EPIPE && errno != ECONNRESET))
                return SOURCE_ERR_IO;
            disconnect(c);
            continue;
        }
        if (code == 301 || code == 302 || code == 307 || code == 308) {
            if (request || ++hops > 10 || !redirect(c, b.location)) return SOURCE_ERR_IO;
            disconnect(c);
            continue;
        }
        if (c->auth && (code == 401 || (!c->approved && code == 200))) {
            const char *args[] = {"credential", code == 401 ? "reject" : "approve", NULL};
            source_run_git(NULL, args, NULL, NULL, c->credentials.data, c->credentials.len);
            c->approved = true;
        }
        if (code == 401 && !c->auth) {
            disconnect(c);
            if (authenticate(c, &b)) continue;
        }
        if (code != 200 || read_body(c, &b, consume, context)) return SOURCE_ERR_IO;
        c->reused = true;
        if (b.close || b.end != b.pos) disconnect(c);
        return SOURCE_OK;
    }
}
