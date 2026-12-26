#ifndef SOURCE_H
#define SOURCE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/types.h>

#define SOURCE_VERSION "0.3.0"
#define SOURCE_OID_MAX_RAWSZ 32
#define SOURCE_OID_MAX_HEXSZ 64
#define SOURCE_OID_SHA1_RAWSZ 20
#define SOURCE_OID_SHA256_RAWSZ 32
#define SOURCE_PATH_MAX 4096

typedef enum {
    SOURCE_HASH_SHA1 = 1,
    SOURCE_HASH_SHA256 = 2
} source_hash_alg;

typedef struct {
    uint8_t bytes[SOURCE_OID_MAX_RAWSZ];
    uint8_t len;
} source_oid;

typedef enum {
    SOURCE_OK = 0,
    SOURCE_ERR_GENERIC = -1,
    SOURCE_ERR_NOMEM = -2,
    SOURCE_ERR_IO = -3,
    SOURCE_ERR_FORMAT = -4,
    SOURCE_ERR_NOTFOUND = -5,
    SOURCE_ERR_UNSUPPORTED = -6,
    SOURCE_ERR_EXISTS = -7,
    SOURCE_ERR_FALLBACK = -8,
    SOURCE_ERR_SIGNAL = -9
} source_err;

typedef enum {
    SOURCE_VERIFY_STAT = 0,
    SOURCE_VERIFY_HASH = 1
} source_verify_mode;

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} source_buf;

typedef struct source_arena_block {
    struct source_arena_block *next;
    size_t used;
    size_t cap;
    uint8_t data[];
} source_arena_block;

typedef struct {
    source_arena_block *head;
    size_t default_block_size;
} source_arena;

typedef struct {
    int index_version;
    bool index_version_explicit;
    bool ignore_case;
    bool quote_path;
    bool file_mode;
    bool trust_ctime;
    bool symlinks;
    bool autocrlf;
    bool autocrlf_input;
    bool eol_crlf;
    bool sparse_checkout;
    bool sparse_checkout_cone;
    bool is_bare;
    bool auto_include;
    bool worktree_config;
    bool relative_worktrees;
    bool has_reftable;
    bool has_include_if;
    bool has_fsmonitor;
    bool has_config_hooks;
    bool has_content_filter;
    bool has_promisor;
    source_hash_alg hash_alg;
    char hooks_path[SOURCE_PATH_MAX];
    char attributes_file[SOURCE_PATH_MAX];
    char excludes_file[SOURCE_PATH_MAX];
} source_config;

typedef struct {
    const char *dest_path;
    const char *commit_ish;
    const char *new_branch;
    const char *lock_reason;
    int force;
    bool force_branch;
    bool detach;
    bool no_checkout;
    bool lock;
    bool orphan;
    bool quiet;
    bool tracking_explicit;
    bool relative_paths_explicit;
    bool relative_paths_value;
    bool include_explicit;
    bool include_ignored;
    bool require_cow;
    bool json_output;
    int index_version_override;
    source_verify_mode verify_mode;
    int orig_argc;
    char **orig_argv;
} source_add_opts;

typedef struct {
    uint64_t cloned_files;
    uint64_t dir_cloned_subtrees;
    uint64_t oid_donor_matches;
    uint64_t dedup_cloned_files;
    uint64_t materialized_files;
    uint64_t symlink_files;
    uint64_t gitlink_entries;
    uint64_t attr_fallback_files;
    uint64_t zero_byte_files;
    uint64_t skipped_sparse_files;
    uint64_t included_entries;
    double ms_preflight;
    double ms_plan;
    double ms_register;
    double ms_materialize;
    double ms_index;
    double ms_total;
    char fallback_reason[256];
} source_stats;

static inline size_t source_oid_rawsz(source_hash_alg alg) {
    return alg == SOURCE_HASH_SHA256 ? SOURCE_OID_SHA256_RAWSZ : SOURCE_OID_SHA1_RAWSZ;
}

static inline size_t source_oid_hexsz(source_hash_alg alg) {
    return source_oid_rawsz(alg) * 2;
}

#endif
