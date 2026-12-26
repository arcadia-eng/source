#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "index.h"
#include "hash.h"
#include "tree.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

_Static_assert(offsetof(source_index_entry, file_size) == 9u * sizeof(uint32_t), "index entry layout");

static void copy_be32_10(void *dst, const void *src) {
    for (size_t i = 0; i < 40; i += 8) {
        uint64_t pair;
        memcpy(&pair, (const uint8_t *)src + i, 8);
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
        pair = __builtin_bswap64(pair);
        pair = (pair >> 32) | (pair << 32);
#endif
        memcpy((uint8_t *)dst + i, &pair, 8);
    }
}

static void parse_tree_ext_root(const uint8_t *data, size_t len, size_t rawsz, source_index *idx) {
    if (len < rawsz + 5 || data[0] || (unsigned)(data[1] - '0') > 9) return;
    const uint8_t *nl = memchr(data, '\n', len - rawsz);
    if (!nl) return;
    idx->root_tree_oid.len = (uint8_t)rawsz;
    memcpy(idx->root_tree_oid.bytes, nl + 1, rawsz);
    idx->has_root_tree = true;
}

int source_index_read(const char *path, source_hash_alg alg, source_index *idx) {
    memset(idx, 0, sizeof(*idx));
    idx->arena = (source_arena){.default_block_size = 262144};

    const char *prev_path = "";
    size_t prev_len = 0;
    size_t rawsz = source_oid_rawsz(alg);
    struct stat st;
    int rc = source_mmap_readonly(path, 12 + rawsz, &idx->mmap_base, &idx->mmap_len, &st);
    if (rc != SOURCE_OK) {
        goto fail;
    }
#if defined(__APPLE__)
    idx->index_mtime = st.st_mtimespec;
#else
    idx->index_mtime = st.st_mtim;
#endif
    size_t file_len = idx->mmap_len;

    const uint8_t *buf = idx->mmap_base;
    rc = SOURCE_ERR_FORMAT;
    if (source_get_be32(buf) != 0x44495243u) {
        goto fail;
    }
    uint32_t ver = source_get_be32(buf + 4);
    uint32_t cnt = source_get_be32(buf + 8);
    if (ver < 2 || ver > 4) {
        rc = SOURCE_ERR_UNSUPPORTED;
        goto fail;
    }
    size_t end_data = file_len - rawsz;
    if (cnt > (end_data - 12) / (40 + rawsz + 3)) {
        goto fail;
    }
    idx->version = ver;
    idx->count = cnt;
    if (cnt > 0) {
        idx->entries = calloc(cnt, sizeof(source_index_entry));
        if (idx->entries == NULL) {
            rc = SOURCE_ERR_NOMEM;
            goto fail;
        }
    }
    size_t fixed = 42 + rawsz;
    size_t pos = 12;

    for (uint32_t i = 0; i < cnt; i++) {
        size_t entry_start = pos;
        if (fixed > end_data - pos) {
            goto fail;
        }
        source_index_entry *e = &idx->entries[i];
        e->offset = pos;
        copy_be32_10(e, buf + pos);
        pos += fixed;
        e->oid.len = (uint8_t)rawsz;
        if (rawsz == SOURCE_OID_SHA1_RAWSZ) memcpy(e->oid.bytes, buf + entry_start + 40, SOURCE_OID_SHA1_RAWSZ);
        else memcpy(e->oid.bytes, buf + entry_start + 40, SOURCE_OID_SHA256_RAWSZ);
        e->flags = source_get_be16(buf + pos - 2);
        if ((e->flags & SOURCE_CE_STAGEMASK) != 0) {
            idx->has_unmerged = true;
        }
        if ((e->flags & SOURCE_CE_EXTENDED) != 0) {
            if (ver < 3 || end_data - pos < 2) {
                goto fail;
            }
            e->ext_flags = source_get_be16(buf + pos);
            pos += 2;
        }
        size_t prefix = 0;
        if (ver == 4) {
            uint64_t strip;
            if (source_decode_varint(buf, end_data, &pos, &strip) || strip > prev_len) {
                goto fail;
            }
            prefix = prev_len - (size_t)strip;
        }
        const char *suffix = (const char *)buf + pos;
        const char *nul = memchr(suffix, 0, end_data - pos);
        if (!nul) {
            goto fail;
        }
        size_t len = (size_t)(nul - suffix);
        if (len >= SOURCE_PATH_MAX - prefix || prefix + len == 0) {
            goto fail;
        }
        e->path_len = (uint32_t)(prefix + len);
        pos = (size_t)((const uint8_t *)nul - buf) + 1;
        if (ver == 4) {
            char *stored = source_arena_alloc(&idx->arena, e->path_len + 1u, 1);
            if (!stored) {
                rc = SOURCE_ERR_NOMEM;
                goto fail;
            }
            memcpy(stored, prev_path, prefix);
            memcpy(stored + prefix, suffix, len + 1);
            e->path = prev_path = stored;
            prev_len = e->path_len;
        } else {
            e->path = suffix;
            pos += (entry_start - pos) & 7u;
            if (pos > end_data) {
                goto fail;
            }
        }
    }
    idx->entries_end = pos;
    while (pos < end_data) {
        if (end_data - pos < 8) {
            goto fail;
        }
        const uint8_t *sig = buf + pos;
        uint32_t tag = source_get_be32(sig);
        uint32_t ext_len = source_get_be32(sig + 4);
        pos += 8;
        if (ext_len > end_data - pos) {
            goto fail;
        }
        if (tag == 0x54524545u) {
            parse_tree_ext_root(buf + pos, ext_len, rawsz, idx);
        } else if (sig[0] < 'A' || sig[0] > 'Z') {
            idx->has_split_or_sparse = true;
        }
        pos += ext_len;
    }

    return SOURCE_OK;
fail:
    source_index_free(idx);
    return rc;
}

bool source_index_verified(const source_index *idx, source_hash_alg alg) {
    if (idx->has_split_or_sparse || idx->has_unmerged) return false;
    size_t n = idx->mmap_len - source_oid_rawsz(alg);
    source_oid sum;
    return !source_hash_buffer(alg, idx->mmap_base, n, &sum) && !memcmp(sum.bytes, idx->mmap_base + n, sum.len);
}

void source_index_free(source_index *idx) {
    free(idx->entries);
    source_arena_free(&idx->arena);
    if (idx->mmap_base != NULL) {
        munmap(idx->mmap_base, idx->mmap_len);
    }
    memset(idx, 0, sizeof(*idx));
}

static uint32_t ce_size_from_stat(off_t sz) {
    uint32_t v = (uint32_t)sz;
    return (v == 0 && sz != 0) ? 0x80000000u : v;
}

static int ts_cmp_u32(uint32_t sec, uint32_t nsec, const struct timespec *ts) {
    uint64_t a = ((uint64_t)sec << 32) | nsec;
    uint64_t b = ((uint64_t)(uint32_t)ts->tv_sec << 32) | (uint32_t)ts->tv_nsec;
    return (a > b) - (a < b);
}

bool source_oid_is_empty_blob(const source_oid *oid) {
    static const uint8_t empty_sha1[SOURCE_OID_SHA1_RAWSZ] = {
        0xe6, 0x9d, 0xe2, 0x9b, 0xb2, 0xd1, 0xd6, 0x43, 0x4b, 0x8b,
        0x29, 0xae, 0x77, 0x5a, 0xd8, 0xc2, 0xe4, 0x8c, 0x53, 0x91
    };
    static const uint8_t empty_sha256[SOURCE_OID_SHA256_RAWSZ] = {
        0x47, 0x3a, 0x0f, 0x4c, 0x3b, 0xe8, 0xa9, 0x36, 0x81, 0xa2, 0x67, 0xe3, 0xb1, 0xe9, 0xa7, 0xdc,
        0xda, 0x11, 0x85, 0x43, 0x6f, 0xe1, 0x41, 0xf7, 0x74, 0x91, 0x20, 0xa3, 0x03, 0x72, 0x18, 0x13
    };
    const uint8_t *want = oid->len == SOURCE_OID_SHA1_RAWSZ ? empty_sha1
        : (oid->len == SOURCE_OID_SHA256_RAWSZ ? empty_sha256 : NULL);
    return want != NULL && memcmp(oid->bytes, want, oid->len) == 0;
}

bool source_index_entry_is_certifiable(const source_index_entry *e, const struct timespec *index_mtime) {
    return (e->flags & (SOURCE_CE_STAGEMASK | SOURCE_CE_VALID)) == 0 &&
           (e->ext_flags & (SOURCE_CE_EXT_SKIP_WORKTREE | SOURCE_CE_EXT_INTENT_TO_ADD)) == 0 &&
           (e->mode == 0100644u || e->mode == 0100755u || e->mode == 0120000u) &&
           (e->ctime_sec | e->ctime_nsec | e->mtime_sec | e->mtime_nsec | e->file_size) != 0 &&
           (e->file_size != 0 || source_oid_is_empty_blob(&e->oid)) &&
           ts_cmp_u32(e->mtime_sec, e->mtime_nsec, index_mtime) < 0 &&
           ts_cmp_u32(e->ctime_sec, e->ctime_nsec, index_mtime) < 0;
}

bool source_index_entry_matches_stat_ex(const source_index_entry *e, const struct stat *st, bool trust_ctime, bool file_mode, bool check_size) {
    if (e->mode == 0120000u) {
        if (!S_ISLNK(st->st_mode)) return false;
    } else if ((e->mode != 0100644u && e->mode != 0100755u) || !S_ISREG(st->st_mode) ||
               (file_mode && ((e->mode ^ st->st_mode) & 0100u))) return false;
    if (st->st_size < 0 ||
        (check_size ? (uint64_t)st->st_size : ce_size_from_stat(st->st_size)) != e->file_size ||
        (((uint32_t)st->st_ino ^ e->ino) | ((uint32_t)st->st_dev ^ e->dev) |
         ((uint32_t)st->st_uid ^ e->uid) | ((uint32_t)st->st_gid ^ e->gid)) != 0) {
        return false;
    }
#if defined(__APPLE__)
    const struct timespec *mt = &st->st_mtimespec;
    const struct timespec *ct = &st->st_ctimespec;
#else
    const struct timespec *mt = &st->st_mtim;
    const struct timespec *ct = &st->st_ctim;
#endif
    return e->mtime_sec == (uint32_t)mt->tv_sec && e->mtime_nsec == (uint32_t)mt->tv_nsec &&
           (!trust_ctime || (e->ctime_sec == (uint32_t)ct->tv_sec && e->ctime_nsec == (uint32_t)ct->tv_nsec));
}

bool source_index_entry_matches_stat(const source_index_entry *e, const struct stat *st, bool trust_ctime, bool file_mode) {
    return source_index_entry_matches_stat_ex(e, st, trust_ctime, file_mode, true);
}

void source_index_entry_set_stat(source_index_entry *e, const struct stat *st) {
#if defined(__APPLE__)
    const struct timespec *mt = &st->st_mtimespec;
    const struct timespec *ct = &st->st_ctimespec;
#else
    const struct timespec *mt = &st->st_mtim;
    const struct timespec *ct = &st->st_ctim;
#endif
    e->ctime_sec = (uint32_t)ct->tv_sec;
    e->ctime_nsec = (uint32_t)ct->tv_nsec;
    e->mtime_sec = (uint32_t)mt->tv_sec;
    e->mtime_nsec = (uint32_t)mt->tv_nsec;
    e->dev = (uint32_t)st->st_dev;
    e->ino = (uint32_t)st->st_ino;
    e->uid = (uint32_t)st->st_uid;
    e->gid = (uint32_t)st->st_gid;
    e->file_size = ce_size_from_stat(st->st_size);
}

typedef struct ct_node ct_node;
struct ct_node {
    const char *name;
    size_t name_len;
    size_t entry_count;
    source_oid tree_oid;
    ct_node *children;
    size_t child_count;
};

static int ct_child_name_cmp(const void *va, const void *vb) {
    const ct_node *a = va, *b = vb;
    return source_plan_sort_cmp_paths(a->name, a->name_len, b->name, b->name_len);
}

static int ct_build_range(
    ct_node *node, const source_index_entry *entries, size_t count,
    size_t start, size_t prefix, size_t depth, source_hash_alg alg, source_store_tree *store
) {
    if (depth >= 256) {
        return SOURCE_ERR_UNSUPPORTED;
    }
    source_buf raw = {0};
    size_t i = start, child_cap = 0;
    int rc = SOURCE_OK;
    while (i < count) {
        const source_index_entry *e = &entries[i];
        if (e->path_len < prefix ||
            (prefix != 0 && memcmp(e->path, entries[start].path, prefix) != 0)) {
            break;
        }
        if ((e->flags & SOURCE_CE_STAGEMASK) != 0 || (e->ext_flags & SOURCE_CE_EXT_INTENT_TO_ADD) != 0) {
            rc = SOURCE_ERR_UNSUPPORTED;
            break;
        }
        const char *name = e->path + prefix;
        size_t len = e->path_len - prefix;
        const char *slash = memchr(name, '/', len);
        const source_oid *oid = &e->oid;
        uint32_t mode = e->mode;
        if (slash != NULL) {
            len = (size_t)(slash - name);
            if (len == 0) {
                rc = SOURCE_ERR_UNSUPPORTED;
                break;
            }
            if (!source_vec_grow((void **)&node->children, &child_cap, node->child_count + 1, sizeof(ct_node), 4)) {
                rc = SOURCE_ERR_NOMEM;
                break;
            }
            ct_node *child = &node->children[node->child_count++];
            *child = (ct_node){.name = name, .name_len = len};
            rc = ct_build_range(child, entries, count, i, prefix + len + 1, depth + 1, alg, store);
            if (rc != SOURCE_OK) {
                break;
            }
            i += child->entry_count;
            mode = 040000u;
            oid = &child->tree_oid;
        } else {
            i++;
        }
        if (source_buf_appendf(&raw, "%o %.*s%c", mode, (int)len, name, '\0') != SOURCE_OK ||
            source_buf_append(&raw, oid->bytes, oid->len) != SOURCE_OK) {
            rc = SOURCE_ERR_NOMEM;
            break;
        }
    }
    node->entry_count = i - start;
    if (rc == SOURCE_OK) {
        rc = source_hash_git_object(alg, "tree", raw.data, raw.len, store != NULL, &node->tree_oid);
        if (!rc && store) rc = store(&node->tree_oid, &raw);
    }
    source_buf_free(&raw);
    if (node->child_count > 1) {
        qsort(node->children, node->child_count, sizeof(ct_node), ct_child_name_cmp);
    }
    return rc;
}

static int ct_finish(ct_node *node, source_buf *out, int rc) {
    if (!rc && out && (source_buf_appendf(out, "%.*s%c%zu %zu\n", (int)node->name_len, node->name, '\0',
                                  node->entry_count, node->child_count) ||
                source_buf_append(out, node->tree_oid.bytes, node->tree_oid.len))) {
        rc = SOURCE_ERR_NOMEM;
    }
    for (size_t i = 0; i < node->child_count; i++) {
        rc = ct_finish(&node->children[i], out, rc);
    }
    free(node->children);
    return rc;
}

int source_index_build_tree(const source_index *idx, source_hash_alg alg, source_store_tree *store, source_oid *oid) {
    ct_node root = {.name = ""};
    int rc = ct_build_range(&root, idx->entries, idx->count, 0, 0, 0, alg, store);
    *oid = root.tree_oid;
    return ct_finish(&root, NULL, rc);
}

static int write_index(
    int fd,
    const char *path,
    int version,
    source_hash_alg alg,
    const source_index_entry *entries,
    size_t count,
    bool emit_cache_tree
) {
    if (version < 2 || version > 4 || count > UINT32_MAX) {
        return SOURCE_ERR_UNSUPPORTED;
    }
    size_t rawsz = source_oid_rawsz(alg);
    source_buf out = {0};
    size_t per_entry = 72 + rawsz;
    if (count > (SIZE_MAX - 12) / per_entry) {
        return SOURCE_ERR_NOMEM;
    }
    int rc = source_buf_reserve(&out, 12 + count * per_entry);
    if (rc != SOURCE_OK) {
        return rc;
    }

    out.len = 12;
    const char *prev_path = "";
    size_t prev_len = 0;

    for (size_t i = 0; i < count; i++) {
        const source_index_entry *e = &entries[i];
        if (source_buf_reserve(&out, 44 + rawsz + 16 + (size_t)e->path_len) != SOURCE_OK) {
            rc = SOURCE_ERR_NOMEM;
            goto done;
        }
        uint8_t *fixed = (uint8_t *)out.data + out.len;
        copy_be32_10(fixed, e);
        memcpy(fixed + 40, e->oid.bytes, rawsz);
        uint16_t flags = (uint16_t)(e->path_len < SOURCE_CE_NAMEMASK ? e->path_len : SOURCE_CE_NAMEMASK);
        flags = (uint16_t)(flags | (e->flags & (SOURCE_CE_STAGEMASK | SOURCE_CE_VALID)));
        size_t flen = 40 + rawsz + 2;
        if (e->ext_flags != 0) {
            if (version == 2) version = 3;
            flags = (uint16_t)(flags | SOURCE_CE_EXTENDED);
            source_put_be16(fixed + 40 + rawsz + 2, e->ext_flags);
            flen += 2;
        }
        source_put_be16(fixed + 40 + rawsz, flags);
        size_t common = 0;
        if (version >= 4) {
            size_t max_c = prev_len < e->path_len ? prev_len : e->path_len;
            while (max_c - common >= 8 && !memcmp(prev_path + common, e->path + common, 8)) common += 8;
            while (common < max_c && prev_path[common] == e->path[common]) common++;
            uint32_t strip = (uint32_t)(prev_len - common);
            uint64_t digits = strip & 127u;
            while ((strip >>= 7) != 0) digits = (digits << 8) | 128u | (--strip & 127u);
            do {
                fixed[flen++] = (uint8_t)digits;
                digits >>= 8;
            } while (fixed[flen - 1] & 128u);
            prev_path = e->path;
            prev_len = e->path_len;
        }
        size_t pad = version < 4 ? (8 - ((flen + e->path_len) & 7u)) : 1u;
        size_t tail = e->path_len - common;
        memcpy(fixed + flen, e->path + common, tail);
        memset(fixed + flen + tail, 0, 8);
        out.len += flen + tail + pad;
    }
    source_put_be32((uint8_t *)out.data, 0x44495243u);
    source_put_be32((uint8_t *)out.data + 4, (uint32_t)version);
    source_put_be32((uint8_t *)out.data + 8, (uint32_t)count);
    if (emit_cache_tree && count > 0) {
        size_t start = out.len;
        int tree_rc = source_buf_append(&out, "TREE\0\0\0\0", 8);
        if (tree_rc == SOURCE_OK) {
            ct_node root = {.name = ""};
            tree_rc = ct_build_range(&root, entries, count, 0, 0, 0, alg, NULL);
            tree_rc = ct_finish(&root, &out, tree_rc);
        }
        if (tree_rc == SOURCE_OK && out.len - start - 8 <= UINT32_MAX) {
            source_put_be32((uint8_t *)out.data + start + 4, (uint32_t)(out.len - start - 8));
        } else {
            out.len = start;
        }
        if (tree_rc == SOURCE_ERR_NOMEM) {
            rc = tree_rc;
            goto done;
        }
    }

    source_oid cksum;
    rc = source_hash_buffer(alg, out.data, out.len, &cksum);
    if (rc == SOURCE_OK) {
        rc = source_buf_append(&out, cksum.bytes, cksum.len);
    }
    if (rc == SOURCE_OK) {
        rc = fd >= 0 ? source_write_all(fd, out.data, out.len) : source_write_file_dotlock(path, out.data, out.len, 0666);
    }
done:
    source_buf_free(&out);
    return rc;
}

int source_index_write_locked(int fd, source_hash_alg alg, const source_index *idx, bool cache_tree) {
    return write_index(fd, NULL, (int)idx->version, alg, idx->entries, idx->count, cache_tree);
}

int source_index_refresh_locked(int fd, source_hash_alg alg, const source_index *idx, bool *publish) {
    uint8_t *raw = NULL;
    for (size_t i = 0; i < idx->count; i++) {
        const source_index_entry *e = idx->entries + i;
        uint8_t stat_data[40];
        copy_be32_10(stat_data, e);
        if (!memcmp(idx->mmap_base + e->offset, stat_data, sizeof(stat_data))) continue;
        if (!raw) {
            raw = malloc(idx->mmap_len);
            if (!raw) return SOURCE_ERR_NOMEM;
            memcpy(raw, idx->mmap_base, idx->mmap_len);
        }
        memcpy(raw + e->offset, stat_data, sizeof(stat_data));
    }
    *publish = raw != NULL;
    if (!raw) return SOURCE_OK;
    source_oid sum;
    size_t n = idx->mmap_len - source_oid_rawsz(alg);
    int rc = source_hash_buffer(alg, raw, n, &sum);
    if (!rc) {
        memcpy(raw + n, sum.bytes, sum.len);
        rc = source_write_all(fd, raw, idx->mmap_len);
    }
    free(raw);
    return rc;
}

int source_index_write(
    const char *path,
    int version,
    source_hash_alg alg,
    const source_index_entry *entries,
    size_t count,
    bool emit_cache_tree
) {
    return write_index(-1, path, version, alg, entries, count, emit_cache_tree);
}
