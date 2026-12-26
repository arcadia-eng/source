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
    source_net_url url;
    source_buf auth, extra;
    int fd;
    pid_t child;
    void *tls;
    short want;
    double until;
    bool reused;
};

static const char *default_port(source_net_scheme scheme) {
    return scheme == SOURCE_NET_HTTP ? "80" : scheme == SOURCE_NET_HTTPS ? "443" : "";
}

static bool copy_part(char *out, size_t cap, const char *start, const char *end) {
    size_t n = (size_t)(end - start);
    if (!n || n >= cap || *start == '-') return false;
    memcpy(out, start, n);
    out[n] = 0;
    return true;
}

#define NAME_CHARS "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_."

static bool safe_name(const char *s) {
    return !s[strspn(s, NAME_CHARS)];
}

static bool safe_path(const char *path) {
    return *path && *path != '-' && !path[strspn(path, NAME_CHARS "/")];
}

static bool unsafe(const char *s) {
    for (; *s; ++s) if ((unsigned char)*s <= 32 || *s == 127) return true;
    return false;
}

int source_net_parse_url(const char *url, source_net_url *u) {
    if (!url || !u || unsafe(url) || strpbrk(url, "?#")) return SOURCE_ERR_FORMAT;
    *u = (source_net_url){0};
    const char *end = url + strlen(url);
    if (!copy_part(u->base_url, sizeof u->base_url, url, end)) return SOURCE_ERR_FORMAT;
    const char *p = strstr(url, "://");
    bool scp = !p && url[strcspn(url, ":/")] == ':';
    if (scp || !strncasecmp(url, "ssh://", 6)) u->scheme = SOURCE_NET_SSH;
    else if (!strncasecmp(url, "https://", 8)) u->scheme = SOURCE_NET_HTTPS;
    else if (!strncasecmp(url, "http://", 7)) u->scheme = SOURCE_NET_HTTP;
    else {
        if (p && strncasecmp(url, "file:///", 8)) return SOURCE_ERR_FORMAT;
        u->scheme = SOURCE_NET_LOCAL;
        strcpy(u->path, p ? p + 3 : url);
        return SOURCE_OK;
    }
    p = scp ? url : p + 3;
    const char *path = strchr(p, scp ? ':' : '/');
    if (!path) path = end;
    const char *at = memchr(p, '@', (size_t)(path - p));
    if (at) {
        if (u->scheme != SOURCE_NET_SSH || !copy_part(u->user, sizeof u->user, p, at) || !safe_name(u->user))
            return SOURCE_ERR_FORMAT;
        p = at + 1;
    }
    const char *port;
    if (*p == '[') {
        struct in6_addr ip;
        port = strchr(++p, ']');
        if (!port || port >= path || !copy_part(u->host, sizeof u->host, p, port) ||
            inet_pton(AF_INET6, u->host, &ip) != 1) return SOURCE_ERR_FORMAT;
        ++port;
    } else {
        port = p + strcspn(p, ":/");
        if (!copy_part(u->host, sizeof u->host, p, port) || !safe_name(u->host)) return SOURCE_ERR_FORMAT;
    }
    if (port == path) strcpy(u->port, default_port(u->scheme));
    else {
        if (*port != ':' || !copy_part(u->port, sizeof u->port, port + 1, path) ||
            u->port[strspn(u->port, "0123456789")]) return SOURCE_ERR_FORMAT;
        unsigned long num = strtoul(u->port, NULL, 10);
        if (!num || num > 65535) return SOURCE_ERR_FORMAT;
        snprintf(u->port, sizeof u->port, "%lu", num);
    }
    path += scp;
    if (u->scheme == SOURCE_NET_SSH && !safe_path(path)) return SOURCE_ERR_FORMAT;
    strcpy(u->path, path);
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

static int configure(int fd) {
    return fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || fcntl(fd, F_SETFL, O_NONBLOCK) < 0;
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
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return -1;
    struct lookup *job = calloc(1, sizeof *job);
    pthread_t tid;
    if (job) {
        strcpy(job->host, u->host);
        strcpy(job->port, u->port);
        job->notify = pair[1];
    }
    if (!job || configure(pair[0]) || configure(pair[1]) || pthread_create(&tid, NULL, resolve, job)) {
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
            if (!configure(fd) && !setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) &&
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
    X(int, SSLClose, (void *))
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
#ifdef __APPLE__
    void (*CFRelease)(const void *);
#endif
};

static _Atomic(struct tls_api *) api;

static struct tls_api *load_tls(void) {
    struct tls_api *a = api;
    if (a) return a;
    int flags = RTLD_LAZY | RTLD_LOCAL;
#ifdef __APPLE__
    void *lib = dlopen("/System/Library/Frameworks/Security.framework/Security", flags);
    void *cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", flags);
#else
    void *lib = dlopen("libssl.so.3", flags);
    if (!lib) lib = dlopen("libssl.so.1.1", flags);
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
#ifdef __APPLE__
        if (!cf || !(symbol = dlsym(cf, "CFRelease"))) goto fail;
        memcpy(&a->CFRelease, &symbol, sizeof symbol);
#endif
        struct tls_api *empty = NULL;
        if (atomic_compare_exchange_strong(&api, &empty, a)) return a;
    }
fail:
    free(a);
    if (lib) dlclose(lib);
#ifdef __APPLE__
    if (cf) dlclose(cf);
#endif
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

static int tls_write(const void *ref, const void *buf, size_t *len) {
    source_net_conn *c = (source_net_conn *)ref;
    c->want = POLLOUT;
    size_t requested = *len;
    *len = 0;
    while (*len < requested) {
        ssize_t n = send(c->fd, (const char *)buf + *len, requested - *len, MSG_NOSIGNAL);
        if (n > 0) *len += (size_t)n;
        else if (!n || (errno != EAGAIN && errno != EINTR) || ready(c->fd, POLLOUT, c->until)) return tls_abort;
    }
    return 0;
}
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

enum operation { HANDSHAKE, READ_DATA, WRITE_DATA, SHUTDOWN };

static ssize_t transfer(source_net_conn *c, enum operation op, void *buf, size_t len) {
    void *s = c->tls;
    struct tls_api *a = api;
    bool write_data = op == WRITE_DATA;
    for (;;) {
        if (op != SHUTDOWN && c->until > 0 && source_now_ms() > c->until) {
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

static int spawn_stream(source_net_conn *c, const char *control) {
    const source_net_url *u = &c->url;
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return SOURCE_ERR_IO;
    if (!configure(pair[0]) && !fcntl(pair[1], F_SETFD, FD_CLOEXEC)) {
        c->child = fork();
        if (!c->child) {
            close(pair[0]);
            if (setpgid(0, 0) || dup2(pair[1], STDIN_FILENO) < 0 || dup2(pair[1], STDOUT_FILENO) < 0 ||
                setenv("GIT_PROTOCOL", "version=2", 1)) _exit(127);
            if (pair[1] > STDOUT_FILENO) close(pair[1]);
            if (u->scheme == SOURCE_NET_LOCAL) {
                execlp("git-upload-pack", "git-upload-pack", u->path, (char *)NULL);
                _exit(127);
            }
            char host[384], command[SOURCE_PATH_MAX + 32], option[SOURCE_PATH_MAX + 16];
            snprintf(host, sizeof host, "%s%s%s", u->user, *u->user ? "@" : "", u->host);
            snprintf(command, sizeof command, "git-upload-pack '%s'", u->path);
            snprintf(option, sizeof option, "-oControlPath=%s", control && *control ? control : "none");
            char *args[14] = {"ssh", "-T", "-oBatchMode=yes", "-oClearAllForwardings=yes", "-oControlMaster=auto",
                              "-oControlPersist=120", option, "-oSendEnv=GIT_PROTOCOL"};
            int i = 8;
            if (*u->port) {
                args[i++] = "-p";
                args[i++] = (char *)u->port;
            }
            args[i++] = "--";
            args[i++] = host;
            args[i] = command;
            execvp("ssh", args);
            _exit(127);
        }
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
        kill(-c->child, SIGKILL);
        while (waitpid(c->child, NULL, 0) < 0 && errno == EINTR) {}
    }
    source_buf_free(&c->auth);
    source_buf_free(&c->extra);
    free(c);
}

int source_net_stream_fd(const source_net_conn *c) {
    return c->fd;
}

static int send_all(source_net_conn *c, const void *buf, size_t len) {
    while (len) {
        ssize_t n = transfer(c, WRITE_DATA, (void *)buf, len);
        if (n <= 0) return SOURCE_ERR_IO;
        buf = (const char *)buf + n;
        len -= (size_t)n;
    }
    return SOURCE_OK;
}

int source_net_stream_write(source_net_conn *c, const void *buf, size_t len, int timeout_ms) {
    c->until = deadline(timeout_ms);
    return send_all(c, buf, len);
}

ssize_t source_net_stream_read(source_net_conn *c, void *buf, size_t cap, int timeout_ms) {
    c->until = deadline(timeout_ms);
    return transfer(c, READ_DATA, buf, cap);
}

static bool invalid_header(const char *s) {
    return s && strpbrk(s, "\r\n");
}

int source_net_set_auth(source_net_conn *c, const char *header) {
    source_buf_reset(&c->auth);
    if (invalid_header(header)) return SOURCE_ERR_FORMAT;
    if (!header || !*header) return SOURCE_OK;
    return source_buf_appendf(&c->auth, "%s%s\r\n", source_str_prefix_ci(header, "Authorization:") ? "" : "Authorization: ", header);
}

int source_net_set_extra_headers(source_net_conn *c, const char *const *headers, size_t count) {
    source_buf_reset(&c->extra);
    for (size_t i = 0; i < count; ++i) {
        const char *h = headers[i];
        if (!h || invalid_header(h) || !strchr(h, ':') || *h == ' ' || *h == '\t' ||
            source_str_prefix_ci(h, "Host:") || source_str_prefix_ci(h, "Content-Length:") ||
            source_str_prefix_ci(h, "Transfer-Encoding:")) return SOURCE_ERR_FORMAT;
        if (source_buf_appendf(&c->extra, "%s\r\n", h)) return SOURCE_ERR_NOMEM;
    }
    return SOURCE_OK;
}

typedef int (*sink_fn)(void *, const uint8_t *, size_t);

struct request {
    const char *type, *protocol;
    const uint8_t *body;
    size_t len;
    sink_fn sink;
    void *ctx;
};

static int send_request(source_net_conn *c, const source_net_url *u, const struct request *r, bool trusted) {
    source_buf b = {0};
    bool ipv6 = strchr(u->host, ':') != NULL;
    bool port = strcmp(u->port, default_port(u->scheme)) != 0;
    int rc = SOURCE_ERR_NOMEM;
    if (!source_buf_appendf(&b, "%s %s HTTP/1.1\r\nHost: %s%s%s%s%s\r\nUser-Agent: git/source\r\n"
                            "Accept: */*\r\nConnection: keep-alive\r\n%s%s",
                            r->type ? "POST" : "GET", u->path, ipv6 ? "[" : "", u->host, ipv6 ? "]" : "",
                            port ? ":" : "", port ? u->port : "", trusted && c->auth.len ? c->auth.data : "",
                            trusted && c->extra.len ? c->extra.data : "") &&
        (!r->protocol || !*r->protocol || !source_buf_appendf(&b, "Git-Protocol: %s\r\n", r->protocol)) &&
        (!r->type || !source_buf_appendf(&b, "Content-Type: %s\r\nContent-Length: %zu\r\n", r->type, r->len)) &&
        !source_buf_append_str(&b, "\r\n")) {
        rc = send_all(c, b.data, b.len);
        if (!rc) rc = send_all(c, r->body, r->len);
    }
    source_buf_free(&b);
    return rc;
}

struct response {
    char data[16384], location[SOURCE_PATH_MAX];
    size_t pos, end;
    uint64_t length;
    bool close, chunked, sized, started;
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

static int read_headers(source_net_conn *c, struct response *b) {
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
                if (b->sized || !number(value, 10, &b->length)) return -1;
                b->sized = true;
                break;
            case 1:
                if (b->chunked || strcasecmp(value, "chunked")) return -1;
                b->chunked = true;
                break;
            case 2:
                if (!strcasecmp(value, "close")) b->close = true;
                break;
            case 3:
                if (strlen(value) >= sizeof b->location) return -1;
                strcpy(b->location, value);
                break;
            }
        }
        if (!s || (b->chunked && b->sized)) return -1;
        if (status >= 200) return status;
    }
}

static int read_body(source_net_conn *c, struct response *b, sink_fn sink, void *ctx) {
    bool eof = !b->chunked && !b->sized;
    if (eof) b->close = true;
    for (;;) {
        char *s;
        if (b->chunked) {
            s = line(c, b);
            if (!s || !number(s, 16, &b->length)) return SOURCE_ERR_IO;
            if (!b->length) {
                do s = line(c, b); while (s && *s);
                return s ? SOURCE_OK : SOURCE_ERR_IO;
            }
        }
        while (eof || b->length) {
            if (b->pos == b->end) {
                int rc = fill(c, b);
                if (rc <= 0) return !rc && eof ? SOURCE_OK : SOURCE_ERR_IO;
            }
            size_t n = b->end - b->pos;
            if (!eof && n > b->length) n = (size_t)b->length;
            if (sink) {
                int rc = sink(ctx, (uint8_t *)b->data + b->pos, n);
                if (rc) return rc;
            }
            b->pos += n;
            if (!eof) b->length -= n;
        }
        if (!b->chunked) return SOURCE_OK;
        s = line(c, b);
        if (!s || *s) return SOURCE_ERR_IO;
    }
}

static int redirect(source_net_url *u, char *location) {
    location[strcspn(location, "#")] = 0;
    if (!*location || unsafe(location)) return -1;
    if (!strncmp(location, "//", 2) || location[strcspn(location, ":/?")] == ':') {
        char url[SOURCE_PATH_MAX];
        const char *scheme = *location == '/' ? (u->scheme == SOURCE_NET_HTTP ? "http:" : "https:") : "";
        if (snprintf(url, sizeof url, "%s%s", scheme, location) >= (int)sizeof url) return -1;
        char *query = strchr(url, '?');
        if (query) *query = 0;
        if (source_net_parse_url(url, u) || u->scheme > SOURCE_NET_HTTPS) return -1;
        if (!*u->path) strcpy(u->path, "/");
        if (!query) return 0;
        *query = '?';
        strcat(u->path, query);
    } else {
        u->path[strcspn(u->path, "?")] = 0;
        if (*location == '/') *u->path = 0;
        else if (*location != '?') strrchr(u->path, '/')[1] = 0;
        if (strlen(u->path) + strlen(location) >= sizeof u->path) return -1;
        strcat(u->path, location);
    }
    return 0;
}

static bool same_origin(const source_net_url *a, const source_net_url *b) {
    return a->scheme == b->scheme && !strcasecmp(a->host, b->host) && !strcmp(a->port, b->port);
}

static int http(source_net_conn *c, const char *suffix, const struct request *r, int *status, int ms) {
    *status = 0;
    source_net_url u = c->url;
    if (u.scheme > SOURCE_NET_HTTPS || invalid_header(r->type) || invalid_header(r->protocol) ||
        unsafe(suffix) || strchr(suffix, '#') || source_path_join(u.path, sizeof u.path, c->url.path, suffix))
        return SOURCE_ERR_FORMAT;
    c->until = deadline(ms);
    bool trusted = true;
    int rc = SOURCE_ERR_IO;
    for (int hops = 0;;) {
        if (c->fd < 0 && open_http(c, &u)) break;
        struct response b = {0};
        int sent = send_request(c, &u, r, trusted);
        int code = sent ? -1 : read_headers(c, &b);
        if (code < 0) {
            if (!c->reused || b.started || (errno != EPIPE && errno != ECONNRESET)) break;
            disconnect(c);
            continue;
        }
        c->reused = true;
        bool follow = *b.location && (code == 307 || code == 308 || (!r->type && (code == 301 || code == 302)));
        if (!follow) {
            *status = code;
            rc = code == 204 || code == 304 ? SOURCE_OK : read_body(c, &b, r->sink, r->ctx);
            if (!rc && trusted && !b.close && b.end == b.pos) return SOURCE_OK;
            break;
        }
        if (++hops > 5 || redirect(&u, b.location)) break;
        trusted = trusted && same_origin(&u, &c->url);
        if (!trusted || b.close || (!b.chunked && !b.sized)) disconnect(c);
        else if (read_body(c, &b, NULL, NULL) || b.end != b.pos) break;
    }
    disconnect(c);
    return rc;
}

static int append(void *ctx, const uint8_t *buf, size_t len) {
    return source_buf_append(ctx, buf, len);
}

int source_net_http_get(source_net_conn *c, const char *suffix, const char *protocol,
                        int *status, source_buf *body, int ms) {
    source_buf_reset(body);
    struct request r = {.protocol = protocol, .sink = append, .ctx = body};
    return http(c, suffix, &r, status, ms);
}

int source_net_http_post_stream(source_net_conn *c, const char *suffix, const char *type,
                                const char *protocol, const uint8_t *body, size_t len, int *status,
                                sink_fn sink, void *ctx, int ms) {
    if (!type || (len && !body)) return SOURCE_ERR_FORMAT;
    struct request r = {type, protocol, body, len, sink, ctx};
    return http(c, suffix, &r, status, ms);
}
