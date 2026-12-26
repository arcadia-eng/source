#ifndef SOURCE_WORKTREE_H
#define SOURCE_WORKTREE_H

#include "source.h"

typedef struct {
    bool is_bare;
    char top_level[SOURCE_PATH_MAX];
    char git_dir[SOURCE_PATH_MAX];
    char common_dir[SOURCE_PATH_MAX];
} source_repo;

int source_read_dotgit_gitdir(const char *dir, char *out, size_t out_sz);
bool source_hook_exists_exec(const char *hooks_path, const char *common_dir, const char *top_level, const char *hook_name, char *path_out);
int source_repo_discover(const char *start_dir, source_repo *repo);
int source_cmd_prune(char **argv, bool dry, bool verbose, const char *expire);
int source_cmd_add(const source_add_opts *opts);
int source_cmd_include(const char *dest_wt_path, bool json_output);
int source_cmd_doctor(bool json_output);
int source_refuse_require_cow(bool json_out, const char *reason);

#endif
