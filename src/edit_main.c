#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "edit.h"
#include "util.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

SOURCE_COLD int source_edit_dispatch(int argc, char **argv) {
    (void)argc;
    (void)argv;
    return -1;
}

SOURCE_COLD int main(int argc, char **argv) {
    for (int fd = 0; fd < 3; fd++) {
        if (fcntl(fd, F_GETFD) < 0 && open("/dev/null", O_RDWR) != fd) {
            return 128;
        }
    }
    int cmd = 1;
    while (cmd < argc && !strncmp(argv[cmd], "-C", 2)) {
        cmd += argv[cmd][2] ? 1 : 2;
    }
    if (cmd >= argc) {
        return 129;
    }
    for (int argi = 1; argi < cmd; argi++) {
        const char *dir = argv[argi][2] != '\0' ? argv[argi] + 2 : argv[++argi];
        if (dir == NULL) {
            return source_error(false, "No directory given for -C.", 129);
        }
        if (dir[0] != '\0' && chdir(dir) != 0) {
            return source_error(false, strerror(errno), 128);
        }
    }
    argv[cmd - 1] = argv[0];
    argv += cmd - 1;
    argc -= cmd - 1;
    int rc = source_edit_dispatch(argc, argv);
    if (rc >= 0) {
        return rc;
    }
    argv[0] = "git";
    execvp("git", argv);
    return 127;
}
