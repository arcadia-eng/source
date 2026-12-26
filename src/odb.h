#ifndef SOURCE_ODB_H
#define SOURCE_ODB_H

#include "source.h"

#include <pthread.h>

typedef enum {
    SOURCE_OBJ_NONE = 0,
    SOURCE_OBJ_COMMIT = 1,
    SOURCE_OBJ_TREE = 2,
    SOURCE_OBJ_BLOB = 3,
    SOURCE_OBJ_TAG = 4,
    SOURCE_OBJ_OFS_DELTA = 6,
    SOURCE_OBJ_REF_DELTA = 7
} source_obj_type;

typedef struct {
    uint8_t *idx_map;
    size_t idx_len;
    uint8_t *pack_map;
    size_t pack_len;
    uint32_t obj_count;
    uint8_t idx_version;
    bool covered;
    char idx_path[SOURCE_PATH_MAX];
} source_pack;

typedef struct {
    uint8_t *map;
    size_t len;
    uint32_t pack_count;
    const uint8_t *oidf;
    const uint8_t *oidl;
    const uint8_t *ooff;
    const uint8_t *loff;
    size_t loff_len;
    size_t *pack_map_idx;
} source_midx;

typedef struct source_delta_cache_entry source_delta_cache_entry;

#define SOURCE_DELTA_MAX_DEPTH 512
#define SOURCE_DELTA_CACHE_SLOTS 256
#define SOURCE_DELTA_CACHE_MAX_BYTES (16u * 1024u * 1024u)

typedef struct {
    bool indexed;
    bool lazy;
    bool has_promisor_pack;
    bool fixed_packs;
    source_hash_alg hash_alg;
    char **alt_dirs;
    size_t alt_count;
    size_t alt_cap;
    source_pack *packs;
    size_t pack_count;
    size_t pack_cap;
    source_midx *midx;
    pthread_rwlock_t packs_lock;
    uint64_t pack_gen;
    pthread_mutex_t cache_mu;
    size_t cache_bytes;
    size_t cache_count;
    source_delta_cache_entry *cache[SOURCE_DELTA_CACHE_SLOTS];
    char objects_dir[SOURCE_PATH_MAX];
} source_odb;

typedef struct {
    source_obj_type type;
    uint64_t size;
    size_t pos;
    union {
        uint64_t base_offset;
        source_oid base_oid;
    };
} source_pack_header;

int source_decode_varint(const uint8_t *buf, size_t len, size_t *pos, uint64_t *val_out);
int source_odb_pack_header(const uint8_t *map, size_t end, size_t rawsz, uint64_t offset, source_pack_header *hdr);
int source_odb_apply_delta(const uint8_t *base, size_t base_len, const uint8_t *delta, size_t delta_len, uint8_t **out_buf, size_t *out_len);
int source_odb_prepare(source_odb *odb, const char *common_dir, source_hash_alg alg);
int source_odb_index(source_odb *odb);
int source_odb_open(source_odb *odb, const char *common_dir, source_hash_alg alg);
void source_odb_close(source_odb *odb);
bool source_odb_has(const source_odb *odb, const source_oid *oid);
int source_odb_read(source_odb *odb, const source_oid *oid, source_obj_type *type_out, uint8_t **data_out, size_t *len_out);
int source_odb_read_commit(source_odb *odb, const source_oid *oid, uint8_t **data, size_t *len);
int source_odb_read_header(source_odb *odb, const source_oid *oid, source_obj_type *type_out);
int source_odb_blob_size(source_odb *odb, const source_oid *oid, uint64_t *size_out);

#endif
