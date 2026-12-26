#if defined(__APPLE__)
#define _DARWIN_C_SOURCE

#include "cow.h"
#include "hash.h"
#include "index.h"
#include "util.h"

#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/acl.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/vnode.h>
#include <sys/xattr.h>
#include <unistd.h>

#if defined(__clang__)
#define SOURCE_COLD_FN __attribute__((cold, minsize))
#else
#define SOURCE_COLD_FN __attribute__((cold))
#endif
#define APFS_CHUNK_LIMIT 65536u
#define APFS_MAX_CONCURRENT_CLONES 1u
#define APFS_MAX_FILE_CLONES 4
#define APFS_BULK_BUFSZ 65536u
#define APFS_SUB_BUFSZ (NAME_MAX * 2 + 2)
#define APFS_LOCK_FLAGS (UF_IMMUTABLE | UF_APPEND | SF_IMMUTABLE | SF_APPEND)
#define APFS_USER_CLEAR_FLAGS (UF_IMMUTABLE | UF_APPEND | UF_NODUMP | UF_HIDDEN | UF_OPAQUE)
#define APFS_BITPOS(x) ((uint8_t)(     (((x) & 0xFFFF0000u) ? 16 : 0) |     (((x) & 0xFF00FF00u) ? 8 : 0) |     (((x) & 0xF0F0F0F0u) ? 4 : 0) |     (((x) & 0xCCCCCCCCu) ? 2 : 0) |     (((x) & 0xAAAAAAAAu) ? 1 : 0)))

typedef struct {
    uint32_t objtype;
    uint32_t bsd_flags;
    uint32_t access_mask;
    uint32_t dir_entry_count;
    bool has_dir_entry_count;
    bool has_file_stat;
    struct stat st;
    char name[NAME_MAX + 1];
} bulk_entry;

static __attribute__((noinline)) int open_dir_nofollow(int base_fd, const char *rel) {
    return openat(base_fd, rel, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
}

static __attribute__((noinline)) bool lstat_at(int base_fd, const char *rel, struct stat *st) {
    return fstatat(base_fd, rel, st, AT_SYMLINK_NOFOLLOW) == 0;
}

static __attribute__((noinline)) bool clone_at(int sfd, const char *src, int dfd, const char *dst) {
    return clonefileat(sfd, src, dfd, dst, CLONE_NOFOLLOW | CLONE_NOOWNERCOPY) == 0;
}

static const char *te_base_name(const source_target_entry *te, size_t *len_out) {
    size_t skip = te->dir_len > 0 ? (size_t)te->dir_len + 1 : 0;
    if (len_out != NULL) {
        *len_out = te->path_len - skip;
    }
    return te->path + skip;
}

static size_t append_path_seg(char *buf, size_t base_len, size_t cap, const char *seg, size_t slen) {
    size_t out = base_len + 1 + slen;
    if (out + 1 > cap) {
        return 0;
    }
    buf[base_len] = '/';
    memcpy(buf + base_len + 1, seg, slen);
    buf[out] = '\0';
    return out;
}

static size_t join_path_buf(char *out, size_t cap, const char *a, size_t alen, const char *b, size_t blen) {
    if (alen >= cap) {
        return 0;
    }
    memcpy(out, a, alen);
    return append_path_seg(out, alen, cap, b, blen);
}

static const struct attrlist k_bulk_al = {
    ATTR_BIT_MAP_COUNT,
    0,
    ATTR_CMN_RETURNED_ATTRS |
    ATTR_CMN_NAME |
    ATTR_CMN_DEVID |
    ATTR_CMN_OBJTYPE |
    ATTR_CMN_MODTIME |
    ATTR_CMN_CHGTIME |
    ATTR_CMN_OWNERID |
    ATTR_CMN_GRPID |
    ATTR_CMN_ACCESSMASK |
    ATTR_CMN_FLAGS |
    ATTR_CMN_FILEID,
    0,
    0,
    ATTR_FILE_DATALENGTH,
    0
};

static __attribute__((noinline)) bool parse_bulk_record(const uint8_t *rec, size_t rec_len, bulk_entry *out) {
    memset(out, 0, sizeof(*out));
    if (rec_len < sizeof(uint32_t) + sizeof(attribute_set_t)) {
        return false;
    }
    const uint8_t *p = rec + sizeof(uint32_t);
    const uint8_t *end = rec + rec_len;
    attribute_set_t ret;
    memcpy(&ret, p, sizeof(ret));
    p += sizeof(ret);

    if ((ret.commonattr & ATTR_CMN_NAME) != 0) {
        if (p + sizeof(attrreference_t) > end) {
            return false;
        }
        attrreference_t ref;
        memcpy(&ref, p, sizeof(ref));
        if (ref.attr_dataoffset < 0 || ref.attr_dataoffset >= end - p || ref.attr_length == 0) {
            return false;
        }
        const uint8_t *np = p + ref.attr_dataoffset;
        size_t nlen = ref.attr_length;
        if (nlen > (size_t)(end - np)) {
            return false;
        }
        size_t copy_len = strnlen((const char *)np, nlen);
        if (copy_len == 0 || copy_len > NAME_MAX || copy_len == nlen) {
            return false;
        }
        memcpy(out->name, np, copy_len);
        out->name[copy_len] = '\0';
        p += sizeof(attrreference_t);
    }
    static const struct {
        uint8_t bitpos;
        uint8_t off;
        uint8_t sz;
    } k_cmn[9] = {
        {APFS_BITPOS(ATTR_CMN_DEVID), (uint8_t)offsetof(bulk_entry, st.st_dev), (uint8_t)sizeof(dev_t)},
        {APFS_BITPOS(ATTR_CMN_OBJTYPE), (uint8_t)offsetof(bulk_entry, objtype), (uint8_t)sizeof(uint32_t)},
        {APFS_BITPOS(ATTR_CMN_MODTIME), (uint8_t)offsetof(bulk_entry, st.st_mtimespec), (uint8_t)sizeof(struct timespec)},
        {APFS_BITPOS(ATTR_CMN_CHGTIME), (uint8_t)offsetof(bulk_entry, st.st_ctimespec), (uint8_t)sizeof(struct timespec)},
        {APFS_BITPOS(ATTR_CMN_OWNERID), (uint8_t)offsetof(bulk_entry, st.st_uid), (uint8_t)sizeof(uid_t)},
        {APFS_BITPOS(ATTR_CMN_GRPID), (uint8_t)offsetof(bulk_entry, st.st_gid), (uint8_t)sizeof(gid_t)},
        {APFS_BITPOS(ATTR_CMN_ACCESSMASK), (uint8_t)offsetof(bulk_entry, access_mask), (uint8_t)sizeof(uint32_t)},
        {APFS_BITPOS(ATTR_CMN_FLAGS), (uint8_t)offsetof(bulk_entry, bsd_flags), (uint8_t)sizeof(uint32_t)},
        {APFS_BITPOS(ATTR_CMN_FILEID), (uint8_t)offsetof(bulk_entry, st.st_ino), (uint8_t)sizeof(uint64_t)}
    };
    for (size_t i = 0; i < 9; i++) {
        if ((ret.commonattr & (1u << k_cmn[i].bitpos)) != 0) {
            if (p + k_cmn[i].sz > end) {
                return false;
            }
            memcpy((char *)out + k_cmn[i].off, p, k_cmn[i].sz);
            p += k_cmn[i].sz;
        }
    }
    if ((ret.dirattr & ATTR_DIR_ENTRYCOUNT) != 0) {
        if (p + sizeof(uint32_t) > end) {
            return false;
        }
        memcpy(&out->dir_entry_count, p, sizeof(uint32_t));
        out->has_dir_entry_count = true;
        p += sizeof(uint32_t);
    }
    if ((ret.fileattr & ATTR_FILE_DATALENGTH) != 0 && p + sizeof(off_t) <= end) {
        off_t dl = 0;
        memcpy(&dl, p, sizeof(off_t));
        out->st.st_size = dl > 0 ? dl : 0;
        uint32_t required = k_bulk_al.commonattr & ~(uint32_t)ATTR_CMN_RETURNED_ATTRS;
        out->has_file_stat = dl >= 0 && (ret.commonattr & required) == required;
    }
    static const uint16_t k_vt[6] = {0, S_IFREG, S_IFDIR, 0, 0, S_IFLNK};
    mode_t ft = out->objtype < 6 ? k_vt[out->objtype] : 0;
    out->st.st_mode = (mode_t)(ft | (out->access_mask & 07777u));
    out->st.st_flags = out->bsd_flags;
    return out->name[0] != '\0' && out->objtype != VNON;
}

static SOURCE_COLD_FN int probe_same_dev(const char *donor_dir, const char *dest_parent_dir) {
    struct stat st_donor;
    struct stat st_dest;
    if (stat(donor_dir, &st_donor) != 0 || stat(dest_parent_dir, &st_dest) != 0) {
        return 1;
    }
    return st_donor.st_dev != st_dest.st_dev ? 2 : 0;
}

SOURCE_COLD_FN bool source_cow_probe_fast(const char *donor_dir, const char *dest_parent_dir, source_cow_probe_result *out) {
    memset(out, 0, sizeof(*out));
    if (probe_same_dev(donor_dir, dest_parent_dir) != 0) {
        return false;
    }
    struct attrlist al = {ATTR_BIT_MAP_COUNT, 0, 0, ATTR_VOL_INFO | ATTR_VOL_CAPABILITIES, 0, 0, 0};
    struct {
        uint32_t len;
        vol_capabilities_attr_t caps;
    } cap_buf;
    memset(&cap_buf, 0, sizeof(cap_buf));
    if (getattrlistat(AT_FDCWD, dest_parent_dir, &al, &cap_buf, sizeof(cap_buf), 0) != 0) {
        return false;
    }
    if ((cap_buf.caps.valid[VOL_CAPABILITIES_INTERFACES] & VOL_CAP_INT_CLONE) != 0 &&
        (cap_buf.caps.capabilities[VOL_CAPABILITIES_INTERFACES] & VOL_CAP_INT_CLONE) != 0) {
        out->supported = true;
        return true;
    }
    return false;
}

SOURCE_COLD_FN int source_cow_probe(const char *donor_dir, const char *dest_parent_dir, source_cow_probe_result *out) {
    memset(out, 0, sizeof(*out));
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0) {
        out->rlimit_nofile = (long)rl.rlim_cur;
    }
    struct statfs sfs;
    source_copy_cstr(out->fs_type, sizeof(out->fs_type), statfs(dest_parent_dir, &sfs) == 0 ? sfs.f_fstypename : "unknown");
    out->case_sensitive = pathconf(dest_parent_dir, _PC_CASE_SENSITIVE) > 0;

    const char *detail = NULL;
    int sdev = probe_same_dev(donor_dir, dest_parent_dir);
    if (sdev != 0) {
        detail = sdev == 1 ? "stat failed" : "cross-device (EXDEV)";
    } else {
        char *buf = malloc(SOURCE_PATH_MAX * 2 + 16384);
        int sfd = -1;
        const char *src_tmp = buf;
        const char *dst_tmp = buf + SOURCE_PATH_MAX;
        if (buf != NULL) {
            const char *dirs[2] = {donor_dir, dest_parent_dir};
            long pid = (long)getpid();
            for (int ti = 0; ti < 2; ti++) {
                snprintf(buf + ti * SOURCE_PATH_MAX, SOURCE_PATH_MAX, "%s/.source-probe-%d-%ld", dirs[ti], ti, pid);
            }
            sfd = open(src_tmp, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        }
        if (sfd < 0) {
            detail = "cannot create probe file in donor";
        } else {
            uint8_t *block = (uint8_t *)(buf + SOURCE_PATH_MAX * 2);
            memset(block, 0x5a, 16384);
            if (source_write_all(sfd, block, 16384) == SOURCE_OK) {
                if (clone_at(AT_FDCWD, src_tmp, AT_FDCWD, dst_tmp)) {
                    out->supported = true;
                    int dfd = open(dst_tmp, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
                    if (dfd >= 0) {
                        struct log2phys l2p[2];
                        memset(l2p, 0, sizeof(l2p));
                        if (fcntl(sfd, F_LOG2PHYS_EXT, &l2p[0]) == 0 &&
                            fcntl(dfd, F_LOG2PHYS_EXT, &l2p[1]) == 0 &&
                            l2p[0].l2p_devoffset == l2p[1].l2p_devoffset) {
                            out->extent_shared_verified = true;
                        }
                        close(dfd);
                    }
                    detail = "APFS clonefileat supported";
                    unlink(dst_tmp);
                } else {
                    snprintf(out->detail, sizeof(out->detail), "clonefileat unsupported: %s", strerror(errno));
                }
            }
            close(sfd);
            unlink(src_tmp);
        }
        free(buf);
    }
    if (detail != NULL) {
        source_copy_cstr(out->detail, sizeof(out->detail), detail);
    }
    return SOURCE_OK;
}

SOURCE_COLD_FN int source_cow_clone_file_simple(const char *src_path, const char *dst_path, mode_t mode) {
    (void)mode;
    return clone_at(AT_FDCWD, src_path, AT_FDCWD, dst_path) ? SOURCE_OK : SOURCE_ERR_IO;
}

SOURCE_COLD_FN int source_cow_clone_tree_simple(const char *src_path, const char *dst_path) {
    char *dst_parent = malloc(SOURCE_PATH_MAX);
    if (dst_parent != NULL) {
        if (source_path_dirname(dst_path, dst_parent, SOURCE_PATH_MAX) == SOURCE_OK) {
            (void)source_mkdir_p(dst_parent, 0777);
        }
        free(dst_parent);
    }
    return clone_at(AT_FDCWD, src_path, AT_FDCWD, dst_path) ? SOURCE_OK : SOURCE_ERR_IO;
}

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} str_vec;

#define APFS_F_LOCAL_CLEAN   (1u << 0)
#define APFS_F_MISSING       (1u << 1)
#define APFS_F_DONOR_CLEAN   (1u << 2)
#define APFS_F_PURE          (1u << 3)
#define APFS_F_HYBRID        (1u << 4)
#define APFS_F_CLONED        (1u << 5)
#define APFS_F_HAS_UNLINKS   (1u << 6)
#define APFS_F_DIR_CREATED   (1u << 7)
#define APFS_F_HAS_NON_ASCII (1u << 8)

typedef struct apfs_dir apfs_dir;
struct apfs_dir {
    const char *rel_path;
    size_t rel_len;
    const char *name;
    size_t name_len;
    apfs_dir *parent;
    apfs_dir **children;
    size_t child_count;
    size_t child_cap;
    size_t *file_indices;
    size_t file_count;
    size_t file_cap;
    uint32_t subtree_nodes;
    uint32_t transitive_changed;
    uint32_t local_changed;
    uint32_t non_ascii_direct;
    uint16_t flags;
    size_t verified_child_dirs;
    size_t pending_scan_tasks;
    int64_t donor_entry_count;
};

#define APFS_SCAN_SPLIT_THRESH 256u

static apfs_dir *apfs_find_or_add_dir(apfs_dir *root, const char *rel_path, size_t rel_len, source_arena *arena) {
    apfs_dir *cur = root;
    size_t pos = 0;
    while (pos < rel_len) {
        size_t start = pos;
        while (pos < rel_len && rel_path[pos] != '/') {
            pos++;
        }
        size_t slen = pos - start;
        apfs_dir *found = NULL;
        for (size_t i = cur->child_count; i-- > 0; ) {
            apfs_dir *ch = cur->children[i];
            if (ch->name_len == slen && memcmp(ch->name, rel_path + start, slen) == 0) {
                found = ch;
                break;
            }
        }
        if (found == NULL) {
            found = source_arena_alloc(arena, sizeof(apfs_dir), 8);
            if (found == NULL) {
                return NULL;
            }
            memset(found, 0, sizeof(*found));
            found->rel_path = source_arena_strndup(arena, rel_path, pos);
            if (found->rel_path == NULL ||
                !source_vec_grow((void **)&cur->children, &cur->child_cap, cur->child_count + 1, sizeof(apfs_dir *), 8)) {
                return NULL;
            }
            found->rel_len = pos;
            found->name = found->rel_path + start;
            found->name_len = slen;
            found->parent = cur;
            found->donor_entry_count = -1;
            cur->children[cur->child_count++] = found;
        }
        cur = found;
        if (pos < rel_len) {
            pos++;
        }
    }
    return cur;
}

static SOURCE_COLD_FN void apfs_dir_free_arrays(apfs_dir *d) {
    for (size_t i = 0; i < d->child_count; i++) {
        apfs_dir_free_arrays(d->children[i]);
    }
    free(d->children);
    free(d->file_indices);
}

static int apfs_dir_ptr_name_cmp(const void *va, const void *vb) {
    const apfs_dir *a = *(const apfs_dir *const *)va;
    const apfs_dir *b = *(const apfs_dir *const *)vb;
    return strcmp(a->name, b->name);
}

static bool str_has_non_ascii(const char *s) {
    for (; *s != '\0'; s++) {
        if (((unsigned char)*s) >= 0x80u) {
            return true;
        }
    }
    return false;
}

static const char *apfs_dir_slot_name(const source_plan *plan, const apfs_dir *d, size_t k) {
    if (k < d->child_count) {
        return d->children[k]->name;
    }
    return te_base_name(&plan->entries[d->file_indices[k - d->child_count]], NULL);
}

static SOURCE_COLD_FN bool dir_has_ascii_ci_conflict(const source_plan *plan, const apfs_dir *d, size_t skip_slot) {
    const char *name = apfs_dir_slot_name(plan, d, skip_slot);
    size_t total = d->child_count + d->file_count;
    for (size_t k = 0; k < total; k++) {
        if (k != skip_slot && source_str_eq_ci(apfs_dir_slot_name(plan, d, k), name)) {
            return true;
        }
    }
    return false;
}

typedef struct {
    ino_t ino;
    uint8_t collided;
} probe_slot;

static SOURCE_COLD_FN void resolve_non_ascii_collisions_rec(source_plan *plan, const apfs_dir *d, bool ancestor_safe, int pfd) {
    size_t total = d->child_count + d->file_count;
    bool probed = d->non_ascii_direct > 0 && total >= 2;
    probe_slot *slots = probed && pfd >= 0 ? calloc(total, sizeof(probe_slot)) : NULL;
    bool probe_ok = !probed || slots != NULL;
    if (probed && probe_ok) {
        for (size_t k = 0; k < total && probe_ok; k++) {
            const char *nm = apfs_dir_slot_name(plan, d, k);
            int fd = openat(pfd, nm, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            struct stat st;
            if (fd >= 0) {
                if (fstat(fd, &st) == 0) {
                    slots[k].ino = st.st_ino;
                } else {
                    probe_ok = false;
                    (void)unlinkat(pfd, nm, 0);
                }
                close(fd);
            } else if (errno == EEXIST && lstat_at(pfd, nm, &st)) {
                slots[k].collided = 1;
                for (size_t j = 0; j < k; j++) {
                    if (slots[j].ino == st.st_ino) {
                        slots[j].collided = 1;
                        break;
                    }
                }
            } else {
                probe_ok = false;
            }
        }
        for (size_t k = 0; k < total; k++) {
            if (slots[k].ino != 0) {
                (void)unlinkat(pfd, apfs_dir_slot_name(plan, d, k), 0);
            }
        }
    }
    size_t lim = probe_ok ? total : d->child_count;
    for (size_t k = 0; k < lim; k++) {
        bool col = probed
            ? (!probe_ok || slots[k].collided != 0)
            : (!ancestor_safe || dir_has_ascii_ci_conflict(plan, d, k));
        if (k < d->child_count) {
            resolve_non_ascii_collisions_rec(plan, d->children[k], ancestor_safe && !col, pfd);
        } else {
            source_target_entry *te = &plan->entries[d->file_indices[k - d->child_count]];
            if (probed && col) {
                te->case_collision = true;
            } else if (ancestor_safe && !col) {
                te->case_collision = false;
            }
        }
    }
    free(slots);
}

static SOURCE_COLD_FN int resolve_darwin_non_ascii_collisions(source_plan *plan, const apfs_dir *root, int dst_root_fd) {
    if (!plan->has_case_collisions) {
        return SOURCE_OK;
    }
    int pfd = -1;
    char probe_name[64];
    if ((root->flags & APFS_F_HAS_NON_ASCII) != 0) {
        int n = snprintf(probe_name, sizeof(probe_name), ".source-probe-%ld", (long)getpid());
        if (n > 0 && (size_t)n < sizeof(probe_name) && mkdirat(dst_root_fd, probe_name, 0700) == 0) {
            pfd = open_dir_nofollow(dst_root_fd, probe_name);
            if (pfd < 0) {
                (void)unlinkat(dst_root_fd, probe_name, AT_REMOVEDIR);
            }
        }
    }
    resolve_non_ascii_collisions_rec(plan, root, true, pfd);
    if (pfd >= 0) {
        close(pfd);
        (void)unlinkat(dst_root_fd, probe_name, AT_REMOVEDIR);
    }
    bool any = false;
    int rc = SOURCE_OK;
    for (size_t i = 0; i < plan->count; i++) {
        const source_target_entry *te = &plan->entries[i];
        if (te->case_collision) {
            any = true;
            if ((unsigned)(te->action - SOURCE_ACT_GITLINK) <= 1u) {
                rc = SOURCE_ERR_FALLBACK;
            }
        }
    }
    plan->has_case_collisions = any;
    return rc;
}

static SOURCE_COLD_FN uint32_t apfs_prepare_tree(const source_plan *plan, apfs_dir *d, apfs_dir *root) {
    if (d->child_count > 1) {
        qsort(d->children, d->child_count, sizeof(apfs_dir *), apfs_dir_ptr_name_cmp);
    }
    size_t total_slots = d->child_count + d->file_count;
    uint32_t na = 0;
    for (size_t k = 0; k < total_slots; k++) {
        na += (uint32_t)str_has_non_ascii(apfs_dir_slot_name(plan, d, k));
    }
    uint32_t total = (uint32_t)d->file_count;
    for (size_t i = 0; i < d->child_count; i++) {
        total += apfs_prepare_tree(plan, d->children[i], root) + 1u;
    }
    d->non_ascii_direct = na;
    if (na > 0 && total_slots >= 2) {
        root->flags |= APFS_F_HAS_NON_ASCII;
    }
    d->subtree_nodes = total;
    return total;
}

static void *find_dir_entry(const source_plan *plan, const apfs_dir *d, bool is_file, const char *name) {
    size_t lo = is_file ? d->child_count : 0;
    size_t hi = is_file ? d->child_count + d->file_count : d->child_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int cmp = strcmp(apfs_dir_slot_name(plan, d, mid), name);
        if (cmp == 0) {
            return is_file ? (void *)&plan->entries[d->file_indices[mid - d->child_count]]
                           : (void *)d->children[mid];
        }
        if (cmp < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return NULL;
}

static SOURCE_COLD_FN void free_strlist(str_vec *v) {
    for (size_t i = 0; i < v->count; i++) {
        free(v->items[i]);
    }
    free(v->items);
}

static SOURCE_COLD_FN int apfs_strlist_push(str_vec *v, const char *name) {
    if (!source_vec_grow((void **)&v->items, &v->cap, v->count + 1, sizeof(char *), 4)) {
        return SOURCE_ERR_NOMEM;
    }
    char *copy = strdup(name);
    if (copy == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    v->items[v->count++] = copy;
    return SOURCE_OK;
}

static size_t donor_lower_bound(const source_index *idx, const char *path, size_t plen) {
    size_t lo = 0;
    size_t hi = idx->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const source_index_entry *e = &idx->entries[mid];
        if (source_plan_sort_cmp_paths(e->path, e->path_len, path, plen) < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static bool donor_has_prefix_at(const source_index *idx, size_t i, const char *prefix, size_t plen) {
    return i < idx->count && idx->entries[i].path_len >= plen &&
           memcmp(idx->entries[i].path, prefix, plen) == 0;
}

static const source_index_entry *find_donor_by_path(const source_index *idx, const char *path, size_t plen) {
    size_t lo = donor_lower_bound(idx, path, plen);
    if (donor_has_prefix_at(idx, lo, path, plen) && idx->entries[lo].path_len == plen) {
        return &idx->entries[lo];
    }
    return NULL;
}

typedef bool (*bulk_walk_cb)(const bulk_entry *be, void *ctx);

static bool bulk_dir_walk(
    int dirfd,
    bool want_dir_ec,
    uint8_t *bulk_buf,
    bulk_entry *be,
    int64_t expected_ec,
    bulk_walk_cb cb,
    void *ctx
) {
    struct attrlist al = k_bulk_al;
    if (want_dir_ec) {
        al.dirattr = ATTR_DIR_ENTRYCOUNT;
    }
    int64_t seen = 0;
    for (;;) {
        int n = getattrlistbulk(dirfd, &al, bulk_buf, APFS_BULK_BUFSZ, FSOPT_NOFOLLOW);
        if (n <= 0) {
            return n == 0;
        }
        seen += n;
        size_t off = 0;
        for (int r = 0; r < n; r++) {
            if (off > APFS_BULK_BUFSZ - sizeof(uint32_t)) {
                return false;
            }
            uint32_t rec_len = 0;
            memcpy(&rec_len, bulk_buf + off, sizeof(rec_len));
            if (rec_len > APFS_BULK_BUFSZ - off ||
                !parse_bulk_record(bulk_buf + off, rec_len, be) || !cb(be, ctx)) {
                return false;
            }
            off += rec_len;
        }
        if (expected_ec >= 0 && seen >= expected_ec) {
            return true;
        }
    }
}

static int open_apfs_dirfd(int root_fd, int parent_fd, int depth, int max_depth, const apfs_dir *d) {
    if (parent_fd >= 0 && depth < max_depth) {
        int dirfd = open_dir_nofollow(parent_fd, d->name);
        if (dirfd >= 0 || errno != EMFILE) {
            return dirfd;
        }
    }
    return open_dir_nofollow(root_fd, d->rel_path);
}

static SOURCE_COLD_FN int compute_fd_max_depth(int nw) {
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        return 8;
    }
    long per = rl.rlim_cur >= 2048 ? 32 : ((long)rl.rlim_cur - 64) / nw;
    return per < 2 ? 2 : (per > 32 ? 32 : (int)per);
}

typedef struct {
    apfs_dir *dir;
    apfs_dir *top;
    uint32_t weight;
    bool recurse;
} darwin_dir_task;

typedef struct {
    void *items;
    size_t count;
    size_t cap;
} raw_vec;

typedef struct {
    uint64_t cloned_files;
    uint64_t dir_cloned_subtrees;
    uint64_t oid_donor_matches;
    uint64_t materialized_files;
    uint64_t symlink_files;
    uint64_t gitlink_entries;
} darwin_worker_stats;

typedef struct {
    const source_config *cfg;
    const char *dest_root;
    size_t dest_root_len;
    source_plan *plan;
    volatile sig_atomic_t *cancel_flag;
    int dst_root_fd;
    int max_depth;
    mode_t proc_umask;
    mode_t target_dir_mode;
    bool verify_hash;
} darwin_common_ctx;

typedef struct {
    darwin_common_ctx c;
    const source_donor_wt *primary_donor;
    int donor_root_fd;

    pthread_mutex_t mu;
    pthread_cond_t cv;

    const darwin_dir_task *scan_tasks;
    size_t scan_count;
    size_t scan_next;

    raw_vec q[2];
    size_t q_head[2];
    size_t active_clones;
    size_t producers;

    int err;
} darwin_pipeline_pool;

typedef struct {
    darwin_worker_stats local_stats;
    darwin_pipeline_pool *pool;
    uint8_t *bulk_buf;
    char *path_buf;
    char *sub_buf;
    bulk_entry be;
} darwin_pipeline_worker_arg;

typedef struct {
    const source_index *didx;
    char *rel_buf;
    size_t rel_len;
    uint32_t *entry_count_io;
    str_vec subdirs;
} extra_dir_cb_ctx;

static SOURCE_COLD_FN bool verify_extra_entry_cb(const bulk_entry *be, void *vctx) {
    extra_dir_cb_ctx *c = (extra_dir_cb_ctx *)vctx;
    if ((be->bsd_flags & APFS_LOCK_FLAGS) != 0 || ++(*c->entry_count_io) > 128u) {
        return false;
    }
    if (be->objtype == VDIR) {
        return apfs_strlist_push(&c->subdirs, be->name) == SOURCE_OK;
    }
    if (be->objtype == VREG || be->objtype == VLNK) {
        size_t fn = append_path_seg(c->rel_buf, c->rel_len, SOURCE_PATH_MAX, be->name, strlen(be->name));
        bool ok = fn > 0 && find_donor_by_path(c->didx, c->rel_buf, fn) != NULL;
        c->rel_buf[c->rel_len] = '\0';
        return ok;
    }
    return false;
}

static SOURCE_COLD_FN bool verify_donor_extra_dir_tracked(
    const source_index *didx,
    darwin_pipeline_worker_arg *wa,
    int parent_fd,
    const char *name,
    size_t base_len,
    int depth,
    uint32_t *entry_count_io
) {
    if (depth > 16 || *entry_count_io > 128u) {
        return false;
    }
    size_t rel_len = append_path_seg(wa->path_buf, base_len, SOURCE_PATH_MAX, name, strlen(name));
    int dirfd = rel_len > 0 ? open_dir_nofollow(parent_fd, name) : -1;
    if (dirfd < 0) {
        wa->path_buf[base_len] = '\0';
        return false;
    }
    extra_dir_cb_ctx c = {didx, wa->path_buf, rel_len, entry_count_io, {NULL, 0, 0}};
    bool ok = bulk_dir_walk(dirfd, false, wa->bulk_buf, &wa->be, -1, verify_extra_entry_cb, &c);
    for (size_t i = 0; ok && i < c.subdirs.count; i++) {
        ok = verify_donor_extra_dir_tracked(didx, wa, dirfd, c.subdirs.items[i], rel_len, depth + 1, entry_count_io);
    }
    free_strlist(&c.subdirs);
    close(dirfd);
    wa->path_buf[base_len] = '\0';
    return ok;
}

static bool try_scan_leaf_dir_fstatat(
    const darwin_pipeline_pool *p,
    darwin_pipeline_worker_arg *wa,
    int parent_fd,
    apfs_dir *d,
    int64_t expected_ec
) {
    if (parent_fd < 0 || d->child_count != 0 || d->file_count == 0 || d->file_count > 3 ||
        expected_ec != (int64_t)d->file_count || d->non_ascii_direct != 0) {
        return false;
    }
    struct attrlist al = k_bulk_al;
    for (size_t i = 0; i < d->file_count; i++) {
        const source_target_entry *te = &p->c.plan->entries[d->file_indices[i]];
        if (te->case_collision || te->donor_entry == NULL ||
            (te->action != SOURCE_ACT_CLONE_PATH && !(te->action == SOURCE_ACT_SYMLINK && p->c.cfg->symlinks))) {
            return false;
        }
        size_t blen = 0;
        const char *base = te_base_name(te, &blen);
        if (join_path_buf(wa->sub_buf, APFS_SUB_BUFSZ, d->name, d->name_len, base, blen) == 0 ||
            getattrlistat(parent_fd, wa->sub_buf, &al, wa->bulk_buf, 1024, FSOPT_NOFOLLOW) != 0) {
            return false;
        }
        uint32_t rlen = 0;
        memcpy(&rlen, wa->bulk_buf, sizeof(rlen));
        if (rlen > 1024u || !parse_bulk_record(wa->bulk_buf, rlen, &wa->be) ||
            strcmp(wa->be.name, base) != 0 || (wa->be.bsd_flags & APFS_LOCK_FLAGS) != 0 ||
            !source_index_entry_matches_stat(te->donor_entry, &wa->be.st, p->c.cfg->trust_ctime, p->c.cfg->file_mode)) {
            return false;
        }
    }
    d->flags |= APFS_F_LOCAL_CLEAN;
    return true;
}

typedef struct {
    const darwin_pipeline_pool *p;
    darwin_pipeline_worker_arg *wa;
    apfs_dir *d;
    str_vec extra_dirs;
    size_t verified_target_files;
    size_t verified_child_dirs;
    uint32_t local_changed;
    bool record_child_ec;
    bool has_extras;
} scan_donor_cb_ctx;

static bool scan_donor_entry_cb(const bulk_entry *be, void *vctx) {
    scan_donor_cb_ctx *c = (scan_donor_cb_ctx *)vctx;
    const source_config *cfg = c->p->c.cfg;
    const source_index *didx = &c->p->primary_donor->index;
    apfs_dir *d = c->d;
    if ((be->bsd_flags & APFS_LOCK_FLAGS) != 0) {
        return false;
    }
    bool is_dir = be->objtype == VDIR;
    if (!is_dir && be->objtype != VREG && !(be->objtype == VLNK && cfg->symlinks)) {
        return false;
    }
    void *ent = find_dir_entry(c->p->c.plan, d, !is_dir, be->name);
    if (ent != NULL) {
        if (is_dir) {
            c->verified_child_dirs++;
            if (c->record_child_ec && be->has_dir_entry_count) {
                ((apfs_dir *)ent)->donor_entry_count = (int64_t)be->dir_entry_count;
            }
            return true;
        }
        const source_target_entry *te = (const source_target_entry *)ent;
        if (te->donor_entry != NULL &&
            te->action == (be->objtype == VREG ? SOURCE_ACT_CLONE_PATH : SOURCE_ACT_SYMLINK)) {
            if (!source_index_entry_matches_stat(te->donor_entry, &be->st, cfg->trust_ctime, cfg->file_mode)) {
                return false;
            }
            c->verified_target_files++;
            return true;
        }
    }
    size_t pn = join_path_buf(c->wa->path_buf, SOURCE_PATH_MAX, d->rel_path, d->rel_len, be->name, strlen(be->name));
    if (pn == 0 || (is_dir && pn + 1 >= SOURCE_PATH_MAX)) {
        return false;
    }
    if (is_dir) {
        c->wa->path_buf[pn++] = '/';
        c->wa->path_buf[pn] = '\0';
        size_t lo = donor_lower_bound(didx, c->wa->path_buf, pn);
        if (!donor_has_prefix_at(didx, lo, c->wa->path_buf, pn) ||
            donor_has_prefix_at(didx, lo + 128, c->wa->path_buf, pn) ||
            apfs_strlist_push(&c->extra_dirs, be->name) != SOURCE_OK) {
            return false;
        }
    } else {
        if (find_donor_by_path(didx, c->wa->path_buf, pn) == NULL) {
            return false;
        }
        c->local_changed++;
    }
    c->has_extras = true;
    return true;
}

static void scan_donor_dir_fd(
    const darwin_pipeline_pool *p,
    darwin_pipeline_worker_arg *wa,
    int dirfd,
    apfs_dir *d,
    int64_t expected_ec,
    bool record_child_ec
) {
    struct stat dir_st;
    if (fstat(dirfd, &dir_st) != 0 || (dir_st.st_flags & (SF_IMMUTABLE | SF_APPEND)) != 0) {
        return;
    }

    size_t matched_clone_files = 0;
    uint32_t local_changed = 0;
    for (size_t i = 0; i < d->file_count; i++) {
        const source_target_entry *te = &p->c.plan->entries[d->file_indices[i]];
        if (te->case_collision || te->action >= SOURCE_ACT_GITLINK ||
            (te->action == SOURCE_ACT_SYMLINK && !p->c.cfg->symlinks)) {
            return;
        }
        if (te->action == SOURCE_ACT_CLONE_PATH || (te->action == SOURCE_ACT_SYMLINK && te->donor_entry != NULL)) {
            matched_clone_files++;
        } else {
            local_changed++;
        }
    }

    scan_donor_cb_ctx sc = {p, wa, d, {NULL, 0, 0}, 0, 0, local_changed, record_child_ec, false};
    bool ok = bulk_dir_walk(dirfd, record_child_ec && d->child_count > 0, wa->bulk_buf, &wa->be, expected_ec, scan_donor_entry_cb, &sc);
    local_changed = sc.local_changed;

    if (ok && sc.extra_dirs.count > 0) {
        memcpy(wa->path_buf, d->rel_path, d->rel_len);
        for (size_t i = 0; ok && i < sc.extra_dirs.count; i++) {
            uint32_t ec = 1u;
            ok = verify_donor_extra_dir_tracked(&p->primary_donor->index, wa, dirfd, sc.extra_dirs.items[i], d->rel_len, 0, &ec);
            local_changed += ec;
        }
    }
    free_strlist(&sc.extra_dirs);

    if (ok && sc.verified_target_files == matched_clone_files && sc.verified_child_dirs <= d->child_count) {
        d->verified_child_dirs = sc.verified_child_dirs;
        d->flags |= APFS_F_LOCAL_CLEAN | (uint16_t)(sc.has_extras ? APFS_F_HAS_UNLINKS : 0u);
        d->local_changed = local_changed;
    }
}

static void scan_donor_dir_rec(
    const darwin_pipeline_pool *p,
    darwin_pipeline_worker_arg *wa,
    int parent_fd,
    int depth,
    apfs_dir *d,
    int64_t expected_ec
) {
    if (try_scan_leaf_dir_fstatat(p, wa, parent_fd, d, expected_ec)) {
        return;
    }
    int dirfd = open_apfs_dirfd(p->donor_root_fd, parent_fd, depth, p->c.max_depth, d);
    if (dirfd < 0) {
        if (errno == ENOENT) {
            d->flags |= APFS_F_MISSING;
        }
        return;
    }
    scan_donor_dir_fd(p, wa, dirfd, d, expected_ec, depth >= 0);
    if (depth < 0) {
        close(dirfd);
        return;
    }
    int child_pfd = (d->child_count > 0 && depth + 1 < p->c.max_depth) ? dirfd : -1;
    if (child_pfd < 0) {
        close(dirfd);
    }
    for (size_t i = 0; i < d->child_count; i++) {
        apfs_dir *ch = d->children[i];
        scan_donor_dir_rec(p, wa, child_pfd, child_pfd >= 0 ? depth + 1 : 0, ch, ch->donor_entry_count);
    }
    if (child_pfd >= 0) {
        close(dirfd);
    }
}

static int dir_task_weight_desc_cmp(const void *va, const void *vb) {
    uint32_t a = ((const darwin_dir_task *)va)->weight;
    uint32_t b = ((const darwin_dir_task *)vb)->weight;
    return (b > a) - (b < a);
}

static int apfs_dir_trans_desc_cmp(const void *va, const void *vb) {
    uint32_t a = (*(const apfs_dir *const *)va)->subtree_nodes;
    uint32_t b = (*(const apfs_dir *const *)vb)->subtree_nodes;
    return (b > a) - (b < a);
}

static int collect_split_dir_tasks(apfs_dir *d, apfs_dir *top, raw_vec *out) {
    if (top == NULL && (d->flags & APFS_F_CLONED) == 0) {
        return SOURCE_OK;
    }
    bool split = d->subtree_nodes > APFS_SCAN_SPLIT_THRESH && d->child_count > 0;
    if (!source_vec_grow(&out->items, &out->cap, out->count + 1, sizeof(darwin_dir_task), 128)) {
        return SOURCE_ERR_NOMEM;
    }
    ((darwin_dir_task *)out->items)[out->count++] = (darwin_dir_task){
        d, top, split ? (uint32_t)(d->file_count + d->child_count) : d->subtree_nodes, !split
    };
    for (size_t i = 0; top != NULL && split && i < d->child_count; i++) {
        int rc = collect_split_dir_tasks(d->children[i], top, out);
        if (rc != SOURCE_OK) {
            return rc;
        }
    }
    return SOURCE_OK;
}

static void rollup_apfs_dir_purity(apfs_dir *d) {
    uint32_t trans_changed = d->local_changed;
    bool all_children_clean = true;
    bool all_children_pure = true;
    size_t missing_children = 0;

    for (size_t i = 0; i < d->child_count; i++) {
        apfs_dir *ch = d->children[i];
        rollup_apfs_dir_purity(ch);
        if ((ch->flags & APFS_F_DONOR_CLEAN) != 0) {
            trans_changed += ch->transitive_changed;
            if ((ch->flags & APFS_F_PURE) == 0) {
                all_children_pure = false;
            }
        } else if ((ch->flags & APFS_F_MISSING) != 0) {
            missing_children++;
            trans_changed += ch->subtree_nodes + 1u;
            all_children_pure = false;
        } else {
            all_children_clean = false;
            all_children_pure = false;
        }
    }

    if ((d->flags & APFS_F_LOCAL_CLEAN) == 0 || !all_children_clean ||
        d->verified_child_dirs + missing_children != d->child_count) {
        return;
    }

    d->flags |= APFS_F_DONOR_CLEAN;
    d->transitive_changed = trans_changed;
    if (all_children_pure && trans_changed == 0 && (d->flags & APFS_F_HAS_UNLINKS) == 0) {
        d->flags |= APFS_F_PURE;
    }
    if (d->subtree_nodes >= 16 && d->subtree_nodes <= APFS_CHUNK_LIMIT &&
        trans_changed * 100u <= d->subtree_nodes * 15u) {
        d->flags |= APFS_F_HYBRID;
    }
}

static ssize_t listxattr_any(int fd, const char *path, char *buf, size_t cap) {
    return fd >= 0 ? flistxattr(fd, buf, cap, 0) : listxattr(path, buf, cap, XATTR_NOFOLLOW);
}

SOURCE_COLD_FN bool source_darwin_xattrs_op(int fd, const char *path, ssize_t sz, bool strip, bool ignore_provenance) {
    if (sz < 0) {
        sz = listxattr_any(fd, path, NULL, 0);
    }
    char *buf = NULL;
    bool res = !strip;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (sz <= 0) {
            res = sz == 0 ? strip : !strip;
            break;
        }
        char *nb = realloc(buf, (size_t)sz + 1);
        if (nb == NULL) {
            break;
        }
        buf = nb;
        ssize_t got = listxattr_any(fd, path, buf, (size_t)sz);
        if (got < 0) {
            if (errno == ERANGE) {
                sz = listxattr_any(fd, path, NULL, 0);
                continue;
            }
            break;
        }
        buf[got] = '\0';
        res = strip;
        for (size_t pos = 0; pos < (size_t)got; ) {
            const char *name = buf + pos;
            size_t nlen = strlen(name);
            if (nlen > 0 && (!ignore_provenance || strcmp(name, "com.apple.provenance") != 0)) {
                if (!strip) {
                    res = true;
                    break;
                }
                int rrc = fd >= 0 ? fremovexattr(fd, name, 0) : removexattr(path, name, XATTR_NOFOLLOW);
                if (rrc != 0 && errno != ENOATTR) {
                    res = false;
                }
            }
            pos += nlen + 1;
        }
        break;
    }
    free(buf);
    return res;
}

static SOURCE_COLD_FN bool clear_flags_at(int fd_base, const char *rel, uint32_t flags, uint32_t clear_mask) {
    if ((flags & clear_mask) == 0) {
        return true;
    }
    int ufd = openat(fd_base, rel, O_SYMLINK | O_CLOEXEC | O_NONBLOCK);
    if (ufd < 0) {
        return false;
    }
    bool ok = fchflags(ufd, flags & ~clear_mask) == 0;
    close(ufd);
    return ok;
}

static SOURCE_COLD_FN int rm_rf_rel(char *buf, const char *dest_root, const char *rel_a, const char *rel_b) {
    if (source_path_join(buf, SOURCE_PATH_MAX, dest_root, rel_a) != SOURCE_OK ||
        (rel_b != NULL && source_path_join(buf, SOURCE_PATH_MAX, buf, rel_b) != SOURCE_OK)) {
        return SOURCE_ERR_FORMAT;
    }
    return source_rm_rf(buf);
}

#define VF_IS_REG       1u
#define VF_ALREADY_FAIL 2u

static __attribute__((noinline)) bool verify_and_finalize_cloned(
    const darwin_common_ctx *ctx,
    char *path_buf,
    int fd_base,
    const char *rel,
    source_target_entry *te,
    unsigned vflags,
    const bulk_entry *be
) {
    bool is_reg = (vflags & VF_IS_REG) != 0;
    bool existed = false;
    bool has_st = false;
    bool skip_xattr = false;
    struct stat *st = &te->out_stat;

    if ((vflags & VF_ALREADY_FAIL) != 0) {
        has_st = lstat_at(fd_base, rel, st);
        existed = has_st || errno != ENOENT;
        goto bad;
    }
    if ((ctx->verify_hash || te->verify_donor) && is_reg) {
        int fd = openat(fd_base, rel, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) {
            if (errno != ENOENT) {
                has_st = lstat_at(fd_base, rel, st);
                existed = has_st || errno != ENOENT;
            }
            goto bad;
        }
        existed = true;
        source_oid got;
        has_st = fstat(fd, st) == 0;
        bool hok = has_st && S_ISREG(st->st_mode) && (st->st_flags & APFS_LOCK_FLAGS) == 0 &&
                   st->st_size >= 0 &&
                   source_hash_file_as_blob(ctx->cfg->hash_alg, fd, (uint64_t)st->st_size, true, &got) == SOURCE_OK &&
                   source_oid_eq(&got, &te->oid);
        if (hok) {
            ssize_t xsz = flistxattr(fd, NULL, 0, 0);
            skip_xattr = xsz == 0 || (xsz < 0 && errno == ENOTSUP);
        }
        close(fd);
        if (!hok) {
            goto bad;
        }
    } else {
        if (be != NULL && be->has_file_stat) {
            *st = be->st;
        } else if (!lstat_at(fd_base, rel, st)) {
            existed = errno != ENOENT;
            goto bad;
        }
        existed = true;
        has_st = true;
        if ((st->st_flags & APFS_LOCK_FLAGS) != 0) {
            goto bad;
        }
        if (ctx->verify_hash) {
            source_oid got;
            ssize_t llen = S_ISLNK(st->st_mode) ? readlinkat(fd_base, rel, path_buf, SOURCE_PATH_MAX) : -1;
            if (llen < 0 || (size_t)llen >= SOURCE_PATH_MAX ||
                (be != NULL && (off_t)llen != st->st_size) ||
                source_hash_git_object(ctx->cfg->hash_alg, "blob", path_buf, (size_t)llen, true, &got) != SOURCE_OK ||
                !source_oid_eq(&got, &te->oid)) {
                goto bad;
            }
        } else if (be != NULL) {
            const source_index_entry *de = te->donor_entry;
            if (de == NULL || (is_reg ? !S_ISREG(st->st_mode) : !S_ISLNK(st->st_mode)) ||
                (((uint64_t)st->st_size ^ (uint64_t)de->file_size) |
                 ((uint32_t)st->st_mtimespec.tv_sec ^ de->mtime_sec) |
                 ((uint32_t)st->st_mtimespec.tv_nsec ^ de->mtime_nsec)) != 0) {
                goto bad;
            }
        }
    }

    bool need_restat = false;
    if ((st->st_flags & APFS_USER_CLEAR_FLAGS) != 0) {
        if (!clear_flags_at(fd_base, rel, st->st_flags, APFS_USER_CLEAR_FLAGS)) {
            goto bad;
        }
        need_restat = true;
    }
    mode_t want = (mode_t)(((is_reg && te->mode != 0100755u) ? 0666u : 0777u) & ~(unsigned)ctx->proc_umask);
    if ((st->st_mode & 07777u) != want) {
        if (fchmodat(fd_base, rel, want, AT_SYMLINK_NOFOLLOW) != 0) {
            goto bad;
        }
        need_restat = true;
    }
    if (!skip_xattr) {
        if (join_path_buf(path_buf, SOURCE_PATH_MAX, ctx->dest_root, ctx->dest_root_len, te->path, te->path_len) == 0) {
            goto bad;
        }
        ssize_t sz = listxattr(path_buf, NULL, 0, XATTR_NOFOLLOW);
        if (sz > 0) {
            if (!source_darwin_xattrs_op(-1, path_buf, sz, true, false)) {
                goto bad;
            }
            need_restat = true;
        } else if (sz < 0 && errno != ENOTSUP) {
            goto bad;
        }
    }
    if (need_restat && !lstat_at(fd_base, rel, st)) {
        goto bad;
    }
    te->has_stat = true;
    return true;

bad:
    if (!existed || be != NULL) {
        return false;
    }
    if (has_st && S_ISDIR(st->st_mode)) {
        (void)rm_rf_rel(path_buf, ctx->dest_root, te->path, NULL);
    } else {
        if (has_st) {
            (void)clear_flags_at(fd_base, rel, st->st_flags, UF_IMMUTABLE | UF_APPEND);
        }
        (void)unlinkat(fd_base, rel, 0);
    }
    return false;
}

typedef struct {
    int dirfd;
    darwin_pipeline_worker_arg *wa;
    const apfs_dir *d;
    str_vec rm;
    int rc;
    size_t accepted;
    bool donor_scanned;
} harvest_cb_ctx;

static bool recheck_donor_entry_cb(const bulk_entry *be, void *vctx) {
    harvest_cb_ctx *c = vctx;
    const darwin_common_ctx *ctx = &c->wa->pool->c;
    source_target_entry *te = find_dir_entry(ctx->plan, c->d, true, be->name);
    if (te != NULL && te->donor_entry != NULL) {
        te->donor_stat_matches = be->has_file_stat &&
            source_index_entry_matches_stat(te->donor_entry, &be->st, true, ctx->cfg->file_mode);
    }
    return true;
}

static bool harvest_entry_cb(const bulk_entry *be, void *vctx) {
    harvest_cb_ctx *c = vctx;
    darwin_pipeline_worker_arg *wa = c->wa;
    const darwin_common_ctx *ctx = &wa->pool->c;
    bool is_dir = be->objtype == VDIR;
    void *ent = find_dir_entry(ctx->plan, c->d, !is_dir, be->name);
    if (is_dir) {
        apfs_dir *child = ent;
        if (child != NULL && (child->flags & APFS_F_MISSING) == 0) {
            child->flags |= APFS_F_CLONED;
            return true;
        }
    } else {
        source_target_entry *te = ent;
        if (te != NULL) {
            if (te->has_stat) {
                return true;
            }
            bool reg = te->action == SOURCE_ACT_CLONE_PATH;
            bool sym = te->action == SOURCE_ACT_SYMLINK && te->donor_entry != NULL;
            if (((reg && be->objtype == VREG) || (sym && be->objtype == VLNK)) &&
                (ctx->verify_hash || (reg && te->verify_donor) || (c->donor_scanned && te->donor_stat_matches)) &&
                verify_and_finalize_cloned(ctx, wa->path_buf, c->dirfd, be->name, te, (unsigned)reg, be)) {
                c->accepted++;
                if (reg) {
                    wa->local_stats.cloned_files++;
                } else {
                    wa->local_stats.symlink_files++;
                }
                return true;
            }
        }
        (void)clear_flags_at(c->dirfd, be->name, be->bsd_flags, UF_IMMUTABLE | UF_APPEND);
    }
    c->rc = apfs_strlist_push(&c->rm, be->name);
    return c->rc == SOURCE_OK;
}

static int harvest_dir_entries(darwin_pipeline_worker_arg *wa, int fd, const apfs_dir *d) {
    const darwin_common_ctx *ctx = &wa->pool->c;
    harvest_cb_ctx c = {.dirfd = fd, .wa = wa, .d = d, .rc = SOURCE_OK};
    if (!ctx->verify_hash && d->file_count != 0) {
        int donor_fd = open_dir_nofollow(wa->pool->donor_root_fd, d->rel_path);
        if (donor_fd >= 0) {
            c.donor_scanned = bulk_dir_walk(donor_fd, false, wa->bulk_buf, &wa->be, -1, recheck_donor_entry_cb, &c);
            close(donor_fd);
        }
    }
    if (!bulk_dir_walk(fd, false, wa->bulk_buf, &wa->be, -1, harvest_entry_cb, &c) && c.rc == SOURCE_OK) {
        c.rc = SOURCE_ERR_IO;
    }
    for (size_t i = 0; c.rc == SOURCE_OK && i < c.rm.count; i++) {
        int rrc = rm_rf_rel(wa->path_buf, ctx->dest_root, d->rel_path, c.rm.items[i]);
        if (rrc != SOURCE_OK) {
            c.rc = rrc == SOURCE_ERR_FORMAT ? SOURCE_ERR_FORMAT : SOURCE_ERR_IO;
        }
    }
    free_strlist(&c.rm);
    if (c.rc != SOURCE_OK || c.accepted == d->file_count) {
        return c.rc;
    }
    for (size_t i = 0; i < d->file_count; i++) {
        source_target_entry *te = &ctx->plan->entries[d->file_indices[i]];
        if (!te->has_stat && (te->action == SOURCE_ACT_CLONE_PATH || te->action == SOURCE_ACT_SYMLINK)) {
            if (te->action == SOURCE_ACT_CLONE_PATH) {
                te->action = SOURCE_ACT_MATERIALIZE;
            }
            te->donor_entry = NULL;
        }
    }
    return SOURCE_OK;
}

static int harvest_cloned_dir_rec(
    const darwin_pipeline_pool *p,
    darwin_pipeline_worker_arg *wa,
    int parent_fd,
    int depth,
    apfs_dir *d
) {
    if ((d->flags & APFS_F_CLONED) == 0) {
        return SOURCE_OK;
    }
    int dirfd = open_apfs_dirfd(p->c.dst_root_fd, parent_fd, depth, p->c.max_depth, d);
    if (dirfd < 0) {
        if (errno == ENOENT) {
            d->flags &= (uint16_t)~APFS_F_CLONED;
            return SOURCE_OK;
        }
        return SOURCE_ERR_IO;
    }
    struct stat dst_st;
    if (fstat(dirfd, &dst_st) != 0 || !S_ISDIR(dst_st.st_mode) ||
        (dst_st.st_flags & (SF_IMMUTABLE | SF_APPEND)) != 0 ||
        ((dst_st.st_flags & APFS_USER_CLEAR_FLAGS) != 0 &&
         fchflags(dirfd, dst_st.st_flags & ~(uint32_t)APFS_USER_CLEAR_FLAGS) != 0) ||
        ((dst_st.st_mode & 07777u) != p->c.target_dir_mode && fchmod(dirfd, p->c.target_dir_mode) != 0)) {
        close(dirfd);
        return SOURCE_ERR_IO;
    }
    ssize_t xsz = listxattr_any(dirfd, NULL, NULL, 0);
    if (xsz > 0) {
        (void)source_darwin_xattrs_op(dirfd, NULL, xsz, true, false);
    }
    d->flags |= APFS_F_DIR_CREATED;
    int rc = harvest_dir_entries(wa, dirfd, d);
    if (rc == SOURCE_OK && depth >= 0 && d->child_count > 0) {
        int child_pfd = depth + 1 < p->c.max_depth ? dirfd : -1;
        if (child_pfd < 0) {
            close(dirfd);
            dirfd = -1;
        }
        for (size_t i = 0; rc == SOURCE_OK && i < d->child_count; i++) {
            rc = harvest_cloned_dir_rec(p, wa, child_pfd, child_pfd >= 0 ? depth + 1 : 0, d->children[i]);
        }
    }
    if (dirfd >= 0) {
        close(dirfd);
    }
    return rc;
}

static SOURCE_COLD_FN void ensure_apfs_dir_created(int dst_root_fd, apfs_dir *d) {
    if (d == NULL || d->rel_len == 0 || (d->flags & APFS_F_DIR_CREATED) != 0) {
        return;
    }
    ensure_apfs_dir_created(dst_root_fd, d->parent);
    if (mkdirat(dst_root_fd, d->rel_path, 0777) == 0 || errno == EEXIST) {
        d->flags |= APFS_F_DIR_CREATED;
    }
}

static SOURCE_COLD_FN void create_remaining_apfs_dirs(
    const darwin_common_ctx *ctx,
    int parent_fd,
    int depth,
    const apfs_dir *d
) {
    if ((d->flags & APFS_F_DIR_CREATED) == 0) {
        (void)mkdirat(parent_fd >= 0 ? parent_fd : ctx->dst_root_fd,
                      parent_fd >= 0 ? d->name : d->rel_path, 0777);
    }
    if (d->child_count == 0) {
        return;
    }
    int cur_fd = -1;
    for (size_t i = 0; i < d->child_count && depth + 1 < ctx->max_depth; i++) {
        if ((d->children[i]->flags & APFS_F_DIR_CREATED) == 0) {
            cur_fd = open_apfs_dirfd(ctx->dst_root_fd, parent_fd, depth, ctx->max_depth, d);
            break;
        }
    }
    for (size_t i = 0; i < d->child_count; i++) {
        create_remaining_apfs_dirs(ctx, cur_fd, cur_fd >= 0 ? depth + 1 : 0, d->children[i]);
    }
    if (cur_fd >= 0) {
        close(cur_fd);
    }
}

static SOURCE_COLD_FN int collect_cloneable_subtrees(int dst_root_fd, apfs_dir *d, raw_vec *out) {
    if (d->subtree_nodes <= APFS_CHUNK_LIMIT && (d->flags & (APFS_F_PURE | APFS_F_HYBRID)) != 0) {
        ensure_apfs_dir_created(dst_root_fd, d->parent);
        if (!source_vec_grow(&out->items, &out->cap, out->count + 1, sizeof(apfs_dir *), 64)) {
            return SOURCE_ERR_NOMEM;
        }
        ((apfs_dir **)out->items)[out->count++] = d;
        return SOURCE_OK;
    }
    for (size_t i = 0; i < d->child_count; i++) {
        int rc = collect_cloneable_subtrees(dst_root_fd, d->children[i], out);
        if (rc != SOURCE_OK) {
            return rc;
        }
    }
    return SOURCE_OK;
}

static SOURCE_COLD_FN void pipeline_notify_locked(darwin_pipeline_pool *p, int err, size_t pushed, bool released_clone) {
    if (err != SOURCE_OK && p->err == SOURCE_OK) {
        p->err = err;
    }
    if (p->err == SOURCE_OK && p->c.cancel_flag != NULL && *p->c.cancel_flag != 0) {
        p->err = SOURCE_ERR_SIGNAL;
    }
    bool producers_done = p->producers == 0 && p->q_head[1] == p->q[1].count;
    if (p->err != SOURCE_OK || producers_done || pushed > 1) {
        pthread_cond_broadcast(&p->cv);
    } else if (pushed == 1 || released_clone) {
        pthread_cond_signal(&p->cv);
    }
    pthread_mutex_unlock(&p->mu);
}

typedef enum {
    APFS_SCAN,
    APFS_CLONE,
    APFS_HARVEST
} pipeline_stage;

static SOURCE_COLD_FN void pipeline_finish_vec(
    darwin_pipeline_pool *p,
    pipeline_stage stage,
    raw_vec *src,
    int lrc
) {
    int qi = stage == APFS_SCAN ? 1 : 0;
    size_t elem_sz = qi != 0 ? sizeof(apfs_dir *) : sizeof(darwin_dir_task);
    raw_vec *dst = &p->q[qi];
    pthread_mutex_lock(&p->mu);
    if (lrc == SOURCE_OK && src->count > 0) {
        if (!source_vec_grow(&dst->items, &dst->cap, dst->count + src->count, elem_sz, 64)) {
            lrc = SOURCE_ERR_NOMEM;
        } else {
            memcpy((char *)dst->items + dst->count * elem_sz, src->items, src->count * elem_sz);
            dst->count += src->count;
        }
    }
    p->producers--;
    if (stage == APFS_CLONE) {
        p->active_clones--;
    }
    pipeline_notify_locked(p, lrc, src->count, stage == APFS_CLONE);
    free(src->items);
}

static void *darwin_pipeline_worker(void *arg) {
    darwin_pipeline_worker_arg *wa = (darwin_pipeline_worker_arg *)arg;
    darwin_pipeline_pool *p = wa->pool;

    for (;;) {
        pipeline_stage stage;
        apfs_dir *clone_dir = NULL;
        darwin_dir_task task;

        pthread_mutex_lock(&p->mu);
        for (;;) {
            if (p->c.cancel_flag != NULL && *p->c.cancel_flag != 0 && p->err == SOURCE_OK) {
                pipeline_notify_locked(p, SOURCE_ERR_SIGNAL, 0, false);
                return NULL;
            }
            if (p->err != SOURCE_OK) {
                goto stop;
            }
            if (p->q_head[1] < p->q[1].count && p->active_clones < APFS_MAX_CONCURRENT_CLONES) {
                apfs_dir **cq = (apfs_dir **)p->q[1].items;
                size_t best = p->q_head[1];
                for (size_t ci = best + 1; ci < p->q[1].count; ci++) {
                    if (cq[ci]->subtree_nodes > cq[best]->subtree_nodes) {
                        best = ci;
                    }
                }
                clone_dir = cq[best];
                cq[best] = cq[p->q_head[1]++];
                p->active_clones++;
                p->producers++;
                stage = APFS_CLONE;
                break;
            }
            if (p->scan_next < p->scan_count) {
                task = p->scan_tasks[p->scan_next++];
                stage = APFS_SCAN;
                break;
            }
            if (p->q_head[0] < p->q[0].count) {
                task = ((const darwin_dir_task *)p->q[0].items)[p->q_head[0]++];
                if (!task.recurse) {
                    p->producers++;
                }
                stage = APFS_HARVEST;
                break;
            }
            if (p->producers == 0) {
stop:
                pthread_mutex_unlock(&p->mu);
                return NULL;
            }
            pthread_cond_wait(&p->cv, &p->mu);
        }
        pthread_mutex_unlock(&p->mu);

        if (stage == APFS_CLONE) {
            raw_vec local_htasks = {NULL, 0, 0};
            int lrc = SOURCE_OK;
            if (clone_at(p->donor_root_fd, clone_dir->rel_path, p->c.dst_root_fd, clone_dir->rel_path)) {
                wa->local_stats.dir_cloned_subtrees++;
                clone_dir->flags |= APFS_F_CLONED;
                lrc = collect_split_dir_tasks(clone_dir, NULL, &local_htasks);
            }
            pipeline_finish_vec(p, stage, &local_htasks, lrc);
        } else {
            int init_depth = task.recurse ? 0 : -1;
            if (stage == APFS_SCAN) {
                scan_donor_dir_rec(p, wa, -1, init_depth, task.dir, -1);
                if (__atomic_sub_fetch(&task.top->pending_scan_tasks, 1, __ATOMIC_ACQ_REL) == 0) {
                    rollup_apfs_dir_purity(task.top);
                    raw_vec local_clones = {NULL, 0, 0};
                    int lrc = collect_cloneable_subtrees(p->c.dst_root_fd, task.top, &local_clones);
                    pipeline_finish_vec(p, stage, &local_clones, lrc);
                }
            } else {
                int hrc = harvest_cloned_dir_rec(p, wa, -1, init_depth, task.dir);
                if (!task.recurse) {
                    raw_vec children = {NULL, 0, 0};
                    for (size_t i = 0; hrc == SOURCE_OK && i < task.dir->child_count; i++) {
                        hrc = collect_split_dir_tasks(task.dir->children[i], NULL, &children);
                    }
                    if (hrc == SOURCE_OK && children.count > 1) {
                        qsort(children.items, children.count, sizeof(darwin_dir_task), dir_task_weight_desc_cmp);
                    }
                    pipeline_finish_vec(p, stage, &children, hrc);
                } else if (hrc != SOURCE_OK) {
                    pthread_mutex_lock(&p->mu);
                    pipeline_notify_locked(p, hrc, 0, false);
                    return NULL;
                }
            }
        }
    }
}

static SOURCE_COLD_FN void add_darwin_stats(source_stats *dst, const darwin_worker_stats *src) {
    dst->cloned_files += src->cloned_files;
    dst->dir_cloned_subtrees += src->dir_cloned_subtrees;
    dst->oid_donor_matches += src->oid_donor_matches;
    dst->materialized_files += src->materialized_files;
    dst->symlink_files += src->symlink_files;
    dst->gitlink_entries += src->gitlink_entries;
}

static SOURCE_COLD_FN void run_darwin_workers(int nw, void *(*fn)(void *), void *wargs, size_t elem_sz, source_stats *stats) {
    pthread_t th[12];
    int started = 0;
    while (started < nw - 1 &&
           pthread_create(&th[started], NULL, fn, (char *)wargs + (size_t)started * elem_sz) == 0) {
        started++;
    }
    fn((char *)wargs + (size_t)started * elem_sz);
    for (int t = 0; t < started; t++) {
        pthread_join(th[t], NULL);
    }
    for (int t = 0; t <= started; t++) {
        add_darwin_stats(stats, (const darwin_worker_stats *)((const char *)wargs + (size_t)t * elem_sz));
    }
}

static SOURCE_COLD_FN int run_apfs_subtree_pipeline(
    const darwin_common_ctx *ctx,
    const source_donor_wt *primary_donor,
    int donor_root_fd,
    apfs_dir *root,
    source_stats *stats,
    int nw
) {
    if (root->child_count == 0) {
        return SOURCE_OK;
    }

    if (root->child_count > 1) {
        qsort(root->children, root->child_count, sizeof(apfs_dir *), apfs_dir_trans_desc_cmp);
        if (root->children[0]->subtree_nodes > root->children[1]->subtree_nodes * 2u) {
            apfs_dir *tmp = root->children[0];
            root->children[0] = root->children[1];
            root->children[1] = tmp;
        }
    }

    raw_vec scan_tasks = {NULL, 0, 0};
    int rc = SOURCE_OK;
    for (size_t i = 0; i < root->child_count; i++) {
        apfs_dir *top = root->children[i];
        size_t before = scan_tasks.count;
        rc = collect_split_dir_tasks(top, top, &scan_tasks);
        if (rc != SOURCE_OK) {
            break;
        }
        size_t added = scan_tasks.count - before;
        if (added > 1) {
            qsort((darwin_dir_task *)scan_tasks.items + before, added, sizeof(darwin_dir_task), dir_task_weight_desc_cmp);
        }
        top->pending_scan_tasks = added;
    }
    if (rc != SOURCE_OK) {
        free(scan_tasks.items);
        return rc;
    }

    darwin_pipeline_pool pool;
    memset(&pool, 0, sizeof(pool));
    pool.c = *ctx;
    pool.primary_donor = primary_donor;
    pool.donor_root_fd = donor_root_fd;
    pool.scan_tasks = (const darwin_dir_task *)scan_tasks.items;
    pool.scan_count = scan_tasks.count;
    pool.producers = root->child_count;
    pthread_mutex_init(&pool.mu, NULL);
    pthread_cond_init(&pool.cv, NULL);

    size_t scratch_sz = APFS_BULK_BUFSZ + SOURCE_PATH_MAX + APFS_SUB_BUFSZ;
    size_t wargs_bytes = (size_t)nw * sizeof(darwin_pipeline_worker_arg);
    uint8_t *mem = calloc(1, wargs_bytes + (size_t)nw * scratch_sz);
    if (mem != NULL) {
        darwin_pipeline_worker_arg *wargs = (darwin_pipeline_worker_arg *)mem;
        uint8_t *raw = mem + wargs_bytes;
        for (int t = 0; t < nw; t++) {
            wargs[t].pool = &pool;
            wargs[t].bulk_buf = raw + (size_t)t * scratch_sz;
            wargs[t].path_buf = (char *)(wargs[t].bulk_buf + APFS_BULK_BUFSZ);
            wargs[t].sub_buf = wargs[t].path_buf + SOURCE_PATH_MAX;
        }
        run_darwin_workers(nw, darwin_pipeline_worker, wargs, sizeof(wargs[0]), stats);
        rc = pool.err;
        free(mem);
    } else {
        rc = SOURCE_ERR_NOMEM;
    }
    pthread_cond_destroy(&pool.cv);
    pthread_mutex_destroy(&pool.mu);
    free(pool.q[0].items);
    free(pool.q[1].items);
    free(scan_tasks.items);
    return rc;
}

static __attribute__((noinline)) int materialize_odb_entry_darwin(source_odb *odb, int dst_root_fd, source_target_entry *te, darwin_worker_stats *st, bool is_sym) {
    int rc = write_odb_entry_at(odb, dst_root_fd, te->path, te, is_sym);
    if (rc == SOURCE_OK) {
        if (is_sym) {
            st->symlink_files++;
        } else {
            te->materialized = true;
            st->materialized_files++;
        }
    }
    return rc;
}

typedef struct {
    size_t next;
    size_t end;
    size_t batch;
} darwin_file_queue;

typedef struct {
    darwin_common_ctx c;
    source_odb *odb;
    int *donor_root_fds;
    size_t donor_count;
    const size_t *pending_indices;
    darwin_file_queue clones;
    darwin_file_queue writes;
    int err;
} darwin_pool_ctx;

typedef struct {
    darwin_worker_stats local_stats;
    darwin_pool_ctx *pool;
    char *path_buf;
    darwin_file_queue *queue;
} darwin_worker_arg;

static SOURCE_COLD_FN bool try_clone_verified_entry(const darwin_pool_ctx *pool, char *path_buf, source_target_entry *te, bool is_sym) {
    if (te->donor_entry == NULL || te->donor_wt_idx >= pool->donor_count) {
        return false;
    }
    int sroot = pool->donor_root_fds[te->donor_wt_idx];
    if (sroot < 0) {
        return false;
    }
    const source_index_entry *de = te->donor_entry;
    struct stat sb;
    if (!lstat_at(sroot, de->path, &sb) ||
        (sb.st_flags & APFS_LOCK_FLAGS) != 0 ||
        (is_sym ? !S_ISLNK(sb.st_mode) : !S_ISREG(sb.st_mode)) ||
        !source_index_entry_matches_stat(de, &sb, pool->c.cfg->trust_ctime, pool->c.cfg->file_mode)) {
        return false;
    }
    int droot = pool->c.dst_root_fd;
    if (!clone_at(sroot, de->path, droot, te->path)) {
        return false;
    }
    struct stat sa;
    bool same = lstat_at(sroot, de->path, &sa) &&
                (((uint64_t)sb.st_dev ^ (uint64_t)sa.st_dev) |
                 ((uint64_t)sb.st_ino ^ (uint64_t)sa.st_ino) |
                 ((uint64_t)sb.st_size ^ (uint64_t)sa.st_size) |
                 ((uint64_t)sb.st_flags ^ (uint64_t)sa.st_flags) |
                 ((uint64_t)sb.st_mtimespec.tv_sec ^ (uint64_t)sa.st_mtimespec.tv_sec) |
                 ((uint64_t)sb.st_mtimespec.tv_nsec ^ (uint64_t)sa.st_mtimespec.tv_nsec) |
                 ((uint64_t)sb.st_ctimespec.tv_sec ^ (uint64_t)sa.st_ctimespec.tv_sec) |
                 ((uint64_t)sb.st_ctimespec.tv_nsec ^ (uint64_t)sa.st_ctimespec.tv_nsec)) == 0;
    unsigned vf = (unsigned)(!is_sym) | (same ? 0u : VF_ALREADY_FAIL);
    return verify_and_finalize_cloned(&pool->c, path_buf, droot, te->path, te, vf, NULL);
}

typedef struct {
    size_t dst;
    size_t src;
} darwin_dedup_pair;

static SOURCE_COLD_FN darwin_dedup_pair *extract_darwin_dedups(
    const source_plan *plan,
    size_t *pending,
    size_t *pending_count_io,
    size_t mat_count,
    size_t *dedup_count_out
) {
    *dedup_count_out = 0;
    if (mat_count < 2) {
        return NULL;
    }
    size_t cap = 128;
    while (cap < mat_count * 2) {
        cap *= 2;
    }
    size_t *tab = calloc(cap, sizeof(size_t));
    darwin_dedup_pair *pairs = tab != NULL ? malloc(mat_count * sizeof(*pairs)) : NULL;
    if (pairs == NULL) {
        free(tab);
        return NULL;
    }
    size_t mask = cap - 1;
    size_t wr = 0;
    size_t dc = 0;
    for (size_t p = 0; p < *pending_count_io; p++) {
        size_t idx = pending[p];
        const source_target_entry *te = &plan->entries[idx];
        if (te->action == SOURCE_ACT_MATERIALIZE) {
            size_t src = dedup_source(plan, idx, tab, mask);
            if (src != SIZE_MAX) {
                pairs[dc++] = (darwin_dedup_pair){idx, src};
                continue;
            }
        }
        pending[wr++] = idx;
    }
    free(tab);
    *pending_count_io = wr;
    *dedup_count_out = dc;
    return pairs;
}

static void record_file_error(darwin_pool_ctx *pool, int rc) {
    int expected = SOURCE_OK;
    (void)__atomic_compare_exchange_n(&pool->err, &expected, rc, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

static void *darwin_file_worker(void *arg) {
    darwin_worker_arg *wa = (darwin_worker_arg *)arg;
    darwin_pool_ctx *pool = wa->pool;
    darwin_file_queue *queue = wa->queue;
    for (;;) {
        if (pool->c.cancel_flag != NULL && *pool->c.cancel_flag != 0) {
            record_file_error(pool, SOURCE_ERR_SIGNAL);
            break;
        }
        if (__atomic_load_n(&pool->err, __ATOMIC_ACQUIRE) != SOURCE_OK) {
            break;
        }
        size_t start = __atomic_fetch_add(&queue->next, queue->batch, __ATOMIC_RELAXED);
        if (start >= queue->end) {
            if (queue == &pool->writes) {
                break;
            }
            queue = &pool->writes;
            continue;
        }
        size_t end = start + queue->batch;
        if (end > queue->end) {
            end = queue->end;
        }
        for (size_t k = start; k < end; k++) {
            source_target_entry *te = &pool->c.plan->entries[pool->pending_indices[k]];
            if (te->action == SOURCE_ACT_GITLINK) {
                (void)mkdirat(pool->c.dst_root_fd, te->path, 0777);
                if (lstat_at(pool->c.dst_root_fd, te->path, &te->out_stat)) {
                    te->out_stat.st_size = 0;
                    te->has_stat = true;
                }
                wa->local_stats.gitlink_entries++;
                continue;
            }
            bool is_sym = te->action == SOURCE_ACT_SYMLINK && pool->c.cfg->symlinks;
            if (queue == &pool->clones && try_clone_verified_entry(pool, wa->path_buf, te, is_sym)) {
                if (is_sym) {
                    wa->local_stats.symlink_files++;
                } else {
                    wa->local_stats.cloned_files++;
                    wa->local_stats.oid_donor_matches += (uint64_t)(te->action == SOURCE_ACT_CLONE_OID);
                }
                continue;
            }
            int rc = materialize_odb_entry_darwin(pool->odb, pool->c.dst_root_fd, te, &wa->local_stats, is_sym);
            if (rc != SOURCE_OK) {
                record_file_error(pool, rc);
                break;
            }
        }
    }
    return NULL;
}

SOURCE_COLD_FN __attribute__((noinline)) int source_cow_materialize(
    const source_config *cfg,
    const source_add_opts *opts,
    source_odb *odb,
    const source_donor_wt *donors,
    size_t donor_count,
    const char *dest_root,
    source_plan *plan,
    source_stats *stats,
    volatile sig_atomic_t *cancel_flag
) {
    if (donor_count > MAX_DONORS) {
        return SOURCE_ERR_FORMAT;
    }
    mode_t proc_umask = umask(0);
    (void)umask(proc_umask);
    bool strict_umask = (proc_umask & 0755u) != 0;

    int dst_root_fd = open(dest_root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dst_root_fd < 0) {
        return SOURCE_ERR_IO;
    }

    source_arena dir_arena = {.default_block_size = 65536};
    apfs_dir root;
    memset(&root, 0, sizeof(root));
    root.rel_path = "";
    root.name = "";

    int rc = SOURCE_OK;
    int donor_root_fds[MAX_DONORS];
    open_donor_roots(donors, donor_count, donor_root_fds);

    apfs_dir *last_dir = &root;
    const source_index *sym_didx = (cfg->symlinks && donor_count > 0 && donors[0].loaded) ? &donors[0].index : NULL;
    for (size_t i = 0; i < plan->count; i++) {
        source_target_entry *te = &plan->entries[i];
        if (te->action == SOURCE_ACT_SKIP_SPARSE) {
            continue;
        }
        if (sym_didx != NULL && te->action == SOURCE_ACT_SYMLINK && te->donor_entry == NULL) {
            const source_index_entry *de = find_donor_by_path(sym_didx, te->path, te->path_len);
            if (de != NULL && de->mode == 0120000u &&
                source_oid_eq(&de->oid, &te->oid) &&
                source_index_entry_is_certifiable(de, &sym_didx->index_mtime)) {
                te->donor_entry = de;
            }
        }
        if (te->dir_len != last_dir->rel_len || memcmp(te->path, last_dir->rel_path, te->dir_len) != 0) {
            last_dir = apfs_find_or_add_dir(&root, te->path, te->dir_len, &dir_arena);
        }
        if (last_dir == NULL || !source_vec_grow((void **)&last_dir->file_indices, &last_dir->file_cap, last_dir->file_count + 1, sizeof(size_t), 16)) {
            rc = SOURCE_ERR_NOMEM;
            goto cleanup;
        }
        last_dir->file_indices[last_dir->file_count++] = i;
    }

    (void)apfs_prepare_tree(plan, &root, &root);
    rc = resolve_darwin_non_ascii_collisions(plan, &root, dst_root_fd);

    int nw = source_cpu_count();
    nw = nw < 4 ? 4 : (nw > 12 ? 12 : nw);

    darwin_common_ctx cctx = {
        .cfg = cfg,
        .dest_root = dest_root,
        .dest_root_len = strlen(dest_root),
        .plan = plan,
        .cancel_flag = cancel_flag,
        .dst_root_fd = dst_root_fd,
        .max_depth = compute_fd_max_depth(nw),
        .proc_umask = proc_umask,
        .target_dir_mode = (mode_t)(0777u & ~(unsigned)proc_umask),
        .verify_hash = opts->verify_mode == SOURCE_VERIFY_HASH
    };

    if (rc == SOURCE_OK && !strict_umask && donor_count > 0 && donors[0].loaded && donor_root_fds[0] >= 0) {
        acl_t acl = acl_get_fd_np(dst_root_fd, ACL_TYPE_EXTENDED);
        if (acl != NULL) {
            acl_free(acl);
        } else {
            rc = run_apfs_subtree_pipeline(&cctx, &donors[0], donor_root_fds[0], &root, stats, nw);
        }
    }

    for (size_t i = 0; rc == SOURCE_OK && i < root.child_count; i++) {
        create_remaining_apfs_dirs(&cctx, dst_root_fd, 0, root.children[i]);
    }

    size_t dedup_count = 0;
    darwin_dedup_pair *dedups = NULL;
    if (rc == SOURCE_OK && plan->count > 0) {
        size_t *pending = malloc(plan->count * sizeof(size_t));
        size_t pending_count = 0;
        size_t mat_count = 0;
        size_t clone_count = 0;
        if (pending == NULL) {
            rc = SOURCE_ERR_NOMEM;
        }
        for (size_t i = 0; rc == SOURCE_OK && i < plan->count; i++) {
            const source_target_entry *te = &plan->entries[i];
            if (te->has_stat || te->case_collision) {
                continue;
            }
            if (te->action == SOURCE_ACT_SKIP_SPARSE) {
                stats->skipped_sparse_files++;
            } else if (te->action == SOURCE_ACT_ATTR_CHECKOUT) {
                stats->attr_fallback_files++;
            } else if (te->donor_entry != NULL && (te->action <= SOURCE_ACT_CLONE_OID ||
                       (te->action == SOURCE_ACT_SYMLINK && cfg->symlinks))) {
                clone_count++;
                pending[plan->count - clone_count] = i;
            } else {
                pending[pending_count++] = i;
                mat_count += (size_t)(te->action == SOURCE_ACT_MATERIALIZE);
            }
        }
        if (rc == SOURCE_OK) {
            dedups = extract_darwin_dedups(plan, pending, &pending_count, mat_count, &dedup_count);
        }
        if (rc == SOURCE_OK && (pending_count > 0 || clone_count > 0)) {
            darwin_pool_ctx pool = {
                .c = cctx,
                .odb = odb,
                .donor_root_fds = donor_root_fds,
                .donor_count = donor_count,
                .pending_indices = pending,
                .clones = {plan->count - clone_count, plan->count, 1},
                .writes = {0, pending_count, pending_count < (size_t)nw * 4 ? 1u : 4u},
                .err = SOURCE_OK
            };
            size_t clone_workers = clone_count < APFS_MAX_FILE_CLONES ? clone_count : APFS_MAX_FILE_CLONES;
            size_t jobs = clone_workers + pending_count;
            int fnw = jobs < (size_t)nw ? (int)jobs : nw;
            char *pbufs = malloc((size_t)fnw * SOURCE_PATH_MAX);
            if (pbufs == NULL) {
                rc = SOURCE_ERR_NOMEM;
            } else {
                darwin_worker_arg wargs[12];
                memset(wargs, 0, sizeof(wargs));
                for (int t = 0; t < fnw; t++) {
                    wargs[t].pool = &pool;
                    wargs[t].queue = (size_t)t < clone_workers ? &pool.clones : &pool.writes;
                    wargs[t].path_buf = pbufs + (size_t)t * SOURCE_PATH_MAX;
                }
                run_darwin_workers(fnw, darwin_file_worker, wargs, sizeof(wargs[0]), stats);
                rc = pool.err;
                free(pbufs);
            }
        }
        free(pending);
    }

    darwin_worker_stats tail_stats;
    memset(&tail_stats, 0, sizeof(tail_stats));
    for (size_t k = 0; rc == SOURCE_OK && k < dedup_count; k++) {
        source_target_entry *te = &plan->entries[dedups[k].dst];
        const source_target_entry *me = &plan->entries[dedups[k].src];
        if (clone_at(dst_root_fd, me->path, dst_root_fd, te->path)) {
            bool mode_ok = me->mode == te->mode ||
                           fchmodat(dst_root_fd, te->path,
                                    (mode_t)((te->mode == 0100755u ? 0777u : 0666u) & ~(unsigned)proc_umask),
                                    AT_SYMLINK_NOFOLLOW) == 0;
            if (mode_ok && lstat_at(dst_root_fd, te->path, &te->out_stat)) {
                te->has_stat = true;
                stats->dedup_cloned_files++;
                continue;
            }
        }
        (void)unlinkat(dst_root_fd, te->path, 0);
        rc = materialize_odb_entry_darwin(odb, dst_root_fd, te, &tail_stats, false);
    }
    free(dedups);

    if (rc == SOURCE_OK && plan->has_case_collisions) {
        for (size_t i = 0; i < plan->count; i++) {
            source_target_entry *te = &plan->entries[i];
            if (!te->case_collision || te->action >= SOURCE_ACT_ATTR_CHECKOUT) {
                continue;
            }
            (void)unlinkat(dst_root_fd, te->path, 0);
            rc = materialize_odb_entry_darwin(odb, dst_root_fd, te, &tail_stats, te->action == SOURCE_ACT_SYMLINK && cfg->symlinks);
            if (rc != SOURCE_OK) {
                break;
            }
        }
    }
    add_darwin_stats(stats, &tail_stats);

cleanup:
    apfs_dir_free_arrays(&root);
    source_arena_free(&dir_arena);
    close_donor_roots(donor_root_fds, donor_count);
    close(dst_root_fd);
    return rc;
}

#else
typedef int source_cow_darwin_unused;
#endif
