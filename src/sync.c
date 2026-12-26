#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "sync.h"
#include "util.h"
#include <string.h>

SOURCE_COLD int source_switch_main(int argc, char **argv) {
    if (argc < 2 || strcmp(argv[1], "switch")) return 129;
    return source_cmd_switch(argc - 1, argv + 1);
}

