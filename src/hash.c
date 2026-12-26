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
    for (int i = 16; i < 80; i++) {
        w[i] = rotl32(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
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

enum { SHA1_DC_MAX_WORDS = 93, SHA1_DC_WORDS = 352 };
static const uint8_t sha1_last_k[] = {52, 50, 58, 51};
static const uint16_t sha1_offsets[] = {0, 90, 174, 267, SHA1_DC_WORDS};
static uint32_t sha1_dm[SHA1_DC_WORDS];

static void sha1_init_schedules(void) {
    for (int group = 0; group < 4; group++) {
        uint32_t *dm = sha1_dm + sha1_offsets[group];
        int count = sha1_offsets[group + 1] - sha1_offsets[group];
        int k = sha1_last_k[group];
        uint32_t bit = group & 1 ? 4u : 1u;
        uint32_t dw[SHA1_DC_MAX_WORDS + 5] = {0};
        dw[k + 20] = bit;
        if (group >= 2) {
            dw[k + 6] = dw[k + 8] = rotr32(bit, 1);
        }
        for (int i = k + 21; i < count + 5; i++) {
            dw[i] = rotl32(dw[i - 3] ^ dw[i - 8] ^ dw[i - 14] ^ dw[i - 16], 1);
        }
        for (int i = k + 4; i >= 0; i--) {
            dw[i] = rotr32(dw[i + 16], 1) ^ dw[i + 13] ^ dw[i + 8] ^ dw[i + 2];
        }
        for (int i = 0; i < count; i++) {
            dm[i] = dw[i + 5] ^ rotl32(dw[i + 4], 5) ^ dw[i + 3] ^ rotr32(dw[i + 2] ^ dw[i + 1] ^ dw[i], 2);
        }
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
    SHA1_DC_K_BASE = 42,
    SHA1_DC_K_COUNT = 17,
    SHA1_DC_I_0 = 0,
    SHA1_DC_I_2 = SHA1_DC_K_COUNT,
    SHA1_DC_II_0 = 2 * SHA1_DC_K_COUNT,
    SHA1_DC_II_2 = 3 * SHA1_DC_K_COUNT
};

uint64_t source_sha1_dc_mask(const uint32_t w[80]);
const uint32_t *source_sha1_dc_schedule(int candidate, int *step);

static bool sha1_dc_ubc_pass(const uint32_t w[80], int candidate) {
    typedef struct {
        int8_t left, right, shift;
    } bit_equality;
    static const bit_equality equal[4][4] = {
        {{3, 0, 25}, {1, -2, 25}, {-1, -4, 25}, {-3, -6, 25}},
        {{0, -2, 0}, {0, -4, 0}, {0, -6, 0}, {0, 1, 5}},
        {{0, -1, 0}, {0, -2, 0}, {0, -4, 25}},
        {{2, 4, 0}, {4, 5, 5}, {-4, -3, 5}}
    };
    int group = candidate / SHA1_DC_K_COUNT;
    int k = SHA1_DC_K_BASE + candidate % SHA1_DC_K_COUNT;
    if (k < 43 || k > 56) {
        return true;
    }
    const uint32_t *p = w + k;
    uint32_t diff = 0;
    for (int i = 0; i < 4; i++) {
        bit_equality test = equal[group][i];
        diff |= p[test.left] ^ (p[test.right] << test.shift);
    }
    return !(diff & (1u << (group & 1 ? 6 : 29)));
}

uint64_t source_sha1_dc_mask(const uint32_t w[80]) {
    uint64_t x0 = 0, x1 = 0, x2 = 0;
    const uint64_t lanes = UINT64_C(0x100000001);
    for (int t = 76; t >= 57; t--) {
        uint32_t equal = ~(w[t] ^ (w[t + 1] >> 5));
        uint64_t pair = equal | ((uint64_t)equal << 30);
        x0 = (x0 << 1) | (pair & lanes);
        x1 = (x1 << 1) | (pair & (lanes << 1));
        x2 = (x2 << 1) | (pair & (lanes << 2));
    }
    uint64_t common = x0 | (x1 >> 4) | (x2 >> 8) | (x1 >> 9);
    uint64_t type_ii = common | (x0 >> 4) | (x1 >> 8);
    uint64_t mask = ((~common & 0x7ffu) << SHA1_DC_I_0)
        | (((~common >> 32) & 0x1f0u) << SHA1_DC_I_2)
        | ((~type_ii & 0x1fff8u) << SHA1_DC_II_0)
        | (((~type_ii >> 32) & 0x390u) << SHA1_DC_II_2);
    for (uint64_t bits = mask; bits; bits &= bits - 1) {
        if (!sha1_dc_ubc_pass(w, __builtin_ctzll(bits))) {
            mask ^= bits & -bits;
        }
    }
    return mask;
}

static const uint32_t *sha1_dc_schedule(int candidate, int *step) {
    int k = SHA1_DC_K_BASE + candidate % SHA1_DC_K_COUNT;
    *step = k + (candidate < SHA1_DC_II_0 ? 10 : 12);
    int group = candidate / SHA1_DC_K_COUNT;
    return sha1_dm + sha1_offsets[group] + (sha1_last_k[group] - k);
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
            if (found) {
                ctx->collision_found = true;
            }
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
