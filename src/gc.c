#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#else
#define _POSIX_C_SOURCE 200809L
#endif

#include "gc.h"
#include "hash.h"
#include "inflate.h"
#include "refs.h"
#include "util.h"
#include "worktree.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    uint64_t stats[6];
    char head[SOURCE_OID_MAX_HEXSZ + 1];
    char base[SOURCE_OID_MAX_HEXSZ + 1];
    char branch[256];
} wt_common;

typedef struct {
    int64_t created_epoch;
    wt_common c;
    bool has[4];
    char created_at[32];
    char manifest_sha256[SOURCE_OID_MAX_HEXSZ + 1];
    char id[256];
    char main_ref[256];
    char original_path[SOURCE_PATH_MAX];
} attic_meta;

typedef struct {
    int64_t last_mtime;
    wt_common c;
    uint8_t sar[3];
    bool locked;
    bool dir_exists;
    char admin_name[256];
    char attic_id[256];
    char path[SOURCE_PATH_MAX];
    char admin_dir[SOURCE_PATH_MAX];
    bool nested_checkout;
    bool incomplete_scan;
} gc_wt_entry;

typedef struct {
    source_gc_opts opts;
    bool ok_flag;
    bool detached;
    bool applied[2];
    bool bundle_applied;
    uint64_t cnt[7];
    uint64_t untracked_restored;
    char main_ref[256];
} gc_ws_head;

#define GC_STRTAB_LEN 1857u
enum { S_ARTS = 67, GC_PATH_COUNT = 9 };
enum {
    OFF_UNTRACKED = 203u,
    OFF_LOCKED = 261u,
    OFF_UNTRACKED_LIST = 810u,
    OFF_MANIFEST = 825u,
    OFF_META_JSON = 841u,
    OFF_OPS = 851u,
    OFF_HEAD = 857u,
    OFF_WL = 941u,
    OFF_CANDS = 1038u,
    OFF_GIT = 1132u,
    OFF_DASHDASH = 1516u,
    OFF_CACHED = 1677u,
    OFF_ORIG_HEAD = 1686u,
    OFF_ATTIC_DIR = 1711u,
    OFF_REFS_HEADS = 1724u,
    OFF_JSON_ATTIC = 1735u,
    OFF_JSON_ID = 1759u,
    OFF_JSON_WT = 1776u,
    OFF_JSON_SNAPS = 1791u,
    OFF_JSON_DROPPED = 1806u,
    OFF_JSON_END = 1824u,
    OFF_JSON_ESC = 1828u,
    OFF_ERR_ATTIC = 1844u
};
#if defined(__APPLE__) && defined(__aarch64__)
__attribute__((section("__DATA_CONST,__const")))
#elif defined(__APPLE__)
__attribute__((section("__DATA,__const")))
#endif
static const uint8_t k_zstr[1046] = {
    120u, 218u, 141u, 84u, 91u, 111u, 27u, 69u, 20u, 62u, 110u, 108u, 167u, 244u, 34u, 33u, 181u,
    161u, 180u, 152u, 52u, 49u, 13u, 55u, 101u, 214u, 80u, 20u, 34u, 5u, 34u, 145u, 164u, 86u,
    91u, 1u, 162u, 114u, 10u, 8u, 1u, 90u, 141u, 119u, 103u, 237u, 193u, 187u, 51u, 219u, 153u,
    89u, 59u, 1u, 241u, 0u, 15u, 126u, 231u, 47u, 240u, 147u, 224u, 15u, 113u, 230u, 178u, 27u,
    135u, 242u, 192u, 195u, 106u, 231u, 59u, 151u, 57u, 115u, 190u, 115u, 25u, 245u, 63u, 235u, 173u,
    195u, 233u, 241u, 159u, 215u, 127u, 91u, 251u, 99u, 125u, 244u, 112u, 9u, 221u, 214u, 178u, 213u,
    189u, 178u, 188u, 210u, 93u, 235u, 244u, 54u, 122u, 59u, 189u, 189u, 222u, 209u, 230u, 233u, 167u,
    163u, 158u, 181u, 104u, 247u, 110u, 247u, 30u, 160u, 4u, 173u, 156u, 197u, 58u, 140u, 118u, 59u,
    173u, 14u, 108u, 192u, 18u, 126u, 239u, 212u, 126u, 203u, 181u, 110u, 123u, 217u, 238u, 180u, 254u,
    218u, 255u, 251u, 219u, 254u, 118u, 235u, 238u, 70u, 107u, 167u, 181u, 215u, 26u, 182u, 186u, 157u,
    45u, 56u, 2u, 104u, 193u, 171u, 0u, 59u, 183u, 218u, 157u, 219u, 27u, 175u, 221u, 185u, 122u,
    253u, 198u, 205u, 215u, 239u, 222u, 123u, 163u, 247u, 230u, 250u, 230u, 253u, 173u, 237u, 254u, 91u,
    15u, 238u, 193u, 78u, 187u, 243u, 246u, 59u, 239u, 190u, 247u, 62u, 220u, 218u, 38u, 251u, 155u,
    247u, 123u, 119u, 118u, 247u, 63u, 225u, 41u, 36u, 138u, 81u, 195u, 210u, 152u, 154u, 230u, 200u,
    74u, 153u, 76u, 65u, 42u, 62u, 225u, 130u, 230u, 113u, 73u, 205u, 20u, 198u, 138u, 10u, 20u,
    78u, 25u, 77u, 97u, 76u, 53u, 131u, 130u, 114u, 17u, 43u, 150u, 65u, 202u, 149u, 57u, 143u,
    51u, 158u, 51u, 13u, 218u, 208u, 9u, 94u, 224u, 65u, 37u, 254u, 5u, 141u, 162u, 201u, 108u,
    5u, 23u, 76u, 89u, 117u, 34u, 139u, 130u, 27u, 141u, 23u, 233u, 89u, 60u, 62u, 55u, 168u,
    155u, 82u, 29u, 7u, 103u, 140u, 110u, 227u, 162u, 160u, 185u, 239u, 66u, 52u, 174u, 68u, 154u,
    179u, 160u, 13u, 215u, 227u, 203u, 4u, 207u, 152u, 54u, 177u, 158u, 210u, 135u, 123u, 31u, 3u,
    77u, 11u, 124u, 170u, 160u, 5u, 179u, 239u, 51u, 149u, 6u, 154u, 24u, 46u, 5u, 96u, 186u,
    26u, 127u, 185u, 116u, 110u, 57u, 69u, 151u, 194u, 112u, 52u, 163u, 198u, 240u, 36u, 70u, 114u,
    228u, 12u, 82u, 117u, 30u, 171u, 74u, 120u, 25u, 200u, 60u, 101u, 42u, 54u, 83u, 42u, 98u,
    205u, 18u, 41u, 82u, 204u, 57u, 161u, 66u, 160u, 191u, 98u, 133u, 156u, 227u, 223u, 59u, 215u,
    72u, 207u, 120u, 89u, 226u, 155u, 67u, 144u, 26u, 218u, 23u, 204u, 25u, 204u, 88u, 105u, 98u,
    71u, 32u, 186u, 39u, 57u, 197u, 224u, 105u, 160u, 192u, 177u, 158u, 50u, 67u, 147u, 169u, 245u,
    243u, 153u, 211u, 178u, 204u, 57u, 194u, 134u, 138u, 90u, 224u, 137u, 88u, 209u, 215u, 92u, 43u,
    36u, 66u, 42u, 20u, 65u, 8u, 105u, 95u, 0u, 19u, 110u, 234u, 23u, 37u, 149u, 82u, 76u,
    152u, 120u, 33u, 213u, 204u, 40u, 198u, 26u, 157u, 43u, 19u, 228u, 232u, 227u, 160u, 63u, 149u,
    72u, 74u, 137u, 116u, 208u, 49u, 234u, 10u, 174u, 53u, 23u, 19u, 155u, 0u, 8u, 182u, 168u,
    137u, 49u, 83u, 12u, 58u, 69u, 166u, 96u, 33u, 171u, 60u, 13u, 84u, 184u, 92u, 3u, 73u,
    113u, 70u, 241u, 238u, 90u, 239u, 153u, 245u, 180u, 5u, 69u, 67u, 70u, 211u, 37u, 161u, 205u,
    26u, 152u, 228u, 12u, 67u, 173u, 234u, 0u, 139u, 92u, 42u, 57u, 193u, 224u, 58u, 150u, 229u,
    106u, 127u, 137u, 44u, 231u, 137u, 235u, 48u, 123u, 135u, 174u, 198u, 133u, 76u, 171u, 156u, 5u,
    86u, 35u, 223u, 79u, 53u, 167u, 1u, 134u, 174u, 140u, 66u, 139u, 53u, 140u, 70u, 57u, 215u,
    166u, 233u, 177u, 40u, 244u, 88u, 129u, 133u, 138u, 126u, 178u, 221u, 244u, 229u, 112u, 244u, 120u,
    24u, 63u, 25u, 30u, 61u, 130u, 209u, 240u, 248u, 232u, 52u, 156u, 79u, 158u, 12u, 71u, 163u,
    239u, 226u, 103u, 79u, 79u, 62u, 175u, 149u, 223u, 12u, 71u, 207u, 253u, 89u, 49u, 59u, 82u,
    196u, 189u, 183u, 6u, 182u, 148u, 231u, 112u, 252u, 244u, 116u, 120u, 242u, 60u, 254u, 226u, 171u,
    199u, 128u, 249u, 165u, 236u, 44u, 114u, 181u, 176u, 94u, 254u, 20u, 97u, 185u, 252u, 73u, 203u,
    74u, 37u, 44u, 178u, 21u, 138u, 194u, 217u, 91u, 96u, 225u, 47u, 78u, 131u, 139u, 147u, 179u,
    196u, 140u, 69u, 80u, 227u, 10u, 193u, 121u, 214u, 3u, 59u, 227u, 122u, 96u, 231u, 251u, 50u,
    214u, 134u, 41u, 47u, 177u, 85u, 196u, 30u, 29u, 248u, 21u, 177u, 98u, 250u, 146u, 194u, 249u,
    184u, 28u, 209u, 96u, 78u, 74u, 170u, 112u, 117u, 16u, 50u, 103u, 138u, 103u, 231u, 64u, 94u,
    0u, 184u, 164u, 137u, 91u, 41u, 206u, 196u, 209u, 75u, 72u, 34u, 145u, 113u, 8u, 125u, 13u,
    193u, 30u, 154u, 98u, 132u, 67u, 189u, 150u, 200u, 35u, 116u, 129u, 122u, 188u, 9u, 41u, 37u,
    166u, 159u, 219u, 103u, 145u, 159u, 129u, 84u, 52u, 207u, 81u, 200u, 39u, 2u, 39u, 129u, 52u,
    229u, 215u, 135u, 66u, 10u, 188u, 131u, 36u, 88u, 236u, 92u, 170u, 168u, 226u, 135u, 31u, 88u,
    148u, 242u, 44u, 139u, 132u, 44u, 49u, 37u, 126u, 182u, 34u, 42u, 4u, 166u, 39u, 120u, 242u,
    108u, 69u, 145u, 224u, 149u, 209u, 139u, 10u, 179u, 182u, 3u, 123u, 248u, 97u, 99u, 172u, 48u,
    190u, 29u, 56u, 52u, 179u, 24u, 227u, 11u, 73u, 92u, 28u, 127u, 52u, 236u, 204u, 96u, 103u,
    206u, 61u, 66u, 64u, 130u, 153u, 86u, 9u, 9u, 161u, 233u, 0u, 113u, 170u, 77u, 141u, 199u,
    136u, 191u, 254u, 8u, 101u, 99u, 92u, 204u, 10u, 249u, 35u, 89u, 149u, 231u, 196u, 53u, 70u,
    67u, 142u, 223u, 226u, 0u, 205u, 64u, 135u, 249u, 179u, 4u, 189u, 36u, 203u, 156u, 216u, 247u,
    218u, 202u, 181u, 139u, 41u, 199u, 50u, 150u, 52u, 97u, 200u, 209u, 130u, 42u, 97u, 233u, 243u,
    81u, 254u, 135u, 45u, 96u, 10u, 184u, 117u, 83u, 91u, 95u, 50u, 190u, 12u, 137u, 95u, 105u,
    190u, 92u, 171u, 114u, 176u, 69u, 247u, 203u, 238u, 191u, 90u, 201u, 245u, 144u, 111u, 107u, 226u,
    23u, 198u, 69u, 111u, 194u, 47u, 125u, 57u, 235u, 31u, 24u, 85u, 177u, 221u, 190u, 223u, 35u,
    56u, 233u, 253u, 131u, 75u, 114u, 158u, 162u, 96u, 183u, 95u, 51u, 160u, 251u, 7u, 223u, 35u,
    212u, 130u, 150u, 184u, 171u, 76u, 128u, 169u, 146u, 118u, 61u, 123u, 159u, 95u, 175u, 193u, 143u,
    248u, 245u, 127u, 24u, 140u, 51u, 161u, 12u, 254u, 175u, 222u, 184u, 118u, 243u, 21u, 23u, 96u,
    43u, 44u, 170u, 127u, 0u, 160u, 242u, 153u, 118u
};

typedef struct {
    uint16_t fd[55];
    uint16_t str_sz[5];
    uint8_t ki[36];
    uint8_t tbl[5];
    uint8_t pl[7];
    char str[GC_STRTAB_LEN];
} gc_zdata;

typedef struct {
    source_buf b[3];
    char *p[GC_PATH_COUNT];
    uint8_t *mraw;
    size_t mlen;
    struct stat st;
    char main_oid[SOURCE_OID_MAX_HEXSZ + 1];
    char hex[SOURCE_OID_MAX_HEXSZ + 1];
    gc_zdata z;
    gc_ws_head h;
    attic_meta m;
    void *entries;
    size_t count;
    const char *argv[24];
    char *strings[S_ARTS + 6];
    char reason[64];
    source_add_opts aopts;
    source_repo repo;
    char paths[GC_PATH_COUNT][SOURCE_PATH_MAX];
} gc_ws;

_Static_assert(offsetof(gc_wt_entry, admin_name) == 453 && offsetof(gc_wt_entry, path) == 965, "worktree JSON offsets");
_Static_assert(offsetof(gc_zdata, str) == 168u, "zdata hdr");
_Static_assert(sizeof(gc_zdata) >= 168u + GC_STRTAB_LEN, "zdata sz");
_Static_assert(offsetof(gc_ws, m) - offsetof(gc_ws, h) == sizeof(gc_ws_head), "hm adj");

enum {
    MF_S32 = 0,
    MF_S65 = 1,
    MF_S256 = 2,
    MF_S4096 = 3,
    MF_KSTR = 4,
    MF_BOOL = 5,
    MF_U64 = 6,
    MF_I64 = 7
};

enum {
    TBL_META = 0,
    TBL_WT = 1,
    TBL_GC = 2,
    TBL_RES = 3
};

#define ZS(w, off) ((w)->z.str + (off))

enum {
    S_LOCKED = 23,
    S_REMOVED = 31,
    S_ATTIC_RM = 32,
    S_EMPTY = 43,
    S_ACTIVE = 44,
    S_SKIP = 45,
    S_GIT_LOCKED = 46,
    S_CUR_WT = 47,
    S_GIT_LOCK_FILE = 48,
    S_LIVE_LOCK = 49,
    S_LIVE_PID = 50,
    S_PRUNABLE = 51,
    S_MISSING_DIR = 52,
    S_NEWER = 53,
    S_WOULD_RM = 54,
    S_KEPT = 55,
    S_RM_FAILED = 56,
    S_WOULD_ATTIC = 57,
    S_ATTIC_FAILED = 58,
    S_UNMERGED = 60,
    S_DIRTY = 63,
    S_IN_PROG = 64,
    S_CONFLICT = 65,
    S_DIRTY_SUB = 66
};

enum {
    G_REVPARSE = 0,
    G_MB = 1,
    G_REVLIST = 2,
    G_BVER = 3,
    G_BUNB = 4,
    G_BR_DEL = 5,
    G_STATUS = 6,
    G_DIFF = 7,
    G_BCREATE = 8,
    G_WT_RM = 9,
    G_WT_RMF = 10,
    G_APPLY_I = 11,
    G_APPLY = 12
};

static SOURCE_COLD bool pjoin(char *out, const char *a, const char *b) {
    return source_path_join(out, SOURCE_PATH_MAX, a, b) == SOURCE_OK;
}

static SOURCE_COLD __attribute__((noinline)) char *art_path(gc_ws *w, const char *dir, int idx) {
    char *rel = idx >= 0 ? w->strings[S_ARTS + idx] : w->p[6];
    return pjoin(w->p[4], dir, rel) ? rel : NULL;
}

static SOURCE_COLD void realpath_or_copy(const char *src, char *dst) {
    if (source_path_realpath(src, dst, SOURCE_PATH_MAX) != SOURCE_OK) {
        source_copy_cstr(dst, SOURCE_PATH_MAX, src);
    }
}

static SOURCE_COLD __attribute__((noinline)) bool is_dir_st(gc_ws *w, const char *path, bool follow) {
    return (follow ? stat(path, &w->st) : lstat(path, &w->st)) == 0 && S_ISDIR(w->st.st_mode);
}

static SOURCE_COLD const char *skip_ws(const char *p) {
    while (*p != '\0' && (unsigned char)*p <= ' ') {
        p++;
    }
    return p;
}

static SOURCE_COLD const char *parse_u64(const char *s, uint64_t *val_out) {
    uint64_t v = 0;
    const char *p = s;
    for (; *p >= '0' && *p <= '9'; p++) {
        uint64_t d = (uint64_t)(unsigned char)(*p - '0');
        if (v > (UINT64_MAX - d) / UINT64_C(10)) {
            return NULL;
        }
        v = v * UINT64_C(10) + d;
    }
    if (p == s) {
        return NULL;
    }
    *val_out = v;
    return p;
}

static SOURCE_COLD __attribute__((noinline)) gc_ws *ws_open(bool json_out, int *rc_out) {
    gc_ws *w = calloc(1, sizeof(*w));
    if (w == NULL) {
        *rc_out = source_error(json_out, "out of memory", 1);
        return NULL;
    }
    for (size_t i = 0; i < GC_PATH_COUNT; i++) {
        w->p[i] = w->paths[i];
    }
    if (source_zlib_inflate_into(k_zstr, sizeof(k_zstr), (uint8_t *)&w->z, offsetof(gc_zdata, str) + GC_STRTAB_LEN) != SOURCE_OK ||
        source_repo_discover(NULL, &w->repo) != SOURCE_OK ||
        !pjoin(w->p[1], w->repo.common_dir, ZS(w, OFF_ATTIC_DIR))) {
        free(w);
        *rc_out = source_error(json_out, "not a git repository", 128);
        return NULL;
    }
    char *s = w->z.str;
    for (size_t i = 0; i < sizeof(w->strings) / sizeof(w->strings[0]); i++) {
        w->strings[i] = s;
        s += strlen(s) + 1;
    }
    return w;
}

static SOURCE_COLD void free_ws(gc_ws *w) {
    for (int i = 0; i < 3; i++) {
        source_buf_free(&w->b[i]);
    }
    free(w->entries);
    free(w);
}

static SOURCE_COLD size_t unpack_argv(gc_ws *w, unsigned cid, size_t n) {
    for (const char *p = ZS(w, OFF_GIT);; p += strlen(p) + 1) {
        if (*p == '\0') {
            if (cid-- == 0u) {
                return n;
            }
            continue;
        }
        if (cid == 0u) {
            w->argv[n++] = p;
        }
    }
}

static SOURCE_COLD int git_run(
    gc_ws *w,
    const char *dir,
    unsigned cid,
    const char *a1
) {
    const char **av = w->argv;
    size_t n = 0;
    const char *cwd = NULL;
    if (cid <= G_BR_DEL) {
        av[n++] = "--git-dir";
        av[n++] = dir != NULL ? dir : w->repo.common_dir;
    } else {
        cwd = dir != NULL ? dir : (w->repo.is_bare ? w->repo.common_dir : w->repo.top_level);
    }
    n = unpack_argv(w, cid, n);
    if (cid == G_REVPARSE) {
        snprintf(w->p[4], SOURCE_PATH_MAX, "%s^{commit}", a1);
        a1 = w->p[4];
    } else if (cid == G_MB || cid == G_BCREATE) {
        av[n++] = cid == G_MB ? w->main_oid : w->p[4];
    }
    if (a1 != NULL) {
        av[n++] = a1;
    }
    av[n] = NULL;
    if (cid <= G_REVLIST) {
        return source_run_git_trimmed(cwd, av, true, &w->b[0]) ? 0 : 1;
    }
    source_buf_reset(&w->b[0]);
    return source_run_git_capture(cwd, av, true, &w->b[0]);
}

static SOURCE_COLD void append_fields_json(gc_ws *w, const void *obj, unsigned tbl) {
    source_buf *j = &w->b[0];
    if (tbl >= TBL_GC) {
        source_buf_reset(j);
    }
    size_t st = w->z.tbl[tbl];
    size_t en = w->z.tbl[tbl + 1];
    for (size_t i = st; i < en; i++) {
        unsigned desc = w->z.fd[i];
        unsigned kind = desc & 0xfu;
        const char *p = (const char *)obj + (desc >> 4);
        (void)source_buf_appendf(j, "%c\"%s\":", i > st ? ',' : '{', w->strings[i < 19u ? i : w->z.ki[i - 19u]]);
        if (kind <= MF_KSTR) {
            source_json_append_escaped(j, kind < MF_KSTR ? p : w->strings[*(const uint8_t *)p]);
        } else if (kind == MF_BOOL) {
            (void)source_buf_append_str(j, *(const bool *)p ? "true" : "false");
        } else {
            uint64_t v = *(const uint64_t *)(const void *)p;
            if (kind == MF_I64) (void)source_buf_appendf(j, "%lld", (long long)v);
            else (void)source_buf_appendf(j, "%llu", (unsigned long long)v);
        }
    }
    if (tbl != TBL_GC) {
        (void)source_buf_append_ch(j, '}');
    }
}

static SOURCE_COLD __attribute__((noinline)) void append_json_arr(gc_ws *w, unsigned tbl) {
    (void)source_buf_append_str(&w->b[0], ZS(w, tbl ? OFF_JSON_WT : OFF_JSON_SNAPS));
    size_t stride = tbl ? sizeof(gc_wt_entry) : sizeof(attic_meta);
    for (size_t i = 0; i < w->count; i++) {
        if (i > 0) {
            (void)source_buf_append_ch(&w->b[0], ',');
        }
        append_fields_json(w, (const char *)w->entries + i * stride, tbl);
    }
}

SOURCE_COLD int source_parse_duration(const char *s, uint64_t *secs_out) {
    uint64_t val;
    const char *end = s != NULL && secs_out != NULL ? parse_u64(s, &val) : NULL;
    if (end == NULL) {
        return SOURCE_ERR_FORMAT;
    }
    if (!*end) {
        if (val || end != s + 1) return SOURCE_ERR_FORMAT;
        *secs_out = 0;
        return SOURCE_OK;
    }
    static const uint8_t k_uf[10] = {'s', 1u, 'm', 60u, 'h', 60u, 'd', 24u, 'w', 7u};
    uint64_t mult = 1;
    if (end[1] == '\0') {
        for (size_t i = 0; i < 10; i += 2) {
            mult *= k_uf[i + 1];
            if (*end == (char)k_uf[i]) {
                return __builtin_mul_overflow(val, mult, secs_out) ? SOURCE_ERR_FORMAT : SOURCE_OK;
            }
        }
    }
    return SOURCE_ERR_FORMAT;
}

SOURCE_COLD bool source_attic_id_is_valid(const char *id) {
    if (id == NULL || *id == '\0') {
        return false;
    }
    unsigned char prev = '.';
    size_t len = 0;
    for (unsigned char c; (c = (unsigned char)id[len]) != '\0'; prev = c) {
        if (c <= ' ' || c == 0x7f || c == '/' || c == '\\' || (c == '.' && prev == '.') || ++len >= 200) {
            return false;
        }
    }
    return true;
}

static SOURCE_COLD int open_rel_dir_nofollow(const char *root, char *rel, bool create_dirs, const char **leaf_out) {
    int dir_fd = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir_fd < 0) {
        return -1;
    }
    char *p = rel;
    char *slash;
    while ((slash = strchr(p, '/')) != NULL) {
        size_t slen = (size_t)(slash - p);
        if (slen == 0 || slen > NAME_MAX) {
            close(dir_fd);
            return -1;
        }
        *slash = '\0';
        int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        int next_fd = openat(dir_fd, p, flags);
        if (next_fd < 0 && create_dirs && errno == ENOENT && mkdirat(dir_fd, p, 0755) == 0) {
            next_fd = openat(dir_fd, p, flags);
        }
        *slash = '/';
        close(dir_fd);
        if (next_fd < 0) {
            return -1;
        }
        dir_fd = next_fd;
        p = slash + 1;
    }
    if (*p == '\0') {
        close(dir_fd);
        return -1;
    }
    *leaf_out = p;
    return dir_fd;
}

static SOURCE_COLD __attribute__((noinline)) uint8_t *read_regular(int fd, struct stat *st) {
    if (fstat(fd, st) || !S_ISREG(st->st_mode) || st->st_size < 0 || (uintmax_t)st->st_size >= SIZE_MAX) return NULL;
    size_t left = (size_t)st->st_size + 1;
    uint8_t *data = malloc(left);
    if (!data) return NULL;
    uint8_t *p = data;
    while (left) {
        ssize_t n = read(fd, p, left);
        if (n > 0) {
            p += n;
            left -= (size_t)n;
        } else if (!n) {
            if (left == 1) return data;
            break;
        } else if (errno != EINTR) break;
    }
    free(data);
    return NULL;
}

static SOURCE_COLD int entry_op(
    gc_ws *w,
    const char *src_root,
    char *src_rel,
    const char *dst_root,
    char *dst_rel,
    bool want_link
) {
    const char *src_leaf = NULL;
    int src_dir = open_rel_dir_nofollow(src_root, src_rel, false, &src_leaf);
    if (src_dir < 0) {
        return SOURCE_ERR_IO;
    }
    int dst_dir = -1;
    const char *dst_leaf = NULL;
    uint8_t *owned = NULL;
    int rc = SOURCE_ERR_IO;
    if (fstatat(src_dir, src_leaf, &w->st, AT_SYMLINK_NOFOLLOW) != 0) {
        goto out;
    }
    mode_t mode = w->st.st_mode;
    bool is_lnk = S_ISLNK(mode);
    if ((dst_root == NULL && is_lnk != want_link) || (!is_lnk && !S_ISREG(mode))) {
        goto out;
    }
    if (dst_root != NULL && (dst_dir = open_rel_dir_nofollow(dst_root, dst_rel, true, &dst_leaf)) < 0) {
        goto out;
    }
    size_t len;
    const void *data;
    if (is_lnk) {
        char *link = w->p[7];
        ssize_t n = readlinkat(src_dir, src_leaf, link, SOURCE_PATH_MAX - 1);
        if (n < 0 || (size_t)n >= SOURCE_PATH_MAX - 1) goto out;
        link[n] = '\0';
        if (dst_dir >= 0) {
            if (!symlinkat(link, dst_dir, dst_leaf)) rc = 1;
            goto out;
        }
        len = (size_t)n;
        data = link;
    } else {
        int fd = openat(src_dir, src_leaf, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) goto out;
        owned = read_regular(fd, &w->st);
        close(fd);
        if (!owned) goto out;
        len = (size_t)w->st.st_size;
        data = owned;
    }
    if (dst_dir < 0) {
        rc = source_sha256_hex(data, len, w->hex);
    } else {
        int fd = openat(dst_dir, dst_leaf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) goto out;
        if (!source_write_all(fd, data, len) && !fchmod(fd, mode & 07777)) rc = SOURCE_OK;
        else (void)unlinkat(dst_dir, dst_leaf, 0);
        close(fd);
    }
out:
    free(owned);
    if (dst_dir >= 0) {
        close(dst_dir);
    }
    close(src_dir);
    return rc;
}

static SOURCE_COLD void scan_tree_stats(gc_wt_entry *e, char *path, struct stat *st, int depth) {
    size_t plen = strlen(path);
    DIR *d = depth <= 256 ? opendir(path) : NULL;
    if (d == NULL) {
        e->incomplete_scan = true;
        return;
    }
    for (;;) {
        errno = 0;
        struct dirent *de = readdir(d);
        if (de == NULL) {
            e->incomplete_scan |= errno != 0;
            break;
        }
        const char *name = de->d_name;
        if (source_is_dot_dir(name)) {
            continue;
        }
        if (strcmp(name, ".git") == 0) {
            e->nested_checkout |= depth > 0;
            continue;
        }
        path[plen] = '\0';
        if (!pjoin(path, path, name) || lstat(path, st) != 0) {
            e->incomplete_scan = true;
            continue;
        }
        if ((int64_t)st->st_mtime > e->last_mtime) {
            e->last_mtime = (int64_t)st->st_mtime;
        }
        mode_t ft = st->st_mode & S_IFMT;
        if (ft == S_IFDIR) {
            scan_tree_stats(e, path, st, depth + 1);
        } else if (ft == S_IFREG || ft == S_IFLNK) {
            e->c.stats[5] += (uint64_t)st->st_size;
        }
    }
    path[plen] = '\0';
    closedir(d);
}

static SOURCE_COLD bool any_joined_nul(gc_ws *w, const char *dir, const char *names_nul) {
    for (const char *p = names_nul; *p != '\0'; p += strlen(p) + 1) {
        if (source_joined_stat(dir, p, &w->st, false)) {
            return true;
        }
    }
    return false;
}

static SOURCE_COLD uint8_t check_active_locks(gc_ws *w, const gc_wt_entry *wt) {
    int *ep = &errno;
    const char *n = ZS(w, OFF_WL);
    for (size_t i = 0; *n != '\0'; i++, n += strlen(n) + 1) {
        bool in_admin = ((0x0bu >> i) & 1u) != 0u;
        if ((!in_admin && !wt->dir_exists) || !pjoin(w->p[3], in_admin ? wt->admin_dir : wt->path, n)) {
            continue;
        }
        if (i < 3) {
            if (lstat(w->p[3], &w->st) == 0) {
                return S_GIT_LOCK_FILE;
            }
            continue;
        }
        int fd = open(w->p[3], O_RDONLY | O_NONBLOCK);
        if (fd < 0) {
            if (*ep == ENOENT || *ep == ENOTDIR) {
                continue;
            }
            return S_LIVE_LOCK;
        }
        ssize_t nr = read(fd, w->p[3], 63);
        uint8_t rsn = S_LIVE_LOCK;
        if (nr > 0) {
            w->p[3][nr] = '\0';
            uint64_t v;
            const char *end = parse_u64(w->p[3], &v);
            if (end != NULL && v > 0 && v <= INT32_MAX && (unsigned char)*end <= ' ') {
                if (kill((pid_t)v, 0) == 0 || *ep == EPERM) {
                    rsn = S_LIVE_PID;
                } else if (flock(fd, LOCK_EX | LOCK_NB) == 0 || (*ep != EWOULDBLOCK && *ep != EAGAIN)) {
                    rsn = 0;
                }
            }
        }
        close(fd);
        if (rsn != 0) {
            return rsn;
        }
    }
    return 0;
}

static SOURCE_COLD void resolve_main_ref(gc_ws *w) {
    for (const char *c = ZS(w, OFF_CANDS); *c != '\0'; c += strlen(c) + 1) {
        const char *cand = c;
        if (c[0] == '\1') {
            if (!source_read_symref_joined(w->repo.common_dir, ZS(w, OFF_ORIG_HEAD), w->h.main_ref, sizeof(w->h.main_ref))) {
                continue;
            }
            cand = w->h.main_ref;
        }
        if (git_run(w, NULL, G_REVPARSE, cand) == 0) {
            source_copy_cstr(w->main_oid, sizeof(w->main_oid), w->b[0].data);
            if (strcmp(cand, ZS(w, OFF_HEAD)) == 0 &&
                source_read_symref_joined(w->repo.common_dir, ZS(w, OFF_HEAD), w->h.main_ref, sizeof(w->h.main_ref))) {
                break;
            }
            if (c[0] != '\1') {
                source_copy_cstr(w->h.main_ref, sizeof(w->h.main_ref), cand);
            }
            break;
        }
        w->h.main_ref[0] = '\0';
    }
}

static SOURCE_COLD const char *parse_json_str(const char *esc, const char *p, char *out, size_t out_sz) {
    if (*p++ != '"') {
        return NULL;
    }
    size_t pos = 0;
    for (char c; (c = *p++) != '\0';) {
        if (c == '"') {
            out[pos] = '\0';
            return p;
        }
        if (c == '\\') {
            char e = *p++;
            size_t ei = 0;
            for (; ei < 8 && esc[ei] != e; ei++) {
            }
            if (ei < 8) {
                c = esc[ei + 8];
            } else if (e == 'u') {
                unsigned cp = 0;
                for (int k = 0; k < 4; k++) {
                    unsigned char h = (unsigned char)*p++;
                    if (h == 0) {
                        return NULL;
                    }
                    cp = (cp << 4) | ((h & 0xfu) + (h > '9' ? 9u : 0u));
                }
                c = cp < 0x80u ? (char)cp : '?';
            } else {
                return NULL;
            }
        }
        if (pos + 1 < out_sz) {
            out[pos++] = c;
        }
    }
    return NULL;
}

static SOURCE_COLD bool read_meta_file(gc_ws *w, const char *snap_dir, attic_meta *m) {
    if (source_read_joined_file(snap_dir, ZS(w, OFF_META_JSON), &w->mraw, &w->mlen) != SOURCE_OK) {
        return false;
    }
    memset(m, 0, sizeof(*m));
    const char *p = skip_ws((const char *)w->mraw);
    bool ok = false;
    if (*p++ != '{') {
        goto out;
    }
    for (p = skip_ws(p);; p = skip_ws(p)) {
        if (*p == '}') {
            ok = m->id[0] != '\0' && m->manifest_sha256[63] != '\0';
            goto out;
        }
        p = parse_json_str(ZS(w, OFF_JSON_ESC), p, w->p[7], 64);
        if (p == NULL || *(p = skip_ws(p)) != ':') {
            goto out;
        }
        p = skip_ws(p + 1);
        int i = source_word_index(w->p[7], w->z.str);
        unsigned desc = (unsigned)i < 19 ? w->z.fd[i] : MF_KSTR;
        unsigned kind = desc & 0xfu;
        char *slot = kind == MF_KSTR ? w->p[7] : (char *)m + (desc >> 4);
        if (kind <= MF_KSTR && *p == '"') {
            p = parse_json_str(ZS(w, OFF_JSON_ESC), p, slot, w->z.str_sz[kind]);
            if (p == NULL) {
                goto out;
            }
        } else if (kind == MF_BOOL || kind == MF_KSTR) {
            if (kind == MF_BOOL) {
                if (*p != 't' && *p != 'f') {
                    goto out;
                }
                *(bool *)slot = *p == 't';
            }
            while ((unsigned char)*p > ' ' && *p != ',' && *p != '}') {
                p++;
            }
        } else if (kind >= MF_U64) {
            bool neg = *p == '-';
            uint64_t uv;
            if ((p = parse_u64(p + (neg ? 1 : 0), &uv)) == NULL) {
                goto out;
            }
            *(uint64_t *)(void *)slot = neg ? 0u - uv : uv;
        } else {
            goto out;
        }
        p = skip_ws(p);
        if (*p == ',') {
            p++;
        } else if (*p != '}') {
            goto out;
        }
    }
out:
    free(w->mraw);
    return ok;
}

static SOURCE_COLD bool manifest_find_next(gc_ws *w, size_t *pos, const char *rel) {
    size_t rlen = strlen(rel);
    const uint8_t *line;
    size_t llen;
    while (source_next_line(w->mraw, w->mlen, pos, &line, &llen)) {
        if (llen == 66 + rlen && memcmp(line + 66, rel, rlen) == 0) {
            return true;
        }
    }
    return false;
}

static SOURCE_COLD bool add_manifest(gc_ws *w, int art_idx) {
    char *rel = art_path(w, w->p[3], art_idx);
    if (rel == NULL) {
        return false;
    }
    if (art_idx >= 0 && art_idx != 2) {
        const source_buf *b = &w->b[art_idx == 3 ? 1 : (art_idx == 4 ? 2 : 0)];
        if (source_write_file_atomic(w->p[4], b->data != NULL ? b->data : "", b->len, 0644) != SOURCE_OK) {
            return false;
        }
        if (art_idx >= 4) {
            return true;
        }
    }
    bool is_link = art_idx < -1;
    bool ok = entry_op(w, w->p[3], rel, NULL, NULL, is_link) == SOURCE_OK &&
              source_buf_appendf(&w->b[2], "%s %c%s\n", w->hex, is_link ? '@' : ' ', rel) == SOURCE_OK;
    if (art_idx >= 0) {
        w->m.has[art_idx] = ok;
    }
    return ok;
}

typedef enum { SAVE_FILES, VERIFY_FILES, RESTORE_FILES } untracked_action;

static SOURCE_COLD bool walk_untracked(gc_ws *w, untracked_action mode, const char *snap_dir, const char *wt_dir) {
    uint8_t *owned = NULL;
    uint8_t *data = (uint8_t *)w->b[1].data;
    size_t len = w->b[1].len;
    if (mode != SAVE_FILES) {
        if (source_read_joined_file(snap_dir, ZS(w, OFF_UNTRACKED_LIST), &owned, &len) != SOURCE_OK) {
            return false;
        }
        data = owned;
    }
    bool ok = false;
    size_t manifest_pos = 0;
    for (size_t up = 0; up < len;) {
        char *rel = (char *)data + up;
        size_t slen = strlen(rel);
        if (slen == 0 || up + slen >= len || !source_path_is_safe(rel, slen) ||
            !pjoin(w->p[6], ZS(w, OFF_UNTRACKED), rel)) {
            goto done;
        }
        if (mode == VERIFY_FILES) {
            if (!manifest_find_next(w, &manifest_pos, w->p[6])) goto done;
        } else if (mode == SAVE_FILES) {
            int cr = entry_op(w, wt_dir, rel, snap_dir, w->p[6], false);
            if (cr < 0 || !add_manifest(w, cr > 0 ? -2 : -1)) goto done;
        } else {
            if (entry_op(w, snap_dir, w->p[6], wt_dir, rel, false) < 0) goto done;
            w->h.untracked_restored++;
        }
        up += slen + 1;
    }
    ok = true;
done:
    free(owned);
    return ok;
}

static SOURCE_COLD bool run_artifact(gc_ws *w, const char *snap_dir, unsigned index, unsigned cmd, const char *dir) {
    return !w->m.has[index] || (art_path(w, snap_dir, (int)index) && git_run(w, dir, cmd, w->p[4]) == 0);
}

static SOURCE_COLD bool verify_snapshot(gc_ws *w, const char *snap_dir) {
    if (source_read_joined_file(snap_dir, ZS(w, OFF_MANIFEST), &w->mraw, &w->mlen) != SOURCE_OK) {
        return false;
    }
    bool ok = false;
    if (source_sha256_hex(w->mraw, w->mlen, w->hex) != SOURCE_OK ||
        strcmp(w->hex, w->m.manifest_sha256) != 0) {
        goto done;
    }

    size_t pos = 0;
    const uint8_t *line;
    size_t llen;
    while (source_next_line(w->mraw, w->mlen, &pos, &line, &llen)) {
        if (llen == 0) {
            continue;
        }
        if (llen <= 66 || llen - 66 >= SOURCE_PATH_MAX || line[64] != ' ' || (line[65] != ' ' && line[65] != '@')) {
            goto done;
        }
        size_t rlen = llen - 66;
        memcpy(w->p[5], line + 66, rlen);
        w->p[5][rlen] = '\0';
        if (!source_path_is_safe(w->p[5], rlen) ||
            entry_op(w, snap_dir, w->p[5], NULL, NULL, line[65] == '@') != SOURCE_OK ||
            memcmp(w->hex, line, 64) != 0) {
            goto done;
        }
    }

    pos = 0;
    for (size_t i = 0; i < 4; i++) {
        if (w->m.has[i] && !manifest_find_next(w, &pos, w->strings[S_ARTS + i])) {
            goto done;
        }
    }

    if (w->m.has[3] && !walk_untracked(w, VERIFY_FILES, snap_dir, NULL)) {
        goto done;
    }

    ok = run_artifact(w, snap_dir, 2, G_BVER, NULL);
done:
    free(w->mraw);
    return ok;
}

static SOURCE_COLD __attribute__((noinline)) bool create_attic_snapshot(gc_ws *w, gc_wt_entry *wt) {
    memset(&w->m, 0, sizeof(w->m));
    source_buf_reset(&w->b[2]);
    time_t now = time(NULL);
    struct tm tm_utc;

    if (gmtime_r(&now, &tm_utc) == NULL ||
        strftime(w->m.created_at, sizeof(w->m.created_at), "%Y-%m-%dT%H:%M:%SZ", &tm_utc) == 0) {
        return false;
    }

    size_t prefix = strftime(w->m.id, sizeof(w->m.id), "%Y%m%dT%H%M%SZ-", &tm_utc);
    if (!prefix) {
        return false;
    }
    char *dst = w->m.id + prefix;
    for (size_t i = 0; wt->admin_name[i] != '\0' && i < 48; i++) {
        unsigned char c = (unsigned char)wt->admin_name[i];
        *dst++ = (c <= ' ' || c == '.' || c == '\\' || c >= 0x7f) ? '-' : (char)c;
    }
    *dst = '\0';

    for (unsigned seq = 0; seq < 1000; seq++) {
        if (seq > 0) {
            snprintf(dst, 16, "-%u", seq + 1);
        }
        if (pjoin(w->p[2], w->p[1], w->m.id) && lstat(w->p[2], &w->st) != 0) {
            goto got_id;
        }
    }
    return false;
got_id:
    if (snprintf(w->p[3], SOURCE_PATH_MAX, "%s/.tmp-%d", w->p[1], (int)getpid()) >= SOURCE_PATH_MAX) {
        return false;
    }
    (void)source_rm_rf(w->p[3]);
    if (source_mkdir_p(w->p[3], 0755) != SOURCE_OK) {
        return false;
    }

    w->m.created_epoch = (int64_t)now;
    w->m.c = wt->c;
    source_copy_cstr(w->m.original_path, sizeof(w->m.original_path), wt->path);
    source_copy_cstr(w->m.main_ref, sizeof(w->m.main_ref), w->h.main_ref);

    for (unsigned pass = 0; pass < 2; pass++) {
        if (git_run(w, wt->path, G_DIFF, pass == 0 ? ZS(w, OFF_CACHED) : NULL) != 0 ||
            (w->b[0].len > 0 && !add_manifest(w, (int)pass))) {
            goto fail;
        }
    }

    if (wt->c.stats[4] > 0 && wt->c.head[0] != '\0') {
        const char *spec = ZS(w, OFF_HEAD);
        if (wt->c.base[0] != '\0') {
            snprintf(w->p[6], SOURCE_PATH_MAX, "%s..%s", wt->c.base, spec);
            spec = w->p[6];
        }
        if (art_path(w, w->p[3], 2) == NULL ||
            git_run(w, wt->path, G_BCREATE, spec) != 0 ||
            !add_manifest(w, 2)) {
            goto fail;
        }
    }

    if (w->b[1].len > 0 &&
        (!walk_untracked(w, SAVE_FILES, w->p[3], wt->path) || !add_manifest(w, 3))) {
        goto fail;
    }

    if (!add_manifest(w, 4) ||
        source_sha256_hex(w->b[2].data, w->b[2].len, w->m.manifest_sha256) != SOURCE_OK) {
        goto fail;
    }

    source_buf_reset(&w->b[0]);
    append_fields_json(w, &w->m, TBL_META);
    (void)source_buf_append_ch(&w->b[0], '\n');
    if (!add_manifest(w, 5) ||
        !read_meta_file(w, w->p[3], &w->m) ||
        !verify_snapshot(w, w->p[3]) ||
        rename(w->p[3], w->p[2]) != 0) {
        goto fail;
    }

    source_copy_cstr(wt->attic_id, sizeof(wt->attic_id), w->m.id);
    return true;
fail:
    (void)source_rm_rf(w->p[3]);
    return false;
}

static SOURCE_COLD uint8_t read_status(gc_ws *w, gc_wt_entry *e, const source_gc_opts *opts) {
    source_buf_reset(&w->b[1]);
    uint8_t reason = 0u;
    if (git_run(w, e->path, G_STATUS, NULL)) return S_ATTIC_FAILED;
    if (!w->b[0].len) return 0;
    const char *s = w->b[0].data;
    const char *se = s + w->b[0].len;
    if (se[-1]) return S_ATTIC_FAILED;
    while (s < se) {
        if (se - s < 5 || s[2] != ' ' || !s[3]) return S_ATTIC_FAILED;
        char x = s[0];
        char y = s[1];
        const char *rel = s + 3;
        size_t rlen = strlen(rel);
        s = rel + rlen + 1;
        if (x == '!') {
            continue;
        }
        if (reason == 0u && source_joined_stat(e->path, rel, &w->st, false) &&
            S_ISDIR(w->st.st_mode)) {
            reason = S_DIRTY_SUB;
        }
        if (x == '?') {
            e->c.stats[3]++;
            if (opts->attic && !opts->dry_run && source_buf_append(&w->b[1], rel, rlen + 1) != SOURCE_OK) {
                return S_ATTIC_FAILED;
            }
        } else {
            if (x == 'U' || y == 'U' || (x == y && (x == 'A' || x == 'D'))) {
                reason = S_CONFLICT;
            }
            e->c.stats[0]++;
            e->c.stats[1] += x != ' ';
            e->c.stats[2] += y != ' ';
            if (x == 'R' || x == 'C' || y == 'R' || y == 'C') {
                if (s == se || *s == '\0') {
                    return S_ATTIC_FAILED;
                }
                s += strlen(s) + 1;
            }
        }
    }
    return reason;
}

static SOURCE_COLD bool index_hides_edits(gc_ws *w, const char *path) {
    static const char *const args[] = {"ls-files", "-v", "-z", NULL};
    source_buf *out = &w->b[0];
    source_buf_reset(out);
    if (source_run_git_capture(path, args, true, out) != 0) {
        return true;
    }
    for (size_t pos = 0; pos < out->len;) {
        const char *entry = out->data + pos;
        size_t n = strlen(entry);
        if (n < 3 || pos + n >= out->len || entry[1] != ' ' ||
            (entry[0] >= 'a' && entry[0] <= 'z')) {
            return true;
        }
        if (entry[0] == 'S' && (!pjoin(w->p[4], path, entry + 2) ||
            lstat(w->p[4], &w->st) == 0 || errno != ENOENT)) {
            return true;
        }
        pos += n + 1;
    }
    return false;
}

static int cmp_gc_wt(const void *a, const void *b) {
    return strcmp(((const gc_wt_entry *)a)->admin_name, ((const gc_wt_entry *)b)->admin_name);
}

static SOURCE_COLD __attribute__((noinline)) bool too_recent(const gc_wt_entry *e, int64_t now, const source_gc_opts *opts) {
    return opts->older_than_seconds > 0 &&
           (e->last_mtime >= now || (uint64_t)(now - e->last_mtime) < opts->older_than_seconds);
}

static int cmp_attic_newest(const void *a, const void *b) {
    const attic_meta *ma = (const attic_meta *)a;
    const attic_meta *mb = (const attic_meta *)b;
    return mb->created_epoch != ma->created_epoch
        ? (mb->created_epoch > ma->created_epoch ? 1 : -1)
        : strcmp(mb->id, ma->id);
}

static SOURCE_COLD __attribute__((noinline)) bool collect_entries(gc_ws *w, const source_gc_opts *opts, int64_t now) {
    size_t cap = 0;
    size_t stride = opts ? sizeof(gc_wt_entry) : sizeof(attic_meta);
    char *dir = w->p[opts ? 2 : 1];
    char *child = w->p[3];
    DIR *d = opts ? source_opendir_joined(w->repo.common_dir, "worktrees", dir, SOURCE_PATH_MAX) : opendir(dir);
    if (d == NULL) {
        return true;
    }
    const char *name;
    while ((name = source_readdir_joined(d, dir, child, SOURCE_PATH_MAX)) != NULL) {
        if ((!opts && !source_attic_id_is_valid(name)) || !is_dir_st(w, child, true) ||
            (opts && !source_resolve_admin_wt_root(child, 0u, w->p[4], SOURCE_PATH_MAX))) {
            continue;
        }
        if (!source_vec_grow(&w->entries, &cap, w->count + 1, stride, 8)) {
            closedir(d);
            return false;
        }
        void *slot = (char *)w->entries + w->count * stride;
        if (!opts) {
            w->count += read_meta_file(w, child, slot);
            continue;
        }
        w->count++;
        gc_wt_entry *e = slot;
        memset(e, 0, sizeof(*e));
        source_copy_cstr(e->admin_name, sizeof(e->admin_name), name);
        realpath_or_copy(child, e->admin_dir);
        realpath_or_copy(w->p[4], e->path);
        e->locked = source_joined_stat(e->admin_dir, ZS(w, OFF_LOCKED), &w->st, false);
        if (is_dir_st(w, w->p[4], false)) {
            e->dir_exists = true;
            e->last_mtime = (int64_t)w->st.st_mtime;
            if (opts->json_output || (!e->locked && !too_recent(e, now, opts))) {
                scan_tree_stats(e, e->path, &w->st, 0);
            }
        }
    }
    closedir(d);
    if (w->count > 1) {
        qsort(w->entries, w->count, stride, opts ? cmp_gc_wt : cmp_attic_newest);
    }
    return true;
}

SOURCE_COLD __attribute__((noinline)) int source_cmd_gc(const source_gc_opts *opts) {
    double t_start = source_now_ms();
    int rc = 0;
    gc_ws *w = ws_open(opts->json_output, &rc);
    if (w == NULL) {
        return rc;
    }
    if (getcwd(w->p[0], SOURCE_PATH_MAX) != NULL) {
        (void)source_path_realpath(w->p[0], w->p[0], SOURCE_PATH_MAX);
    }
    realpath_or_copy(w->repo.git_dir, w->p[8]);
    resolve_main_ref(w);
    int64_t now = (int64_t)time(NULL);

    if (!collect_entries(w, opts, now)) {
        rc = source_error(opts->json_output, "out of memory", 1);
        goto done;
    }
    gc_wt_entry *wts = w->entries;
    size_t wt_count = w->count;
    w->h.cnt[0] = wt_count;

    for (size_t i = 0; i < wt_count; i++) {
        gc_wt_entry *e = &wts[i];
        e->sar[0] = S_ACTIVE;
        e->sar[1] = S_SKIP;
        e->sar[2] = S_EMPTY;

        uint8_t rsn = 0;
        if (e->locked) {
            e->sar[0] = S_LOCKED;
            rsn = S_GIT_LOCKED;
            w->h.cnt[3]++;
        } else if ((e->dir_exists && w->p[0][0] != '\0' && source_path_is_within(e->path, w->p[0])) ||
                   strcmp(e->admin_dir, w->p[8]) == 0) {
            rsn = S_CUR_WT;
        } else if ((rsn = check_active_locks(w, e)) != 0) {
        } else if (!e->dir_exists) {
            e->sar[0] = S_PRUNABLE;
            rsn = S_MISSING_DIR;
        } else if (too_recent(e, now, opts)) {
            rsn = S_NEWER;
        }
        if (!rsn || opts->json_output) {
            (void)source_read_head_symref(e->admin_dir, e->c.branch, sizeof(e->c.branch), NULL, 0);
            if (git_run(w, e->admin_dir, G_REVPARSE, ZS(w, OFF_HEAD)) == 0) {
                source_copy_cstr(e->c.head, sizeof(e->c.head), w->b[0].data);
            }
        }
        if (rsn != 0) {
            e->sar[2] = rsn;
            if (e->sar[0] == S_ACTIVE) {
                w->h.cnt[4]++;
            }
            continue;
        }

        bool merged = false;
        if (e->c.head[0] != '\0') {
            const char *range = e->c.head;
            if (w->main_oid[0] != '\0' &&
                git_run(w, NULL, G_MB, e->c.head) == 0) {
                if (strcmp(w->b[0].data, e->c.head) == 0) {
                    merged = true;
                } else {
                    source_copy_cstr(e->c.base, sizeof(e->c.base), w->b[0].data);
                    snprintf(w->p[4], SOURCE_PATH_MAX, "%s..%s", w->main_oid, e->c.head);
                    range = w->p[4];
                }
            }
            if (!merged && (opts->attic || opts->json_output) && git_run(w, NULL, G_REVLIST, range) == 0) {
                (void)parse_u64(w->b[0].data, &e->c.stats[4]);
            }
        }

        uint8_t unsafe_rsn = read_status(w, e, opts);
        if (unsafe_rsn != S_CONFLICT && any_joined_nul(w, e->admin_dir, ZS(w, OFF_OPS))) {
            unsafe_rsn = S_IN_PROG;
        }
        if (unsafe_rsn == 0 && e->nested_checkout) {
            unsafe_rsn = S_DIRTY_SUB;
        }
        bool visible_edits = e->c.stats[0] > 0 || e->c.stats[3] > 0;
        bool check_index = opts->attic || !visible_edits || (!merged && opts->json_output);
        if (unsafe_rsn == 0 && (e->incomplete_scan || (check_index && index_hides_edits(w, e->path)))) {
            unsafe_rsn = S_DIRTY;
        }
        bool is_dirty = unsafe_rsn != 0 || visible_edits;

        e->sar[0] = (uint8_t)(S_UNMERGED + (merged ? 2u : 0u) + (is_dirty ? 1u : 0u));
        uint8_t act = S_KEPT;
        if (!is_dirty && merged) {
            act = opts->dry_run ? S_WOULD_RM : S_REMOVED;
        } else if (unsafe_rsn != 0) {
            rsn = unsafe_rsn;
        } else if (!opts->attic) {
            rsn = e->sar[0];
        } else if (!merged && e->c.stats[4] == 0) {
            rsn = S_ATTIC_FAILED;
        } else if (opts->dry_run) {
            act = S_WOULD_ATTIC;
        } else if (!create_attic_snapshot(w, e)) {
            rsn = S_ATTIC_FAILED;
        } else {
            act = S_ATTIC_RM;
        }
        if (act == S_REMOVED || act == S_ATTIC_RM) {
            unsigned is_a = act == S_ATTIC_RM ? 1u : 0u;
            if (git_run(w, NULL, G_WT_RM + is_a, e->path) == 0) {
                w->h.cnt[1u + is_a]++;
                w->h.cnt[6] += e->c.stats[5];
            } else {
                act = S_KEPT;
                rsn = S_RM_FAILED;
            }
        }
        e->sar[1] = act;
        if (act == S_KEPT) {
            e->sar[2] = rsn;
            w->h.cnt[5]++;
        }
    }

    if (opts->json_output) {
        w->h.opts = *opts;
        w->h.ok_flag = true;
        append_fields_json(w, &w->h, TBL_GC);
        append_json_arr(w, TBL_WT);
        (void)source_buf_appendf(&w->b[0], "],\"elapsed_ms\":%.2f}\n", source_now_ms() - t_start);
        source_flush_buf_stdout(&w->b[0]);
    } else {
        printf("gc:");
        for (size_t i = 0; i < 7; i++) {
            printf(" %s=%llu", w->strings[w->z.pl[i]], (unsigned long long)w->h.cnt[i]);
        }
        puts("B");
        for (size_t i = 0; i < wt_count; i++) {
            printf("  %s %s %s\n", w->strings[wts[i].sar[0]], w->strings[wts[i].sar[1]], wts[i].path);
        }
    }

done:
    free_ws(w);
    return rc;
}

static SOURCE_COLD int attic_list(gc_ws *w, bool json_out) {
    if (!collect_entries(w, NULL, 0)) {
        return source_error(json_out, "out of memory", 1);
    }
    attic_meta *items = w->entries;
    size_t count = w->count;
    if (json_out) {
        source_json_append_kv(&w->b[0], ZS(w, OFF_JSON_ATTIC), w->p[1]);
        append_json_arr(w, TBL_META);
        (void)source_buf_append_str(&w->b[0], ZS(w, OFF_JSON_END));
    } else {
        for (size_t i = 0; i < count; i++) {
            printf("%s %s %.8s %s\n", items[i].id, items[i].c.branch[0] ? items[i].c.branch : ZS(w, OFF_DASHDASH + 1), items[i].c.head, items[i].original_path);
        }
    }
    return 0;
}

static SOURCE_COLD bool owns_lock(gc_ws *w) {
    return source_read_trimmed_file(w->p[8], w->p[4], SOURCE_PATH_MAX) && strcmp(w->p[4], w->reason) == 0;
}

static SOURCE_COLD bool attic_restore(gc_ws *w, const source_attic_opts *opts) {
    const char *snap_dir = w->p[2];
    char *dest = w->p[3];

    if (!read_meta_file(w, snap_dir, &w->m) || strcmp(w->m.id, opts->id) != 0 ||
        w->m.c.head[0] == '\0' || !verify_snapshot(w, snap_dir)) {
        return false;
    }

    const char *raw_dest = (opts->dest_path != NULL && opts->dest_path[0] != '\0') ? opts->dest_path : w->m.original_path;
    if (raw_dest[0] == '\0' || source_path_make_abs(raw_dest, dest, SOURCE_PATH_MAX) != SOURCE_OK ||
        lstat(dest, &w->st) == 0) {
        return false;
    }

    if (!run_artifact(w, snap_dir, 2, G_BUNB, NULL)) {
        return false;
    }
    w->h.bundle_applied = w->m.has[2];

    const char *new_branch = NULL;
    const char *commit_ish = w->m.c.head;
    const char *br = w->m.c.branch;
    if (br[0] != '\0' && pjoin(w->p[5], ZS(w, OFF_REFS_HEADS), br)) {
        if (git_run(w, NULL, G_REVPARSE, w->p[5]) != 0) {
            new_branch = br;
        } else if (strcmp(w->b[0].data, w->m.c.head) == 0 &&
                   source_refs_check_worktrees(w->repo.common_dir, w->p[5], true, NULL, NULL, NULL) == SOURCE_OK) {
            commit_ish = br;
        }
    }
    bool det = new_branch == NULL && commit_ish == w->m.c.head;
    w->h.detached = det;

    char *reason = w->reason;
    snprintf(reason, sizeof(w->reason), "src attic restore %d", (int)getpid());
    const char **av = w->argv;
    static const char *const add[] = {"src", "add", "-q", "--lock", "--reason"};
    memcpy(av, add, sizeof(add));
    size_t oa = sizeof(add) / sizeof(*add);
    av[oa++] = reason;
    if (new_branch != NULL) {
        av[oa++] = "-b";
        av[oa++] = new_branch;
    } else if (det) {
        av[oa++] = "--detach";
    }
    av[oa++] = ZS(w, OFF_DASHDASH);
    av[oa++] = dest;
    av[oa++] = commit_ish;
    av[oa] = NULL;

    source_add_opts *ao = &w->aopts;
    ao->dest_path = dest;
    ao->commit_ish = commit_ish;
    ao->new_branch = new_branch;
    ao->detach = det;
    ao->quiet = true;
    ao->lock = true;
    ao->lock_reason = reason;
    ao->include_explicit = true;
    ao->orig_argc = (int)oa;
    ao->orig_argv = (char **)(void *)av;

    pid_t pid = fork();
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        for (int fd = 0; fd < 3; fd++) {
            (void)dup2(dn, fd);
        }
        _exit(source_cmd_add(ao));
    }
    int wst = 1;
    if (pid > 0) {
        while (waitpid(pid, &wst, 0) < 0 && errno == EINTR) {
        }
    }
    char *lock = w->p[8];
    if (source_read_dotgit_gitdir(dest, w->p[0], SOURCE_PATH_MAX) <= 0 ||
        !pjoin(lock, w->p[0], ZS(w, OFF_LOCKED)) ||
        !owns_lock(w)) {
        return false;
    }
    if (git_run(w, w->p[0], G_REVPARSE, ZS(w, OFF_HEAD)) != 0 ||
        strcmp(w->b[0].data, w->m.c.head) != 0 ||
        index_hides_edits(w, dest) || git_run(w, dest, G_STATUS, NULL) != 0 ||
        w->b[0].len != 0) {
        (void)unlink(lock);
        return false;
    }
    if (wst != 0) {
        goto rollback;
    }

    for (unsigned p = 0; p < 2; p++) {
        if (!run_artifact(w, snap_dir, p, G_APPLY_I + p, dest)) {
            goto rollback;
        }
        w->h.applied[p] = w->m.has[p];
    }

    if (w->m.has[3] && !walk_untracked(w, RESTORE_FILES, snap_dir, dest)) {
        goto rollback;
    }

    if (unlink(lock) != 0) {
        return false;
    }
    realpath_or_copy(dest, w->m.original_path);
    if (opts->json_output) {
        w->h.ok_flag = true;
        if (det) {
            w->m.c.branch[0] = '\0';
        }
        append_fields_json(w, &w->h, TBL_RES);
        (void)source_buf_append_ch(&w->b[0], '\n');
    } else {
        printf("Restored %s to %s\n", w->m.id, w->m.original_path);
    }
    return true;
rollback:
    if (owns_lock(w) &&
        unlink(lock) == 0 && git_run(w, NULL, wst == 0 ? G_WT_RMF : G_WT_RM, dest) == 0 &&
        new_branch != NULL && pjoin(w->p[5], ZS(w, OFF_REFS_HEADS), new_branch) &&
        git_run(w, NULL, G_REVPARSE, w->p[5]) == 0 && strcmp(w->b[0].data, w->m.c.head) == 0) {
        (void)git_run(w, NULL, G_BR_DEL, new_branch);
    }
    return false;
}

SOURCE_COLD int source_cmd_attic(const source_attic_opts *opts) {
    int rc = 0;
    gc_ws *w = ws_open(opts->json_output, &rc);
    if (w == NULL) {
        return rc;
    }
    if (opts->action == SOURCE_ATTIC_LIST) {
        rc = attic_list(w, opts->json_output);
    } else if (!source_attic_id_is_valid(opts->id) || !pjoin(w->p[2], w->p[1], opts->id) || !is_dir_st(w, w->p[2], false)) {
        rc = 128;
    } else if (opts->action == SOURCE_ATTIC_DROP) {
        if (source_rm_rf(w->p[2]) != SOURCE_OK) {
            rc = 128;
        } else if (opts->json_output) {
            source_json_append_kv(&w->b[0], ZS(w, OFF_JSON_ID), opts->id);
            (void)source_buf_append_str(&w->b[0], ZS(w, OFF_JSON_DROPPED));
        } else {
            printf("Dropped %s\n", opts->id);
        }
    } else if (!attic_restore(w, opts)) {
        rc = 128;
    }
    if (rc == 128) {
        rc = source_error(opts->json_output, ZS(w, OFF_ERR_ATTIC), rc);
    } else if (opts->json_output && rc == 0) {
        source_flush_buf_stdout(&w->b[0]);
    }
    free_ws(w);
    return rc;
}
