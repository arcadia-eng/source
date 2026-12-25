#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "odb.h"
#include "inflate.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__clang__)
#define SOURCE_ODB_COLD __attribute__((cold, minsize))
#elif defined(__GNUC__)
#define SOURCE_ODB_COLD __attribute__((cold))
#else
#define SOURCE_ODB_COLD
#endif

static SOURCE_ODB_COLD void unmap_pack(const source_pack *p) {
    if (p->pack_map != NULL) {
        munmap(p->pack_map, p->pack_len);
    }
    if (p->idx_map != NULL) {
        munmap(p->idx_map, p->idx_len);
    }
}

static SOURCE_ODB_COLD bool has_suffix(const char *s, size_t len, const char *suf, size_t slen) {
    return len > slen && strcmp(s + len - slen, suf) == 0;
}

static SOURCE_ODB_COLD size_t find_pack_by_idx_path(const source_odb *odb, const char *idx_path) {
    for (size_t i = 0; i < odb->pack_count; i++) {
        if (strcmp(odb->packs[i].idx_path, idx_path) == 0) {
            return i;
        }
    }
    return SIZE_MAX;
}

static SOURCE_ODB_COLD bool read_fanout(const uint8_t *table, uint32_t *count) {
    uint32_t prev = 0;
    for (size_t i = 0; i < 256; i++) {
        uint32_t cur = source_get_be32(table + i * 4);
        if (cur < prev) {
            return false;
        }
        prev = cur;
    }
    *count = prev;
    return true;
}

static SOURCE_ODB_COLD bool valid_offsets(const uint8_t *offsets, size_t stride, size_t count, size_t large_len) {
    if (large_len % 8 != 0 || large_len / 8 > count) {
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        if (source_get_be32(offsets + i * stride) >= 0x80000000u + large_len / 8) {
            return false;
        }
    }
    return true;
}

static SOURCE_ODB_COLD int map_pack(const source_odb *odb, source_pack *p) {
    size_t rawsz = source_oid_rawsz(odb->hash_alg);
    char *suffix = p->idx_path + strlen(p->idx_path) - 4;
    memcpy(suffix, ".pack", 6);
    int rc = source_mmap_readonly(p->idx_path, 12 + rawsz, &p->pack_map, &p->pack_len, NULL);
    memcpy(suffix, ".idx", 5);
    if (rc != SOURCE_OK) {
        return rc;
    }
    uint32_t version = source_get_be32(p->pack_map + 4);
    if (source_get_be32(p->pack_map) != 0x5041434bu || (version != 2 && version != 3) ||
        source_get_be32(p->pack_map + 8) != p->obj_count ||
        memcmp(p->pack_map + p->pack_len - rawsz, p->idx_map + p->idx_len - 2 * rawsz, rawsz) != 0) {
        munmap(p->pack_map, p->pack_len);
        p->pack_map = NULL;
        return SOURCE_ERR_FORMAT;
    }
    return SOURCE_OK;
}

static SOURCE_ODB_COLD int add_pack_from_dir(source_odb *odb, const char *pack_dir, const char *idx_name, size_t name_len) {
    if (!has_suffix(idx_name, name_len, ".idx", 4)) {
        return SOURCE_OK;
    }
    source_pack *cand = calloc(1, sizeof(*cand));
    if (cand == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    int rc = SOURCE_OK;
    if (source_path_join(cand->idx_path, sizeof(cand->idx_path), pack_dir, idx_name) != SOURCE_OK ||
        find_pack_by_idx_path(odb, cand->idx_path) != SIZE_MAX) {
        goto done;
    }
    size_t ilen = strlen(cand->idx_path);
    if (ilen + 2 > sizeof(cand->idx_path)) {
        goto done;
    }
    if (source_mmap_readonly(cand->idx_path, 1, &cand->idx_map, &cand->idx_len, NULL) != SOURCE_OK) {
        goto done;
    }
    rc = SOURCE_ERR_UNSUPPORTED;
    size_t rawsz = source_oid_rawsz(odb->hash_alg);
    if (cand->idx_len < 256 * 4 + 2 * rawsz) {
        goto done;
    }
    bool v2 = source_get_be32(cand->idx_map) == 0xff744f63u;
    size_t header = v2 ? 8 : 0;
    if ((v2 ? source_get_be32(cand->idx_map + 4) != 2 : odb->hash_alg != SOURCE_HASH_SHA1) ||
        !read_fanout(cand->idx_map + header, &cand->obj_count)) {
        goto done;
    }
    cand->idx_version = v2 ? 2 : 1;
    size_t count = cand->obj_count;
    size_t fixed = header + 256 * 4 + count * (rawsz + (v2 ? 8u : 4u));
    size_t end = cand->idx_len - 2 * rawsz;
    if (fixed > end || (v2 ? !odb->lazy && !valid_offsets(cand->idx_map + fixed - count * 4, 4, count, end - fixed) : fixed != end)) {
        goto done;
    }
    int mapped = odb->lazy ? SOURCE_OK : map_pack(odb, cand);
    if (mapped != SOURCE_OK) {
        if (mapped != SOURCE_ERR_FORMAT) {
            rc = SOURCE_OK;
        }
        goto done;
    }
    if (!source_vec_grow((void **)&odb->packs, &odb->pack_cap, odb->pack_count + 1, sizeof(source_pack), 16)) {
        rc = SOURCE_ERR_NOMEM;
        goto done;
    }
    odb->packs[odb->pack_count++] = *cand;
    free(cand);
    return SOURCE_OK;
done:
    unmap_pack(cand);
    free(cand);
    return rc;
}

static SOURCE_ODB_COLD int scan_pack_dir(source_odb *odb, const char *obj_dir) {
    char *pack_dir = source_path_join_alloc(obj_dir, "pack");
    DIR *d = pack_dir != NULL ? opendir(pack_dir) : NULL;
    int rc = SOURCE_OK;
    if (d != NULL) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL) {
            size_t len = strlen(ent->d_name);
            if (has_suffix(ent->d_name, len, ".promisor", 9)) {
                odb->has_promisor_pack = true;
            }
            rc = add_pack_from_dir(odb, pack_dir, ent->d_name, len);
            if (rc != SOURCE_OK) {
                break;
            }
        }
        closedir(d);
    }
    free(pack_dir);
    return rc;
}

static SOURCE_ODB_COLD void destroy_midx(source_midx *mx) {
    if (mx != NULL) {
        munmap(mx->map, mx->len);
        free(mx->pack_map_idx);
        free(mx);
    }
}

static SOURCE_ODB_COLD void free_midx(source_odb *odb) {
    for (size_t i = 0; i < odb->pack_count; i++) {
        odb->packs[i].covered = false;
    }
    destroy_midx(odb->midx);
    odb->midx = NULL;
}

static SOURCE_ODB_COLD void load_midx(source_odb *odb, const char *obj_dir) {
    char *path_buf = source_path_join_alloc(obj_dir, "pack/multi-pack-index");
    uint8_t *map = NULL;
    size_t len = 0;
    if (path_buf == NULL || source_mmap_readonly(path_buf, 12, &map, &len, NULL) != SOURCE_OK) {
        free(path_buf);
        return;
    }
    source_midx *mx = NULL;
    size_t rawsz = source_oid_rawsz(odb->hash_alg);
    uint8_t want_ver = odb->hash_alg == SOURCE_HASH_SHA256 ? 2 : 1;
    uint8_t chunk_count = map[6];
    size_t table_end = 12u + ((size_t)chunk_count + 1u) * 12u;
    if (source_get_be32(map) != 0x4d494458u || map[4] != 1 ||
        map[5] != want_ver || table_end + rawsz > len) {
        goto fail;
    }
    mx = calloc(1, sizeof(*mx));
    if (mx == NULL) {
        goto fail;
    }
    mx->map = map;
    mx->len = len;
    mx->pack_count = source_get_be32(map + 8);
    const uint8_t *pnam = NULL;
    size_t pnam_len = 0, oidl_len = 0, ooff_len = 0;
    for (uint8_t i = 0; i < chunk_count; i++) {
        const uint8_t *ce = map + 12 + (size_t)i * 12;
        uint64_t off = source_get_be64(ce + 4);
        uint64_t next_off = source_get_be64(ce + 16);
        if (off < table_end || next_off > len - rawsz || next_off < off) {
            goto fail;
        }
        size_t clen = (size_t)(next_off - off);
        const uint8_t *ptr = map + off;
        uint32_t tag = source_get_be32(ce);
        if (tag == 0x504e414du) {
            pnam = ptr;
            pnam_len = clen;
        } else if (tag == 0x4f494446u && clen == 256 * 4) {
            mx->oidf = ptr;
        } else if (tag == 0x4f49444cu) {
            mx->oidl = ptr;
            oidl_len = clen;
        } else if (tag == 0x4f4f4646u) {
            mx->ooff = ptr;
            ooff_len = clen;
        } else if (tag == 0x4c4f4646u) {
            mx->loff = ptr;
            mx->loff_len = clen;
        }
    }
    uint32_t count;
    if (pnam == NULL || mx->oidf == NULL || mx->oidl == NULL || mx->ooff == NULL ||
        !read_fanout(mx->oidf, &count) || oidl_len != count * rawsz || ooff_len != (size_t)count * 8 ||
        (!odb->lazy && mx->loff != NULL && !valid_offsets(mx->ooff + 4, 8, count, mx->loff_len))) {
        goto fail;
    }
    mx->pack_map_idx = malloc((size_t)mx->pack_count * sizeof(size_t));
    if (mx->pack_map_idx == NULL) {
        goto fail;
    }
    char *base = strrchr(path_buf, '/') + 1;
    size_t rem_sz = SOURCE_PATH_MAX - (size_t)(base - path_buf);
    size_t pos = 0;
    for (uint32_t pi = 0; pi < mx->pack_count; pi++) {
        if (pos >= pnam_len) {
            goto fail;
        }
        const char *idx_name = (const char *)(pnam + pos);
        pos += strnlen(idx_name, pnam_len - pos) + 1;
        if (pos > pnam_len) {
            goto fail;
        }
        source_copy_cstr(base, rem_sz, idx_name);
        size_t found = find_pack_by_idx_path(odb, path_buf);
        if (found == SIZE_MAX) {
            goto fail;
        }
        mx->pack_map_idx[pi] = found;
    }
    for (uint32_t pi = 0; pi < mx->pack_count; pi++) {
        odb->packs[mx->pack_map_idx[pi]].covered = odb->lazy;
    }
    odb->midx = mx;
    free(path_buf);
    return;
fail:
    if (mx != NULL) {
        destroy_midx(mx);
    } else {
        munmap(map, len);
    }
    free(path_buf);
}

static SOURCE_ODB_COLD bool dir_has_any_file(const char *dir_path, int depth) {
    if (depth >= 32) {
        return true;
    }
    DIR *d = opendir(dir_path);
    if (d == NULL) {
        return false;
    }
    struct dirent *ent;
    bool found = false;
    while ((ent = readdir(d)) != NULL) {
        if (source_is_dot_dir(ent->d_name)) {
            continue;
        }
        char *child = source_path_join_alloc(dir_path, ent->d_name);
        struct stat st;
        found = child == NULL || stat(child, &st) != 0 || !S_ISDIR(st.st_mode) || dir_has_any_file(child, depth + 1);
        free(child);
        if (found) {
            break;
        }
    }
    closedir(d);
    return found;
}

static SOURCE_ODB_COLD bool has_replace_refs(const char *common_dir) {
    if (getenv("GIT_NO_REPLACE_OBJECTS") != NULL) {
        return false;
    }
    if (getenv("GIT_REPLACE_REF_BASE") != NULL) {
        return true;
    }
    char *rep_dir = source_path_join_alloc(common_dir, "refs/replace");
    bool has = rep_dir == NULL || dir_has_any_file(rep_dir, 0);
    free(rep_dir);
    return has || source_scan_packed_refs(common_dir, "refs/replace/", 2, 0, NULL) != SOURCE_ERR_NOTFOUND;
}

static SOURCE_ODB_COLD bool parse_alt_entry(const char *src, size_t len, bool colon_sep, const char **next_out, char *out, size_t out_sz) {
    size_t pos = 0;
    size_t opos = 0;
    if (len == 0 || src[0] != '"') {
        while (pos < len && (!colon_sep || src[pos] != ':')) {
            pos++;
        }
        if (pos >= out_sz) {
            return false;
        }
        memcpy(out, src, pos);
        opos = pos;
        goto done;
    }
    pos = 1;
    while (pos < len) {
        char c = src[pos++];
        if (c == '"') {
            if (opos >= out_sz || (colon_sep && pos < len && src[pos] != ':')) {
                return false;
            }
            goto done;
        }
        char emit = c;
        if (c == '\\') {
            if (pos >= len) {
                return false;
            }
            char e = src[pos++];
            if (e >= '0' && e <= '7') {
                unsigned v = (unsigned)(e - '0');
                for (int k = 0; k < 2 && pos < len && src[pos] >= '0' && src[pos] <= '7'; k++) {
                    v = (v << 3) | (unsigned)(src[pos++] - '0');
                }
                emit = (char)(v & 0xffu);
            } else {
                static const char k_ef[] = "abfnrtv";
                static const char k_et[] = "\a\b\f\n\r\t\v";
                const char *hit = strchr(k_ef, (int)e);
                emit = hit != NULL ? k_et[hit - k_ef] : e;
            }
        }
        if (opos + 1 >= out_sz) {
            return false;
        }
        out[opos++] = emit;
    }
    return false;
done:
    out[opos] = '\0';
    if (next_out != NULL) {
        *next_out = src + pos + (colon_sep && pos < len && src[pos] == ':' ? 1 : 0);
    }
    return true;
}

static SOURCE_ODB_COLD int load_alternates_rec(source_odb *odb, const char *obj_dir, int depth, const char *root_key, char *tmp);

static SOURCE_ODB_COLD int register_alternate_dir(source_odb *odb, const char *resolved, int depth, const char *root_key, char *tmp) {
    const char *key = source_path_realpath(resolved, tmp, SOURCE_PATH_MAX) == SOURCE_OK ? tmp : resolved;
    if (strcmp(root_key, key) == 0) {
        return SOURCE_OK;
    }
    for (size_t i = 0; i < odb->alt_count; i++) {
        if (strcmp(odb->alt_dirs[i], key) == 0) {
            return SOURCE_OK;
        }
    }
    if (!source_vec_grow((void **)&odb->alt_dirs, &odb->alt_cap, odb->alt_count + 1, sizeof(char *), 8)) {
        return SOURCE_ERR_NOMEM;
    }
    char *owned = strdup(key);
    if (owned == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    odb->alt_dirs[odb->alt_count++] = owned;
    int rc = scan_pack_dir(odb, owned);
    if (rc == SOURCE_OK) {
        rc = load_alternates_rec(odb, owned, depth + 1, root_key, tmp);
    }
    return rc;
}

static SOURCE_ODB_COLD int load_alternates_rec(source_odb *odb, const char *obj_dir, int depth, const char *root_key, char *tmp) {
    uint8_t *raw = NULL;
    size_t len = 0;
    if (depth >= 5 || source_read_joined_file(obj_dir, "info/alternates", &raw, &len) != SOURCE_OK) {
        return SOURCE_OK;
    }
    int rc = SOURCE_OK;
    size_t i = 0;
    const uint8_t *lp = NULL;
    size_t l = 0;
    while (rc == SOURCE_OK && source_next_line(raw, len, &i, &lp, &l)) {
        if (l == 0 || lp[0] == '#' || !parse_alt_entry((const char *)lp, l, false, NULL, tmp, SOURCE_PATH_MAX) || tmp[0] == '\0') {
            continue;
        }
        if (source_path_join_rel(obj_dir, tmp, tmp + SOURCE_PATH_MAX, SOURCE_PATH_MAX)) {
            rc = register_alternate_dir(odb, tmp + SOURCE_PATH_MAX, depth, root_key, tmp);
        }
    }
    free(raw);
    return rc;
}

static SOURCE_ODB_COLD int load_alternates(source_odb *odb) {
    char *mem = malloc(SOURCE_PATH_MAX * 3u);
    if (mem == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    char *root_key = mem;
    char *tmp = mem + SOURCE_PATH_MAX;
    if (source_path_realpath(odb->objects_dir, root_key, SOURCE_PATH_MAX) != SOURCE_OK) {
        source_copy_cstr(root_key, SOURCE_PATH_MAX, odb->objects_dir);
    }
    int rc = SOURCE_OK;
    const char *p = source_getenv_nonempty("GIT_ALTERNATE_OBJECT_DIRECTORIES");
    char *entry = tmp + SOURCE_PATH_MAX;
    while (p != NULL && *p != '\0' && rc == SOURCE_OK) {
        if (!parse_alt_entry(p, strlen(p), true, &p, entry, SOURCE_PATH_MAX)) {
            rc = SOURCE_ERR_UNSUPPORTED;
            break;
        }
        if (entry[0] != '\0') {
            rc = entry[0] != '/' ? SOURCE_ERR_UNSUPPORTED : register_alternate_dir(odb, entry, 0, root_key, tmp);
        }
    }
    if (rc == SOURCE_OK) {
        rc = load_alternates_rec(odb, odb->objects_dir, 0, root_key, tmp);
    }
    free(mem);
    return rc;
}

SOURCE_ODB_COLD int source_odb_prepare(source_odb *odb, const char *common_dir, source_hash_alg alg) {
    memset(odb, 0, sizeof(*odb));
    odb->hash_alg = alg;
    odb->lazy = true;
    if (has_replace_refs(common_dir)) {
        return SOURCE_ERR_UNSUPPORTED;
    }
    const char *env_obj_dir = getenv("GIT_OBJECT_DIRECTORY");
    if (env_obj_dir != NULL) {
        if (env_obj_dir[0] != '/') {
            return SOURCE_ERR_UNSUPPORTED;
        }
        if (strlen(env_obj_dir) >= sizeof(odb->objects_dir)) {
            return SOURCE_ERR_FORMAT;
        }
        source_copy_cstr(odb->objects_dir, sizeof(odb->objects_dir), env_obj_dir);
    } else if (source_path_join(odb->objects_dir, sizeof(odb->objects_dir), common_dir, "objects") != SOURCE_OK) {
        return SOURCE_ERR_FORMAT;
    }
    if (pthread_mutex_init(&odb->cache_mu, NULL) != 0) {
        return SOURCE_ERR_GENERIC;
    }
    if (pthread_rwlock_init(&odb->packs_lock, NULL) != 0) {
        pthread_mutex_destroy(&odb->cache_mu);
        return SOURCE_ERR_GENERIC;
    }
    return SOURCE_OK;
}

SOURCE_ODB_COLD int source_odb_index(source_odb *odb) {
    if (odb->indexed)
        return SOURCE_OK;
    int rc = scan_pack_dir(odb, odb->objects_dir);
    if (rc == SOURCE_OK) {
        load_midx(odb, odb->objects_dir);
        rc = load_alternates(odb);
    }
    odb->indexed = rc == SOURCE_OK;
    return rc;
}

SOURCE_ODB_COLD int source_odb_open(source_odb *odb, const char *common_dir, source_hash_alg alg) {
    int rc = source_odb_prepare(odb, common_dir, alg);
    if (rc)
        return rc;
    odb->lazy = false;
    rc = source_odb_index(odb);
    if (rc != SOURCE_OK) {
        source_odb_close(odb);
    }
    return rc;
}

SOURCE_ODB_COLD void source_odb_close(source_odb *odb) {
    for (size_t i = 0; i < odb->alt_count; i++) {
        free(odb->alt_dirs[i]);
    }
    free(odb->alt_dirs);
    for (size_t i = 0; i < odb->pack_count; i++) {
        unmap_pack(&odb->packs[i]);
    }
    free_midx(odb);
    free(odb->packs);
    for (size_t i = 0; i < SOURCE_DELTA_CACHE_SLOTS; i++) {
        free(odb->cache[i].data);
    }
    pthread_rwlock_destroy(&odb->packs_lock);
    pthread_mutex_destroy(&odb->cache_mu);
    memset(odb, 0, sizeof(*odb));
}

static bool fanout_bsearch(const uint8_t *fanout, const uint8_t *table, size_t stride, size_t oid_off, const source_oid *oid, uint32_t *idx_out) {
    uint8_t first = oid->bytes[0];
    uint32_t lo = first == 0 ? 0 : source_get_be32(fanout + ((size_t)first - 1) * 4);
    uint32_t hi = source_get_be32(fanout + (size_t)first * 4);
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        int cmp = memcmp(table + (size_t)mid * stride + oid_off, oid->bytes, oid->len);
        if (cmp == 0) {
            *idx_out = mid;
            return true;
        }
        if (cmp < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return false;
}

static uint64_t decode_pack_off(uint32_t off, const uint8_t *large, size_t large_len) {
    size_t i = off & 0x7fffffffu;
    if (large == NULL || i == off) {
        return off;
    }
    return i < large_len / 8 ? source_get_be64(large + i * 8) : UINT64_MAX;
}

static bool lookup_in_idx(const source_pack *p, const source_oid *oid, uint64_t *offset_out) {
    size_t rawsz = oid->len;
    uint32_t mid = 0;
    if (p->idx_version == 1) {
        if (rawsz != SOURCE_OID_SHA1_RAWSZ ||
            !fanout_bsearch(p->idx_map, p->idx_map + 256 * 4, 24, 4, oid, &mid)) {
            return false;
        }
        *offset_out = (uint64_t)source_get_be32(p->idx_map + 256 * 4 + (size_t)mid * 24);
        return true;
    }
    const uint8_t *oids = p->idx_map + 8 + 256 * 4;
    if (!fanout_bsearch(p->idx_map + 8, oids, rawsz, 0, oid, &mid)) {
        return false;
    }
    const uint8_t *off32 = oids + (size_t)p->obj_count * (rawsz + 4);
    const uint8_t *off64 = off32 + (size_t)p->obj_count * 4;
    *offset_out = decode_pack_off(source_get_be32(off32 + (size_t)mid * 4), off64,
                                  p->idx_len - 2 * rawsz - (size_t)(off64 - p->idx_map));
    return true;
}

static bool lookup_in_midx(const source_odb *odb, const source_oid *oid, size_t *pack_idx_out, uint64_t *offset_out) {
    const source_midx *mx = odb->midx;
    uint32_t mid = 0;
    if (mx == NULL || !fanout_bsearch(mx->oidf, mx->oidl, oid->len, 0, oid, &mid)) {
        return false;
    }
    const uint8_t *ent = mx->ooff + (size_t)mid * 8;
    uint32_t pid = source_get_be32(ent);
    if (pid >= mx->pack_count) {
        return false;
    }
    *pack_idx_out = mx->pack_map_idx[pid];
    *offset_out = decode_pack_off(source_get_be32(ent + 4), mx->loff, mx->loff_len);
    return true;
}

static source_delta_cache_entry *cache_find(source_odb *odb, uint32_t pack_idx, uint64_t offset, size_t *free_out) {
    size_t free_idx = SIZE_MAX;
    for (size_t i = 0; i < SOURCE_DELTA_CACHE_SLOTS; i++) {
        source_delta_cache_entry *e = &odb->cache[i];
        if (e->data == NULL) {
            free_idx = i;
        } else if (e->pack_idx == pack_idx && e->offset == offset) {
            e->stamp = ++odb->cache_clock;
            return e;
        }
    }
    if (free_out != NULL) {
        *free_out = free_idx;
    }
    return NULL;
}

static bool cache_get(source_odb *odb, uint32_t pack_idx, uint64_t offset, source_obj_type *type_out, uint8_t **data_out, size_t *len_out) {
    pthread_mutex_lock(&odb->cache_mu);
    source_delta_cache_entry *e = cache_find(odb, pack_idx, offset, NULL);
    bool hit = false;
    if (e != NULL) {
        uint8_t *copy = (uint8_t *)source_strdup_n((const char *)e->data, e->len);
        if (copy != NULL) {
            *type_out = e->type;
            *data_out = copy;
            *len_out = e->len;
            hit = true;
        }
    }
    pthread_mutex_unlock(&odb->cache_mu);
    return hit;
}

static void cache_put(source_odb *odb, uint32_t pack_idx, uint64_t offset, source_obj_type type, const uint8_t *data, size_t len) {
    if (len > 512u * 1024u) {
        return;
    }
    pthread_mutex_lock(&odb->cache_mu);
    size_t victim = SIZE_MAX;
    if (cache_find(odb, pack_idx, offset, &victim) != NULL) {
        goto done;
    }
    while (victim == SIZE_MAX || odb->cache_bytes + len > SOURCE_DELTA_CACHE_MAX_BYTES) {
        size_t ev = SIZE_MAX;
        for (size_t i = 0; i < SOURCE_DELTA_CACHE_SLOTS; i++) {
            if (odb->cache[i].data != NULL && (ev == SIZE_MAX || odb->cache[i].stamp < odb->cache[ev].stamp)) {
                ev = i;
            }
        }
        if (ev == SIZE_MAX) {
            goto done;
        }
        odb->cache_bytes -= odb->cache[ev].len;
        free(odb->cache[ev].data);
        odb->cache[ev].data = NULL;
        victim = ev;
    }
    uint8_t *copy = (uint8_t *)source_strdup_n((const char *)data, len);
    if (copy != NULL) {
        odb->cache[victim] = (source_delta_cache_entry){pack_idx, offset, type, copy, len, ++odb->cache_clock};
        odb->cache_bytes += len;
    }
done:
    pthread_mutex_unlock(&odb->cache_mu);
}

static int decode_delta_hdr(const uint8_t *d, size_t dlen, size_t *pos, uint64_t *base_sz, uint64_t *res_sz) {
    for (int k = 0; k < 2; k++) {
        uint64_t v = 0;
        unsigned shift = 0;
        for (;;) {
            if (*pos >= dlen) {
                return SOURCE_ERR_FORMAT;
            }
            uint8_t b = d[(*pos)++];
            if (shift >= 64 || (shift == 63 && (b & 0x7eu) != 0u)) {
                return SOURCE_ERR_FORMAT;
            }
            v |= (uint64_t)(b & 0x7fu) << shift;
            if ((b & 0x80u) == 0u) {
                break;
            }
            shift += 7;
        }
        *(k == 0 ? base_sz : res_sz) = v;
    }
    return *res_sz >= SIZE_MAX ? SOURCE_ERR_FORMAT : SOURCE_OK;
}

static int apply_delta(const uint8_t *base, size_t base_len, const uint8_t *delta, size_t delta_len, uint8_t **out_buf, size_t *out_len) {
    size_t pos = 0;
    uint64_t expect_base = 0;
    uint64_t result_len_u64 = 0;
    if (decode_delta_hdr(delta, delta_len, &pos, &expect_base, &result_len_u64) != SOURCE_OK ||
        expect_base != (uint64_t)base_len) {
        return SOURCE_ERR_FORMAT;
    }
    size_t result_len = (size_t)result_len_u64;
    uint8_t *out = malloc(result_len + 1);
    if (out == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    size_t out_pos = 0;
    while (pos < delta_len) {
        uint8_t cmd = delta[pos++];
        const uint8_t *src;
        size_t n;
        if ((cmd & 0x80u) != 0u) {
            uint64_t pair[2] = {0, 0};
            for (unsigned b = 0; b < 7; b++) {
                if ((cmd & (1u << b)) != 0u) {
                    if (pos >= delta_len) {
                        goto bad;
                    }
                    pair[b >> 2] |= (uint64_t)delta[pos++] << ((b & 3u) * 8u);
                }
            }
            if (pair[1] == 0) {
                pair[1] = 0x10000u;
            }
            if (pair[0] + pair[1] > base_len) {
                goto bad;
            }
            src = base + pair[0];
            n = (size_t)pair[1];
        } else if (cmd != 0) {
            if (cmd > delta_len - pos) {
                goto bad;
            }
            src = delta + pos;
            n = cmd;
            pos += cmd;
        } else {
            goto bad;
        }
        if (n > result_len - out_pos) {
            goto bad;
        }
        memcpy(out + out_pos, src, n);
        out_pos += n;
    }
    if (out_pos != result_len) {
        goto bad;
    }
    *out_buf = out;
    *out_len = result_len;
    return SOURCE_OK;
bad:
    free(out);
    return SOURCE_ERR_FORMAT;
}

static int parse_pack_entry_hdr(const source_pack *p, size_t end, uint64_t offset, source_obj_type *type_out, uint64_t *size_out, size_t *pos_out) {
    if (offset < 12 || offset >= end) {
        return SOURCE_ERR_FORMAT;
    }
    size_t pos = (size_t)offset;
    uint8_t b = p->pack_map[pos++];
    source_obj_type otype = (source_obj_type)((b >> 4) & 7u);
    uint64_t size = (uint64_t)(b & 0x0fu);
    unsigned shift = 4;
    while ((b & 0x80u) != 0u) {
        if (pos >= end) {
            return SOURCE_ERR_FORMAT;
        }
        b = p->pack_map[pos++];
        if (shift == 60 && b > 15) {
            return SOURCE_ERR_FORMAT;
        }
        size |= (uint64_t)(b & 0x7fu) << shift;
        shift += 7;
    }
    *type_out = otype;
    *size_out = size;
    *pos_out = pos;
    return SOURCE_OK;
}

static int odb_query_by_oid(
    source_odb *odb,
    const source_oid *oid,
    int depth,
    source_obj_type *type_out,
    uint8_t **data_out,
    size_t *len_out,
    uint64_t *size_out
);

static int parse_pack_delta_base(
    const source_pack *p,
    size_t rawsz,
    size_t end,
    source_obj_type otype,
    uint64_t offset,
    size_t *pos_io,
    uint64_t *base_offset_out,
    source_oid *base_oid_out
) {
    size_t pos = *pos_io;
    if (otype == SOURCE_OBJ_OFS_DELTA) {
        if (pos >= end) {
            return SOURCE_ERR_FORMAT;
        }
        uint8_t b = p->pack_map[pos++];
        uint64_t neg = (uint64_t)(b & 0x7fu);
        while ((b & 0x80u) != 0u) {
            if (pos >= end) {
                return SOURCE_ERR_FORMAT;
            }
            b = p->pack_map[pos++];
            neg = ((neg + 1u) << 7) | (uint64_t)(b & 0x7fu);
        }
        if (neg > offset) {
            return SOURCE_ERR_FORMAT;
        }
        *base_offset_out = offset - neg;
    } else if (otype == SOURCE_OBJ_REF_DELTA) {
        if (rawsz > end - pos) {
            return SOURCE_ERR_FORMAT;
        }
        base_oid_out->len = (uint8_t)rawsz;
        memcpy(base_oid_out->bytes, p->pack_map + pos, rawsz);
        pos += rawsz;
    } else {
        return SOURCE_ERR_FORMAT;
    }
    *pos_io = pos;
    return SOURCE_OK;
}

static int read_pack_at_offset(source_odb *odb, size_t pack_idx, uint64_t offset, int depth, source_obj_type *type_out, uint8_t **data_out, size_t *len_out, uint64_t *size_out) {
    if (depth > 512) {
        return SOURCE_ERR_FORMAT;
    }
    if (size_out == NULL && cache_get(odb, (uint32_t)pack_idx, offset, type_out, data_out, len_out)) {
        return SOURCE_OK;
    }
    source_pack *p = &odb->packs[pack_idx];
    if (!p->pack_map && map_pack(odb, p))
        return SOURCE_ERR_IO;
    source_obj_type otype = SOURCE_OBJ_NONE;
    uint64_t size = 0;
    size_t pos = 0;
    size_t rawsz = source_oid_rawsz(odb->hash_alg);
    size_t end = p->pack_len - rawsz;
    if (parse_pack_entry_hdr(p, end, offset, &otype, &size, &pos) != SOURCE_OK) {
        return SOURCE_ERR_FORMAT;
    }
    bool is_base = (otype >= SOURCE_OBJ_COMMIT && otype <= SOURCE_OBJ_TAG);
    if (size_out != NULL && is_base) {
        if (type_out != NULL) {
            *type_out = otype;
        } else if (otype != SOURCE_OBJ_BLOB) {
            return SOURCE_ERR_FORMAT;
        }
        *size_out = size;
        return SOURCE_OK;
    }
    uint64_t base_offset = 0;
    source_oid base_oid = {0};
    if (!is_base && parse_pack_delta_base(p, rawsz, end, otype, offset, &pos, &base_offset, &base_oid) != SOURCE_OK) {
        return SOURCE_ERR_FORMAT;
    }
    if (size_out != NULL && type_out != NULL) {
        return otype == SOURCE_OBJ_OFS_DELTA
            ? read_pack_at_offset(odb, pack_idx, base_offset, depth + 1, type_out, NULL, NULL, size_out)
            : odb_query_by_oid(odb, &base_oid, depth + 1, type_out, NULL, NULL, size_out);
    }
    if (size_out != NULL) {
        uint8_t hdr[32];
        size_t hdr_len = (size_t)size;
        int irc = size <= sizeof(hdr)
            ? source_zlib_inflate_into(p->pack_map + pos, end - pos, hdr, hdr_len)
            : source_zlib_inflate_prefix(p->pack_map + pos, end - pos, hdr, sizeof(hdr), &hdr_len);
        if (irc != SOURCE_OK || (size > sizeof(hdr) && hdr_len < sizeof(hdr))) {
            return SOURCE_ERR_FORMAT;
        }
        size_t dpos = 0;
        uint64_t base_sz = 0;
        return decode_delta_hdr(hdr, hdr_len, &dpos, &base_sz, size_out);
    }
    if (size >= SIZE_MAX) {
        return SOURCE_ERR_FORMAT;
    }
    size_t blen = (size_t)size;
    uint8_t *buf = malloc(blen + 1);
    if (buf == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    int rc = source_zlib_inflate_into(p->pack_map + pos, end - pos, buf, blen);
    uint8_t *res = buf;
    size_t res_len = blen;
    source_obj_type res_type = otype;
    if (rc == SOURCE_OK && !is_base) {
        uint8_t *base = NULL;
        size_t base_len = 0;
        rc = otype == SOURCE_OBJ_OFS_DELTA
            ? read_pack_at_offset(odb, pack_idx, base_offset, depth + 1, &res_type, &base, &base_len, NULL)
            : odb_query_by_oid(odb, &base_oid, depth + 1, &res_type, &base, &base_len, NULL);
        if (rc == SOURCE_OK) {
            rc = apply_delta(base, base_len, buf, blen, &res, &res_len);
            free(base);
        }
    }
    if (!is_base || rc != SOURCE_OK) {
        free(buf);
    }
    if (rc != SOURCE_OK) {
        return rc;
    }
    res[res_len] = 0;
    if (depth > 0) {
        cache_put(odb, (uint32_t)pack_idx, offset, res_type, res, res_len);
    }
    *type_out = res_type;
    *data_out = res;
    *len_out = res_len;
    return SOURCE_OK;
}

static SOURCE_ODB_COLD int parse_loose_header(
    const uint8_t *buf,
    size_t buf_len,
    source_obj_type *type_out,
    uint64_t *size_out,
    size_t *hdr_total_out
) {
    const uint8_t *nul = memchr(buf, '\0', buf_len);
    if (nul == NULL) {
        return SOURCE_ERR_FORMAT;
    }
    size_t hdr_len = (size_t)(nul - buf);
    static const char k_types[] = "commit\0tree\0blob\0tag";
    source_obj_type otype = SOURCE_OBJ_NONE;
    size_t pos = 0;
    const char *tp = k_types;
    for (int i = 0; i < 4; i++) {
        size_t klen = strlen(tp);
        if (hdr_len > klen + 1 && memcmp(buf, tp, klen) == 0 && buf[klen] == ' ') {
            otype = (source_obj_type)(i + 1);
            pos = klen + 1;
            break;
        }
        tp += klen + 1;
    }
    if (otype == SOURCE_OBJ_NONE || (buf[pos] == '0' && pos + 1 < hdr_len)) {
        return SOURCE_ERR_FORMAT;
    }
    uint64_t sz = 0;
    for (; pos < hdr_len; pos++) {
        uint8_t ch = buf[pos];
        if (ch < '0' || ch > '9') {
            return SOURCE_ERR_FORMAT;
        }
        uint64_t digit = (uint64_t)(ch - '0');
        if (sz > (UINT64_MAX - digit) / 10u) {
            return SOURCE_ERR_FORMAT;
        }
        sz = sz * 10u + digit;
    }
    *type_out = otype;
    *size_out = sz;
    *hdr_total_out = hdr_len + 1;
    return SOURCE_OK;
}

static SOURCE_ODB_COLD int query_loose_from_dir(
    const char *obj_dir,
    const char *rel,
    source_obj_type *type_out,
    uint8_t **data_out,
    size_t *len_out,
    uint64_t *size_out
) {
    char *full = source_path_join_alloc(obj_dir, rel);
    if (full == NULL) {
        return SOURCE_ERR_NOTFOUND;
    }
    uint8_t comp_buf[512];
    uint8_t *comp = NULL;
    size_t comp_len = 0;
    int rc;
    errno = 0;
    if (size_out != NULL) {
        ssize_t n = source_read_prefix(full, comp_buf, sizeof(comp_buf));
        rc = n < 0 ? SOURCE_ERR_IO : SOURCE_OK;
        comp = comp_buf;
        comp_len = n < 0 ? 0 : (size_t)n;
    } else {
        rc = source_read_entire_file(full, &comp, &comp_len);
    }
    int err = errno;
    free(full);
    if (rc != SOURCE_OK) {
        return (rc == SOURCE_ERR_IO && (err == ENOENT || err == ENOTDIR || err == EACCES || err == EPERM))
            ? SOURCE_ERR_NOTFOUND : rc;
    }
    uint8_t hdr[64];
    uint8_t *raw = hdr;
    size_t raw_len = 0;
    if (size_out != NULL) {
        rc = comp_len == 0 ? SOURCE_ERR_FORMAT : source_zlib_inflate_prefix(comp, comp_len, hdr, sizeof(hdr), &raw_len);
    } else {
        size_t hint = comp_len <= 16384 ? (comp_len * 4 + 256) : 65536;
        rc = source_zlib_inflate(comp, comp_len, &raw, &raw_len, hint, NULL);
        free(comp);
    }
    if (rc != SOURCE_OK) {
        return rc;
    }
    source_obj_type otype = SOURCE_OBJ_NONE;
    uint64_t declared_size = 0;
    size_t hdr_total = 0;
    rc = parse_loose_header(raw, raw_len, &otype, &declared_size, &hdr_total);
    if (size_out != NULL) {
        if (rc != SOURCE_OK) {
            return rc;
        }
        if (type_out != NULL) {
            *type_out = otype;
        } else if (otype != SOURCE_OBJ_BLOB) {
            return SOURCE_ERR_FORMAT;
        }
        *size_out = declared_size;
        return SOURCE_OK;
    }
    if (rc != SOURCE_OK || (uint64_t)(raw_len - hdr_total) != declared_size) {
        free(raw);
        return SOURCE_ERR_FORMAT;
    }
    size_t payload_len = raw_len - hdr_total;
    if (payload_len > 0) {
        memmove(raw, raw + hdr_total, payload_len);
    }
    raw[payload_len] = 0;
    *type_out = otype;
    *data_out = raw;
    *len_out = payload_len;
    return SOURCE_OK;
}

static void loose_name(const source_oid *oid, char *rel) {
    source_oid_to_hex(oid, rel + 1);
    rel[0] = rel[1];
    rel[1] = rel[2];
    rel[2] = '/';
}

static bool odb_find_in_packs(const source_odb *odb, const source_oid *oid, size_t *pack_idx_out, uint64_t *offset_out) {
    if (lookup_in_midx(odb, oid, pack_idx_out, offset_out)) {
        return true;
    }
    for (size_t i = 0; i < odb->pack_count; i++) {
        if (!odb->packs[i].covered && lookup_in_idx(&odb->packs[i], oid, offset_out)) {
            *pack_idx_out = i;
            return true;
        }
    }
    return false;
}

static int odb_query_by_oid(
    source_odb *odb,
    const source_oid *oid,
    int depth,
    source_obj_type *type_out,
    uint8_t **data_out,
    size_t *len_out,
    uint64_t *size_out
) {
    size_t pack_idx = 0;
    uint64_t offset = 0;
    if (odb_find_in_packs(odb, oid, &pack_idx, &offset)) {
        return read_pack_at_offset(odb, pack_idx, offset, depth, type_out, data_out, len_out, size_out);
    }
    char rel[SOURCE_OID_MAX_HEXSZ + 4];
    loose_name(oid, rel);
    for (size_t i = 0; i <= odb->alt_count; i++) {
        const char *dir = i == 0 ? odb->objects_dir : odb->alt_dirs[i - 1];
        int rc = query_loose_from_dir(dir, rel, type_out, data_out, len_out, size_out);
        if (rc != SOURCE_ERR_NOTFOUND) {
            return rc;
        }
    }
    return SOURCE_ERR_NOTFOUND;
}

static SOURCE_ODB_COLD bool odb_rescan_packs(source_odb *odb, uint64_t seen_gen) {
    pthread_rwlock_wrlock(&odb->packs_lock);
    bool did = odb->pack_gen == seen_gen;
    if (did) {
        for (size_t i = 0; i <= odb->alt_count; i++) {
            (void)scan_pack_dir(odb, i == 0 ? odb->objects_dir : odb->alt_dirs[i - 1]);
        }
        free_midx(odb);
        load_midx(odb, odb->objects_dir);
        odb->pack_gen++;
    }
    pthread_rwlock_unlock(&odb->packs_lock);
    return did;
}

static int odb_query_with_rescan(
    source_odb *odb,
    const source_oid *oid,
    source_obj_type *type_out,
    uint8_t **data_out,
    size_t *len_out,
    uint64_t *size_out
) {
    if (oid->len != source_oid_rawsz(odb->hash_alg)) {
        return SOURCE_ERR_FORMAT;
    }
    bool rescanned = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        pthread_rwlock_rdlock(&odb->packs_lock);
        uint64_t gen = odb->pack_gen;
        int rc = odb_query_by_oid(odb, oid, 0, type_out, data_out, len_out, size_out);
        pthread_rwlock_unlock(&odb->packs_lock);
        if (rc != SOURCE_ERR_NOTFOUND || attempt == 2 || (attempt == 1 && rescanned)) {
            return rc;
        }
        if (odb_rescan_packs(odb, gen)) {
            rescanned = true;
        }
    }
    return SOURCE_ERR_NOTFOUND;
}

int source_odb_read(source_odb *odb, const source_oid *oid, source_obj_type *type_out, uint8_t **data_out, size_t *len_out) {
    return odb_query_with_rescan(odb, oid, type_out, data_out, len_out, NULL);
}

int source_odb_read_commit(source_odb *odb, const source_oid *oid, uint8_t **data, size_t *len) {
    source_obj_type type = SOURCE_OBJ_NONE;
    int rc = SOURCE_ERR_NOTFOUND;
    if (!odb->indexed) {
        char rel[SOURCE_OID_MAX_HEXSZ + 4];
        loose_name(oid, rel);
        rc = query_loose_from_dir(odb->objects_dir, rel, &type, data, len, NULL);
    }
    if (rc == SOURCE_ERR_NOTFOUND) {
        rc = source_odb_index(odb);
        if (rc == SOURCE_OK) {
            rc = source_odb_read(odb, oid, &type, data, len);
        }
    }
    return rc == SOURCE_OK && type != SOURCE_OBJ_COMMIT ? SOURCE_ERR_FORMAT : rc;
}

int source_odb_read_header(source_odb *odb, const source_oid *oid, source_obj_type *type_out) {
    uint64_t size;
    return odb_query_with_rescan(odb, oid, type_out, NULL, NULL, &size);
}

int source_odb_blob_size(source_odb *odb, const source_oid *oid, uint64_t *size_out) {
    return odb_query_with_rescan(odb, oid, NULL, NULL, NULL, size_out);
}
