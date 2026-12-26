#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "pack_index.h"
#include "hash.h"
#include "inflate.h"
#include "util.h"

#if defined(__ARM_FEATURE_CRC32) && defined(__AARCH64EL__)
#include <arm_acle.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

enum {
    INFLATE_BUDGET = 8 * SOURCE_DELTA_CACHE_MAX_BYTES,
    INITIAL_BYTES = 512,
    PROBE_BYTES = 32 * 1024,
    MAX_WORKERS = 10
};

typedef struct entry entry;
typedef struct identity identity;

struct identity {
    source_oid oid;
    identity *next;
    entry *object;
    entry *waiting;
};

struct entry {
    size_t off, pos, len, consumed;
    uint32_t crc;
    source_obj_type type;
    uint8_t *data;
    identity *id, *ref;
    entry *base, *child, *next;
};

typedef struct {
    int fd;
    char path[SOURCE_PATH_MAX];
} temp_file;

struct source_pack_writer {
    temp_file pack, idx;
    char dir[SOURCE_PATH_MAX];
    source_hash_alg alg;
    size_t pack_len, rawsz;
    uint8_t *map;
    source_oid sum;
    size_t count, used;
    entry *entries;
    identity *ids, **buckets;
    entry *jobs;
    pthread_mutex_t lock;
    int error;
    size_t probed;
};

static void discard(temp_file *f) {
    if (f->fd >= 0) {
        close(f->fd);
        if (*f->path) unlink(f->path);
    }
}

void source_pack_writer_abort(source_pack_writer *w) {
    if (!w) return;
    discard(&w->pack);
    discard(&w->idx);
    free(w);
}

static int create_temp(temp_file *f, const char *dir, const char *name) {
    if (source_path_join(f->path, sizeof(f->path), dir, name)) return SOURCE_ERR_IO;
    f->fd = mkostemp(f->path, O_CLOEXEC);
    return f->fd < 0 || fchmod(f->fd, 0644) ? SOURCE_ERR_IO : SOURCE_OK;
}

int source_pack_writer_begin(source_pack_writer **out, const char *objects_dir, source_hash_alg alg) {
    *out = NULL;
    if (alg != SOURCE_HASH_SHA1 && alg != SOURCE_HASH_SHA256) return SOURCE_ERR_FORMAT;
    source_pack_writer *w = calloc(1, sizeof(*w));
    if (!w) return SOURCE_ERR_NOMEM;
    w->pack.fd = w->idx.fd = -1;
    w->alg = alg;
    w->rawsz = source_oid_rawsz(alg);
    if (source_path_join(w->dir, sizeof(w->dir), objects_dir, "pack") ||
        source_mkdir_p(w->dir, 0755) || create_temp(&w->pack, w->dir, "tmp_pack_XXXXXX")) {
        source_pack_writer_abort(w);
        return SOURCE_ERR_IO;
    }
    *out = w;
    return SOURCE_OK;
}

int source_pack_writer_feed(source_pack_writer *w, const uint8_t *data, size_t len) {
    if (len > SIZE_MAX - w->pack_len || source_write_all(w->pack.fd, data, len)) return SOURCE_ERR_IO;
    w->pack_len += len;
    return SOURCE_OK;
}

static uint32_t crc32_entry(const uint8_t *p, size_t n) {
    uint32_t c = UINT32_MAX;
#if defined(__ARM_FEATURE_CRC32) && defined(__AARCH64EL__)
    while (n >= 8) {
        uint64_t word;
        memcpy(&word, p, sizeof(word));
        c = __crc32d(c, word);
        p += 8;
        n -= 8;
    }
    while (n--) c = __crc32b(c, *p++);
#else
    static const uint32_t table[] = {
        0, 0x1db71064, 0x3b6e20c8, 0x26d930ac, 0x76dc4190, 0x6b6b51f4, 0x4db26158, 0x5005713c,
        0xedb88320, 0xf00f9344, 0xd6d6a3e8, 0xcb61b38c, 0x9b64c2b0, 0x86d3d2d4, 0xa00ae278, 0xbdbdf21c
    };
    while (n--) {
        c ^= *p++;
        c = (c >> 4) ^ table[c & 15];
        c = (c >> 4) ^ table[c & 15];
    }
#endif
    return ~c;
}

static identity *lookup(source_pack_writer *w, const source_oid *oid) {
    identity **bucket = &w->buckets[source_get_be32(oid->bytes) % w->count];
    for (identity *id = *bucket; id; id = id->next)
        if (source_oid_eq(&id->oid, oid)) return id;
    identity *id = &w->ids[w->used++];
    id->oid = *oid;
    id->next = *bucket;
    return *bucket = id;
}

static int identify(source_pack_writer *w, entry *e) {
    static const char names[][7] = {"", "commit", "tree", "blob", "tag"};
    source_oid oid;
    if (e->type < SOURCE_OBJ_COMMIT || e->type > SOURCE_OBJ_TAG ||
        source_hash_git_object(w->alg, names[e->type], e->data, e->len, w->alg == SOURCE_HASH_SHA1, &oid))
        return SOURCE_ERR_FORMAT;
    if (e->id) return source_oid_eq(&e->id->oid, &oid) ? SOURCE_OK : SOURCE_ERR_FORMAT;
    pthread_mutex_lock(&w->lock);
    e->id = lookup(w, &oid);
    int rc = e->id->object ? SOURCE_ERR_FORMAT : SOURCE_OK;
    if (!rc) e->id->object = e;
    pthread_mutex_unlock(&w->lock);
    return rc;
}

static entry *by_offset(entry *entries, size_t n, uint64_t off) {
    size_t lo = 0;
    while (lo < n) {
        size_t mid = (lo + n) / 2;
        if (entries[mid].off == off) return &entries[mid];
        if (entries[mid].off < off) lo = mid + 1;
        else n = mid;
    }
    return NULL;
}

static int inflate_entry(source_pack_writer *w, entry *e) {
    size_t avail = w->pack_len - w->rawsz - e->pos;
    if (e->type == SOURCE_OBJ_NONE && avail > PROBE_BYTES) avail = PROBE_BYTES;
    if (e->len / 1032 > avail) return SOURCE_ERR_FORMAT;
    return source_zlib_inflate(w->map + e->pos, avail, &e->data, &e->len, e->len, &e->consumed);
}

static void run_workers(source_pack_writer *w);

static int parse_entries(source_pack_writer *w) {
    size_t budget = INFLATE_BUDGET;
    entry *ahead = w->entries + w->count;
    entry *limit = ahead;
    size_t end = w->pack_len - w->rawsz;
    for (size_t i = 12; i + 1 < end && limit < ahead + w->count; i++) {
        uint8_t flags = w->map[i + 1];
        if (w->map[i] == 0x78 && !(flags & 0x20) && (0x7800u + flags) % 31 == 0) {
            limit->len = INITIAL_BYTES;
            limit->pos = i;
            limit->next = w->jobs;
            w->jobs = limit++;
        }
    }
    run_workers(w);
    size_t pos = 12;
    for (size_t i = 0; i < w->count; i++) {
        entry *e = &w->entries[i];
        source_pack_header h;
        if (source_odb_pack_header(w->map, end, w->rawsz, pos, &h) || h.size >= SIZE_MAX)
            return SOURCE_ERR_FORMAT;
        e->off = pos;
        e->pos = h.pos;
        e->len = (size_t)h.size;
        e->type = h.type;
        while (ahead < limit && ahead->pos < h.pos) ahead++;
        if (ahead < limit && ahead->pos == h.pos && ahead->data) {
            e->len = ahead->len;
            e->consumed = ahead->consumed;
            e->data = ahead->data;
            ahead->data = NULL;
        } else {
            int rc = inflate_entry(w, e);
            if (rc) return rc;
        }
        if (e->len != h.size) return SOURCE_ERR_FORMAT;
        pos = e->pos + e->consumed;
        size_t charge = e->len + INITIAL_BYTES;
        if (budget >= charge) budget -= charge;
        else {
            free(e->data);
            e->data = NULL;
        }
        e->crc = crc32_entry(w->map + e->off, pos - e->off);
        entry **pending;
        if (h.type == SOURCE_OBJ_OFS_DELTA) {
            e->base = by_offset(w->entries, i, h.base_offset);
            if (!e->base) return SOURCE_ERR_FORMAT;
            pending = &e->base->child;
        } else if (h.type == SOURCE_OBJ_REF_DELTA) {
            e->ref = lookup(w, &h.base_oid);
            pending = &e->ref->waiting;
        } else {
            pending = w->jobs && w->jobs->len > e->len ? &w->jobs->next : &w->jobs;
        }
        e->next = *pending;
        *pending = e;
    }
    return pos == end ? SOURCE_OK : SOURCE_ERR_FORMAT;
}

static int resolve(source_pack_writer *w, entry *base) {
    unsigned depth = 0;
    while (base) {
        entry **pending = base->child ? &base->child : &base->id->waiting;
        entry *e = *pending;
        if (!e) {
            if (base->off) {
                free(base->data);
                base->data = NULL;
            }
            if (!depth) break;
            depth--;
            base = base->base;
            continue;
        }
        if (++depth > SOURCE_DELTA_MAX_DEPTH) return SOURCE_ERR_FORMAT;
        if (!e->data) {
            int rc = inflate_entry(w, e);
            if (rc) return rc;
        }
        *pending = e->next;
        e->base = base;
        e->type = base->type;
        uint8_t *data;
        int rc = source_odb_apply_delta(base->data, base->len, e->data, e->len, &data, &e->len);
        if (rc) return rc;
        free(e->data);
        e->data = data;
        if (identify(w, e)) return SOURCE_ERR_FORMAT;
        if (base->off && !base->child && !base->id->waiting) {
            free(base->data);
            base->data = NULL;
        }
        base = e;
    }
    return SOURCE_OK;
}

static void *process_entries(void *arg) {
    source_pack_writer *w = arg;
    pthread_mutex_lock(&w->lock);
    while (w->jobs && !w->error) {
        entry *e = w->jobs;
        w->jobs = e->next;
        pthread_mutex_unlock(&w->lock);
        int rc = e->data ? SOURCE_OK : inflate_entry(w, e);
        if (e->type != SOURCE_OBJ_NONE && !rc) {
            rc = identify(w, e);
            if (!rc) rc = resolve(w, e);
        }
        pthread_mutex_lock(&w->lock);
        if (e->type == SOURCE_OBJ_NONE) {
            if ((w->probed += e->len + INITIAL_BYTES) >= INFLATE_BUDGET) w->jobs = NULL;
            continue;
        }
        if (rc) w->error = rc;
    }
    pthread_mutex_unlock(&w->lock);
    return NULL;
}

static void run_workers(source_pack_writer *w) {
    pthread_t workers[MAX_WORKERS - 1];
    long cpus = sysconf(_SC_NPROCESSORS_ONLN);
    size_t n = 0;
    if (w->count >= 128 && w->jobs && w->jobs->next) {
        while (n + 1 < MAX_WORKERS && (long)n + 1 < cpus &&
               !pthread_create(&workers[n], NULL, process_entries, w)) n++;
    }
    process_entries(w);
    while (n) pthread_join(workers[--n], NULL);
}

static int resolve_all(source_pack_writer *w, source_odb *odb, size_t *total) {
    run_workers(w);
    if (w->error) return w->error;
    for (size_t i = 0; i < w->used; i++) {
        identity *id = &w->ids[i];
        if (!id->waiting || !odb) continue;
        entry *e = &w->entries[*total];
        int rc = source_odb_read(odb, &id->oid, &e->type, &e->data, &e->len);
        if (rc == SOURCE_ERR_NOTFOUND) continue;
        if (rc) return rc;
        (*total)++;
        e->id = id;
        e->child = id->waiting;
        id->waiting = NULL;
        e->next = w->jobs;
        w->jobs = e;
    }
    if (w->jobs) run_workers(w);
    if (w->error) return w->error;
    if (w->used > UINT32_MAX) return SOURCE_ERR_FORMAT;
    for (size_t i = 0; i < w->count; i++) {
        entry *e = &w->entries[i];
        if (!e->id) return SOURCE_ERR_FORMAT;
        if (w->used == *total) continue;
        unsigned depth = 0;
        while (e && e->base) {
            if (++depth > SOURCE_DELTA_MAX_DEPTH) return SOURCE_ERR_FORMAT;
            e = e->ref ? e->ref->object : e->base;
        }
    }
    return SOURCE_OK;
}

static int append_base(source_pack_writer *w, entry *e) {
    size_t n = e->len;
    size_t extra = 32 + 5 * (n / 65535);
    if (n > SIZE_MAX - extra) return SOURCE_ERR_FORMAT;
    uint8_t *buf = malloc(n + extra);
    if (!buf) return SOURCE_ERR_NOMEM;
    uint8_t *p = buf;
    uint8_t b = (uint8_t)((unsigned)e->type << 4 | (n & 15));
    n >>= 4;
    while (n) {
        *p++ = b | 128;
        b = (uint8_t)(n & 127);
        n >>= 7;
    }
    *p++ = b;
    *p++ = 0x78;
    *p++ = 1;
    uint32_t a = 1, sum = 0;
    do {
        size_t len = e->len - n;
        if (len > 65535) len = 65535;
        *p++ = n + len == e->len;
        *p++ = (uint8_t)len;
        *p++ = (uint8_t)(len >> 8);
        *p++ = (uint8_t)~len;
        *p++ = (uint8_t)(~len >> 8);
        for (size_t i = 0; i < len; i++) {
            *p = e->data[n++];
            a = (a + *p++) % 65521;
            sum = (sum + a) % 65521;
        }
    } while (n < e->len);
    source_put_be32(p, sum << 16 | a);
    size_t size = (size_t)(p - buf) + 4;
    e->off = w->pack_len;
    e->crc = crc32_entry(buf, size);
    e->id->object = e;
    int rc = source_pack_writer_feed(w, buf, size);
    free(buf);
    return rc;
}

static int map_and_hash(source_pack_writer *w, size_t len) {
    w->map = mmap(NULL, w->pack_len, PROT_READ, MAP_PRIVATE, w->pack.fd, 0);
    if (w->map == MAP_FAILED) return SOURCE_ERR_IO;
    return source_hash_buffer(w->alg, w->map, len, &w->sum);
}

static int fix_thin(source_pack_writer *w, size_t total) {
    uint8_t count[4];
    source_put_be32(count, (uint32_t)w->used);
    w->pack_len -= w->rawsz;
    if (pwrite(w->pack.fd, count, 4, 8) != 4 || lseek(w->pack.fd, (off_t)w->pack_len, SEEK_SET) < 0)
        return SOURCE_ERR_IO;
    for (size_t i = w->count; i < total; i++) {
        entry *e = &w->entries[i];
        if (!e->id->object) {
            int rc = append_base(w, e);
            if (rc) return rc;
        }
    }
    int rc = map_and_hash(w, w->pack_len);
    if (rc) return rc;
    munmap(w->map, w->pack_len);
    return source_pack_writer_feed(w, w->sum.bytes, w->rawsz);
}

static int compare_id(const void *a, const void *b) {
    return source_oid_cmp(&((const identity *)a)->oid, &((const identity *)b)->oid);
}

static int write_index(source_pack_writer *w) {
    size_t n = w->used, raw = w->rawsz;
    qsort(w->ids, n, sizeof(*w->ids), compare_id);
    uint8_t *buf = malloc(1032 + n * (raw + 16) + 2 * raw);
    if (!buf) return SOURCE_ERR_NOMEM;
    source_put_be32(buf, 0xff744f63);
    source_put_be32(buf + 4, 2);
    uint8_t *oids = buf + 1032, *crc = oids + n * raw, *offs = crc + 4 * n, *large = offs + 4 * n;
    uint32_t fan = 0, hi = 0;
    for (uint32_t i = 0; i < n; i++) {
        identity *id = &w->ids[i];
        while (fan < id->oid.bytes[0]) source_put_be32(buf + 8 + 4 * fan++, i);
        memcpy(oids + i * raw, id->oid.bytes, raw);
        source_put_be32(crc + (size_t)i * 4, id->object->crc);
        size_t off = id->object->off;
        if (off >= 0x80000000u) {
            if (hi >= 0x80000000u) {
                free(buf);
                return SOURCE_ERR_FORMAT;
            }
            source_put_be64(large, off);
            large += 8;
            off = 0x80000000u | hi++;
        }
        source_put_be32(offs + (size_t)i * 4, (uint32_t)off);
    }
    while (fan < 256) source_put_be32(buf + 8 + 4 * fan++, (uint32_t)n);
    memcpy(large, w->sum.bytes, raw);
    size_t len = (size_t)(large - buf) + raw;
    source_oid sum;
    int rc = source_hash_buffer(w->alg, buf, len, &sum);
    if (!rc) {
        memcpy(buf + len, sum.bytes, raw);
        rc = create_temp(&w->idx, w->dir, "tmp_idx_XXXXXX");
        if (!rc) rc = source_write_all(w->idx.fd, buf, len + raw);
    }
    free(buf);
    return rc;
}

static int publish(temp_file *f, const char *target) {
#if defined(__APPLE__)
    int rc = renamex_np(f->path, target, RENAME_EXCL);
#else
    int rc = renameat2(AT_FDCWD, f->path, AT_FDCWD, target, RENAME_NOREPLACE);
#endif
    if (!rc) {
        f->path[0] = 0;
        return SOURCE_OK;
    }
    if (errno != EEXIST) return SOURCE_ERR_IO;
    int fd = open(target, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return SOURCE_ERR_IO;
    uint8_t a[8192], b[8192];
    rc = SOURCE_ERR_IO;
    if (lseek(f->fd, 0, SEEK_SET) == 0) {
        for (;;) {
            ssize_t n = read(f->fd, a, sizeof(a));
            if (n < 0 || read(fd, b, sizeof(b)) != n || memcmp(a, b, (size_t)n)) break;
            if (!n) {
                rc = SOURCE_OK;
                break;
            }
        }
    }
    close(fd);
    return rc;
}

static int index_pack(source_pack_writer *w, source_odb *odb) {
    if (w->pack_len < 12 + w->rawsz) return SOURCE_ERR_FORMAT;
    size_t end = w->pack_len - w->rawsz;
    int rc = map_and_hash(w, end);
    if (rc) return rc;
    w->count = source_get_be32(w->map + 8);
    size_t total = w->count;
    if (memcmp(w->map, "PACK", 4) || source_get_be32(w->map + 4) != 2 ||
        memcmp(w->map + end, w->sum.bytes, w->rawsz) || w->count > (end - 12) / 9 || (!w->count && end != 12)) {
        rc = SOURCE_ERR_FORMAT;
    } else if (w->count) {
        w->entries = calloc(2 * w->count, sizeof(*w->entries));
        w->ids = calloc(2 * w->count, sizeof(*w->ids));
        w->buckets = calloc(w->count, sizeof(*w->buckets));
        if (!w->entries || !w->ids || !w->buckets) rc = SOURCE_ERR_NOMEM;
        else if (pthread_mutex_init(&w->lock, NULL)) rc = SOURCE_ERR_GENERIC;
        else {
            rc = parse_entries(w);
            for (size_t i = w->count; i < 2 * w->count; i++) {
                free(w->entries[i].data);
                w->entries[i].data = NULL;
            }
            if (!rc) rc = resolve_all(w, odb, &total);
            pthread_mutex_destroy(&w->lock);
        }
    }
    munmap(w->map, w->pack_len);
    if (!rc && w->used > w->count) rc = fix_thin(w, total);
    free(w->buckets);
    if (w->entries) {
        for (size_t i = 0; i < total; i++) free(w->entries[i].data);
    }
    if (!rc && w->count) rc = write_index(w);
    free(w->entries);
    free(w->ids);
    return rc;
}

int source_pack_writer_finish(source_pack_writer *w, source_odb *odb, source_oid *pack_oid_out, uint32_t *obj_count_out) {
    int rc = index_pack(w, odb);
    if (!rc && w->used) {
        char hex[SOURCE_OID_MAX_HEXSZ + 1], path[SOURCE_PATH_MAX];
        source_oid_to_hex(&w->sum, hex);
        int n = snprintf(path, sizeof(path), "%s/pack-%s.pack", w->dir, hex);
        if ((size_t)n >= sizeof(path) || fsync(w->pack.fd) || fsync(w->idx.fd)) rc = SOURCE_ERR_IO;
        if (!rc) rc = publish(&w->pack, path);
        if (!rc) {
            memcpy(path + n - 4, "idx", 4);
            rc = publish(&w->idx, path);
        }
    }
    if (!rc) {
        if (pack_oid_out) *pack_oid_out = w->sum;
        if (obj_count_out) *obj_count_out = (uint32_t)w->used;
    }
    source_pack_writer_abort(w);
    return rc;
}
