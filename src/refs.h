#ifndef SOURCE_REFS_H
#define SOURCE_REFS_H

#include "source.h"
#include "odb.h"
#include "worktree.h"

bool source_visit_loose_refs(const char *dir, const char *prefix, size_t local_limit,
                             bool (*visit)(void *, const char *, const source_oid *), void *ctx);
bool source_visit_refs(const source_repo *r, source_hash_alg format, const char *prefix,
                       bool (*visit)(void *, const char *, const source_oid *), void *ctx);

bool source_refs_per_worktree(const char *ref);
int source_refs_read_head(const char *git_dir, const char *common_dir, source_hash_alg alg, source_oid *oid_out, char *symref_out, size_t symref_sz);
int source_refs_resolve_ref(const char *git_dir, const char *common_dir, source_hash_alg alg, const char *refname, source_oid *oid_out);
int source_refs_resolve_commitish(
    const char *git_dir,
    const char *common_dir,
    const char *worktree_dir,
    source_odb *odb,
    const char *spec,
    source_oid *commit_oid_out,
    source_oid *tree_oid_out,
    char *resolved_branch_out,
    size_t resolved_branch_sz
);
bool source_refs_take_oid(source_odb *odb, const uint8_t **data, size_t *len, const char *key, source_oid *oid);
int source_refs_peel_tip(source_odb *odb, source_oid *oid);
int source_refs_commit_tree(source_odb *odb, const source_oid *commit_oid, source_oid *tree_oid_out, source_oid *first_parent_out, bool *has_parent_out);
bool source_refs_is_valid_branch_name(const char *branch);
bool source_refs_has_df_conflict(const char *common_dir, const char *full_ref);
bool source_refs_branch_exists(const char *common_dir, const char *branch);
int source_refs_is_ambiguous_name(const char *git_dir, const char *common_dir, source_hash_alg alg, const char *name);
int source_refs_check_worktrees(
    const char *common_dir,
    const char *full_ref,
    bool check_main_head,
    const char *dest,
    bool *locked,
    char *holder
);

typedef struct {
    char *path;
    source_buf lock;
} source_ref_lock;

int source_refs_stage(source_ref_lock *ref, const char *dir, const char *name, const void *data, size_t len);
int source_refs_finish(source_ref_lock *ref, bool publish);
int source_refs_write_branch(const char *common_dir, const char *full_ref, const source_oid *oid, bool allow_overwrite);

#endif
