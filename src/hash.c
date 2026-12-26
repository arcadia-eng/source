#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "hash.h"
#include "util.h"

#include <errno.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#if defined(__linux__) && defined(__aarch64__) && !defined(__ARM_FEATURE_CRYPTO)
#include <asm/hwcap.h>
#include <sys/auxv.h>
#define SOURCE_ARM_RUNTIME 1
#define SOURCE_SHA_TARGET __attribute__((target("+crypto")))
#else
#define SOURCE_ARM_RUNTIME 0
#define SOURCE_SHA_TARGET
#endif

#if SOURCE_ARM_RUNTIME || (defined(__ARM_FEATURE_CRYPTO) && (defined(__aarch64__) || defined(_M_ARM64)))
#include <arm_neon.h>
#define SOURCE_HAS_ARM_CRYPTO 1
#else
#define SOURCE_HAS_ARM_CRYPTO 0
#endif

#if defined(__SHA__) && defined(__SSSE3__) && (defined(__x86_64__) || defined(__i386__))
#include <immintrin.h>
#define SOURCE_HAS_X86_SHA 1
#else
#define SOURCE_HAS_X86_SHA 0
#endif

static inline uint32_t rotl32(uint32_t x, unsigned n) {
    return (x << n) | (x >> (32u - n));
}

static inline uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static const uint32_t sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
};

#define SHA1_DC_MIN_STEP 52
#define SHA1_DC_MAX_STEP 70
#define SHA1_DC_FIRST_A (SHA1_DC_MIN_STEP - 4)
#define SHA1_DC_LAST_A ((SHA1_DC_MAX_STEP + 3) & ~3)

typedef struct {
    uint32_t w[80];
    uint32_t a_desc[SHA1_DC_LAST_A - SHA1_DC_FIRST_A + 4];
} sha1_dc_trace;

static const uint32_t k_sha1[4] = {
    0x5a827999u, 0x6ed9eba1u, 0x8f1bbcdcu, 0xca62c1d6u
};

static inline __attribute__((always_inline)) uint32_t sha1_fk(int i, uint32_t b, uint32_t c, uint32_t d) {
    unsigned r = (unsigned)i / 20;
    uint32_t f = r == 0 ? (d ^ (b & (c ^ d)))
        : (r == 2 ? ((b & c) | (d & (b | c))) : (b ^ c ^ d));
    return f + k_sha1[r];
}

static void sha1_fwd_rounds(
    uint32_t st[5],
    const uint32_t w[80],
    const uint32_t dm[80],
    int start_i,
    sha1_dc_trace *trace
) {
    uint32_t a = st[0];
    uint32_t b = st[1];
    uint32_t c = st[2];
    uint32_t d = st[3];
    uint32_t e = st[4];
    for (int i = start_i; i < 80; i++) {
        if (trace != NULL && i >= SHA1_DC_FIRST_A && i <= SHA1_DC_LAST_A) {
            trace->a_desc[SHA1_DC_LAST_A - i] = a;
        }
        uint32_t wi = dm != NULL ? (w[i] ^ dm[i]) : w[i];
        uint32_t tmp = rotl32(a, 5) + sha1_fk(i, b, c, d) + e + wi;
        e = d;
        d = c;
        c = rotl32(b, 30);
        b = a;
        a = tmp;
    }
    st[0] = a;
    st[1] = b;
    st[2] = c;
    st[3] = d;
    st[4] = e;
}

static void sha1_expand(uint32_t *w, int count) {
    for (int i = 16; i < count; i++) {
        w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
}

static void sha1_compress_scalar(
    uint32_t state[5],
    const uint8_t block[64],
    sha1_dc_trace *trace
) {
    uint32_t w_local[80];
    uint32_t *w = trace != NULL ? trace->w : w_local;
    for (int i = 0; i < 16; i++) {
        w[i] = source_get_be32(block + (size_t)i * 4);
    }
    sha1_expand(w, 80);
    uint32_t st[5];
    memcpy(st, state, sizeof(st));
    sha1_fwd_rounds(st, w, NULL, 0, trace);
    for (int i = 0; i < 5; i++) {
        state[i] += st[i];
    }
}

static bool sha1_check_dv_pair(
    const uint32_t orig_out[5],
    const uint32_t st_t[5],
    const uint32_t w[80],
    int step_t,
    const uint32_t dm[80]
) {
    uint32_t a2 = st_t[0];
    uint32_t b2 = st_t[1];
    uint32_t c2 = st_t[2];
    uint32_t d2 = st_t[3];
    uint32_t e2 = st_t[4];
    for (int i = step_t - 1; i >= 0; i--) {
        uint32_t na = b2;
        uint32_t nb = rotr32(c2, 30);
        uint32_t nc = d2;
        uint32_t nd = e2;
        uint32_t ne = a2 - rotl32(na, 5) - sha1_fk(i, nb, nc, nd) - (w[i] ^ dm[i]);
        a2 = na;
        b2 = nb;
        c2 = nc;
        d2 = nd;
        e2 = ne;
    }
    uint32_t ihv2[5] = {a2, b2, c2, d2, e2};
    uint32_t fwd[5];
    memcpy(fwd, st_t, sizeof(fwd));
    sha1_fwd_rounds(fwd, w, dm, step_t, NULL);
    for (int i = 0; i < 5; i++) {
        if (ihv2[i] + fwd[i] != orig_out[i]) {
            return false;
        }
    }
    return true;
}

enum { SHA1_DC_WORDS = 353 };
static const uint16_t sha1_offsets[] = {0, 90, 175, 268, SHA1_DC_WORDS};
static uint32_t sha1_dm[SHA1_DC_WORDS];

static const uint32_t sha1_dc_seed[4][16] = {
    {
        0x04000010u, 0xe8000000u, 0x0800000cu, 0x18000000u,
        0xb800000au, 0xc8000010u, 0x2c000010u, 0xf4000014u,
        0xb4000008u, 0x08000000u, 0x9800000cu, 0xd8000010u,
        0x08000010u, 0xb8000010u, 0x98000000u, 0x60000000u,
    },
    {
        0xa0000003u, 0x20000030u, 0x60000000u, 0xe000002au,
        0x20000043u, 0xb0000040u, 0xd0000053u, 0xd0000022u,
        0x20000000u, 0x60000032u, 0x60000043u, 0x20000040u,
        0xe0000042u, 0x60000002u, 0x80000001u, 0x00000020u,
    },
    {
        0x2400001cu, 0x26000014u, 0x2600001au, 0x00000010u,
        0x0400001cu, 0xcc000014u, 0x0c000002u, 0xc0000010u,
        0xb400001cu, 0x3c000004u, 0xbc00001au, 0x20000010u,
        0x2400001cu, 0xec000014u, 0x0c000002u, 0xc0000010u,
    },
    {
        0x00000043u, 0xd0000072u, 0xf0000010u, 0xf000006au,
        0x80000040u, 0x90000070u, 0xb0000053u, 0x30000008u,
        0x00000043u, 0xd0000072u, 0xb0000010u, 0xf0000062u,
        0xc0000042u, 0x00000030u, 0xe0000042u, 0x20000060u,
    },
};

static void sha1_init_schedules(void) {
    for (int group = 0; group < 4; group++) {
        uint32_t *dm = sha1_dm + sha1_offsets[group];
        memcpy(dm, sha1_dc_seed[group], sizeof(sha1_dc_seed[group]));
        sha1_expand(dm, sha1_offsets[group + 1] - sha1_offsets[group]);
    }
}

static void sha1_ensure_schedules(void) {
    enum { UNSET, BUILDING, READY };
    static atomic_int state;
    if (atomic_load_explicit(&state, memory_order_acquire) == READY)
        return;
    int expected = UNSET;
    if (atomic_compare_exchange_strong_explicit(&state, &expected, BUILDING,
                                                memory_order_relaxed, memory_order_relaxed)) {
        sha1_init_schedules();
        atomic_store_explicit(&state, READY, memory_order_release);
    } else {
        while (atomic_load_explicit(&state, memory_order_acquire) != READY) {}
    }
}

enum {
    SHA1_DC_K_COUNT = 17,
    SHA1_DC_I_2 = SHA1_DC_K_COUNT,
    SHA1_DC_II_0 = 2 * SHA1_DC_K_COUNT,
    SHA1_DC_II_2 = 3 * SHA1_DC_K_COUNT
};

uint64_t source_sha1_dc_mask(const uint32_t w[80]);
const uint32_t *source_sha1_dc_schedule(int candidate, int *step);

typedef struct {
    uint16_t offset;
    uint8_t step, k, count, checks[10];
} sha1_dc_candidate;

static const sha1_dc_candidate sha1_candidates[] = {
    [0] = {10, 52, 42, 0, {0}},
    [1] = {9, 53, 43, 6, {0, 1, 2, 3, 4, 5}},
    [2] = {8, 54, 44, 7, {6, 0, 1, 2, 3, 4, 5}},
    [3] = {7, 55, 45, 7, {6, 0, 7, 2, 8, 3, 9}},
    [4] = {6, 56, 46, 6, {6, 8, 0, 7, 2, 9}},
    [5] = {5, 57, 47, 7, {6, 10, 11, 0, 7, 12, 9}},
    [6] = {4, 58, 48, 9, {6, 13, 10, 11, 0, 7, 12, 14, 9}},
    [7] = {3, 59, 49, 8, {6, 10, 13, 11, 14, 0, 7, 12}},
    [8] = {2, 60, 50, 9, {6, 10, 13, 11, 15, 7, 12, 14, 16}},
    [9] = {1, 61, 51, 10, {10, 6, 13, 11, 7, 12, 17, 14, 18, 16}},
    [10] = {0, 62, 52, 9, {13, 6, 10, 11, 15, 12, 19, 14, 16}},
    [21] = {95, 56, 46, 3, {20, 21, 22}},
    [22] = {94, 57, 47, 3, {20, 22, 21}},
    [23] = {93, 58, 48, 3, {20, 22, 21}},
    [24] = {92, 59, 49, 4, {23, 24, 25, 26}},
    [25] = {91, 60, 50, 4, {22, 23, 25, 24}},
    [26] = {90, 65, 51, 6, {22, 20, 25, 23, 27, 28}},
    [37] = {188, 57, 45, 6, {29, 30, 31, 32, 3, 9}},
    [38] = {187, 58, 46, 4, {29, 30, 33, 9}},
    [39] = {186, 59, 47, 7, {10, 29, 30, 34, 35, 9, 36}},
    [40] = {185, 60, 48, 8, {10, 29, 30, 35, 33, 9, 36, 37}},
    [41] = {184, 61, 49, 7, {10, 34, 29, 30, 35, 36, 37}},
    [42] = {183, 62, 50, 7, {10, 29, 30, 35, 33, 36, 37}},
    [43] = {182, 63, 51, 7, {10, 29, 33, 30, 35, 36, 37}},
    [44] = {181, 64, 52, 8, {10, 30, 34, 38, 29, 36, 35, 37}},
    [45] = {180, 65, 53, 7, {10, 39, 38, 33, 40, 36, 35}},
    [46] = {179, 66, 54, 7, {10, 39, 38, 41, 40, 36, 35}},
    [47] = {178, 67, 55, 9, {10, 39, 42, 38, 41, 40, 43, 36, 35}},
    [48] = {177, 68, 56, 9, {10, 44, 39, 42, 38, 41, 40, 36, 35}},
    [49] = {176, 69, 57, 0, {0}},
    [50] = {175, 70, 58, 0, {0}},
    [55] = {273, 58, 46, 4, {45, 21, 46, 47}},
    [58] = {270, 61, 49, 6, {45, 48, 46, 47, 49, 50}},
    [59] = {269, 62, 50, 6, {47, 48, 46, 51, 49, 50}},
    [60] = {268, 63, 51, 6, {47, 48, 46, 51, 49, 50}},
};

uint64_t source_sha1_dc_mask(const uint32_t w[80]) {
    typedef struct {
        int8_t left, left_bit, right, right_bit, different;
    } bit_test;
    static const bit_test tests[] = {
        {1, 29, 3, 29, 1}, {-4, 4, -2, 4, 1}, {-6, 4, -4, 4, 1}, {18, 1, 19, 6, 1},
        {16, 5, 20, 30, 0}, {15, 0, 20, 30, 1}, {-4, 29, -3, 29, 0}, {-1, 29, 1, 29, 1},
        {-10, 4, -6, 29, 0}, {15, 0, 16, 5, 1}, {-7, 29, -6, 29, 0}, {-10, 4, -7, 29, 0},
        {-3, 29, -1, 29, 1}, {-8, 29, -7, 29, 0}, {-13, 4, -9, 29, 0}, {1, 29, 4, 29, 1},
        {-14, 4, -13, 4, 1}, {-3, 29, 4, 29, 1}, {-16, 3, -12, 28, 0}, {-4, 29, 3, 29, 1},
        {-7, 1, -6, 6, 1}, {15, 2, 16, 7, 1}, {-11, 1, -10, 6, 1}, {-14, 1, -13, 6, 1},
        {-7, 1, 1, 1, 1}, {-10, 6, -9, 1, 0}, {-11, 1, -9, 1, 1}, {-14, 1, -14, 6, 0},
        {-16, 5, -12, 30, 0}, {7, 29, 8, 29, 0}, {4, 4, 7, 29, 0}, {-9, 4, -5, 29, 0},
        {5, 29, 7, 29, 1}, {5, 29, 8, 29, 1}, {4, 29, 7, 29, 1}, {-12, 4, -8, 29, 0},
        {-12, 3, -8, 28, 0}, {-13, 30, -8, 28, 1}, {-16, 4, -14, 4, 1}, {-16, 4, -13, 29, 0},
        {4, 4, 8, 29, 0}, {-18, 4, -16, 4, 1}, {-18, 4, -15, 29, 0}, {2, 4, 4, 29, 0},
        {-16, 29, -15, 29, 0}, {-5, 1, -4, 6, 1}, {4, 6, 5, 1, 0}, {-4, 6, -3, 1, 0},
        {-9, 6, -8, 1, 0}, {-12, 5, -8, 30, 0}, {-13, 0, -8, 30, 1}, {-5, 1, -3, 1, 1},
    };
#if SOURCE_HAS_ARM_CRYPTO
    const int32x4_t shifts = {-1, 0, 1, 2};
    const uint32x4_t lanes = {1, 2, 4, 8};
    uint32x4_t v29 = {0}, v4 = {0}, v6 = {0}, v1 = {0};
    for (int i = 63; i >= 35; i -= 4) {
        uint32x4_t word = vshlq_u32(vld1q_u32(w + i), shifts);
        v29 = vorrq_u32(vshlq_n_u32(v29, 4), vandq_u32(vshrq_n_u32(word, 28), lanes));
        v4 = vorrq_u32(vshlq_n_u32(v4, 4), vandq_u32(vshrq_n_u32(word, 3), lanes));
        v6 = vorrq_u32(vshlq_n_u32(v6, 4), vandq_u32(vshrq_n_u32(word, 5), lanes));
        v1 = vorrq_u32(vshlq_n_u32(v1, 4), vandq_u32(word, lanes));
    }
    uint32_t b29 = vaddvq_u32(v29), b4 = vaddvq_u32(v4);
    uint32_t b6 = vaddvq_u32(v6), b1 = vaddvq_u32(v1);
#else
    uint32_t b29 = 0, b4 = 0, b6 = 0, b1 = 0;
    for (int i = 66; i >= 35; i--) {
        b29 = (b29 << 1) | ((w[i] >> 29) & 1);
        b4 = (b4 << 1) | ((w[i] >> 4) & 1);
        b6 = (b6 << 1) | ((w[i] >> 6) & 1);
        b1 = (b1 << 1) | ((w[i] >> 1) & 1);
    }
#endif
    uint32_t adjacent = b29 ^ (b29 >> 1);
    uint32_t across = (b4 << 3) ^ b29;
    uint32_t both = across | adjacent;
    uint32_t even = b6 ^ (b6 >> 2);
    uint32_t i0 = (both >> 10) | (across >> 8) | (across >> 6) | (across >> 4);
    uint32_t i2 = (even >> 5) | (even >> 3) | (even >> 1) | ((b6 ^ (b1 >> 1)) >> 7);
    uint32_t ii0 = (both >> 6) | (adjacent >> 5)
        | ((both >> 1) & ~8u)
        | (((adjacent >> 11) | (across >> 12)) & 0x1ff8u);
    uint32_t ii2 = (even >> 9) | (~(b1 ^ (b6 >> 1)) << 3) | (~(b1 ^ (b1 >> 4)) >> 8);
    uint64_t mask = (~i0 & 0x7feu)
        | ((uint64_t)(~i2 & 0x3f0u) << SHA1_DC_I_2)
        | ((uint64_t)(~ii0 & 0x7ff8u) << SHA1_DC_II_0)
        | ((uint64_t)(~ii2 & 0x390u) << SHA1_DC_II_2);
    for (uint64_t bits = mask; bits; bits &= bits - 1) {
        int c = __builtin_ctzll(bits);
        const sha1_dc_candidate *dv = &sha1_candidates[c];
        const uint32_t *p = w + dv->k;
        for (int i = 0; i < dv->count; i++) {
            bit_test test = tests[dv->checks[i]];
            uint32_t diff = (p[test.left] >> test.left_bit) ^ (p[test.right] >> test.right_bit);
            if ((diff & 1) != (unsigned)test.different) {
                mask ^= bits & -bits;
                break;
            }
        }
    }
    uint32_t i42 = (w[57] ^ (w[58] >> 5)) & ((w[60] ^ (w[61] >> 5)) >> 1)
        & ((w[63] ^ (w[64] >> 5)) >> 2) & ((w[65] ^ (w[66] >> 5)) >> 1);
    uint32_t ii57 = (w[72] ^ (w[73] >> 5)) & ((w[75] ^ (w[76] >> 5)) >> 1);
    uint32_t ii58 = w[73] ^ (w[74] >> 5);
    uint32_t last = (w[76] ^ (w[77] >> 5)) & ((ii57 & 1u) | ((ii58 & 1u) << 1));
    return mask | (i42 & 1u) | ((uint64_t)last << 49);
}

static const uint32_t *sha1_dc_schedule(int candidate, int *step) {
    *step = sha1_candidates[candidate].step;
    return sha1_dm + sha1_candidates[candidate].offset;
}

const uint32_t *source_sha1_dc_schedule(int candidate, int *step) {
    sha1_ensure_schedules();
    return sha1_dc_schedule(candidate, step);
}

static bool sha1_dc_check_block(
    const uint32_t ihv_out[5],
    const sha1_dc_trace *trace
) {
    uint64_t mask = source_sha1_dc_mask(trace->w);
    while (mask != 0) {
        int candidate = __builtin_ctzll(mask);
        mask &= mask - 1;
        int step;
        const uint32_t *dm = sha1_dc_schedule(candidate, &step);
        const uint32_t *a = trace->a_desc + (SHA1_DC_LAST_A - step);
        uint32_t mid[5] = {a[0], a[1], rotr32(a[2], 2), rotr32(a[3], 2), rotr32(a[4], 2)};
        if (sha1_check_dv_pair(ihv_out, mid, trace->w, step, dm)) {
            return true;
        }
    }
    return false;
}

bool source_sha1_dc_scalar(uint32_t state[5], const uint8_t block[64]);

static bool sha1_dc_scalar(uint32_t state[5], const uint8_t block[64]) {
    sha1_dc_trace trace;
    sha1_compress_scalar(state, block, &trace);
    return sha1_dc_check_block(state, &trace);
}

bool source_sha1_dc_scalar(uint32_t state[5], const uint8_t block[64]) {
    sha1_ensure_schedules();
    return sha1_dc_scalar(state, block);
}

#if SOURCE_HAS_ARM_CRYPTO
static SOURCE_SHA_TARGET __attribute__((noinline)) void sha1_rounds_arm(
    uint32_t state[5], const uint8_t block[64], sha1_dc_trace *trace
) {
    uint32x4_t abcd = vld1q_u32(state);
    uint32_t e0 = state[4];
    uint32x4_t abcd_saved = abcd;
    uint32_t e0_saved = e0;

    uint32x4_t m0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block)));
    uint32x4_t m1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 16)));
    uint32x4_t m2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 32)));
    uint32x4_t m3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 48)));

    for (int r = 0; r < 20; r++) {
        if (trace != NULL) {
            int step = r * 4;
            vst1q_u32(trace->w + step, m0);
            if (step >= SHA1_DC_FIRST_A && step <= SHA1_DC_LAST_A) {
                uint32x2_t cd = vget_high_u32(abcd);
                uint32x2_t prev_a = vsri_n_u32(vshl_n_u32(cd, 2), cd, 30);
                uint32x4_t past = vcombine_u32(vget_low_u32(abcd), prev_a);
                vst1q_u32(trace->a_desc + (SHA1_DC_LAST_A - step), past);
            }
        }
        uint32x4_t t = vaddq_u32(m0, vdupq_n_u32(k_sha1[r / 5]));
        uint32_t e1 = vsha1h_u32(vgetq_lane_u32(abcd, 0));
        if (r < 5) {
            abcd = vsha1cq_u32(abcd, e0, t);
        } else if (r < 10 || r >= 15) {
            abcd = vsha1pq_u32(abcd, e0, t);
        } else {
            abcd = vsha1mq_u32(abcd, e0, t);
        }
        e0 = e1;
        uint32x4_t nm = vsha1su1q_u32(vsha1su0q_u32(m0, m1, m2), m3);
        m0 = m1;
        m1 = m2;
        m2 = m3;
        m3 = nm;
    }

    abcd = vaddq_u32(abcd, abcd_saved);
    e0 += e0_saved;
    vst1q_u32(state, abcd);
    state[4] = e0;
}

static SOURCE_SHA_TARGET void sha1_compress_arm(uint32_t state[5], const uint8_t block[64]) {
    sha1_rounds_arm(state, block, NULL);
}

static SOURCE_SHA_TARGET bool sha1_dc_arm(uint32_t state[5], const uint8_t block[64]) {
    sha1_dc_trace trace;
    sha1_rounds_arm(state, block, &trace);
    return sha1_dc_check_block(state, &trace);
}
#elif SOURCE_HAS_X86_SHA
static void sha1_compress_x86(uint32_t state[5], const uint8_t block[64]) {
    const __m128i shuf = _mm_set_epi64x(0x0001020304050607LL, 0x08090a0b0c0d0e0fLL);
    __m128i abcd = _mm_loadu_si128((const __m128i *)state);
    __m128i e0 = _mm_set_epi32((int)state[4], 0, 0, 0);
    abcd = _mm_shuffle_epi32(abcd, 0x1b);
    __m128i abcd_save = abcd;
    __m128i e0_save = e0;

    __m128i m0 = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(block)), shuf);
    __m128i m1 = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(block + 16)), shuf);
    __m128i m2 = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(block + 32)), shuf);
    __m128i m3 = _mm_shuffle_epi8(_mm_loadu_si128((const __m128i *)(block + 48)), shuf);
    __m128i e1;

    e0 = _mm_add_epi32(e0, m0);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 0);

    e1 = _mm_sha1nexte_epu32(e1, m1);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 0);
    m0 = _mm_sha1msg1_epu32(m0, m1);

    e0 = _mm_sha1nexte_epu32(e0, m2);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 0);
    m1 = _mm_sha1msg1_epu32(m1, m2);
    m0 = _mm_xor_si128(m0, m2);

    e1 = _mm_sha1nexte_epu32(e1, m3);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 0);
    m2 = _mm_sha1msg1_epu32(m2, m3);
    m1 = _mm_xor_si128(m1, m3);
    m0 = _mm_sha1msg2_epu32(m0, m3);

    e0 = _mm_sha1nexte_epu32(e0, m0);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 0);
    m3 = _mm_sha1msg1_epu32(m3, m0);
    m2 = _mm_xor_si128(m2, m0);
    m1 = _mm_sha1msg2_epu32(m1, m0);

    e1 = _mm_sha1nexte_epu32(e1, m1);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 1);
    m0 = _mm_sha1msg1_epu32(m0, m1);
    m3 = _mm_xor_si128(m3, m1);
    m2 = _mm_sha1msg2_epu32(m2, m1);

    e0 = _mm_sha1nexte_epu32(e0, m2);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 1);
    m1 = _mm_sha1msg1_epu32(m1, m2);
    m0 = _mm_xor_si128(m0, m2);
    m3 = _mm_sha1msg2_epu32(m3, m2);

    e1 = _mm_sha1nexte_epu32(e1, m3);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 1);
    m2 = _mm_sha1msg1_epu32(m2, m3);
    m1 = _mm_xor_si128(m1, m3);
    m0 = _mm_sha1msg2_epu32(m0, m3);

    e0 = _mm_sha1nexte_epu32(e0, m0);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 1);
    m3 = _mm_sha1msg1_epu32(m3, m0);
    m2 = _mm_xor_si128(m2, m0);
    m1 = _mm_sha1msg2_epu32(m1, m0);

    e1 = _mm_sha1nexte_epu32(e1, m1);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 1);
    m0 = _mm_sha1msg1_epu32(m0, m1);
    m3 = _mm_xor_si128(m3, m1);
    m2 = _mm_sha1msg2_epu32(m2, m1);

    e0 = _mm_sha1nexte_epu32(e0, m2);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 2);
    m1 = _mm_sha1msg1_epu32(m1, m2);
    m0 = _mm_xor_si128(m0, m2);
    m3 = _mm_sha1msg2_epu32(m3, m2);

    e1 = _mm_sha1nexte_epu32(e1, m3);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 2);
    m2 = _mm_sha1msg1_epu32(m2, m3);
    m1 = _mm_xor_si128(m1, m3);
    m0 = _mm_sha1msg2_epu32(m0, m3);

    e0 = _mm_sha1nexte_epu32(e0, m0);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 2);
    m3 = _mm_sha1msg1_epu32(m3, m0);
    m2 = _mm_xor_si128(m2, m0);
    m1 = _mm_sha1msg2_epu32(m1, m0);

    e1 = _mm_sha1nexte_epu32(e1, m1);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 2);
    m0 = _mm_sha1msg1_epu32(m0, m1);
    m3 = _mm_xor_si128(m3, m1);
    m2 = _mm_sha1msg2_epu32(m2, m1);

    e0 = _mm_sha1nexte_epu32(e0, m2);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 2);
    m1 = _mm_sha1msg1_epu32(m1, m2);
    m0 = _mm_xor_si128(m0, m2);
    m3 = _mm_sha1msg2_epu32(m3, m2);

    e1 = _mm_sha1nexte_epu32(e1, m3);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 3);
    m2 = _mm_sha1msg1_epu32(m2, m3);
    m1 = _mm_xor_si128(m1, m3);
    m0 = _mm_sha1msg2_epu32(m0, m3);

    e0 = _mm_sha1nexte_epu32(e0, m0);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 3);
    m3 = _mm_sha1msg1_epu32(m3, m0);
    m2 = _mm_xor_si128(m2, m0);
    m1 = _mm_sha1msg2_epu32(m1, m0);

    e1 = _mm_sha1nexte_epu32(e1, m1);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 3);
    m3 = _mm_xor_si128(m3, m1);
    m2 = _mm_sha1msg2_epu32(m2, m1);

    e0 = _mm_sha1nexte_epu32(e0, m2);
    e1 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e0, 3);
    m3 = _mm_sha1msg2_epu32(m3, m2);

    e1 = _mm_sha1nexte_epu32(e1, m3);
    e0 = abcd;
    abcd = _mm_sha1rnds4_epu32(abcd, e1, 3);

    e0 = _mm_sha1nexte_epu32(e0, e0_save);
    abcd = _mm_add_epi32(abcd, abcd_save);
    abcd = _mm_shuffle_epi32(abcd, 0x1b);
    _mm_storeu_si128((__m128i *)state, abcd);
    state[4] = (uint32_t)_mm_cvtsi128_si32(_mm_srli_si128(e0, 12));
}
#endif

#if SOURCE_ARM_RUNTIME || (!SOURCE_HAS_ARM_CRYPTO && !SOURCE_HAS_X86_SHA)
static void sha1_compress_plain(uint32_t state[5], const uint8_t block[64]) {
    sha1_compress_scalar(state, block, NULL);
}
#endif

#if !SOURCE_HAS_ARM_CRYPTO || SOURCE_ARM_RUNTIME
static void sha256_compress_scalar(uint32_t state[8], const uint8_t block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = source_get_be32(block + (size_t)i * 4);
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    uint32_t e = state[4];
    uint32_t f = state[5];
    uint32_t g = state[6];
    uint32_t h = state[7];

    for (int i = 0; i < 64; i++) {
        uint32_t s1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + s1 + ch + sha256_k[i] + w[i];
        uint32_t s0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = s0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + t1;
        d = c;
        c = b;
        b = a;
        a = t1 + t2;
    }

    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
    state[4] += e;
    state[5] += f;
    state[6] += g;
    state[7] += h;
}

#endif

#if SOURCE_HAS_ARM_CRYPTO
static SOURCE_SHA_TARGET void sha256_compress_arm(uint32_t state[8], const uint8_t block[64]) {
    uint32x4_t s0 = vld1q_u32(state);
    uint32x4_t s1 = vld1q_u32(state + 4);
    uint32x4_t s0_save = s0;
    uint32x4_t s1_save = s1;

    uint32x4_t m0 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block)));
    uint32x4_t m1 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 16)));
    uint32x4_t m2 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 32)));
    uint32x4_t m3 = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(block + 48)));

#if defined(__clang__)
#pragma clang loop unroll_count(4)
#endif
    for (int i = 0; i < 64; i += 4) {
        uint32x4_t t = vaddq_u32(m0, vld1q_u32(sha256_k + i));
        uint32x4_t tmp = s0;
        s0 = vsha256hq_u32(s0, s1, t);
        s1 = vsha256h2q_u32(s1, tmp, t);
        uint32x4_t nm = vsha256su1q_u32(vsha256su0q_u32(m0, m1), m2, m3);
        m0 = m1;
        m1 = m2;
        m2 = m3;
        m3 = nm;
    }

    s0 = vaddq_u32(s0, s0_save);
    s1 = vaddq_u32(s1, s1_save);
    vst1q_u32(state, s0);
    vst1q_u32(state + 4, s1);
}
#endif

#if SOURCE_ARM_RUNTIME
typedef void (*compress_fn)(uint32_t *, const uint8_t *);

static compress_fn select_compressor(source_hash_alg alg) {
    unsigned long caps = getauxval(AT_HWCAP);
    if (alg == SOURCE_HASH_SHA256) {
        return (caps & HWCAP_SHA2) != 0 ? sha256_compress_arm : sha256_compress_scalar;
    }
    return (caps & HWCAP_SHA1) != 0 ? sha1_compress_arm : sha1_compress_plain;
}
#endif

static void hash_blocks(source_hash_ctx *ctx, const uint8_t *p, size_t count) {
#if SOURCE_ARM_RUNTIME
    compress_fn compress = select_compressor(ctx->alg);
#endif
    while (count != 0) {
        if (ctx->detect_collision) {
#if SOURCE_ARM_RUNTIME
            bool found = compress == sha1_compress_arm
                ? sha1_dc_arm(ctx->state, p)
                : sha1_dc_scalar(ctx->state, p);
#elif SOURCE_HAS_ARM_CRYPTO
            bool found = sha1_dc_arm(ctx->state, p);
#else
            bool found = sha1_dc_scalar(ctx->state, p);
#endif
            ctx->collision_found |= found;
        } else {
#if SOURCE_ARM_RUNTIME
            compress(ctx->state, p);
#elif SOURCE_HAS_ARM_CRYPTO
            if (ctx->alg == SOURCE_HASH_SHA256) {
                sha256_compress_arm(ctx->state, p);
            } else {
                sha1_compress_arm(ctx->state, p);
            }
#elif SOURCE_HAS_X86_SHA
            if (ctx->alg == SOURCE_HASH_SHA256) {
                sha256_compress_scalar(ctx->state, p);
            } else {
                sha1_compress_x86(ctx->state, p);
            }
#else
            if (ctx->alg == SOURCE_HASH_SHA256) {
                sha256_compress_scalar(ctx->state, p);
            } else {
                sha1_compress_plain(ctx->state, p);
            }
#endif
        }
        p += 64;
        count--;
    }
}

void source_hash_init(source_hash_ctx *ctx, source_hash_alg alg, bool detect_collision) {
    static const uint32_t k_iv[13] = {
        0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u, 0xc3d2e1f0u,
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u
    };
    memset(ctx, 0, sizeof(*ctx));
    ctx->alg = alg;
    ctx->detect_collision = detect_collision && alg == SOURCE_HASH_SHA1;
    if (ctx->detect_collision) {
        sha1_ensure_schedules();
    }
    bool s256 = alg == SOURCE_HASH_SHA256;
    memcpy(ctx->state, k_iv + (s256 ? 5 : 0), (s256 ? 8u : 5u) * sizeof(uint32_t));
}

void source_hash_update(source_hash_ctx *ctx, const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    ctx->total_len += (uint64_t)len;
    while (len > 0) {
        if (ctx->buf_len == 0 && len >= 64) {
            size_t blocks = len / 64;
            hash_blocks(ctx, p, blocks);
            p += blocks * 64;
            len -= blocks * 64;
            continue;
        }
        size_t take = 64 - ctx->buf_len;
        if (take > len) {
            take = len;
        }
        memcpy(ctx->buf + ctx->buf_len, p, take);
        ctx->buf_len += take;
        p += take;
        len -= take;
        if (ctx->buf_len == 64) {
            hash_blocks(ctx, ctx->buf, 1);
            ctx->buf_len = 0;
        }
    }
}

int source_hash_final(source_hash_ctx *ctx, source_oid *out) {
    uint64_t total_bits = ctx->total_len * 8u;
    size_t used = ctx->buf_len;
    ctx->buf[used++] = 0x80u;
    memset(ctx->buf + used, 0, 64 - used);
    if (used > 56) {
        hash_blocks(ctx, ctx->buf, 1);
        memset(ctx->buf, 0, 56);
    }
    source_put_be64(ctx->buf + 56, total_bits);
    hash_blocks(ctx, ctx->buf, 1);

    memset(out, 0, sizeof(*out));
    size_t words = ctx->alg == SOURCE_HASH_SHA256 ? 8 : 5;
    out->len = (uint8_t)(words * 4);
    for (size_t i = 0; i < words; i++) {
        source_put_be32(out->bytes + i * 4, ctx->state[i]);
    }
    return ctx->collision_found ? SOURCE_ERR_FORMAT : SOURCE_OK;
}

static __attribute__((noinline)) int hash_init_git_hdr(source_hash_ctx *ctx, source_hash_alg alg, const char *type, uint64_t size, bool detect_collision) {
    source_hash_init(ctx, alg, detect_collision);
    int hlen = snprintf((char *)ctx->buf, sizeof(ctx->buf), "%s %llu", type, (unsigned long long)size);
    if (hlen < 0 || (size_t)hlen >= sizeof(ctx->buf)) {
        return SOURCE_ERR_FORMAT;
    }
    ctx->buf_len = (size_t)hlen + 1;
    ctx->total_len = ctx->buf_len;
    if (ctx->buf_len == 64) {
        hash_blocks(ctx, ctx->buf, 1);
        ctx->buf_len = 0;
    }
    return SOURCE_OK;
}

int source_hash_git_object(source_hash_alg alg, const char *type, const void *data, size_t len, bool detect_collision, source_oid *out) {
    source_hash_ctx ctx;
    if (type != NULL) {
        int rc = hash_init_git_hdr(&ctx, alg, type, (uint64_t)len, detect_collision);
        if (rc != SOURCE_OK) {
            return rc;
        }
    } else {
        source_hash_init(&ctx, alg, false);
    }
    if (len > 0) {
        source_hash_update(&ctx, data, len);
    }
    return source_hash_final(&ctx, out);
}

const char *source_hash_name(source_hash_alg alg) {
    return alg == SOURCE_HASH_SHA256 ? "sha256" : "sha1";
}

int source_sha256_hex(const void *data, size_t len, char *out) {
    source_oid oid;
    int rc = source_hash_buffer(SOURCE_HASH_SHA256, data ? data : "", len, &oid);
    if (!rc)
        source_oid_to_hex(&oid, out);
    return rc;
}

int source_hash_buffer(source_hash_alg alg, const void *data, size_t len, source_oid *out) {
    return source_hash_git_object(alg, NULL, data, len, false, out);
}

int source_hash_file_as_blob(source_hash_alg alg, int fd, uint64_t size, bool detect_collision, source_oid *out) {
    source_hash_ctx ctx;
    int rc = hash_init_git_hdr(&ctx, alg, "blob", size, detect_collision);
    if (rc != SOURCE_OK) {
        return rc;
    }
    uint8_t buf[65536];
    uint64_t seen = 0;
    for (;;) {
        ssize_t r = read(fd, buf, sizeof(buf));
        if (r < 0) {
            if (errno == EINTR) {
                continue;
            }
            return SOURCE_ERR_IO;
        }
        if (r == 0) {
            break;
        }
        source_hash_update(&ctx, buf, (size_t)r);
        seen += (uint64_t)r;
    }
    if (seen != size) {
        return SOURCE_ERR_FORMAT;
    }
    return source_hash_final(&ctx, out);
}
