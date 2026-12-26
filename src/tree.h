#ifndef SOURCE_TREE_H
#define SOURCE_TREE_H

#include "util.h"
#include "index.h"
#include "odb.h"

typedef enum {
    SOURCE_ACT_CLONE_PATH = 0,
    SOURCE_ACT_CLONE_OID = 1,
    SOURCE_ACT_MATERIALIZE = 2,
    SOURCE_ACT_SYMLINK = 3,
    SOURCE_ACT_GITLINK = 4,
    SOURCE_ACT_ATTR_CHECKOUT = 5,
    SOURCE_ACT_SKIP_SPARSE = 6
} source_entry_action;

typedef struct {
    bool loaded;
    dev_t dev;
    source_index index;
    char root_dir[SOURCE_PATH_MAX];
    char index_path[SOURCE_PATH_MAX];
} source_donor_wt;

typedef struct {
    const char *path;
    uint32_t path_len;
    uint32_t dir_len;
    uint32_t mode;
    source_oid oid;
    source_entry_action action;
    uint16_t donor_wt_idx;
    const source_index_entry *donor_entry;
    bool verify_donor;
    bool donor_stat_matches;
    bool case_collision;
    bool has_stat;
    bool materialized;
    struct stat out_stat;
} source_target_entry;

typedef struct {
    source_target_entry *entries;
    size_t count;
    size_t cap;
    source_arena arena;
    bool has_gitattributes;
    bool has_case_collisions;
    size_t attr_checkout_count;
} source_plan;

int source_plan_build(
    const source_config *cfg,
    source_odb *odb,
    const char *common_dir,
    const char *src_git_dir,
    const char *src_wt_dir,
    const source_oid *head_tree_oid,
    const source_oid *target_commit_oid,
    const source_oid *target_tree_oid,
    const source_donor_wt *donors,
    size_t donor_count,
    source_plan *plan
);

#define SOURCE_ATTR_RULE_CHECKOUT 1u
#define SOURCE_ATTR_RULE_TEXT_CLEAN 2u

void source_plan_free(source_plan *plan);
int source_plan_sort_cmp_paths(const char *a, size_t alen, const char *b, size_t blen);
const source_pattern_rule *source_pattern_last_rule(const char *path, bool is_dir, const source_pattern_rule *rules, size_t nrules);
int source_pattern_last_match(const char *path, bool is_dir, const source_pattern_rule *rules, size_t nrules);
bool source_sparse_match_rules(const char *rules_text, size_t rules_len, bool cone, bool ignore_case, const char *path);
unsigned source_attr_blob_rules(const uint8_t *data, size_t len, bool crlf_checkout);

typedef enum {
    SOURCE_ADD, SOURCE_DELETE, SOURCE_MODIFY, SOURCE_MODE_CHANGE, SOURCE_TYPE_CHANGE
} source_change_kind;

typedef struct {
    source_change_kind kind;
    size_t index_pos;
    source_index_entry before, after;
    const source_index_entry *donor;
} source_change;

typedef struct {
    source_change *items;
    size_t count, cap;
    source_arena paths;
} source_diff;

typedef struct {
    uint32_t mode;
    uint8_t bytes[SOURCE_OID_MAX_RAWSZ];
} source_tree_key;

typedef struct {
    uint32_t mode;
    const char *name;
    size_t name_len;
    source_oid oid;
} source_tree_item;

typedef struct {
    uint8_t *buf;
    source_tree_item *items;
    size_t count;
} source_tree;

int source_tree_item_cmp(const void *va, const void *vb);
int source_tree_read(source_odb *odb, const source_oid *oid, source_tree *tree);
void source_tree_free(source_tree *tree);
bool source_paths_disjoint(const source_index *idx, const char **paths, size_t n, const source_diff *diff);
size_t source_index_lower_bound(const source_index *idx, const char *prefix, size_t plen);
bool source_tree_valid(uint8_t *data, size_t len, source_hash_alg alg);
typedef bool (*source_tree_visitor)(void *ctx, const char *path, uint32_t mode, const source_oid *oid);
bool source_tree_visit(source_odb *odb, const source_oid *tree, const char *prefix, bool recursive,
                       source_tree_visitor visit, void *ctx);
bool source_tree_lookup(source_odb *odb, source_oid id, const char *path, source_tree_key *key);
int source_tree_diff(source_odb *odb, const source_oid *from, const source_oid *to, const source_index *idx, source_diff *diff);
void source_diff_free(source_diff *diff);

#endif
