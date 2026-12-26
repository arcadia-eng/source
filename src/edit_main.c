#include "edit.h"
#include "util.h"
#include <string.h>

static int dispatch(int argc, char **argv) {
    const char *cmd = argv[1];
    if (!strcmp(cmd, "stage")) return source_edit_stage(argc, argv);
    if (!strcmp(cmd, "commit")) return source_edit_commit(argc - 2, argv + 2);
    if (!strcmp(cmd, "update-ref")) return source_update_ref(argc - 2, argv + 2);
    if (!strcmp(cmd, "reset") || !strcmp(cmd, "restore")) return source_edit_reset(argc - 1, argv + 1);
    if (source_word_index(cmd, "rm\0mv\0clean\0") >= 0) return source_edit_worktree_ops(argc - 1, argv + 1);
    return -1;
}

int main(int argc, char **argv) {
    return source_helper_main(argc, argv, dispatch);
}
