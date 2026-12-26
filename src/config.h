#ifndef SOURCE_CONFIG_H
#define SOURCE_CONFIG_H

#include "hash.h"
#include <time.h>

typedef enum {
    SOURCE_ASM_TRUE = 0,
    SOURCE_ASM_FALSE = 1,
    SOURCE_ASM_ALWAYS = 2,
    SOURCE_ASM_SIMPLE = 3,
    SOURCE_ASM_INHERIT = 4
} source_auto_setup_merge;

typedef struct {
    source_auto_setup_merge auto_setup_merge;
    bool log_all_ref_updates_explicit;
    bool log_all_ref_updates;
    bool log_always;
    bool fsync_refs;
    bool unsupported_ref_config;
    bool has_onbranch_include;
    bool has_gitdir_include;
    bool guess_remote;
    bool shared_repository;
    bool has_attr_tree;
    bool has_worktree;
    bool common_bare;
    bool has_worktree_rel_include;
    bool has_custom_fetch;
    bool ignore_stat;
    bool split_index;
    bool clean_require_force;
    bool has_invalid_config;
    bool needs_git_ident;
    char repository_version[256];
    char user_name[256];
    char user_email[256];
    char default_remote[256];
    char configured_remotes[512];
    size_t configured_remotes_len;
} source_config_extra;

typedef struct {
    char *next;
    const char *section, *sub, *key, *value;
} source_config_cursor;

bool source_ident_date(source_buf *out, const char *date, time_t now);
bool source_reflog_ident(const source_config_extra *cfg, source_buf *ident);
bool source_committer_ident(const source_config_extra *cfg, source_buf *ident);
typedef bool source_config_visit(const char *section, const char *sub, const char *key, const char *value);
int source_config_scan(const char *git_dir, const char *common_dir, source_config *cfg, source_config_extra *extra,
                       const char *branch, const char *only, source_config_visit *visit);
bool source_config_read(source_config_cursor *it);
bool source_config_list(source_buf *list);
char *source_config_next(const source_buf *list, size_t *pos, const char **origin, char **value, source_hash_ctx *auth);
void source_config_init(source_config *cfg);
bool source_config_parse_bool(const char *val, bool fallback);
int source_config_load(
    const char *git_dir,
    const char *common_dir,
    const char *worktree_dir,
    const char *target_branch,
    source_config *cfg,
    source_config_extra *extra
);
int source_config_load_target(
    const char *config_git_dir,
    const char *match_git_dir,
    const char *common_dir,
    const char *worktree_dir,
    const char *target_branch,
    source_config *cfg,
    source_config_extra *extra
);

#endif
