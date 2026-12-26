#define _DARWIN_C_SOURCE
#include "sync.h"
#include "util.h"
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/mount.h>
#include <unistd.h>

#define MONITOR_FUNCTIONS(X) \
    X(CFStringCreateWithFileSystemRepresentation) \
    X(CFArrayCreate) \
    X(CFRelease) \
    X(FSEventStreamCreate) \
    X(FSEventStreamSetDispatchQueue) \
    X(FSEventStreamStart) \
    X(FSEventStreamInvalidate) \
    X(FSEventStreamRelease) \
    X(FSEventStreamFlushSync) \
    X(FSEventStreamStop)

#define DECLARE(name) static typeof(&name) monitor_##name;
MONITOR_FUNCTIONS(DECLARE)
#undef DECLARE

static const CFArrayCallBacks *array_callbacks;

static bool load_monitor(void) {
    void *lib = dlopen("/System/Library/Frameworks/CoreServices.framework/CoreServices", RTLD_LAZY | RTLD_LOCAL);
    if (!lib)
        return false;
#define SLOT(name) {#name, &monitor_##name},
    static const struct {
        const char *name;
        void *slot;
    } symbols[] = {MONITOR_FUNCTIONS(SLOT){"kCFTypeArrayCallBacks", &array_callbacks}};
#undef SLOT
    for (size_t i = 0; i < sizeof(symbols) / sizeof(*symbols); i++) {
        void *symbol = dlsym(lib, symbols[i].name);
        if (!symbol) {
            dlclose(lib);
            return false;
        }
        memcpy(symbols[i].slot, &symbol, sizeof(symbol));
    }
    return true;
}

static FSEventStreamRef stream;
static dispatch_queue_t queue;
static dispatch_semaphore_t observed;
static char runtime_dir[PATH_MAX];
static const char *marker;

static void set_marker(void *path) { marker = path; }

static void receive_events(ConstFSEventStreamRef source, void *context, size_t count, void *paths,
                           const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[]) {
    (void)source;
    (void)ids;
    const char *root = context;
    size_t len = strlen(root);
    bool matched = false;
    for (size_t i = 0; i < count; i++) {
        const char *p = ((char **)paths)[i];
        if ((flags[i] & (kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagRootChanged |
                         kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagUserDropped |
                         kFSEventStreamEventFlagMount | kFSEventStreamEventFlagUnmount |
                         kFSEventStreamEventFlagEventIdsWrapped))) {
            status_event(NULL, 0);
            continue;
        }
        if (source_path_is_within(runtime_dir, p)) {
            if (marker && !strcmp(p, marker)) {
                marker = NULL;
                matched = true;
            }
            continue;
        }
        if (strncmp(p, root, len) || p[len] != '/')
            status_event(NULL, 0);
        else
            status_event(p + len + 1, (flags[i] & kFSEventStreamEventFlagItemIsDir) != 0);
    }
    if (matched)
        dispatch_semaphore_signal(observed);
}

static void release_stream(void) {
    monitor_FSEventStreamRelease(stream);
    stream = NULL;
    if (queue) {
        dispatch_release(queue);
        queue = NULL;
    }
    if (observed) {
        dispatch_release(observed);
        observed = NULL;
    }
}

static int start_stream(const char *root) {
    CFStringRef path = monitor_CFStringCreateWithFileSystemRepresentation(NULL, root);
    if (!path)
        return -1;
    CFStringRef dir = monitor_CFStringCreateWithFileSystemRepresentation(NULL, runtime_dir);
    if (!dir) {
        monitor_CFRelease(path);
        return -1;
    }
    const void *values[] = {path, dir};
    CFArrayRef paths = monitor_CFArrayCreate(NULL, values, 2, array_callbacks);
    monitor_CFRelease(dir);
    monitor_CFRelease(path);
    if (!paths)
        return -1;
    FSEventStreamContext context = {.info = (void *)root};
    stream = monitor_FSEventStreamCreate(NULL, receive_events, &context, paths, kFSEventStreamEventIdSinceNow, 0.0,
                                 kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer |
                                     kFSEventStreamCreateFlagWatchRoot);
    monitor_CFRelease(paths);
    if (!stream)
        return -1;
    dispatch_queue_attr_t attr = dispatch_queue_attr_make_with_qos_class(
        DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0);
    queue = dispatch_queue_create("source.status", attr);
    observed = dispatch_semaphore_create(0);
    if (queue && observed) {
        monitor_FSEventStreamSetDispatchQueue(stream, queue);
        if (monitor_FSEventStreamStart(stream))
            return 0;
        monitor_FSEventStreamInvalidate(stream);
    }
    release_stream();
    return -1;
}

enum { WATCH_LIMIT = 64 };
static struct {
    int fd;
    char *path;
} watches[WATCH_LIMIT];
static size_t watched;
static int changes;

static void clear_watches(void) {
    close(changes);
    while (watched) {
        close(watches[--watched].fd);
        free(watches[watched].path);
    }
}

static bool watch_tree(int parent, const char *name, const char *path, dev_t device) {
    if (watched == WATCH_LIMIT)
        return false;
    int fd = openat(parent, name, O_EVTONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return false;
    size_t i = watched++;
    watches[i].fd = fd;
    watches[i].path = NULL;
    struct stat st;
    if (fstat(fd, &st) || st.st_dev != device)
        return false;
    if (!S_ISDIR(st.st_mode) && (!S_ISREG(st.st_mode) || !(watches[i].path = strdup(path))))
        return false;
    struct kevent event;
    EV_SET(&event, (uintptr_t)fd, EVFILT_VNODE, EV_ADD | EV_CLEAR,
           NOTE_WRITE | NOTE_EXTEND | NOTE_ATTRIB | NOTE_LINK | NOTE_RENAME | NOTE_DELETE | NOTE_REVOKE, 0,
           watches[i].path);
    if (kevent(changes, &event, 1, NULL, 0, NULL))
        return false;
    if (watches[i].path)
        return true;
    DIR *dir = source_opendir_at(fd, ".");
    if (!dir)
        return false;
    bool ok = true;
    while (ok) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            ok = !errno;
            break;
        }
        const char *leaf = entry->d_name;
        if (source_is_dot_dir(leaf) || (!*path && !strcmp(leaf, ".git")))
            continue;
        if (entry->d_type != DT_REG && entry->d_type != DT_DIR) {
            ok = false;
            break;
        }
        char child[PATH_MAX];
        ok = (!*path || !source_path_join(child, sizeof(child), path, leaf)) &&
             watch_tree(fd, leaf, *path ? child : leaf, device);
    }
    closedir(dir);
    return ok;
}

static bool arm_watches(void) {
    struct statfs fs;
    struct stat st;
    if (statfs(".", &fs) || strcmp(fs.f_fstypename, "apfs") || stat(".", &st))
        return false;
    changes = kqueue();
    if (changes < 0)
        return false;
    if (!fcntl(changes, F_SETFD, FD_CLOEXEC) && watch_tree(AT_FDCWD, ".", "", st.st_dev))
        return true;
    clear_watches();
    return false;
}

static int flush_watches(void) {
    struct timespec zero = {0};
    for (size_t i = 0; i <= watched; i++) {
        struct kevent event;
        int n = kevent(changes, NULL, 0, &event, 1, &zero);
        if (n <= 0)
            return n;
        if (!event.udata || (event.flags & (EV_ERROR | EV_EOF)) ||
            (event.fflags & (NOTE_RENAME | NOTE_DELETE | NOTE_REVOKE)))
            break;
        status_event(event.udata, 0);
    }
    clear_watches();
    status_event("", 1);
    return arm_watches() ? 0 : -1;
}

int monitor_start(const char *root, const char *runtime) {
    if (arm_watches())
        return 0;
    if (!load_monitor() || !realpath(runtime, runtime_dir) ||
        strlcat(runtime_dir, "/m-XXXXXX", sizeof(runtime_dir)) >= sizeof(runtime_dir) ||
        !mkdtemp(runtime_dir))
        return -1;
    if (!start_stream(root))
        return 0;
    rmdir(runtime_dir);
    return -1;
}

static bool touch_marker(const char *path) {
    int fd = open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    int rc = close(fd);
    return !unlink(path) && !rc;
}

int monitor_flush(void) {
    if (watched)
        return flush_watches();
    static unsigned long long sequence;
    char path[PATH_MAX];
    int n = snprintf(path, sizeof(path), "%s/barrier.%llu", runtime_dir, ++sequence);
    if (n < 0 || (size_t)n >= sizeof(path))
        return -1;
    dispatch_sync_f(queue, path, set_marker);
    if (touch_marker(path)) {
        monitor_FSEventStreamFlushSync(stream);
        dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC);
        if (!dispatch_semaphore_wait(observed, deadline))
            return 0;
    }
    dispatch_sync_f(queue, NULL, set_marker);
    dispatch_semaphore_wait(observed, DISPATCH_TIME_NOW);
    return -1;
}

void monitor_stop(void) {
    if (watched)
        clear_watches();
    if (!stream)
        return;
    monitor_FSEventStreamStop(stream);
    monitor_FSEventStreamInvalidate(stream);
    dispatch_sync_f(queue, NULL, set_marker);
    release_stream();
    rmdir(runtime_dir);
}
