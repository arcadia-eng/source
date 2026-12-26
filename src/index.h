#ifndef SOURCE_INDEX_H
#define SOURCE_INDEX_H

#include "source.h"
#include <time.h>

#define SOURCE_CE_NAMEMASK 0x0fffu
#define SOURCE_CE_STAGEMASK 0x3000u
#define SOURCE_CE_EXTENDED 0x4000u
#define SOURCE_CE_VALID 0x8000u
#define SOURCE_CE_EXT_SKIP_WORKTREE 0x4000u
#define SOURCE_CE_EXT_INTENT_TO_ADD 0x2000u

typedef struct {
    uint32_t ctime_sec;
    uint32_t ctime_nsec;
    uint32_t mtime_sec;
    uint32_t mtime_nsec;
    uint32_t dev;
    uint32_t ino;
    uint32_t mode;
    uint32_t uid;
    uint32_t gid;
    uint32_t file_size;
    source_oid oid;
    uint16_t flags;
    uint16_t ext_flags;
    const char *path;
    uint32_t path_len;
    size_t offset;
} source_index_entry;

typedef struct {
    uint32_t version;
    struct timespec index_mtime;
    bool has_root_tree;
    source_oid root_tree_oid;
    bool has_split_or_sparse;
    bool has_unmerged;
    source_index_entry *entries;
    size_t count;
    source_arena arena;
    uint8_t *mmap_base;
    size_t mmap_len;
    size_t entries_end;
} source_index;

int source_index_read(const char *path, source_hash_alg alg, source_index *idx);
bool source_index_verified(const source_index *idx, source_hash_alg alg);
void source_index_free(source_index *idx);
bool source_oid_is_empty_blob(const source_oid *oid);
bool source_index_entry_is_certifiable(const source_index_entry *e, const struct timespec *index_mtime);
bool source_index_entry_matches_stat_ex(const source_index_entry *e, const struct stat *st, bool trust_ctime, bool file_mode, bool check_size);
bool source_index_entry_matches_stat(const source_index_entry *e, const struct stat *st, bool trust_ctime, bool file_mode);
void source_index_entry_set_stat(source_index_entry *e, const struct stat *st);

int source_index_write_locked(int fd, source_hash_alg alg, const source_index *idx, bool cache_tree);
int source_index_refresh_locked(int fd, source_hash_alg alg, const source_index *idx, bool *publish);
typedef int source_store_tree(const source_oid *oid, const source_buf *raw);
int source_index_build_tree(const source_index *idx, source_hash_alg alg, source_store_tree *store, source_oid *oid);

int source_index_write(
    const char *path,
    int version,
    source_hash_alg alg,
    const source_index_entry *entries,
    size_t count,
    bool emit_cache_tree
);

#endif
