#define _GNU_SOURCE
#include "sync.h"
#include "util.h"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>

static int stream;
static char **dirs;
static size_t capacity;

static int watch_dir(const char *path, unsigned depth) {
    if (depth >= 128)
        return -1;
    int wd =
        inotify_add_watch(stream - 1, path,
                          IN_ONLYDIR | IN_DONT_FOLLOW | IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
                              IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF);
    if (wd < 0)
        return -1;
    size_t old = capacity;
    if (!source_vec_grow((void **)&dirs, &capacity, (size_t)wd + 1, sizeof(*dirs), 16))
        return -1;
    if (capacity > old)
        memset(dirs + old, 0, (capacity - old) * sizeof(*dirs));
    if (dirs[wd] || !(dirs[wd] = strdup(path)))
        return -1;
    DIR *d = opendir(path);
    if (!d)
        return -1;
    int rc = -1;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) {
            rc = errno ? -1 : 0;
            break;
        }
        if (source_is_dot_dir(e->d_name) || !strcmp(e->d_name, ".git"))
            continue;
        if (e->d_type != DT_DIR && e->d_type != DT_UNKNOWN)
            continue;
        char child[SOURCE_PATH_MAX];
        struct stat st;
        if (source_path_join(child, sizeof(child), path, e->d_name) || lstat(child, &st) ||
            (S_ISDIR(st.st_mode) && watch_dir(child, depth + 1)))
            break;
    }
    closedir(d);
    return rc;
}

int monitor_start(const char *root, const char *runtime) {
    (void)root;
    (void)runtime;
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0)
        return -1;
    stream = fd + 1;
    if (watch_dir(".", 0)) {
        monitor_stop();
        return -1;
    }
    return 0;
}

int monitor_flush(void) {
    if (stream <= 0)
        return -1;
    _Alignas(struct inotify_event) char buf[65536];
    for (;;) {
        ssize_t n = read(stream - 1, buf, sizeof(buf));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n < 0 && errno == EAGAIN ? 0 : -1;
        for (size_t i = 0; i < (size_t)n;) {
            if ((size_t)n - i < sizeof(struct inotify_event))
                return -1;
            const struct inotify_event *e = (const void *)(buf + i);
            if (e->len > (size_t)n - i - sizeof(*e))
                return -1;
            i += sizeof(*e) + e->len;
            if ((e->mask & (IN_Q_OVERFLOW | IN_IGNORED | IN_UNMOUNT | IN_DELETE_SELF | IN_MOVE_SELF)) ||
                !e->len || !memchr(e->name, '\0', e->len) ||
                e->wd < 0 || (size_t)e->wd >= capacity || !dirs[e->wd])
                return -1;
            char path[SOURCE_PATH_MAX];
            if (source_path_join(path, sizeof(path), dirs[e->wd], e->name))
                return -1;
            if (e->mask & IN_ISDIR) {
                if (!(e->mask & (IN_CREATE | IN_MOVED_TO)))
                    return -1;
                if (strcmp(e->name, ".git") && watch_dir(path, 0))
                    return -1;
            }
            status_event(path + 2, (e->mask & IN_ISDIR) != 0);
        }
    }
}

void monitor_stop(void) {
    if (stream > 0)
        close(stream - 1);
    stream = 0;
    for (size_t i = 0; i < capacity; i++)
        free(dirs[i]);
    free(dirs);
    dirs = NULL;
    capacity = 0;
}
