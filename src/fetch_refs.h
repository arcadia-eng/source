#ifndef SOURCE_FETCH_REFS_H
#define SOURCE_FETCH_REFS_H
#include "odb.h"
#include "refs.h"
#include "worktree.h"

typedef struct {
    char remote_ref[512];
    char local_ref[512];
    source_oid new_oid;
    source_oid old_oid;
    bool has_old;
    bool force;
    bool is_tag;
    bool not_for_merge;
} source_fetch_ref_update;

int source_fetch_collect_haves(const source_repo *repo, source_odb *odb, source_hash_alg alg,
                               const char *priority_ref, source_oid *out, size_t max_tips, size_t *count_out);
int source_fetch_verify_connectivity(source_odb *odb, const source_fetch_ref_update *updates, size_t count);
int source_fetch_publish_refs(const source_repo *repo, source_hash_alg alg,
                              const char *remote, const char *display_url,
                              const source_fetch_ref_update *updates, size_t count,
                              bool no_write_fetch_head, bool log_all_ref_updates,
                              int head_lock_fd);
#endif
