#define _GNU_SOURCE
#include "sync.h"
#include "util.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>

static int stream_fd;
static char **dirs;
static size_t capacity;

static void clear_watches(void) {
    if (stream_fd > 0) {
        close(stream_fd - 1);
        stream_fd = 0;
    }
    for (size_t i = 0; i < capacity; i++)
        free(dirs[i]);
    free(dirs);
    dirs = NULL;
    capacity = 0;
}

static int watch_dir(const char *path, unsigned depth) {
    if (depth >= 128)
        return -1;
    int wd =
        inotify_add_watch(stream_fd - 1, path,
                          IN_ONLYDIR | IN_DONT_FOLLOW | IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO |
                              IN_MODIFY | IN_ATTRIB | IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF);
    if (wd < 0)
        return -1;
    size_t old = capacity;
    if (!source_vec_grow((void **)&dirs, &capacity, (size_t)wd + 1, sizeof(*dirs), 16))
        return -1;
    memset(dirs + old, 0, (capacity - old) * sizeof(*dirs));
    if (dirs[wd] || !(dirs[wd] = strdup(path)))
        return -1;
    DIR *d = source_opendir_at(AT_FDCWD, path);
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
        if ((e->d_type != DT_DIR && e->d_type != DT_UNKNOWN) ||
            source_is_dot_dir(e->d_name) || !strcmp(e->d_name, ".git"))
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

static bool arm_watches(void) {
    clear_watches();
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0)
        return false;
    stream_fd = fd + 1;
    if (!watch_dir(".", 0))
        return true;
    clear_watches();
    return false;
}

SOURCE_COLD bool monitor_start(const char *, const char *, const char **) {
    return arm_watches();
}

int monitor_flush(void) {
    _Alignas(struct inotify_event) char buf[65536];
    for (;;) {
        ssize_t n = read(stream_fd - 1, buf, sizeof(buf));
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0) {
            if (n < 0 && errno == EAGAIN)
                return 0;
            goto reset;
        }
        for (size_t i = 0; i < (size_t)n;) {
            if ((size_t)n - i < sizeof(struct inotify_event))
                goto reset;
            const struct inotify_event *e = (const void *)(buf + i);
            if (e->len > (size_t)n - i - sizeof(*e) ||
                (e->mask & (IN_Q_OVERFLOW | IN_IGNORED | IN_UNMOUNT | IN_DELETE_SELF | IN_MOVE_SELF)) ||
                !e->len || !memchr(e->name, '\0', e->len) ||
                e->wd < 0 || (size_t)e->wd >= capacity || !dirs[e->wd])
                goto reset;
            i += sizeof(*e) + e->len;
            char path[SOURCE_PATH_MAX];
            if (source_path_join(path, sizeof(path), dirs[e->wd], e->name))
                goto reset;
            if (e->mask & IN_ISDIR) {
                if (!(e->mask & (IN_CREATE | IN_MOVED_TO)))
                    goto reset;
                if (strcmp(e->name, ".git") && watch_dir(path, 0))
                    goto reset;
            }
            status_event(path + 2, (e->mask & IN_ISDIR) != 0);
        }
    }
reset:
    status_event("", 1);
    return arm_watches() ? 0 : -1;
}
