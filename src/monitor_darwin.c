#define _DARWIN_C_SOURCE
#include "sync.h"
#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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
    size_t len = strlen(root), runtime_len = strlen(runtime_dir);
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
        if (!strncmp(p, runtime_dir, runtime_len) && (!p[runtime_len] || p[runtime_len] == '/')) {
            if (marker && !strcmp(p, marker)) {
                marker = NULL;
                matched = true;
            }
            continue;
        }
        if (strncmp(p, root, len) || p[len] != '/') {
            status_event(NULL, 0);
            continue;
        }
        status_event(p + len + 1, (flags[i] & kFSEventStreamEventFlagItemIsDir) != 0);
    }
    if (matched)
        dispatch_semaphore_signal(observed);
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
    return -1;
}

int monitor_start(const char *root, const char *runtime) {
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
    if (!stream)
        return;
    monitor_FSEventStreamStop(stream);
    monitor_FSEventStreamInvalidate(stream);
    dispatch_sync_f(queue, NULL, set_marker);
    monitor_FSEventStreamRelease(stream);
    dispatch_release(queue);
    dispatch_release(observed);
    queue = NULL;
    observed = NULL;
    stream = NULL;
    rmdir(runtime_dir);
}
