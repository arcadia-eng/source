#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "util.h"
#include "hash.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__clang__)
#define SOURCE_UTIL_COLD __attribute__((cold, minsize))
#else
#define SOURCE_UTIL_COLD __attribute__((cold))
#endif

SOURCE_UTIL_COLD void source_buf_free(source_buf *b) {
    free(b->data);
    *b = (source_buf){0};
}

void source_buf_reset(source_buf *b) {
    b->len = 0;
    if (b->data != NULL) {
        b->data[0] = '\0';
    }
}

int source_buf_reserve(source_buf *b, size_t add) {
    if (add > SIZE_MAX - b->len - 1) {
        return SOURCE_ERR_NOMEM;
    }
    return source_vec_grow((void **)&b->data, &b->cap, b->len + add + 1, 1, 256) ? SOURCE_OK : SOURCE_ERR_NOMEM;
}

int source_buf_append(source_buf *b, const void *data, size_t len) {
    if (source_buf_reserve(b, len) != SOURCE_OK) {
        return SOURCE_ERR_NOMEM;
    }
    if (len > 0) {
        memcpy(b->data + b->len, data, len);
        b->len += len;
    }
    b->data[b->len] = '\0';
    return SOURCE_OK;
}

int source_buf_append_str(source_buf *b, const char *s) {
    return source_buf_append(b, s, strlen(s));
}

int source_buf_append_ch(source_buf *b, char c) {
    return source_buf_append(b, &c, 1);
}

SOURCE_UTIL_COLD int source_buf_vappendf(source_buf *b, const char *fmt, va_list ap) {
    va_list ap_copy;
    va_copy(ap_copy, ap);
    int needed = vsnprintf(NULL, 0, fmt, ap_copy);
    va_end(ap_copy);
    if (needed < 0) {
        return SOURCE_ERR_GENERIC;
    }
    if (source_buf_reserve(b, (size_t)needed) != SOURCE_OK) {
        return SOURCE_ERR_NOMEM;
    }
    vsnprintf(b->data + b->len, (size_t)needed + 1, fmt, ap);
    b->len += (size_t)needed;
    return SOURCE_OK;
}

SOURCE_UTIL_COLD int source_buf_appendf(source_buf *b, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int rc = source_buf_vappendf(b, fmt, ap);
    va_end(ap);
    return rc;
}

SOURCE_UTIL_COLD void source_arena_free(source_arena *a) {
    source_arena_block *cur = a->head;
    while (cur != NULL) {
        source_arena_block *next = cur->next;
        free(cur);
        cur = next;
    }
    a->head = NULL;
}

void *source_arena_alloc(source_arena *a, size_t size, size_t align) {
    if (!size || !align)
        return NULL;
    source_arena_block *b = a->head;
    if (b != NULL) {
        size_t mask = align - 1;
        size_t aligned = (b->used + mask) & ~mask;
        if (aligned >= b->used && aligned <= b->cap && size <= b->cap - aligned) {
            void *ptr = b->data + aligned;
            b->used = aligned + size;
            return ptr;
        }
    }
    size_t cap = size > a->default_block_size ? size : a->default_block_size;
    if (cap > SIZE_MAX - sizeof(source_arena_block)) {
        return NULL;
    }
    source_arena_block *nb = malloc(sizeof(source_arena_block) + cap);
    if (nb == NULL) {
        return NULL;
    }
    nb->next = a->head;
    nb->used = size;
    nb->cap = cap;
    a->head = nb;
    return nb->data;
}

char *source_arena_strndup(source_arena *a, const char *s, size_t len) {
    char *out = source_arena_alloc(a, len + 1, 1);
    if (out == NULL) {
        return NULL;
    }
    if (len > 0) {
        memcpy(out, s, len);
    }
    out[len] = '\0';
    return out;
}

uint16_t source_get_be16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

uint32_t source_get_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

uint64_t source_get_be64(const uint8_t *p) {
    return ((uint64_t)source_get_be32(p) << 32) | (uint64_t)source_get_be32(p + 4);
}

void source_put_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xffu);
}

void source_put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)((v >> 16) & 0xffu);
    p[2] = (uint8_t)((v >> 8) & 0xffu);
    p[3] = (uint8_t)(v & 0xffu);
}

void source_put_be64(uint8_t *p, uint64_t v) {
    source_put_be32(p, (uint32_t)(v >> 32));
    source_put_be32(p + 4, (uint32_t)(v & 0xffffffffu));
}

SOURCE_UTIL_COLD void source_oid_to_hex(const source_oid *oid, char *out) {
    static const char lut[] = "0123456789abcdef";
    for (size_t i = 0; i < oid->len; i++) {
        out[i * 2] = lut[oid->bytes[i] >> 4];
        out[i * 2 + 1] = lut[oid->bytes[i] & 0x0fu];
    }
    out[oid->len * 2] = '\0';
}

static int hex_nibble(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    unsigned lc = ((unsigned char)c | 0x20u) - 'a';
    return lc < 6u ? (int)(lc + 10u) : -1;
}

int source_oid_from_hex(const char *hex, size_t hex_len, source_hash_alg alg, source_oid *out) {
    size_t rawsz = source_oid_rawsz(alg);
    if (hex_len != rawsz * 2) {
        return SOURCE_ERR_FORMAT;
    }
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
        out->len = (uint8_t)rawsz;
    }
    for (size_t i = 0; i < rawsz; i++) {
        int hi = hex_nibble(hex[i * 2]);
        int lo = hex_nibble(hex[i * 2 + 1]);
        if ((hi | lo) < 0) {
            return SOURCE_ERR_FORMAT;
        }
        if (out != NULL) {
            out->bytes[i] = (uint8_t)((hi << 4) | lo);
        }
    }
    return SOURCE_OK;
}

bool source_oid_eq(const source_oid *a, const source_oid *b) {
    return source_oid_cmp(a, b) == 0;
}

bool source_oid_is_zero(const source_oid *oid) {
    for (size_t i = 0; i < oid->len; i++) {
        if (oid->bytes[i] != 0) {
            return false;
        }
    }
    return true;
}

int source_oid_cmp(const source_oid *a, const source_oid *b) {
    if (a->len != b->len) {
        return a->len < b->len ? -1 : 1;
    }
    return memcmp(a->bytes, b->bytes, a->len);
}

double source_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)((int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec) * 1e-6;
}

void source_bump_nofile(void) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        return;
    }
    rlim_t target = 16384;
    if (rl.rlim_max != RLIM_INFINITY && target > rl.rlim_max) {
        target = rl.rlim_max;
    }
    if (rl.rlim_cur < target) {
        rl.rlim_cur = target;
        (void)setrlimit(RLIMIT_NOFILE, &rl);
    }
}

int source_cpu_count(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n < 1) {
        return 4;
    }
    if (n > 128) {
        return 128;
    }
    return (int)n;
}

bool source_path_is_safe(const char *path, size_t len) {
    if (len == 0 || len >= SOURCE_PATH_MAX || path[0] == '/' || path[len - 1] == '/') {
        return false;
    }
    size_t i = 0;
    while (i < len) {
        size_t start = i;
        while (i < len && path[i] != '/') {
            if (path[i] == '\0') {
                return false;
            }
            i++;
        }
        size_t seg_len = i - start;
        if (seg_len == 0 || (path[start] == '.' && (seg_len == 1 || (seg_len == 2 && path[start + 1] == '.') || source_str_eq_ci_n(path + start, seg_len, ".git")))) {
            return false;
        }
        if (i < len) {
            i++;
        }
    }
    return true;
}

SOURCE_UTIL_COLD char *source_path_join_alloc(const char *a, const char *b) {
    int err = EINVAL;
    if (a != NULL && a[0] != '\0' && b != NULL) {
        char *p = malloc(SOURCE_PATH_MAX);
        if (p == NULL) {
            err = ENOMEM;
        } else if (source_path_join(p, SOURCE_PATH_MAX, a, b) == SOURCE_OK) {
            return p;
        } else {
            free(p);
            err = ENAMETOOLONG;
        }
    }
    errno = err;
    return NULL;
}

size_t source_path_trim_len(const char *s) {
    size_t len = strlen(s);
    while (len > 1 && s[len - 1] == '/') {
        len--;
    }
    return len;
}

SOURCE_UTIL_COLD int source_path_join(char *out, size_t out_sz, const char *a, const char *b) {
    size_t alen = source_path_trim_len(a);
    while (*b == '/') {
        b++;
    }
    size_t blen = strlen(b);
    bool need_slash = !(alen == 1 && a[0] == '/');
    size_t total = alen + (need_slash ? 1 : 0) + blen;
    if (total + 1 > out_sz) {
        return SOURCE_ERR_FORMAT;
    }
    memmove(out, a, alen);
    size_t pos = alen;
    if (need_slash) {
        out[pos++] = '/';
    }
    memcpy(out + pos, b, blen);
    out[pos + blen] = '\0';
    return SOURCE_OK;
}

SOURCE_UTIL_COLD int source_path_dirname(const char *path, char *out, size_t out_sz) {
    size_t len = source_path_trim_len(path);
    while (len > 0 && path[len - 1] != '/') {
        len--;
    }
    size_t dlen = len > 1 ? len - 1 : 1;
    if (len == 0) {
        path = ".";
    }
    if (dlen >= out_sz) {
        return SOURCE_ERR_FORMAT;
    }
    memmove(out, path, dlen);
    out[dlen] = '\0';
    return SOURCE_OK;
}

SOURCE_UTIL_COLD int source_path_realpath(const char *path, char *out, size_t out_sz) {
    char *tmp = realpath(path, NULL);
    if (tmp == NULL) {
        return SOURCE_ERR_IO;
    }
    size_t len = strlen(tmp);
    int rc = SOURCE_ERR_FORMAT;
    if (len < out_sz) {
        memcpy(out, tmp, len + 1);
        rc = SOURCE_OK;
    }
    free(tmp);
    return rc;
}

SOURCE_UTIL_COLD void source_canonicalize_path_best(const char *path, char *out, size_t out_sz) {
    char (*b)[SOURCE_PATH_MAX] = malloc(2 * sizeof(*b));
    if (b == NULL) {
        source_copy_cstr(out, out_sz, path);
        return;
    }
    char *cur = b[0];
    char *prefix = b[1];
    source_copy_cstr(cur, SOURCE_PATH_MAX, path);
    cur[source_path_trim_len(cur)] = '\0';
    if (source_path_realpath(cur, out, out_sz) == SOURCE_OK) {
        free(b);
        return;
    }
    source_copy_cstr(prefix, SOURCE_PATH_MAX, cur);
    for (;;) {
        if (!source_path_step_parent(prefix, SOURCE_PATH_MAX)) {
            source_copy_cstr(out, out_sz, cur);
            break;
        }
        if (source_path_realpath(prefix, out, out_sz) == SOURCE_OK) {
            const char *rest = cur + strlen(prefix);
            while (*rest == '/') {
                rest++;
            }
            if (*rest != '\0' && source_path_join(out, out_sz, out, rest) != SOURCE_OK) {
                source_copy_cstr(out, out_sz, cur);
            }
            break;
        }
    }
    free(b);
}

int source_path_make_abs(const char *path, char *out, size_t out_sz) {
    char cwd[SOURCE_PATH_MAX];
    if (*path != '/') {
        if (!getcwd(cwd, sizeof(cwd)))
            return SOURCE_ERR_IO;
        if (source_path_join(cwd, sizeof(cwd), cwd, path))
            return SOURCE_ERR_FORMAT;
        path = cwd;
    }
    size_t len = source_path_trim_len(path);
    if (len >= out_sz)
        return SOURCE_ERR_FORMAT;
    memmove(out, path, len);
    out[len] = '\0';
    return SOURCE_OK;
}

SOURCE_UTIL_COLD int source_mkdir_p(const char *path, mode_t mode) {
    size_t len = source_path_trim_len(path);
    if (len == 0 || len >= SOURCE_PATH_MAX) {
        return SOURCE_ERR_FORMAT;
    }
    char *tmp = source_strdup_n(path, len);
    if (tmp == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    int rc = SOURCE_OK;
    for (char *p = tmp + 1;; p++) {
        if (*p == '/' || *p == '\0') {
            char saved = *p;
            *p = '\0';
            if (mkdirat(AT_FDCWD, tmp, mode) != 0 && errno != EEXIST) {
                rc = SOURCE_ERR_IO;
                break;
            }
            *p = saved;
            if (saved == '\0') {
                break;
            }
        }
    }
    free(tmp);
    return rc;
}

SOURCE_UTIL_COLD DIR *source_opendir_at(int parent_fd, const char *name) {
    int fd = openat(parent_fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) {
        return NULL;
    }
    DIR *d = fdopendir(fd);
    if (d == NULL) {
        close(fd);
    }
    return d;
}

static SOURCE_UTIL_COLD int rm_rf_at(int parent_fd, const char *name) {
    struct stat st;
    if (fstatat(parent_fd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
        return errno == ENOENT ? SOURCE_OK : SOURCE_ERR_IO;
    }
    int child_rc = SOURCE_OK;
    int uflags = 0;
    if (S_ISDIR(st.st_mode)) {
        if ((st.st_mode & 0700u) != 0700u &&
            fchmodat(parent_fd, name, (mode_t)((st.st_mode & 0777u) | 0700u), 0) != 0) {
            return SOURCE_ERR_IO;
        }
        DIR *d = source_opendir_at(parent_fd, name);
        if (d == NULL) {
            return SOURCE_ERR_IO;
        }
        child_rc = source_empty_dir(d);
        closedir(d);
        uflags = AT_REMOVEDIR;
    }
    return (unlinkat(parent_fd, name, uflags) != 0 && errno != ENOENT) ? SOURCE_ERR_IO : child_rc;
}

SOURCE_UTIL_COLD int source_empty_dir(DIR *d) {
    int fd = dirfd(d);
    int rc = SOURCE_OK;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (!source_is_dot_dir(ent->d_name)) {
            int r = rm_rf_at(fd, ent->d_name);
            if (rc == SOURCE_OK) {
                rc = r;
            }
        }
    }
    return rc;
}

SOURCE_UTIL_COLD int source_rm_rf(const char *path) {
    return rm_rf_at(AT_FDCWD, path);
}

SOURCE_UTIL_COLD int source_write_all(int fd, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    size_t rem = len;
    while (rem > 0) {
        ssize_t n = write(fd, p, rem);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return SOURCE_ERR_IO;
        }
        p += (size_t)n;
        rem -= (size_t)n;
    }
    return SOURCE_OK;
}

static SOURCE_UTIL_COLD int write_file_suffixed(const char *path, bool dotlock, const void *data, size_t len, mode_t mode) {
    char lock_path[SOURCE_PATH_MAX];
    int n = dotlock ? snprintf(lock_path, sizeof(lock_path), "%s.lock", path)
                    : snprintf(lock_path, sizeof(lock_path), "%s.source.%ld.tmp", path, (long)getpid());
    if (n < 0 || (size_t)n >= sizeof(lock_path)) {
        return SOURCE_ERR_FORMAT;
    }
    int fd = open(lock_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0) {
        return SOURCE_ERR_IO;
    }
    int rc = source_write_all(fd, data, len);
    if (close(fd) != 0 && rc == SOURCE_OK) {
        rc = SOURCE_ERR_IO;
    }
    if (rc == SOURCE_OK && rename(lock_path, path) != 0) {
        rc = SOURCE_ERR_IO;
    }
    if (rc != SOURCE_OK) {
        unlink(lock_path);
    }
    return rc;
}

SOURCE_UTIL_COLD int source_write_file_dotlock(const char *path, const void *data, size_t len, mode_t mode) {
    return write_file_suffixed(path, true, data, len, mode);
}

SOURCE_UTIL_COLD int source_write_file_atomic(const char *path, const void *data, size_t len, mode_t mode) {
    return write_file_suffixed(path, false, data, len, mode);
}

bool source_stat_matches(const struct stat *st, const struct stat *expected, bool moved) {
    if (st->st_dev != expected->st_dev || st->st_ino != expected->st_ino ||
        st->st_size != expected->st_size || st->st_mtime != expected->st_mtime ||
        (!moved && st->st_ctime != expected->st_ctime)) return false;
#ifdef __APPLE__
    return st->st_mtimespec.tv_nsec == expected->st_mtimespec.tv_nsec &&
        (moved || st->st_ctimespec.tv_nsec == expected->st_ctimespec.tv_nsec);
#else
    return st->st_mtim.tv_nsec == expected->st_mtim.tv_nsec &&
        (moved || st->st_ctim.tv_nsec == expected->st_ctim.tv_nsec);
#endif
}

int source_hash_blob_at(int parent, const char *path, source_hash_alg alg, uint64_t size, bool detect_collision, source_oid *oid) {
    int fd = openat(parent, path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return SOURCE_ERR_IO;
    int rc = source_hash_file_as_blob(alg, fd, size, detect_collision, oid);
    close(fd);
    return rc;
}

SOURCE_UTIL_COLD int source_mmap_readonly(const char *path, size_t min_size, uint8_t **map_out, size_t *len_out, struct stat *st_out) {
    *map_out = NULL;
    *len_out = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return errno == ENOENT ? SOURCE_ERR_NOTFOUND : SOURCE_ERR_IO;
    }
    struct stat st;
    struct stat *stp = st_out != NULL ? st_out : &st;
    int rc = SOURCE_ERR_IO;
    if (fstat(fd, stp) == 0) {
        if (stp->st_size < (off_t)min_size) {
            rc = min_size > 1 ? SOURCE_ERR_FORMAT : SOURCE_ERR_IO;
        } else {
            size_t sz = (size_t)stp->st_size;
            void *m = mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
            if (m != MAP_FAILED) {
                *map_out = (uint8_t *)m;
                *len_out = sz;
                rc = SOURCE_OK;
            }
        }
    }
    close(fd);
    return rc;
}

SOURCE_UTIL_COLD ssize_t source_read_prefix(const char *path, uint8_t *buf, size_t max_len) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    int saved = 0;
    ssize_t got = 0;
    while ((size_t)got < max_len) {
        ssize_t r = read(fd, buf + got, max_len - (size_t)got);
        if (r > 0) {
            got += r;
            continue;
        }
        if (r == 0) {
            break;
        }
        saved = errno;
        if (saved != EINTR) {
            got = -1;
            break;
        }
    }
    close(fd);
    if (got < 0) {
        errno = saved;
    }
    return got;
}

SOURCE_UTIL_COLD int source_read_entire_file(const char *path, uint8_t **out_data, size_t *out_len) {
    *out_data = NULL;
    *out_len = 0;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return errno == ENOENT ? SOURCE_ERR_NOTFOUND : SOURCE_ERR_IO;
    }
    uint8_t *buf = NULL;
    size_t cap = 0;
    size_t len = 0;
    int rc = SOURCE_OK;
    for (;;) {
        if (len + 1 >= cap && !source_vec_grow((void **)&buf, &cap, len + 2, 1, 4096)) {
            rc = SOURCE_ERR_NOMEM;
            break;
        }
        ssize_t r = read(fd, buf + len, cap - 1 - len);
        if (r > 0) {
            len += (size_t)r;
        } else if (r == 0) {
            break;
        } else if (errno != EINTR) {
            rc = SOURCE_ERR_IO;
            break;
        }
    }
    int saved = errno;
    close(fd);
    if (rc != SOURCE_OK) {
        free(buf);
        errno = saved;
        return rc;
    }
    buf[len] = '\0';
    *out_data = buf;
    *out_len = len;
    return SOURCE_OK;
}

static SOURCE_UTIL_COLD void exec_git_argv(const char *subcmd, const char *const *argv) {
    size_t n = 0;
    while (argv[n] != NULL) {
        n++;
    }
    size_t pre = subcmd != NULL ? 2 : 1;
    char **exec_argv = malloc((n + pre + 1) * sizeof(char *));
    if (exec_argv != NULL) {
        exec_argv[0] = (char *)"git";
        exec_argv[1] = (char *)subcmd;
        memcpy(exec_argv + pre, argv, (n + 1) * sizeof(char *));
        execvp("git", exec_argv);
    }
}

SOURCE_UTIL_COLD int source_error(bool json_output, const char *err_msg, int code) {
    if (json_output) {
        source_buf j = {0};
        source_json_append_kv(&j, "{\"ok\":false,\"error\":", err_msg);
        (void)source_buf_append_str(&j, "}\n");
        source_flush_buf_stdout(&j);
    } else {
        fprintf(stderr, "fatal: %s\n", err_msg);
    }
    return code;
}

SOURCE_UTIL_COLD int source_run_git(const char *cwd, const char *const *argv, source_buf *stdout_buf, source_buf *stderr_buf, const void *stdin_data, size_t stdin_len) {
    int pipes[3][2] = {{-1, -1}, {-1, -1}, {-1, -1}};
    const void *io[3] = {stdin_data, stdout_buf, stderr_buf};
    for (int k = 0; k < 3; k++) {
        if (io[k] != NULL && pipe(pipes[k]) != 0) {
            goto fail_pipes;
        }
    }
    pid_t pid = fork();
    if (pid < 0) {
fail_pipes:
        for (int k = 0; k < 6; k++) {
            int fd = (&pipes[0][0])[k];
            if (fd >= 0) {
                close(fd);
            }
        }
        return -1;
    }
    if (pid == 0) {
        if (cwd != NULL && chdir(cwd) != 0) {
            _exit(127);
        }
        for (int k = 0; k < 3; k++) {
            int fd = pipes[k][k != 0];
            if (fd < 0 && k == 0) {
                fd = open("/dev/null", O_RDONLY);
            }
            if (fd >= 0) {
                if (dup2(fd, k) < 0) {
                    _exit(127);
                }
                close(fd);
            } else if (k == 0) {
                _exit(127);
            }
            if (pipes[k][k == 0] >= 0) {
                close(pipes[k][k == 0]);
            }
        }
        exec_git_argv(NULL, argv);
        _exit(127);
    }

    struct pollfd pfds[3];
    int open_fds = 0;
    for (int k = 0; k < 3; k++) {
        int child_end = k != 0;
        if (pipes[k][child_end] >= 0) {
            close(pipes[k][child_end]);
        }
        pfds[k].fd = pipes[k][1 - child_end];
        pfds[k].events = k == 0 ? POLLOUT : POLLIN;
        if (pfds[k].fd >= 0) {
            open_fds++;
        }
    }
    int sfd = pfds[0].fd;
    struct sigaction old_pipe;
    struct sigaction ignore_pipe = {.sa_handler = SIG_IGN};
    bool io_failed = sfd >= 0 && sigaction(SIGPIPE, &ignore_pipe, &old_pipe) != 0;
    bool restore_pipe = sfd >= 0 && !io_failed;
    if (sfd >= 0) {
        int flags = fcntl(sfd, F_GETFL, 0);
        if (flags < 0 || fcntl(sfd, F_SETFL, flags | O_NONBLOCK) < 0) {
            io_failed = true;
        }
    }

    size_t stdin_off = 0;
    uint8_t tmp[2048];
    while (open_fds > 0 && !io_failed) {
        if (poll(pfds, 3, -1) < 0) {
            if (errno == EINTR) {
                continue;
            }
            io_failed = true;
            break;
        }
        for (int k = 0; k < 3; k++) {
            int fd = pfds[k].fd;
            if (fd < 0 || pfds[k].revents == 0) {
                continue;
            }
            bool done = false;
            if (k == 0) {
                ssize_t w = stdin_off < stdin_len
                    ? write(fd, (const uint8_t *)stdin_data + stdin_off, stdin_len - stdin_off)
                    : 0;
                if (w > 0) {
                    stdin_off += (size_t)w;
                }
                if (stdin_off >= stdin_len) {
                    done = true;
                } else if (w < 0) {
                    int err = errno;
                    done = err != EAGAIN && err != EWOULDBLOCK && err != EINTR;
                }
            } else {
                ssize_t r = read(fd, tmp, sizeof(tmp));
                if (r > 0) {
                    if (source_buf_append(k == 1 ? stdout_buf : stderr_buf, tmp, (size_t)r) != SOURCE_OK) {
                        io_failed = true;
                    }
                } else if (r == 0 || errno != EINTR) {
                    done = true;
                    if (r < 0) {
                        io_failed = true;
                    }
                }
            }
            if (done) {
                close(fd);
                pfds[k].fd = -1;
                open_fds--;
            }
        }
    }
    for (int k = 0; k < 3; k++) {
        if (pfds[k].fd >= 0) {
            close(pfds[k].fd);
        }
    }
    if (restore_pipe && sigaction(SIGPIPE, &old_pipe, NULL) != 0) {
        io_failed = true;
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            return -1;
        }
    }
    if (io_failed || (status == 0 && stdin_off != stdin_len)) {
        return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

_Noreturn SOURCE_UTIL_COLD void source_exec_git_worktree(int argc, char **argv) {
    exec_git_argv("worktree", (const char *const *)(argv + (argc > 0)));
    fprintf(stderr, "execvp git: %s\n", strerror(errno));
    _exit(127);
}

SOURCE_UTIL_COLD void source_json_append_escaped(source_buf *out, const char *s) {
    static const char k_from[] = "\"\\\b\f\n\r\t";
    static const char k_to[] = "\"\\bfnrt";
    (void)source_buf_append_ch(out, '"');
    for (const unsigned char *p = (const unsigned char *)s; *p != '\0'; p++) {
        const char *hit = strchr(k_from, (int)*p);
        if (hit == NULL && *p < 0x20) {
            (void)source_buf_appendf(out, "\\u%04x", (unsigned)*p);
        } else {
            if (hit != NULL) {
                (void)source_buf_append_ch(out, '\\');
            }
            (void)source_buf_append_ch(out, hit != NULL ? k_to[hit - k_from] : (char)*p);
        }
    }
    (void)source_buf_append_ch(out, '"');
}

SOURCE_UTIL_COLD void source_json_append_kv(source_buf *out, const char *prefix, const char *val) {
    (void)source_buf_append_str(out, prefix);
    if (val == NULL) {
        (void)source_buf_append_str(out, "null");
    } else {
        source_json_append_escaped(out, val);
    }
}

bool source_path_is_within(const char *root_abs, const char *candidate_abs) {
    size_t rlen = source_path_trim_len(root_abs);
    if (rlen == 1 && root_abs[0] == '/') {
        return candidate_abs[0] == '/';
    }
    if (strncmp(candidate_abs, root_abs, rlen) != 0) {
        return false;
    }
    return candidate_abs[rlen] == '\0' || candidate_abs[rlen] == '/';
}

static SOURCE_UTIL_COLD size_t next_path_seg(const char **pp, const char **seg_out) {
    const char *p = *pp;
    while (*p == '/') {
        p++;
    }
    *seg_out = p;
    while (*p != '\0' && *p != '/') {
        p++;
    }
    *pp = p;
    return (size_t)(p - *seg_out);
}

static SOURCE_UTIL_COLD void normalize_abs_inplace(char *buf) {
    char *w = buf;
    const char *r = buf;
    const char *start;
    size_t len;
    while ((len = next_path_seg(&r, &start)) > 0) {
        if (len == 1 && start[0] == '.') {
            continue;
        }
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            while (w > buf && *--w != '/') {
            }
            continue;
        }
        *w++ = '/';
        memmove(w, start, len);
        w += len;
    }
    if (w == buf) {
        *w++ = '/';
    }
    *w = '\0';
}

SOURCE_UTIL_COLD bool source_symlink_within_root(const char *root_real, const char *rel_path, const char *link_target) {
    if (root_real == NULL || root_real[0] != '/' || rel_path == NULL || link_target == NULL || link_target[0] == '\0') {
        return false;
    }
    char *mem = malloc(SOURCE_PATH_MAX * 2u);
    if (mem == NULL) {
        return false;
    }
    char *buf = mem;
    char *tmp = mem + SOURCE_PATH_MAX;
    bool ok = false;
    if (source_path_join(tmp, SOURCE_PATH_MAX, root_real, rel_path) == SOURCE_OK &&
        (link_target[0] == '/' || source_path_dirname(tmp, buf, SOURCE_PATH_MAX) == SOURCE_OK) &&
        source_path_join_rel(buf, link_target, buf, SOURCE_PATH_MAX)) {
        normalize_abs_inplace(buf);
        if (source_path_is_within(root_real, buf)) {
        const char *probe = tmp;
        for (;;) {
            if (source_path_realpath(probe, tmp, SOURCE_PATH_MAX) == SOURCE_OK) {
                ok = source_path_is_within(root_real, tmp);
                break;
            }
            if (probe == tmp) {
                probe = buf;
            } else if (!source_path_step_parent(buf, SOURCE_PATH_MAX)) {
                break;
            }
        }
        }
    }
    free(mem);
    return ok;
}

static SOURCE_UTIL_COLD unsigned char glob_next_ch(const char *p, size_t plen, size_t *i) {
    if (p[*i] == '\\' && *i + 1 < plen) {
        (*i)++;
    }
    return (unsigned char)p[(*i)++];
}

static SOURCE_UTIL_COLD bool glob_char_class(const char *p, size_t plen, size_t *pos_io, char ch) {
    size_t i = *pos_io + 1;
    bool neg = i < plen && (p[i] == '!' || p[i] == '^');
    if (neg) {
        i++;
    }
    bool matched = false;
    bool first = true;
    unsigned char uch = (unsigned char)ch;
    while (i < plen && (first || p[i] != ']')) {
        first = false;
        unsigned char lo = glob_next_ch(p, plen, &i);
        unsigned char hi = lo;
        if (i + 1 < plen && p[i] == '-' && p[i + 1] != ']') {
            i++;
            hi = glob_next_ch(p, plen, &i);
        }
        if (uch >= lo && uch <= hi) {
            matched = true;
        }
    }
    if (i >= plen || p[i] != ']') {
        return false;
    }
    *pos_io = i + 1;
    return matched != neg;
}

static SOURCE_UTIL_COLD bool glob_seg_match(const char *p, size_t plen, const char *s, size_t slen) {
    size_t pi = 0;
    size_t si = 0;
    size_t star_pi = SIZE_MAX;
    size_t star_si = 0;
    while (si < slen) {
        if (pi < plen) {
            if (p[pi] == '*') {
                star_pi = pi++;
                star_si = si;
                continue;
            }
            size_t npi = pi;
            bool ok = p[pi] == '?'
                ? (npi = pi + 1, true)
                : (p[pi] == '[' ? glob_char_class(p, plen, &npi, s[si])
                                : glob_next_ch(p, plen, &npi) == (unsigned char)s[si]);
            if (ok) {
                pi = npi;
                si++;
                continue;
            }
        }
        if (star_pi == SIZE_MAX) {
            return false;
        }
        pi = star_pi + 1;
        si = ++star_si;
    }
    while (pi < plen && p[pi] == '*') {
        pi++;
    }
    return pi == plen;
}

static SOURCE_UTIL_COLD bool gitignore_match_anchored(const char *p, const char *s, bool prefix_mode) {
    const char *star_p = NULL;
    const char *star_s = NULL;
    bool any_s = false;
    for (;;) {
        const char *p_next = p;
        const char *s_next = s;
        const char *pseg;
        const char *sseg;
        size_t plen = next_path_seg(&p_next, &pseg);
        size_t slen = next_path_seg(&s_next, &sseg);
        if (!any_s && plen == 0) {
            return false;
        }
        if (slen == 0) {
            return prefix_mode ? plen > 0 : (any_s && plen == 0);
        }
        any_s = true;
        if (plen == 2 && pseg[0] == '*' && pseg[1] == '*') {
            if (prefix_mode) {
                return true;
            }
            p = star_p = p_next;
            star_s = s;
        } else if (plen > 0 && glob_seg_match(pseg, plen, sseg, slen)) {
            p = p_next;
            s = s_next;
        } else if (star_p != NULL) {
            (void)next_path_seg(&star_s, &sseg);
            p = star_p;
            s = star_s;
        } else {
            return false;
        }
    }
}

SOURCE_UTIL_COLD bool source_gitignore_match_path(const char *pattern, const char *rel_path, bool anchored, bool is_dir, bool dir_only) {
    if ((dir_only && !is_dir) || pattern == NULL || pattern[0] == '\0' || rel_path == NULL || rel_path[0] == '\0') {
        return false;
    }
    if (!anchored) {
        const char *slash = strrchr(rel_path, '/');
        const char *base = slash != NULL ? slash + 1 : rel_path;
        return glob_seg_match(pattern, strlen(pattern), base, strlen(base));
    }
    return gitignore_match_anchored(pattern, rel_path, false);
}

SOURCE_UTIL_COLD bool source_gitignore_prefix_could_match(const char *pattern, const char *dir_rel, bool anchored) {
    return !anchored || gitignore_match_anchored(pattern, dir_rel, true);
}

static unsigned char source_ascii_lower(unsigned char c) {
    return (c >= 'A' && c <= 'Z') ? (unsigned char)(c + ('a' - 'A')) : c;
}

SOURCE_UTIL_COLD void source_copy_cstr(char *dst, size_t dst_sz, const char *src) {
    if (dst_sz == 0) {
        return;
    }
    size_t n = strlen(src);
    if (n >= dst_sz) {
        n = dst_sz - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

SOURCE_UTIL_COLD void source_trim_ws_end(char *s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = '\0';
    }
}

SOURCE_UTIL_COLD bool source_read_trimmed_file(const char *path, char *out, size_t out_sz) {
    if (out_sz == 0) {
        return false;
    }
    ssize_t n = source_read_prefix(path, (uint8_t *)out, out_sz - 1);
    if (n < 0) {
        return false;
    }
    out[n] = '\0';
    source_trim_ws_end(out);
    return true;
}

SOURCE_UTIL_COLD bool source_str_eq_ci(const char *a, const char *b) {
    return source_str_eq_ci_n(a, strlen(a), b);
}

SOURCE_UTIL_COLD bool source_str_eq_ci_n(const char *a, size_t alen, const char *b) {
    for (size_t i = 0; i < alen; i++) {
        if (b[i] == '\0' || source_ascii_lower((unsigned char)a[i]) != source_ascii_lower((unsigned char)b[i])) {
            return false;
        }
    }
    return b[alen] == '\0';
}

SOURCE_UTIL_COLD bool source_str_prefix_ci(const char *s, const char *pref) {
    for (; *pref != '\0'; s++, pref++) {
        if (source_ascii_lower((unsigned char)*s) != source_ascii_lower((unsigned char)*pref)) {
            return false;
        }
    }
    return true;
}

SOURCE_UTIL_COLD bool source_vec_grow(void **ptr, size_t *cap, size_t need, size_t elem_sz, size_t init_cap) {
    if (need <= *cap) {
        return true;
    }
    size_t ncap = *cap == 0 ? init_cap : *cap;
    while (ncap < need) {
        if (ncap > SIZE_MAX / 2) {
            ncap = need;
            break;
        }
        ncap *= 2;
    }
    if (elem_sz > 1 && ncap > SIZE_MAX / elem_sz) {
        return false;
    }
    void *np = realloc(*ptr, ncap * elem_sz);
    if (np == NULL) {
        return false;
    }
    *ptr = np;
    *cap = ncap;
    return true;
}

SOURCE_UTIL_COLD char *source_strdup_n(const char *s, size_t len) {
    char *copy = malloc(len + 1);
    if (copy != NULL) {
        if (len > 0) {
            memcpy(copy, s, len);
        }
        copy[len] = '\0';
    }
    return copy;
}

SOURCE_UTIL_COLD bool source_next_line(const uint8_t *raw, size_t len, size_t *pos_io, const uint8_t **line_out, size_t *line_len_out) {
    size_t i = *pos_io;
    if (i >= len) {
        return false;
    }
    size_t start = i;
    while (i < len && raw[i] != '\n') {
        i++;
    }
    size_t l = i - start;
    if (i < len) {
        i++;
    }
    while (l > 0 && raw[start + l - 1] == '\r') {
        l--;
    }
    *pos_io = i;
    *line_out = raw + start;
    *line_len_out = l;
    return true;
}

static SOURCE_UTIL_COLD int word_index(const char *s, const char *words, bool icase) {
    size_t len = strlen(s);
    for (int i = 0; *words; i++, words += strlen(words) + 1) {
        if (icase ? source_str_eq_ci_n(s, len, words) : !strcmp(s, words)) return i;
    }
    return -1;
}

SOURCE_UTIL_COLD int source_word_index(const char *s, const char *words) {
    return word_index(s, words, false);
}

SOURCE_UTIL_COLD int source_word_index_ci(const char *s, const char *words) {
    return word_index(s, words, true);
}

SOURCE_UTIL_COLD int source_parse_git_bool(const char *v, bool allow_unit_suffix) {
    if (v == NULL || *v == '\0') {
        return v == NULL;
    }
    int idx = source_word_index_ci(v, "false\0no\0off\0true\0yes\0on\0");
    if (idx >= 0) {
        return idx >= 3 ? 1 : 0;
    }
    errno = 0;
    char *endp = NULL;
    long n = strtol(v, &endp, 0);
    if (endp != v && errno == 0) {
        if (allow_unit_suffix && *endp != '\0' && strchr("kKmMgG", *endp) != NULL) {
            endp++;
        }
        if (*endp == '\0') {
            return n != 0 ? 1 : 0;
        }
    }
    return -1;
}

SOURCE_UTIL_COLD bool source_resolve_tilde_path(const char *raw_path, const char *base_dir, bool require_home, char *out, size_t out_sz) {
    if (raw_path == NULL || raw_path[0] == '\0') {
        return false;
    }
    if (raw_path[0] == '~' && (raw_path[1] == '/' || raw_path[1] == '\0')) {
        const char *home = getenv("HOME");
        if (home != NULL && (!require_home || home[0] != '\0')) {
            if (raw_path[1] == '/') {
                return source_path_join(out, out_sz, home, raw_path + 2) == SOURCE_OK;
            }
            raw_path = home;
            goto copy_raw;
        }
        if (require_home) {
            return false;
        }
    }
    if (raw_path[0] != '/' && base_dir != NULL && base_dir[0] != '\0') {
        if (source_path_join(out, out_sz, base_dir, raw_path) == SOURCE_OK) {
            return true;
        }
        if (require_home) {
            return false;
        }
    }
copy_raw:
    source_copy_cstr(out, out_sz, raw_path);
    return true;
}

SOURCE_UTIL_COLD bool source_env_any(const char *names) {
    for (; *names; names += strlen(names) + 1) {
        if (getenv(names)) {
            return true;
        }
    }
    return false;
}

bool source_repo_env(void) {
    return source_env_any("GIT_DIR\0GIT_COMMON_DIR\0GIT_WORK_TREE\0");
}

const char *source_getenv_nonempty(const char *name) {
    const char *v = getenv(name);
    return (v != NULL && v[0] != '\0') ? v : NULL;
}

SOURCE_UTIL_COLD int source_str_index(const char *s, const char *const *list, size_t n, bool icase) {
    for (size_t i = 0; i < n; i++) {
        if (icase ? source_str_eq_ci(s, list[i]) : strcmp(s, list[i]) == 0) {
            return (int)i;
        }
    }
    return -1;
}

bool source_path_join_rel(const char *base_dir, const char *rel, char *out, size_t out_sz) {
    if (rel[0] == '/') {
        size_t len = strlen(rel);
        if (len >= out_sz) {
            return false;
        }
        memcpy(out, rel, len + 1);
        return true;
    }
    return source_path_join(out, out_sz, base_dir, rel) == SOURCE_OK;
}

SOURCE_UTIL_COLD bool source_path_is_abs_or_tilde(const char *p) {
    return p != NULL && (p[0] == '/' || (p[0] == '~' && (p[1] == '/' || p[1] == '\0')));
}

SOURCE_UTIL_COLD bool source_joined_stat(const char *dir, const char *name, struct stat *st_out, bool follow) {
    char *p = source_path_join_alloc(dir, name);
    if (p == NULL) {
        return false;
    }
    struct stat st;
    struct stat *stp = st_out != NULL ? st_out : &st;
    bool ok = (follow ? stat(p, stp) : lstat(p, stp)) == 0;
    free(p);
    return ok;
}

SOURCE_UTIL_COLD int source_joined_unlink(const char *dir, const char *name) {
    char *p = source_path_join_alloc(dir, name);
    if (p == NULL) {
        return SOURCE_ERR_FORMAT;
    }
    int rc = (unlink(p) != 0 && errno != ENOENT) ? SOURCE_ERR_IO : SOURCE_OK;
    free(p);
    return rc;
}

SOURCE_UTIL_COLD int source_read_joined_file(const char *dir, const char *name, uint8_t **out_data, size_t *out_len) {
    char *p = source_path_join_alloc(dir, name);
    if (p == NULL) {
        return errno == ENOMEM ? SOURCE_ERR_NOMEM : SOURCE_ERR_FORMAT;
    }
    int rc = source_read_entire_file(p, out_data, out_len);
    int *ep = &errno;
    int saved = *ep;
    free(p);
    *ep = saved;
    return rc;
}

SOURCE_UTIL_COLD char *source_read_joined_trimmed_alloc(const char *dir, const char *name) {
    uint8_t *raw = NULL;
    size_t len = 0;
    if (source_read_joined_file(dir, name, &raw, &len) != SOURCE_OK) {
        return NULL;
    }
    source_trim_ws_end((char *)raw);
    return (char *)raw;
}

SOURCE_UTIL_COLD void source_oid_zero_hex(source_hash_alg alg, char *out) {
    size_t n = source_oid_hexsz(alg);
    memset(out, '0', n);
    out[n] = '\0';
}

SOURCE_UTIL_COLD bool source_lines_contain(const char *buf, size_t buf_len, const char *item, size_t item_len) {
    size_t pos = 0;
    while (pos < buf_len) {
        const char *nl = memchr(buf + pos, '\n', buf_len - pos);
        size_t elen = nl != NULL ? (size_t)(nl - (buf + pos)) : (buf_len - pos);
        if (elen == item_len && memcmp(buf + pos, item, item_len) == 0) {
            return true;
        }
        pos += elen + 1;
    }
    return false;
}

SOURCE_UTIL_COLD void source_ascii_tolower_buf(char *s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        s[i] = (char)source_ascii_lower((unsigned char)s[i]);
    }
}

SOURCE_UTIL_COLD bool source_xdg_git_path(const char *name, char *out, size_t out_sz) {
    const char *xdg = source_getenv_nonempty("XDG_CONFIG_HOME");
    const char *base = xdg != NULL ? xdg : source_getenv_nonempty("HOME");
    return base != NULL &&
           source_path_join(out, out_sz, base, xdg != NULL ? "git" : ".config/git") == SOURCE_OK &&
           source_path_join(out, out_sz, out, name) == SOURCE_OK;
}

SOURCE_UTIL_COLD bool source_is_dot_dir(const char *name) {
    return name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'));
}

SOURCE_UTIL_COLD DIR *source_opendir_joined(const char *dir, const char *name, char *path_out, size_t path_sz) {
    if (path_out != NULL) {
        return source_path_join(path_out, path_sz, dir, name) == SOURCE_OK ? opendir(path_out) : NULL;
    }
    char *p = source_path_join_alloc(dir, name);
    DIR *d = p != NULL ? opendir(p) : NULL;
    free(p);
    return d;
}

SOURCE_UTIL_COLD const char *source_readdir_joined(DIR *d, const char *dir, char *path_out, size_t path_sz) {
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (!source_is_dot_dir(ent->d_name) &&
            source_path_join(path_out, path_sz, dir, ent->d_name) == SOURCE_OK) {
            return ent->d_name;
        }
    }
    return NULL;
}

SOURCE_UTIL_COLD const char *source_strip_key_prefix(const char *s, const char *prefix) {
    size_t plen = strlen(prefix);
    if (strncmp(s, prefix, plen) != 0) {
        return NULL;
    }
    s += plen;
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    return s;
}

SOURCE_UTIL_COLD char *source_read_ref_alloc(const char *dir, const char *name) {
    char path[SOURCE_PATH_MAX], target[SOURCE_PATH_MAX];
    if (source_path_join(path, sizeof(path), dir, name) == SOURCE_OK) {
        ssize_t n = readlink(path, target, sizeof(target) - 1);
        if (n > 5 && memcmp(target, "refs/", 5) == 0) {
            target[n] = '\0';
            source_buf ref = {0};
            if (source_buf_appendf(&ref, "ref: %s", target) != SOURCE_OK) {
                source_buf_free(&ref);
                errno = ENOMEM;
            }
            return ref.data;
        }
    }
    errno = 0;
    return source_read_joined_trimmed_alloc(dir, name);
}

static SOURCE_UTIL_COLD char *read_symref_raw(const char *dir, const char *name, const char **target_out) {
    char *raw = source_read_ref_alloc(dir, name);
    if (raw == NULL) {
        return NULL;
    }
    const char *t = source_strip_key_prefix(raw, "ref:");
    if (t == NULL || t[0] == '\0') {
        free(raw);
        errno = 0;
        return NULL;
    }
    *target_out = t;
    return raw;
}

SOURCE_UTIL_COLD bool source_read_symref_joined(const char *dir, const char *name, char *out, size_t out_sz) {
    const char *t = NULL;
    char *raw = read_symref_raw(dir, name, &t);
    if (raw == NULL) {
        return false;
    }
    if (out != NULL) {
        source_copy_cstr(out, out_sz, t);
    }
    free(raw);
    return true;
}

SOURCE_UTIL_COLD bool source_read_head_symref(const char *git_dir, char *short_out, size_t short_sz, char *full_out, size_t full_sz) {
    if (short_out != NULL && short_sz > 0) {
        short_out[0] = '\0';
    }
    if (full_out != NULL && full_sz > 0) {
        full_out[0] = '\0';
    }
    const char *target = NULL;
    char *raw = read_symref_raw(git_dir, "HEAD", &target);
    if (raw == NULL) {
        return false;
    }
    if (full_out != NULL) {
        source_copy_cstr(full_out, full_sz, target);
    }
    bool ok = false;
    if (short_out != NULL && strncmp(target, "refs/heads/", 11) == 0 && target[11] != '\0' && strlen(target + 11) < short_sz) {
        source_copy_cstr(short_out, short_sz, target + 11);
        ok = true;
    }
    free(raw);
    return ok;
}

SOURCE_UTIL_COLD void source_flush_buf_stdout(source_buf *b) {
    if (b->data != NULL) {
        size_t ignored = fwrite(b->data, 1, b->len, stdout);
        (void)ignored;
    }
    source_buf_free(b);
}

SOURCE_UTIL_COLD bool source_resolve_admin_wt_root(const char *admin, unsigned flags, char *wt_root, size_t wt_sz) {
    if ((flags & 8u) != 0u) {
        char *lraw = source_read_joined_trimmed_alloc(admin, "locked");
        bool init_lock = lraw != NULL && strcmp(lraw, "initializing") == 0;
        free(lraw);
        if (init_lock) {
            return false;
        }
    }
    char *raw = source_read_joined_trimmed_alloc(admin, "gitdir");
    if (raw == NULL) {
        return false;
    }
    bool is_rel = raw[0] != '/';
    bool ok = raw[0] != '\0' && source_path_join_rel(admin, raw, wt_root, wt_sz);
    free(raw);
    struct stat dg_st;
    if (!ok || ((flags & 2u) != 0u && lstat(wt_root, &dg_st) != 0) ||
        source_path_dirname(wt_root, wt_root, wt_sz) != SOURCE_OK) {
        return false;
    }
    if ((flags & (is_rel ? 1u : 4u)) != 0u &&
        source_path_realpath(wt_root, wt_root, wt_sz) != SOURCE_OK && is_rel) {
        return false;
    }
    return true;
}

SOURCE_UTIL_COLD bool source_path_step_parent(char *buf, size_t sz) {
    size_t old_len = strlen(buf);
    return !(old_len == 1 && buf[0] == '/') &&
           source_path_dirname(buf, buf, sz) == SOURCE_OK &&
           strlen(buf) != old_len;
}

SOURCE_UTIL_COLD int source_run_git_capture(const char *cwd, const char *const *argv, bool silence_err, source_buf *out) {
    source_buf eb = {0};
    int rc = source_run_git(cwd, argv, out, silence_err ? &eb : NULL, NULL, 0);
    source_buf_free(&eb);
    return rc;
}

SOURCE_UTIL_COLD bool source_run_git_trimmed(const char *cwd, const char *const *argv, bool silence_err, source_buf *out) {
    source_buf_reset(out);
    if (source_run_git_capture(cwd, argv, silence_err, out) != 0 || out->len == 0) {
        return false;
    }
    source_trim_ws_end(out->data);
    out->len = strlen(out->data);
    return out->len > 0;
}

SOURCE_UTIL_COLD int source_scan_packed_refs(const char *common_dir, const char *refname, int mode, int alg, source_oid *oid_out) {
    uint8_t *raw = NULL;
    size_t len = 0;
    int rc = source_read_joined_file(common_dir, "packed-refs", &raw, &len);
    if (rc != SOURCE_OK) {
        return rc;
    }
    size_t rlen = strlen(refname);
    size_t pos = 0;
    int found = SOURCE_ERR_NOTFOUND;
    const uint8_t *line = NULL;
    size_t l = 0;
    while (source_next_line(raw, len, &pos, &line, &l)) {
        if (l == 0 || line[0] == '#' || line[0] == '^') {
            continue;
        }
        const uint8_t *sp = memchr(line, ' ', l);
        if (sp == NULL) {
            continue;
        }
        size_t hlen = (size_t)(sp - line);
        const char *ref = (const char *)(sp + 1);
        size_t clen = l - hlen - 1;
        size_t m = (mode == 1 && clen < rlen) ? clen : rlen;
        if (clen >= m && memcmp(ref, refname, m) == 0) {
            bool match;
            if (mode == 0) {
                source_hash_alg a = alg != 0 ? (source_hash_alg)alg
                    : (hlen == SOURCE_OID_SHA256_RAWSZ * 2 ? SOURCE_HASH_SHA256 : SOURCE_HASH_SHA1);
                match = clen == rlen && source_oid_from_hex((const char *)line, hlen, a, oid_out) == SOURCE_OK;
            } else {
                match = mode != 1 || (clen != rlen && (clen > rlen ? ref[m] : refname[m]) == '/');
            }
            if (match) {
                found = SOURCE_OK;
                break;
            }
        }
    }
    free(raw);
    return found;
}

SOURCE_UTIL_COLD bool source_has_complex_wildmatch(const char *p, size_t len, bool icase) {
    bool in_b = false;
    for (size_t i = 0; i < len; i++) {
        char c = p[i];
        char nxt = i + 1 < len ? p[i + 1] : '\0';
        if (c == '\\') {
            if (i + 1 >= len || p[++i] == '/') {
                return true;
            }
        } else if (c == '/' && (in_b || nxt == '/')) {
            return true;
        } else if (c == '[') {
            if (icase || (in_b && (nxt == ':' || nxt == '=' || nxt == '.'))) {
                return true;
            }
            if (!in_b) {
                in_b = true;
                if (nxt == '!' || nxt == '^') {
                    i++;
                }
                if (i + 1 < len && p[i + 1] == ']') {
                    i++;
                }
            }
        } else if (c == ']') {
            in_b = false;
        }
    }
    return false;
}

SOURCE_UTIL_COLD void source_free_pattern_rules(source_pattern_rule *rules, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free(rules[i].pat);
    }
    free(rules);
}

SOURCE_UTIL_COLD int source_parse_pattern_rules(
    const uint8_t *raw,
    size_t len,
    unsigned flags,
    source_pattern_rule **rules_out,
    size_t *count_out,
    bool *has_empty_slash_out
) {
    bool sparse = (flags & SOURCE_RULE_SPARSE_MODE) != 0u;
    *rules_out = NULL;
    *count_out = 0;
    if (has_empty_slash_out != NULL) {
        *has_empty_slash_out = false;
    }
    source_pattern_rule *rules = NULL;
    size_t count = 0;
    size_t cap = 0;
    size_t i = (sparse && len >= 3 && memcmp(raw, "\xef\xbb\xbf", 3) == 0) ? 3 : 0;
    const uint8_t *lp = NULL;
    size_t l = 0;
    while (source_next_line(raw, len, &i, &lp, &l)) {
        const uint8_t *p = lp;
        size_t n = l;
        while (n > 0 && (p[n - 1] == ' ' || (!sparse && p[n - 1] == '\t'))) {
            size_t j = n - 1;
            while (j > 0 && p[j - 1] == '\\') {
                j--;
            }
            if (((n - 1 - j) & 1u) != 0u) {
                break;
            }
            n--;
        }
        if (n == 0 || p[0] == '#' || (!sparse && n >= SOURCE_PATH_MAX)) {
            continue;
        }
        unsigned rf = p[0] == '!' ? 1u : 0u;
        if (rf != 0u || (!sparse && n >= 2 && p[0] == '\\' && (p[1] == '#' || p[1] == '!'))) {
            p++;
            n--;
        }
        if (n == 0) {
            continue;
        }
        while (n > 0 && p[n - 1] == '/') {
            rf |= 4u;
            n--;
            if (sparse) {
                break;
            }
        }
        while (n > 0 && p[0] == '/') {
            rf |= 2u;
            p++;
            n--;
            if (sparse) {
                break;
            }
        }
        if (n == 0) {
            if (has_empty_slash_out != NULL) {
                *has_empty_slash_out = true;
            }
            continue;
        }
        char *pat = source_strdup_n((const char *)p, n);
        if (pat == NULL || !source_vec_grow((void **)&rules, &cap, count + 1, sizeof(*rules), 32)) {
            free(pat);
            if (!sparse) {
                source_free_pattern_rules(rules, count);
                return SOURCE_ERR_NOMEM;
            }
            break;
        }
        if (!sparse) {
            char *w = pat;
            for (size_t k = 0; k < n; k++) {
                if (pat[k] == '\\' && k + 1 < n && (pat[k + 1] == ' ' || pat[k + 1] == '\t')) {
                    k++;
                }
                *w++ = pat[k];
            }
            *w = '\0';
            n = (size_t)(w - pat);
        }
        if ((flags & SOURCE_RULE_IGNORE_CASE) != 0u) {
            source_ascii_tolower_buf(pat, n);
        }
        source_pattern_rule *r = &rules[count++];
        r->pat = pat;
        r->pat_len = n;
        r->negated = (rf & 1u) != 0u;
        r->leading_slash = (rf & 2u) != 0u;
        r->anchored = r->leading_slash || memchr(pat, '/', n) != NULL;
        r->dir_only = (rf & 4u) != 0u;
    }
    *rules_out = rules;
    *count_out = count;
    return SOURCE_OK;
}
