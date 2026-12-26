#include "inflate.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

#if defined(SOURCE_USE_SYS_ZLIB)
#include <limits.h>
#include <zlib.h>

static uInt zlib_chunk(size_t rem) {
    return rem > (size_t)UINT_MAX ? (uInt)UINT_MAX : (uInt)rem;
}

static int inflate_fixed(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap, bool prefix, size_t *out_len) {
    z_stream strm;
    memset(&strm, 0, sizeof(strm));
    if (inflateInit(&strm) != Z_OK) {
        return SOURCE_ERR_FORMAT;
    }
    size_t in_pos = 0;
    size_t out_pos = 0;
    strm.next_out = dst;
    for (;;) {
        if (strm.avail_in == 0 && in_pos < src_len) {
            uInt chunk = zlib_chunk(src_len - in_pos);
            strm.next_in = (Bytef *)(uintptr_t)(src + in_pos);
            strm.avail_in = chunk;
            in_pos += chunk;
        }
        if (strm.avail_out == 0 && out_pos < dst_cap) {
            uInt chunk = zlib_chunk(dst_cap - out_pos);
            strm.next_out = (Bytef *)(dst + out_pos);
            strm.avail_out = chunk;
            out_pos += chunk;
        }
        int zrc = inflate(&strm, Z_NO_FLUSH);
        size_t produced = out_pos - strm.avail_out;
        if (zrc == Z_STREAM_END || (prefix && (zrc == Z_OK || zrc == Z_BUF_ERROR) && produced >= dst_cap)) {
            inflateEnd(&strm);
            if (out_len != NULL) {
                *out_len = produced;
            }
            return SOURCE_OK;
        }
        if (zrc == Z_BUF_ERROR && strm.avail_in == 0 && in_pos < src_len) {
            continue;
        }
        if (zrc == Z_BUF_ERROR && strm.avail_out == 0 && out_pos < dst_cap) {
            continue;
        }
        if (zrc != Z_OK) {
            inflateEnd(&strm);
            return SOURCE_ERR_FORMAT;
        }
        if (strm.avail_out == 0 && out_pos == dst_cap) {
            inflateEnd(&strm);
            return SOURCE_ERR_FORMAT;
        }
    }
}

int source_zlib_inflate_into(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap) {
    size_t len;
    int rc = inflate_fixed(src, src_len, dst, dst_cap, false, &len);
    return rc == SOURCE_OK && len != dst_cap ? SOURCE_ERR_FORMAT : rc;
}

int source_zlib_inflate(
    const uint8_t *src,
    size_t src_len,
    uint8_t **out_buf,
    size_t *out_len,
    size_t expected_len,
    size_t *consumed_out
) {
    size_t cap = expected_len > 0 ? expected_len : 64;
    if (cap == SIZE_MAX) {
        return SOURCE_ERR_NOMEM;
    }
    uint8_t *buf = malloc(cap + 1);
    if (buf == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    z_stream strm;
    memset(&strm, 0, sizeof(strm));
    if (inflateInit(&strm) != Z_OK) {
        free(buf);
        return SOURCE_ERR_FORMAT;
    }
    size_t in_pos = 0;
    size_t total = 0;
    for (;;) {
        if (total == cap) {
            if (cap > (SIZE_MAX - 1) / 2) {
                inflateEnd(&strm);
                free(buf);
                return SOURCE_ERR_NOMEM;
            }
            size_t next_cap = cap * 2;
            uint8_t *nb = realloc(buf, next_cap + 1);
            if (nb == NULL) {
                inflateEnd(&strm);
                free(buf);
                return SOURCE_ERR_NOMEM;
            }
            buf = nb;
            cap = next_cap;
        }
        if (strm.avail_in == 0 && in_pos < src_len) {
            uInt chunk = zlib_chunk(src_len - in_pos);
            strm.next_in = (Bytef *)(uintptr_t)(src + in_pos);
            strm.avail_in = chunk;
            in_pos += chunk;
        }
        uInt out_chunk = zlib_chunk(cap - total);
        strm.next_out = buf + total;
        strm.avail_out = out_chunk;
        int zrc = inflate(&strm, Z_NO_FLUSH);
        total += (size_t)(out_chunk - strm.avail_out);
        if (zrc == Z_STREAM_END) {
            break;
        }
        if (zrc == Z_BUF_ERROR && strm.avail_in == 0 && in_pos < src_len) {
            continue;
        }
        if (zrc != Z_OK) {
            inflateEnd(&strm);
            free(buf);
            return SOURCE_ERR_FORMAT;
        }
    }
    size_t consumed = in_pos - strm.avail_in;
    inflateEnd(&strm);
    buf[total] = 0;
    *out_buf = buf;
    *out_len = total;
    if (consumed_out != NULL) {
        *consumed_out = consumed;
    }
    return SOURCE_OK;
}

int source_zlib_inflate_prefix(const uint8_t *src, size_t src_len, uint8_t *dst, size_t max_out, size_t *out_len) {
    if (out_len != NULL) {
        *out_len = 0;
    }
    if (src == NULL || src_len < 2 || (max_out > 0 && dst == NULL)) {
        return SOURCE_ERR_FORMAT;
    }
    uint8_t cmf = src[0];
    uint8_t flg = src[1];
    if ((cmf & 0x0fu) != 8u || (cmf >> 4) > 7u || ((((uint32_t)cmf << 8) | flg) % 31u) != 0u) {
        return SOURCE_ERR_FORMAT;
    }
    if ((flg & 0x20u) != 0u) {
        return SOURCE_ERR_UNSUPPORTED;
    }
    if (max_out == 0) {
        return SOURCE_OK;
    }
    return inflate_fixed(src, src_len, dst, max_out, true, out_len);
}

#else

#define INF_MAXBITS 15
#define INF_FASTBITS 9
#define INF_FASTMASK ((1u << INF_FASTBITS) - 1u)
#define INF_MAXLCODES 288
#define INF_MAXDCODES 30

typedef struct {
    uint16_t fast[1u << INF_FASTBITS];
    uint16_t limit[INF_MAXBITS + 1];
    uint16_t base[INF_MAXBITS + 1];
    uint16_t symbol[INF_MAXLCODES];
} inf_huff;

typedef struct {
    const uint8_t *src;
    size_t src_len;
    size_t pos;
    uint64_t bitbuf;
    unsigned bitcnt;
    uint8_t *dst;
    size_t dst_len;
    size_t dst_cap;
    bool owned_dst;
    bool stop_at_cap;
} inf_state;

static uint32_t adler32_compute(const uint8_t *data, size_t len) {
    uint32_t s1 = 1u;
    uint32_t s2 = 0u;
    while (len > 0) {
        size_t chunk = len > 5552 ? 5552 : len;
        len -= chunk;
        while (chunk >= 4) {
            s2 += 4 * (s1 + data[0]) + 3u * data[1] + 2u * data[2] + data[3];
            s1 += (uint32_t)data[0] + data[1] + data[2] + data[3];
            data += 4;
            chunk -= 4;
        }
        while (chunk-- > 0) {
            s1 += *data++;
            s2 += s1;
        }
        s1 %= 65521u;
        s2 %= 65521u;
    }
    return (s2 << 16) | s1;
}

static void inf_refill(inf_state *s) {
#if __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
    if (s->src_len - s->pos >= sizeof(uint64_t)) {
        uint64_t word;
        memcpy(&word, s->src + s->pos, sizeof word);
        s->bitbuf |= word << s->bitcnt;
        unsigned bytes = (64u - s->bitcnt) >> 3;
        s->pos += bytes;
        s->bitcnt += bytes * 8;
        return;
    }
#endif
    while (s->bitcnt <= 56 && s->pos < s->src_len) {
        s->bitbuf |= (uint64_t)s->src[s->pos++] << s->bitcnt;
        s->bitcnt += 8u;
    }
}

static inline __attribute__((always_inline)) int inf_bits(inf_state *s, unsigned n, uint32_t *out) {
    if (s->bitcnt < n) {
        inf_refill(s);
        if (s->bitcnt < n) {
            return SOURCE_ERR_FORMAT;
        }
    }
    *out = (uint32_t)(s->bitbuf & ((1ULL << n) - 1ULL));
    s->bitbuf >>= n;
    s->bitcnt -= n;
    return SOURCE_OK;
}

static uint16_t reverse16(uint16_t code) {
#if defined(__clang__)
    return __builtin_bitreverse16(code);
#else
    unsigned v = code;
    v = ((v & 0x5555u) << 1) | ((v >> 1) & 0x5555u);
    v = ((v & 0x3333u) << 2) | ((v >> 2) & 0x3333u);
    v = ((v & 0x0f0fu) << 4) | ((v >> 4) & 0x0f0fu);
    return __builtin_bswap16((uint16_t)v);
#endif
}

static int inf_build_huff(inf_huff *h, const uint8_t *lengths, int num_syms) {
    uint16_t count[INF_MAXBITS + 1] = {0};
    memset(h->fast, 0, sizeof h->fast);
    for (int i = 0; i < num_syms; i++) {
        if (lengths[i] > INF_MAXBITS) {
            return SOURCE_ERR_FORMAT;
        }
        count[lengths[i]]++;
    }
    uint16_t offs[INF_MAXBITS + 1];
    unsigned code = 0, idx = 0;
    for (unsigned len = 1; len <= INF_MAXBITS; len++) {
        offs[len] = (uint16_t)idx;
        h->base[len] = (uint16_t)(code - idx);
        code += count[len];
        if (code > (1u << len)) return SOURCE_ERR_FORMAT;
        h->limit[len] = (uint16_t)code;
        idx += count[len];
        code <<= 1;
    }
    for (int sym = 0; sym < num_syms; sym++) {
        if (lengths[sym] != 0) {
            h->symbol[offs[lengths[sym]]++] = (uint16_t)sym;
        }
    }
    code = 0;
    idx = 0;
    for (unsigned len = 1; len <= INF_FASTBITS; len++) {
        while (code < h->limit[len]) {
            uint16_t sym = h->symbol[idx++];
            unsigned rev = (unsigned)reverse16((uint16_t)code) >> (16u - len);
            uint16_t entry = (uint16_t)(((unsigned)sym << 4) | len);
            for (uint32_t k = rev; k < (1u << INF_FASTBITS); k += 1u << len) {
                h->fast[k] = entry;
            }
            code++;
        }
        code <<= 1;
    }
    return SOURCE_OK;
}

static inline __attribute__((always_inline)) unsigned inf_symbol(inf_state *s, const inf_huff *h) {
    if (s->bitcnt < INF_MAXBITS) inf_refill(s);
    unsigned entry = h->fast[s->bitbuf & INF_FASTMASK];
    unsigned len = entry & 15u;
    unsigned symbol = entry >> 4;
    if (!len) {
        unsigned bits = reverse16((uint16_t)s->bitbuf);
        len = INF_FASTBITS + 1;
        while ((bits >> (16u - len)) >= h->limit[len]) {
            if (++len > INF_MAXBITS) return UINT16_MAX;
        }
        symbol = h->symbol[(bits >> (16u - len)) - h->base[len]];
    }
    if (s->bitcnt < len) return UINT16_MAX;
    s->bitbuf >>= len;
    s->bitcnt -= len;
    return symbol;
}

static int inf_grow(inf_state *s, size_t add) {
    if (add > SIZE_MAX - s->dst_len - 1) return SOURCE_ERR_NOMEM;
    size_t need = s->dst_len + add;
    if (!s->owned_dst) {
        return SOURCE_ERR_FORMAT;
    }
    size_t new_cap = s->dst_cap == 0 ? 4096 : s->dst_cap;
    while (new_cap < need) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = need;
            break;
        }
        new_cap *= 2;
    }
    uint8_t *nb = realloc(s->dst, new_cap + 1);
    if (nb == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    s->dst = nb;
    s->dst_cap = new_cap;
    return SOURCE_OK;
}

static void inf_align_byte(inf_state *s) {
    s->pos -= s->bitcnt >> 3;
    s->bitbuf = 0;
    s->bitcnt = 0;
}

static int inf_block_stored(inf_state *s) {
    inf_align_byte(s);
    if (s->src_len - s->pos < 4) {
        return SOURCE_ERR_FORMAT;
    }
    uint16_t len = (uint16_t)((uint16_t)s->src[s->pos] | ((uint16_t)s->src[s->pos + 1] << 8));
    uint16_t nlen = (uint16_t)((uint16_t)s->src[s->pos + 2] | ((uint16_t)s->src[s->pos + 3] << 8));
    s->pos += 4;
    if (((uint32_t)len ^ (uint32_t)nlen) != 0xffffu) {
        return SOURCE_ERR_FORMAT;
    }
    size_t take = len;
    size_t avail = s->dst_cap - s->dst_len;
    if (s->stop_at_cap && take > avail) take = avail;
    if (take > s->src_len - s->pos) {
        return SOURCE_ERR_FORMAT;
    }
    if (take > avail) {
        int rc = inf_grow(s, take);
        if (rc != SOURCE_OK) {
            return rc;
        }
    }
    if (take > 0) {
        memcpy(s->dst + s->dst_len, s->src + s->pos, take);
        s->dst_len += take;
        s->pos += take;
    }
    return SOURCE_OK;
}

static int inf_block_huff(inf_state *s, const inf_huff *lit, const inf_huff *dist) {
    for (;;) {
        if (s->stop_at_cap && s->dst_len >= s->dst_cap) {
            return SOURCE_OK;
        }
        unsigned sym = inf_symbol(s, lit);
        int rc;
        if (sym < 256) {
            if (s->dst_len == s->dst_cap && (rc = inf_grow(s, 1))) return rc;
            s->dst[s->dst_len++] = (uint8_t)sym;
        } else if (sym == 256) {
            return SOURCE_OK;
        } else {
            unsigned lidx = sym - 257u;
            if (lidx >= 29u) {
                return SOURCE_ERR_FORMAT;
            }
            static const uint16_t lengths[] = {
                3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
            };
            static const uint16_t distances[] = {
                1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577
            };
            unsigned le = (lidx < 8u || lidx == 28u) ? 0u : ((lidx - 4u) >> 2);
            uint32_t extra;
            if (inf_bits(s, le, &extra)) return SOURCE_ERR_FORMAT;
            size_t match_len = lengths[lidx] + extra;
            unsigned dsym = inf_symbol(s, dist);
            if (dsym >= 30u) return SOURCE_ERR_FORMAT;
            unsigned de = dsym < 4u ? 0u : ((dsym - 2u) >> 1);
            if (inf_bits(s, de, &extra)) return SOURCE_ERR_FORMAT;
            size_t match_dist = distances[dsym] + extra;
            if (match_dist > s->dst_len) {
                return SOURCE_ERR_FORMAT;
            }
            size_t copy_len = match_len;
            size_t avail = s->dst_cap - s->dst_len;
            if (s->stop_at_cap && copy_len > avail) {
                copy_len = avail;
            } else if (copy_len > avail) {
                rc = inf_grow(s, copy_len);
                if (rc != SOURCE_OK) {
                    return rc;
                }
            }
            uint8_t *out = s->dst + s->dst_len;
            const uint8_t *ref = out - match_dist;
            if (match_dist == 1) {
                memset(out, *ref, copy_len);
            } else if (match_dist >= copy_len) {
                memcpy(out, ref, copy_len);
            } else {
                for (size_t i = 0; i < copy_len; i++) {
                    out[i] = ref[i];
                }
            }
            s->dst_len += copy_len;
        }
    }
}

static int inf_block_trees(inf_state *s, bool dynamic) {
    uint8_t lengths[INF_MAXLCODES + INF_MAXDCODES];
    int nlen = 288;
    int ndist = 30;
    if (!dynamic) {
        static const uint8_t k_fix[5][2] = {{144, 8}, {112, 9}, {24, 7}, {8, 8}, {30, 5}};
        uint8_t *lp = lengths;
        for (int i = 0; i < 5; i++) {
            memset(lp, k_fix[i][1], k_fix[i][0]);
            lp += k_fix[i][0];
        }
    } else {
        static const uint8_t order[19] = {
            16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
        };
        uint32_t hdr = 0;
        if (inf_bits(s, 14, &hdr) != SOURCE_OK) {
            return SOURCE_ERR_FORMAT;
        }
        nlen = (int)(hdr & 31u) + 257;
        ndist = (int)((hdr >> 5) & 31u) + 1;
        int ncode = (int)(hdr >> 10) + 4;
        if (nlen > INF_MAXLCODES || ndist > INF_MAXDCODES) {
            return SOURCE_ERR_FORMAT;
        }
        uint8_t code_lens[19];
        memset(code_lens, 0, sizeof(code_lens));
        for (int i = 0; i < ncode; i++) {
            uint32_t v = 0;
            if (inf_bits(s, 3, &v) != SOURCE_OK) {
                return SOURCE_ERR_FORMAT;
            }
            code_lens[order[i]] = (uint8_t)v;
        }
        inf_huff code_huff;
        if (inf_build_huff(&code_huff, code_lens, 19) != SOURCE_OK) {
            return SOURCE_ERR_FORMAT;
        }
        int total = nlen + ndist;
        int idx = 0;
        while (idx < total) {
            unsigned sym = inf_symbol(s, &code_huff);
            if (sym < 16) {
                lengths[idx++] = (uint8_t)sym;
            } else {
                if (sym > 18 || (sym == 16 && idx == 0)) {
                    return SOURCE_ERR_FORMAT;
                }
                uint8_t val = sym == 16 ? lengths[idx - 1] : 0;
                unsigned rbits = sym == 16 ? 2u : (sym == 17 ? 3u : 7u);
                uint32_t rep = 0;
                if (inf_bits(s, rbits, &rep) != SOURCE_OK) {
                    return SOURCE_ERR_FORMAT;
                }
                rep += sym == 18 ? 11u : 3u;
                if (idx + (int)rep > total) {
                    return SOURCE_ERR_FORMAT;
                }
                memset(lengths + idx, val, rep);
                idx += (int)rep;
            }
        }
        if (lengths[256] == 0) {
            return SOURCE_ERR_FORMAT;
        }
    }
    inf_huff lit;
    inf_huff dist;
    if (inf_build_huff(&lit, lengths, nlen) != SOURCE_OK ||
        inf_build_huff(&dist, lengths + nlen, ndist) != SOURCE_OK) {
        return SOURCE_ERR_FORMAT;
    }
    return inf_block_huff(s, &lit, &dist);
}

static int inf_run_zlib(inf_state *s, size_t *consumed_out) {
    if (s->src == NULL || s->src_len < (s->stop_at_cap ? 2u : 6u)) {
        return SOURCE_ERR_FORMAT;
    }
    uint8_t cmf = s->src[0];
    uint8_t flg = s->src[1];
    if ((cmf & 0x0fu) != 8u || (cmf >> 4) > 7u ||
        ((((uint32_t)cmf << 8) | flg) % 31u) != 0u) {
        return SOURCE_ERR_FORMAT;
    }
    if ((flg & 0x20u) != 0u) {
        return SOURCE_ERR_UNSUPPORTED;
    }
    if (s->stop_at_cap && s->dst_cap == 0) {
        return SOURCE_OK;
    }
    s->pos = 2;
    uint32_t bhdr = 0;
    do {
        if (inf_bits(s, 3, &bhdr) != SOURCE_OK || (bhdr >> 1) == 3u) {
            return SOURCE_ERR_FORMAT;
        }
        int rc = (bhdr >> 1) == 0u ? inf_block_stored(s) : inf_block_trees(s, (bhdr >> 1) == 2u);
        if (rc != SOURCE_OK) {
            return rc;
        }
        if (s->stop_at_cap && s->dst_len >= s->dst_cap) {
            return SOURCE_OK;
        }
    } while ((bhdr & 1u) == 0u);

    inf_align_byte(s);
    if (s->src_len - s->pos < 4 ||
        source_get_be32(s->src + s->pos) != adler32_compute(s->dst, s->dst_len)) {
        return SOURCE_ERR_FORMAT;
    }
    if (consumed_out != NULL) {
        *consumed_out = s->pos + 4;
    }
    return SOURCE_OK;
}

static int inf_run_entry(
    const uint8_t *src,
    size_t src_len,
    uint8_t **dst_io,
    size_t dst_cap,
    bool owned,
    bool stop_at_cap,
    size_t *out_len,
    size_t *consumed_out
) {
    inf_state s = {src, src_len, 0, 0, 0, *dst_io, 0, dst_cap, owned, stop_at_cap};
    int rc = inf_run_zlib(&s, consumed_out);
    if (rc != SOURCE_OK) {
        if (owned) {
            free(s.dst);
        }
        return rc;
    }
    if (owned) {
        s.dst[s.dst_len] = 0;
        *dst_io = s.dst;
    }
    if (out_len != NULL) {
        *out_len = s.dst_len;
    }
    return SOURCE_OK;
}

int source_zlib_inflate_into(const uint8_t *src, size_t src_len, uint8_t *dst, size_t dst_cap) {
    size_t len;
    int rc = inf_run_entry(src, src_len, &dst, dst_cap, false, false, &len, NULL);
    return rc == SOURCE_OK && len != dst_cap ? SOURCE_ERR_FORMAT : rc;
}

int source_zlib_inflate(
    const uint8_t *src,
    size_t src_len,
    uint8_t **out_buf,
    size_t *out_len,
    size_t expected_len,
    size_t *consumed_out
) {
    size_t cap = expected_len > 0 ? expected_len : 64;
    if (cap == SIZE_MAX) {
        return SOURCE_ERR_NOMEM;
    }
    uint8_t *buf = malloc(cap + 1);
    if (buf == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    int rc = inf_run_entry(src, src_len, &buf, cap, true, false, out_len, consumed_out);
    if (rc == SOURCE_OK) {
        *out_buf = buf;
    }
    return rc;
}

int source_zlib_inflate_prefix(const uint8_t *src, size_t src_len, uint8_t *dst, size_t max_out, size_t *out_len) {
    if (out_len != NULL) {
        *out_len = 0;
    }
    if (max_out > 0 && dst == NULL) {
        return SOURCE_ERR_FORMAT;
    }
    return inf_run_entry(src, src_len, &dst, max_out, false, true, out_len, NULL);
}

#endif
