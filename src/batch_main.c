#include "edit.h"
#include "util.h"
#include <string.h>

static int dispatch(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "batch")) return source_edit_batch();
    return source_edit_plumbing(argv + 1);
}

int main(int argc, char **argv) {
    return source_helper_main(argc, argv, dispatch);
}
