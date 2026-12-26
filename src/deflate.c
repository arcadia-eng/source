#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "deflate.h"
#include "util.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static unsigned reverse_code(unsigned code, unsigned width) {
    code = ((code & 0x5555) << 1) | ((code >> 1) & 0x5555);
    code = ((code & 0x3333) << 2) | ((code >> 2) & 0x3333);
    code = ((code & 0x0f0f) << 4) | ((code >> 4) & 0x0f0f);
    return (unsigned)__builtin_bswap16((uint16_t)code) >> (16 - width);
}

typedef struct {
    uint64_t bits;
    unsigned used;
} bit_writer;

static inline __attribute__((always_inline)) void emit(bit_writer *w, unsigned value, unsigned width) {
    w->bits |= (uint64_t)value << w->used;
    w->used += width;
}

static uint8_t *put_bits(bit_writer *w, uint8_t *out, unsigned code, unsigned width) {
    emit(w, reverse_code(code, width), width);
    while (w->used >= 8) {
        *out++ = (uint8_t)w->bits;
        w->bits >>= 8;
        w->used -= 8;
    }
    return out;
}

static size_t literal_block(uint8_t *dst, const uint8_t *data, size_t n, size_t best) {
    unsigned weight[514] = {0}, parent[514] = {0};
    for (size_t i = 0; i < n; i++) weight[data[i]]++;
    weight[256] = 1;
    weight[513] = UINT32_MAX;
    unsigned nodes = 257;
    for (;;) {
        unsigned a = 513, b = 513;
        for (unsigned i = 0; i < nodes; i++) {
            if (!weight[i] || weight[i] >= weight[b]) continue;
            if (weight[i] < weight[a]) {
                b = a;
                a = i;
            } else b = i;
        }
        if (b == 513) break;
        parent[a] = parent[b] = nodes;
        weight[nodes++] = weight[a] + weight[b];
        weight[a] = weight[b] = 0;
    }
    unsigned width[514] = {0}, codes[14] = {0};
    while (nodes--) {
        if (!parent[nodes]) continue;
        unsigned bits = width[nodes] = width[parent[nodes]] + 1;
        if (bits > 13) return best;
        if (nodes < 257) codes[bits]++;
    }
    unsigned next = 0;
    for (unsigned i = 1; i <= 13; i++) {
        unsigned count = codes[i];
        codes[i] = next;
        next = (next + count) << 1;
    }
    uint8_t tmp[2048], *out = tmp;
    bit_writer w = {.bits = 5 | (14 << 13), .used = 17};
    for (unsigned i = 0; i < 18; i++) out = put_bits(&w, out, i && i != 16 ? 1 : 0, 3);
    for (unsigned i = 0; i < 257;) {
        unsigned bits = width[i];
        if (bits) parent[i] = codes[bits]++;
        unsigned run = 1;
        if (!bits) while (run < 138 && !width[i + run]) run++;
        if (run >= 3) {
            bool large = run >= 11;
            out = put_bits(&w, out, large ? 15 : 14, 4);
            emit(&w, run - (large ? 11u : 3u), large ? 7 : 3);
            i += run;
        } else {
            out = put_bits(&w, out, bits, 4);
            i++;
        }
    }
    out = put_bits(&w, out, 0, 4);
    for (size_t i = 0; i <= n; i++) {
        unsigned symbol = i < n ? data[i] : 256;
        out = put_bits(&w, out, parent[symbol], width[symbol]);
    }
    if (w.used) *out++ = (uint8_t)w.bits;
    size_t size = (size_t)(out - tmp);
    if (size >= (best ? best : n + 5)) return best;
    memcpy(dst, tmp, size);
    return size;
}

static size_t fixed_block(uint8_t *dst, const uint8_t *data, size_t n, bool last) {
    uint16_t positions[4096] = {0};
    size_t written = 0;
    bit_writer w = {.bits = 2u | last, .used = 3};
    for (size_t i = 0; i < n;) {
        if (written > n || (i >= 1024 && written >= i)) return 0;
        size_t prev = i;
        if (n - i >= 4) {
            uint32_t word;
            memcpy(&word, data + i, 4);
            unsigned slot = (word * 2654435761u) >> 20;
            prev = positions[slot];
            positions[slot] = (uint16_t)i;
            if (i - prev > 32768 || memcmp(data + prev, data + i, 4)) prev = i;
        }
        if (prev == i) {
            unsigned byte = data[i++];
            unsigned width = byte < 144 ? 8 : 9;
            emit(&w, reverse_code(byte + (byte < 144 ? 48 : 256), width), width);
        } else {
            size_t end = n - i < 258 ? n - i : 258;
            unsigned len = 4;
            while (len < end && data[i + len] == data[prev + len]) len++;
            unsigned offset = len - 3;
            unsigned extra = offset < 8 || len == 258 ? 0 : 29u - (unsigned)__builtin_clz(offset);
            unsigned symbol = len == 258 ? 285 : 257 + (offset >> extra) + 4 * extra;
            unsigned width = symbol < 280 ? 7 : 8;
            unsigned code = symbol < 280 ? symbol - 256 : symbol - 88;
            emit(&w, reverse_code(code, width), width);
            emit(&w, offset & ((1u << extra) - 1), extra);
            unsigned distance = (unsigned)(i - prev - 1);
            extra = distance < 4 ? 0 : 30u - (unsigned)__builtin_clz(distance);
            emit(&w, reverse_code((distance >> extra) + 2 * extra, 5), 5);
            emit(&w, distance & ((1u << extra) - 1), extra);
            i += len;
        }
        while (w.used >= 8) {
            dst[written++] = (uint8_t)w.bits;
            w.bits >>= 8;
            w.used -= 8;
        }
    }
    if (written + (last ? 2u : 7u) >= n + 5) return 0;
    emit(&w, 0, 7);
    if (!last) emit(&w, 0, 3);
    for (unsigned i = 0; i < w.used; i += 8) dst[written++] = (uint8_t)(w.bits >> i);
    if (!last) {
        memcpy(dst + written, "\0\0\xff\xff", 4);
        written += 4;
    }
    return written;
}

bool source_deflate_block(source_buf *b, const uint8_t *data, size_t len, bool delta, uint32_t *adler) {
    size_t k = len > 65535 ? 65535 : len;
    if (source_buf_reserve(b, k + 5)) return false;
    uint8_t *dst = (uint8_t *)b->data + b->len;
    size_t size = fixed_block(dst, data, k, k == len);
    if (len >= 128 && len <= 1024 && delta)
        size = literal_block(dst, data, k, size);
    if (size) b->len += size;
    else {
        dst[0] = k == len;
        dst[1] = (uint8_t)k;
        dst[2] = (uint8_t)(k >> 8);
        dst[3] = (uint8_t)~k;
        dst[4] = (uint8_t)(~k >> 8);
        if (k) memcpy(dst + 5, data, k);
        b->len += k + 5;
    }
    uint32_t a = *adler & 65535;
    uint64_t sum = *adler >> 16;
    size_t i = 0;
    for (; i + 4 <= k; i += 4) {
        sum += 4 * a + 4u * data[0] + 3u * data[1] + 2u * data[2] + data[3];
        a += (uint32_t)data[0] + data[1] + data[2] + data[3];
        data += 4;
    }
    for (; i < k; i++) {
        a += *data++;
        sum += a;
    }
    a %= 65521;
    sum %= 65521;
    *adler = (uint32_t)sum << 16 | a;
    return true;
}

int source_zlib_store(const uint8_t *data, size_t len, source_buf *out) {
    uint32_t adler = 1;
    if (source_buf_append(out, "\x78\x01", 2)) return SOURCE_ERR_NOMEM;
    do {
        if (!source_deflate_block(out, data, len, false, &adler)) return SOURCE_ERR_NOMEM;
        size_t n = len > 65535 ? 65535 : len;
        data += n;
        len -= n;
    } while (len);
    uint8_t tail[4];
    source_put_be32(tail, adler);
    return source_buf_append(out, tail, sizeof(tail));
}

static bool stored(const char *path) {
    struct stat st;
    return !lstat(path, &st) && S_ISREG(st.st_mode) && st.st_size > 0;
}

bool source_write_loose(const char *dir, const source_oid *oid, const source_buf *raw, source_buf *z, bool *written) {
    char hex[SOURCE_OID_MAX_HEXSZ + 1], dest[SOURCE_PATH_MAX], tmp[SOURCE_PATH_MAX];
    source_oid_to_hex(oid, hex);
    int n = snprintf(dest, sizeof(dest), "%s/%.2s", dir, hex);
    if (n < 0 || (size_t)n + oid->len * 2 >= sizeof(dest)) return false;
    struct stat st;
    if ((mkdir(dest, 0777) && (errno != EEXIST || lstat(dest, &st) || !S_ISDIR(st.st_mode))) ||
        source_path_join(tmp, sizeof(tmp), dest, "tmp_src_XXXXXX")) return false;
    dest[n] = '/';
    strcpy(dest + n + 1, hex + 2);
    if (!written && stored(dest)) return true;
    source_buf_reset(z);
    if (source_zlib_store((const uint8_t *)raw->data, raw->len, z)) return false;
    int fd = mkstemp(tmp);
    if (fd < 0) return false;
    bool ok = !source_write_all(fd, z->data, z->len) && !fchmod(fd, 0444);
    if (close(fd)) ok = false;
    if (ok) {
        bool created = !link(tmp, dest);
        ok = created || (errno == EEXIST && stored(dest));
        if (written) *written = created;
    }
    unlink(tmp);
    return ok;
}

bool source_store_object(const char *dir, const source_oid *oid, const char *type, const void *data, size_t len) {
    source_buf raw = {0}, z = {0};
    bool ok = !source_buf_appendf(&raw, "%s %zu%c", type, len, 0) && !source_buf_append(&raw, data, len) &&
              source_write_loose(dir, oid, &raw, &z, NULL);
    source_buf_free(&z);
    source_buf_free(&raw);
    return ok;
}
