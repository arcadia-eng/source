#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "../src/source.h"
#include "../src/hash.h"
#include "../src/inflate.h"
#include "../src/index.h"
#include "../src/odb.h"
#include "../src/tree.h"
#include "../src/util.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void check_hex(const source_oid *oid, const char *expected, const char *label) {
    char hex[SOURCE_OID_MAX_HEXSZ + 1];
    source_oid_to_hex(oid, hex);
    if (strcmp(hex, expected) != 0) {
        fprintf(stderr, "FAIL %s: got %s want %s\n", label, hex, expected);
        exit(1);
    }
}

static void test_hashes(void) {
    source_oid oid;

    assert(source_hash_git_object(SOURCE_HASH_SHA1, "blob", "", 0, true, &oid) == SOURCE_OK);
    check_hex(&oid, "e69de29bb2d1d6434b8b29ae775ad8c2e48c5391", "git_empty_blob_sha1");

    assert(source_hash_git_object(SOURCE_HASH_SHA1, "blob", "hello\n", 6, true, &oid) == SOURCE_OK);
    check_hex(&oid, "ce013625030ba8dba906f756967f9e9ca394464a", "git_hello_blob_sha1");

    assert(source_hash_git_object(SOURCE_HASH_SHA256, "blob", "", 0, false, &oid) == SOURCE_OK);
    check_hex(&oid, "473a0f4c3be8a93681a267e3b1e9a7dcda1185436fe141f7749120a303721813", "git_empty_blob_sha256");
}

static void test_inflate(void) {
    uint8_t *out = NULL;
    size_t len = 0;
    uint8_t z_stored[] = {
        0x78, 0x01, 0x01, 0x04, 0x00, 0xfb, 0xff, 't', 'e', 's', 't', 0x04, 0x5d, 0x01, 0xc1
    };
    assert(source_zlib_inflate(z_stored, sizeof(z_stored), &out, &len, 4, NULL) == SOURCE_OK);
    free(out);

    z_stored[0] = 0x88;
    z_stored[1] = 0x1c;
    assert(source_zlib_inflate(z_stored, sizeof(z_stored), &out, &len, 4, NULL) == SOURCE_ERR_FORMAT);
    uint8_t fixed[4];
    assert(source_zlib_inflate_into(z_stored, sizeof(z_stored), fixed, sizeof(fixed)) == SOURCE_ERR_FORMAT);
    assert(source_zlib_inflate_prefix(z_stored, sizeof(z_stored), fixed, 1, &len) == SOURCE_ERR_FORMAT);
    z_stored[0] = 0x78;
    z_stored[1] = 0x01;
    z_stored[sizeof(z_stored) - 1] = 0;
    assert(source_zlib_inflate(z_stored, sizeof(z_stored), &out, &len, 4, NULL) != SOURCE_OK);
}

static void test_path_safety(void) {
    assert(!source_path_is_safe("/etc/passwd", 11));
    assert(!source_path_is_safe("../secret", 9));
    assert(!source_path_is_safe(".git/config", 11));
    assert(!source_path_is_safe("sub/.GIT/hooks", 14));
}

static void test_symlink_containment(void) {
    char tmpl[] = "/tmp/source-unit-sym-XXXXXX";
    char *dir = mkdtemp(tmpl);
    assert(dir != NULL);
    char root_real[SOURCE_PATH_MAX];
    assert(source_path_realpath(dir, root_real, sizeof(root_real)) == SOURCE_OK);

    char sub[SOURCE_PATH_MAX];
    char target_f[SOURCE_PATH_MAX];
    char good_link[SOURCE_PATH_MAX];
    char bad_abs[SOURCE_PATH_MAX];
    char bad_rel[SOURCE_PATH_MAX];
    char bad_dangle[SOURCE_PATH_MAX];
    assert(source_path_join(sub, sizeof(sub), root_real, "a/b") == SOURCE_OK);
    assert(source_mkdir_p(sub, 0755) == SOURCE_OK);
    assert(source_path_join(target_f, sizeof(target_f), root_real, "a/ok.txt") == SOURCE_OK);
    assert(source_write_file_atomic(target_f, "ok\n", 3, 0644) == SOURCE_OK);
    assert(source_path_join(good_link, sizeof(good_link), root_real, "a/b/good") == SOURCE_OK);
    assert(symlink("../ok.txt", good_link) == 0);
    assert(source_symlink_within_root(root_real, "a/b/good", "../ok.txt"));

    assert(source_path_join(bad_abs, sizeof(bad_abs), root_real, "a/b/abs") == SOURCE_OK);
    assert(symlink("/etc/passwd", bad_abs) == 0);
    assert(!source_symlink_within_root(root_real, "a/b/abs", "/etc/passwd"));

    assert(source_path_join(bad_rel, sizeof(bad_rel), root_real, "a/b/rel") == SOURCE_OK);
    assert(symlink("../../../../etc/passwd", bad_rel) == 0);
    assert(!source_symlink_within_root(root_real, "a/b/rel", "../../../../etc/passwd"));

    assert(source_path_join(bad_dangle, sizeof(bad_dangle), root_real, "a/b/dangle") == SOURCE_OK);
    assert(symlink("../../../definitely-outside-missing", bad_dangle) == 0);
    assert(!source_symlink_within_root(root_real, "a/b/dangle", "../../../definitely-outside-missing"));

    (void)source_rm_rf(dir);
}

static void check_sha1_dc(const void *data, size_t len) {
    source_hash_ctx ctx;
    source_oid oid;
    source_hash_init(&ctx, SOURCE_HASH_SHA1, true);
    source_hash_update(&ctx, data, len);
    assert(source_hash_final(&ctx, &oid) == SOURCE_ERR_FORMAT);
}

static void test_sha1_dc_collision(void) {
    static const uint8_t shattered1[320] = {
        0x25, 0x50, 0x44, 0x46, 0x2d, 0x31, 0x2e, 0x33, 0x0a, 0x25, 0xe2, 0xe3, 0xcf, 0xd3, 0x0a, 0x0a,
        0x0a, 0x31, 0x20, 0x30, 0x20, 0x6f, 0x62, 0x6a, 0x0a, 0x3c, 0x3c, 0x2f, 0x57, 0x69, 0x64, 0x74,
        0x68, 0x20, 0x32, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x48, 0x65, 0x69, 0x67, 0x68, 0x74, 0x20, 0x33,
        0x20, 0x30, 0x20, 0x52, 0x2f, 0x54, 0x79, 0x70, 0x65, 0x20, 0x34, 0x20, 0x30, 0x20, 0x52, 0x2f,
        0x53, 0x75, 0x62, 0x74, 0x79, 0x70, 0x65, 0x20, 0x35, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x46, 0x69,
        0x6c, 0x74, 0x65, 0x72, 0x20, 0x36, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x43, 0x6f, 0x6c, 0x6f, 0x72,
        0x53, 0x70, 0x61, 0x63, 0x65, 0x20, 0x37, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x4c, 0x65, 0x6e, 0x67,
        0x74, 0x68, 0x20, 0x38, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x42, 0x69, 0x74, 0x73, 0x50, 0x65, 0x72,
        0x43, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x20, 0x38, 0x3e, 0x3e, 0x0a, 0x73, 0x74,
        0x72, 0x65, 0x61, 0x6d, 0x0a, 0xff, 0xd8, 0xff, 0xfe, 0x00, 0x24, 0x53, 0x48, 0x41, 0x2d, 0x31,
        0x20, 0x69, 0x73, 0x20, 0x64, 0x65, 0x61, 0x64, 0x21, 0x21, 0x21, 0x21, 0x21, 0x85, 0x2f, 0xec,
        0x09, 0x23, 0x39, 0x75, 0x9c, 0x39, 0xb1, 0xa1, 0xc6, 0x3c, 0x4c, 0x97, 0xe1, 0xff, 0xfe, 0x01,
        0x73, 0x46, 0xdc, 0x91, 0x66, 0xb6, 0x7e, 0x11, 0x8f, 0x02, 0x9a, 0xb6, 0x21, 0xb2, 0x56, 0x0f,
        0xf9, 0xca, 0x67, 0xcc, 0xa8, 0xc7, 0xf8, 0x5b, 0xa8, 0x4c, 0x79, 0x03, 0x0c, 0x2b, 0x3d, 0xe2,
        0x18, 0xf8, 0x6d, 0xb3, 0xa9, 0x09, 0x01, 0xd5, 0xdf, 0x45, 0xc1, 0x4f, 0x26, 0xfe, 0xdf, 0xb3,
        0xdc, 0x38, 0xe9, 0x6a, 0xc2, 0x2f, 0xe7, 0xbd, 0x72, 0x8f, 0x0e, 0x45, 0xbc, 0xe0, 0x46, 0xd2,
        0x3c, 0x57, 0x0f, 0xeb, 0x14, 0x13, 0x98, 0xbb, 0x55, 0x2e, 0xf5, 0xa0, 0xa8, 0x2b, 0xe3, 0x31,
        0xfe, 0xa4, 0x80, 0x37, 0xb8, 0xb5, 0xd7, 0x1f, 0x0e, 0x33, 0x2e, 0xdf, 0x93, 0xac, 0x35, 0x00,
        0xeb, 0x4d, 0xdc, 0x0d, 0xec, 0xc1, 0xa8, 0x64, 0x79, 0x0c, 0x78, 0x2c, 0x76, 0x21, 0x56, 0x60,
        0xdd, 0x30, 0x97, 0x91, 0xd0, 0x6b, 0xd0, 0xaf, 0x3f, 0x98, 0xcd, 0xa4, 0xbc, 0x46, 0x29, 0xb1
    };
    static const uint8_t shattered2[320] = {
        0x25, 0x50, 0x44, 0x46, 0x2d, 0x31, 0x2e, 0x33, 0x0a, 0x25, 0xe2, 0xe3, 0xcf, 0xd3, 0x0a, 0x0a,
        0x0a, 0x31, 0x20, 0x30, 0x20, 0x6f, 0x62, 0x6a, 0x0a, 0x3c, 0x3c, 0x2f, 0x57, 0x69, 0x64, 0x74,
        0x68, 0x20, 0x32, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x48, 0x65, 0x69, 0x67, 0x68, 0x74, 0x20, 0x33,
        0x20, 0x30, 0x20, 0x52, 0x2f, 0x54, 0x79, 0x70, 0x65, 0x20, 0x34, 0x20, 0x30, 0x20, 0x52, 0x2f,
        0x53, 0x75, 0x62, 0x74, 0x79, 0x70, 0x65, 0x20, 0x35, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x46, 0x69,
        0x6c, 0x74, 0x65, 0x72, 0x20, 0x36, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x43, 0x6f, 0x6c, 0x6f, 0x72,
        0x53, 0x70, 0x61, 0x63, 0x65, 0x20, 0x37, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x4c, 0x65, 0x6e, 0x67,
        0x74, 0x68, 0x20, 0x38, 0x20, 0x30, 0x20, 0x52, 0x2f, 0x42, 0x69, 0x74, 0x73, 0x50, 0x65, 0x72,
        0x43, 0x6f, 0x6d, 0x70, 0x6f, 0x6e, 0x65, 0x6e, 0x74, 0x20, 0x38, 0x3e, 0x3e, 0x0a, 0x73, 0x74,
        0x72, 0x65, 0x61, 0x6d, 0x0a, 0xff, 0xd8, 0xff, 0xfe, 0x00, 0x24, 0x53, 0x48, 0x41, 0x2d, 0x31,
        0x20, 0x69, 0x73, 0x20, 0x64, 0x65, 0x61, 0x64, 0x21, 0x21, 0x21, 0x21, 0x21, 0x85, 0x2f, 0xec,
        0x09, 0x23, 0x39, 0x75, 0x9c, 0x39, 0xb1, 0xa1, 0xc6, 0x3c, 0x4c, 0x97, 0xe1, 0xff, 0xfe, 0x01,
        0x7f, 0x46, 0xdc, 0x93, 0xa6, 0xb6, 0x7e, 0x01, 0x3b, 0x02, 0x9a, 0xaa, 0x1d, 0xb2, 0x56, 0x0b,
        0x45, 0xca, 0x67, 0xd6, 0x88, 0xc7, 0xf8, 0x4b, 0x8c, 0x4c, 0x79, 0x1f, 0xe0, 0x2b, 0x3d, 0xf6,
        0x14, 0xf8, 0x6d, 0xb1, 0x69, 0x09, 0x01, 0xc5, 0x6b, 0x45, 0xc1, 0x53, 0x0a, 0xfe, 0xdf, 0xb7,
        0x60, 0x38, 0xe9, 0x72, 0x72, 0x2f, 0xe7, 0xad, 0x72, 0x8f, 0x0e, 0x49, 0x04, 0xe0, 0x46, 0xc2,
        0x30, 0x57, 0x0f, 0xe9, 0xd4, 0x13, 0x98, 0xab, 0xe1, 0x2e, 0xf5, 0xbc, 0x94, 0x2b, 0xe3, 0x35,
        0x42, 0xa4, 0x80, 0x2d, 0x98, 0xb5, 0xd7, 0x0f, 0x2a, 0x33, 0x2e, 0xc3, 0x7f, 0xac, 0x35, 0x14,
        0xe7, 0x4d, 0xdc, 0x0f, 0x2c, 0xc1, 0xa8, 0x74, 0xcd, 0x0c, 0x78, 0x30, 0x5a, 0x21, 0x56, 0x64,
        0x61, 0x30, 0x97, 0x89, 0x60, 0x6b, 0xd0, 0xbf, 0x3f, 0x98, 0xcd, 0xa8, 0x04, 0x46, 0x29, 0xa1
    };

    check_sha1_dc(shattered1, sizeof(shattered1));
    check_sha1_dc(shattered2, sizeof(shattered2));
}

static void reject_index(const char *dir, const char *path, const uint8_t *idx, size_t len) {
    source_odb odb;
    assert(source_write_file_atomic(path, idx, len, 0644) == SOURCE_OK);
    assert(source_odb_open(&odb, dir, SOURCE_HASH_SHA1) == SOURCE_ERR_UNSUPPORTED);
    assert(source_odb_prepare(&odb, dir, SOURCE_HASH_SHA1) == SOURCE_OK);
    assert(source_odb_index(&odb) == SOURCE_ERR_UNSUPPORTED);
    source_odb_close(&odb);
}

static void test_midx(const char *dir) {
    enum { names = 12 + 6 * 12, fanout = names + 12, oids = fanout + 1024, offsets = oids + 20, end = offsets + 8 };
    uint8_t map[end + 20] = {'M', 'I', 'D', 'X', 1, 1, 5, 0, 0, 0, 0, 1};
    static const struct { char id[5]; size_t start; } chunks[] = {
        {"TEST", names}, {"PNAM", names}, {"OIDF", fanout}, {"OIDL", oids}, {"OOFF", offsets}, {"", end}
    };
    for (size_t i = 0; i < sizeof(chunks) / sizeof(*chunks); i++) {
        memcpy(map + 12 + i * 12, chunks[i].id, 4);
        source_put_be64(map + 16 + i * 12, chunks[i].start);
    }
    memcpy(map + names, "test.idx", 9);
    for (size_t i = fanout; i < oids; i += 4) source_put_be32(map + i, 1);
    map[oids + 19] = 1;
    char path[SOURCE_PATH_MAX];
    assert(source_path_join(path, sizeof(path), dir, "objects/pack/multi-pack-index") == SOURCE_OK);
    for (int duplicate = 0; duplicate < 2; duplicate++) {
        source_odb odb;
        source_put_be32(map + offsets + 4, duplicate ? 12 : 21);
        assert(source_write_file_atomic(path, map, sizeof(map), 0644) == SOURCE_OK);
        assert(source_odb_prepare(&odb, dir, SOURCE_HASH_SHA1) == SOURCE_OK);
        assert(source_odb_index(&odb) == SOURCE_OK);
        assert((odb.midx == NULL) == duplicate);
        source_oid oid = {.len = 20, .bytes = {[19] = 1}};
        uint64_t size;
        assert(source_odb_blob_size(&odb, &oid, &size) == SOURCE_OK && size == 1);
        source_odb_close(&odb);
        memcpy(map + 12, "PNAM", 4);
    }
}

static void test_odb_corruption(void) {
    char dir[] = "source-unit-odb-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char path[SOURCE_PATH_MAX];
    source_odb odb;
    source_oid oid = {.len = 20};
    uint64_t size;
    assert(source_path_join(path, sizeof(path), dir, "objects/pack") == SOURCE_OK);
    assert(source_mkdir_p(path, 0755) == SOURCE_OK);
    static const uint8_t insert[] = {0x78, 0x9c, 0x63, 0x60, 0x64, 0xac, 0, 0, 0, 0x81, 0, 0x7b};
    static const uint8_t overflow[] = {0x78, 0x9c, 0x63, 0xf8, 0x0f, 3, 0x8c, 0, 0x35, 0xd6, 8, 0xf9};
    enum { count = 5, oids = 8 + 256 * 4, offsets = oids + count * 24, trailer = offsets + count * 4 };
    enum { idx_len = trailer + 40 };
    uint8_t idx[idx_len + (count + 1) * 8] = {0xff, 0x74, 0x4f, 0x63, 0, 0, 0, 2};
    for (size_t i = 8; i < oids; i += 4) {
        source_put_be32(idx + i, count);
    }
    uint8_t pack[21 + 4 * (2 + sizeof(insert)) + 20] = {
        'P', 'A', 'C', 'K', 0, 0, 0, 2, 0, 0, 0, count, 0x30, 0x78, 0x9c, 3, 0, 0, 0, 0, 1
    };
    source_put_be32(idx + offsets, 0x80000000u);
    source_put_be64(idx + trailer, 12);
    static const uint8_t declared[] = {0, 4, 3, 5, 11};
    size_t pos = 21;
    for (uint8_t i = 1; i < count; i++) {
        idx[oids + i * 20 + 19] = i;
        source_put_be32(idx + offsets + i * 4, (uint32_t)pos);
        pack[pos] = (uint8_t)(0x60 + declared[i]);
        pack[pos + 1] = (uint8_t)(pos - 12);
        memcpy(pack + pos + 2, i == 4 ? overflow : insert, sizeof(insert));
        pos += 2 + sizeof(insert);
    }
    assert(source_path_join(path, sizeof(path), dir, "objects/pack/test.pack") == SOURCE_OK);
    assert(source_write_file_atomic(path, pack, sizeof(pack), 0644) == SOURCE_OK);
    assert(source_path_join(path, sizeof(path), dir, "objects/pack/test.idx") == SOURCE_OK);
    assert(source_write_file_atomic(path, idx, idx_len + 8, 0644) == SOURCE_OK);
    assert(source_odb_open(&odb, dir, SOURCE_HASH_SHA1) == SOURCE_OK);
    source_obj_type type;
    uint8_t *data;
    size_t len;
    oid.bytes[19] = 1;
    assert(source_odb_read(&odb, &oid, &type, &data, &len) == SOURCE_OK);
    assert(type == SOURCE_OBJ_BLOB && len == 1 && data[0] == 'x');
    free(data);
    for (oid.bytes[19] = 2; oid.bytes[19] < count; oid.bytes[19]++) {
        assert(source_odb_read(&odb, &oid, &type, &data, &len) == SOURCE_ERR_FORMAT);
    }
    oid.bytes[19] = 4;
    assert(source_odb_blob_size(&odb, &oid, &size) == SOURCE_ERR_FORMAT);
    source_odb_close(&odb);

    test_midx(dir);
    reject_index(dir, path, idx, idx_len);
    source_put_be32(idx + offsets, 0x80000001u);
    reject_index(dir, path, idx, idx_len + 8);
    source_put_be32(idx + offsets, 12);
    source_put_be64(idx + trailer, 0);
    idx[trailer] = 1;
    assert(source_write_file_atomic(path, idx, idx_len, 0644) == SOURCE_OK);
    assert(source_odb_open(&odb, dir, SOURCE_HASH_SHA1) == SOURCE_ERR_UNSUPPORTED);
    idx[trailer] = 0;
    reject_index(dir, path, idx, idx_len - 1);
    reject_index(dir, path, idx, idx_len + 1);
    reject_index(dir, path, idx, sizeof(idx));
    source_put_be32(idx + 12, 0);
    reject_index(dir, path, idx, idx_len);
    (void)source_rm_rf(dir);
}

static void write_raw_loose(const source_odb *odb, const uint8_t *raw, size_t raw_len, source_oid *oid_out) {
    assert(raw_len <= 65535);
    assert(source_hash_buffer(odb->hash_alg, raw, raw_len, oid_out) == SOURCE_OK);
    uint32_t s1 = 1;
    uint32_t s2 = 0;
    for (size_t i = 0; i < raw_len; i++) {
        s1 = (s1 + raw[i]) % 65521u;
        s2 = (s2 + s1) % 65521u;
    }
    size_t zlen = 2 + 5 + raw_len + 4;
    uint8_t *zbuf = malloc(zlen);
    assert(zbuf != NULL);
    zbuf[0] = 0x78;
    zbuf[1] = 0x01;
    zbuf[2] = 0x01;
    zbuf[3] = (uint8_t)(raw_len & 0xffu);
    zbuf[4] = (uint8_t)((raw_len >> 8) & 0xffu);
    zbuf[5] = (uint8_t)(~zbuf[3]);
    zbuf[6] = (uint8_t)(~zbuf[4]);
    memcpy(zbuf + 7, raw, raw_len);
    source_put_be32(zbuf + 7 + raw_len, (s2 << 16) | s1);
    char hex[SOURCE_OID_MAX_HEXSZ + 1];
    source_oid_to_hex(oid_out, hex);
    char sub[3] = {hex[0], hex[1]};
    char dirp[SOURCE_PATH_MAX];
    assert(source_path_join(dirp, sizeof(dirp), odb->objects_dir, sub) == SOURCE_OK);
    assert(source_mkdir_p(dirp, 0755) == SOURCE_OK);
    char objp[SOURCE_PATH_MAX];
    assert(source_path_join(objp, sizeof(objp), dirp, hex + 2) == SOURCE_OK);
    assert(source_write_file_atomic(objp, zbuf, zlen, 0644) == SOURCE_OK);
    free(zbuf);
}

static void write_loose(const source_odb *odb, const char *type, const void *payload, size_t len, source_oid *oid_out) {
    char hdr[64];
    int hlen = snprintf(hdr, sizeof(hdr), "%s %zu", type, len);
    assert(hlen > 0 && (size_t)hlen < sizeof(hdr));
    size_t raw_len = (size_t)hlen + 1 + len;
    uint8_t *raw = malloc(raw_len);
    assert(raw != NULL);
    memcpy(raw, hdr, (size_t)hlen + 1);
    if (len > 0) {
        memcpy(raw + hlen + 1, payload, len);
    }
    write_raw_loose(odb, raw, raw_len, oid_out);
    free(raw);
}

static void check_loose(source_odb *odb, const char *name, source_obj_type expected, const char *body, char *hex) {
    source_oid oid;
    write_loose(odb, name, body, strlen(body), &oid);
    source_oid_to_hex(&oid, hex);
    source_obj_type type;
    assert(source_odb_read_header(odb, &oid, &type) == SOURCE_OK && type == expected);
    type = SOURCE_OBJ_NONE;
    uint8_t *data;
    size_t len;
    assert(source_odb_read(odb, &oid, &type, &data, &len) == SOURCE_OK && type == expected);
    assert(len == strlen(body) && !memcmp(data, body, len));
    free(data);
}

static void test_loose_objects(source_hash_alg alg) {
    char dir[] = "source-unit-loose-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    source_odb odb;
    assert(source_odb_open(&odb, dir, alg) == SOURCE_OK);
    char hex[SOURCE_OID_MAX_HEXSZ + 1], body[256];
    check_loose(&odb, "blob", SOURCE_OBJ_BLOB, "data", hex);
    check_loose(&odb, "tree", SOURCE_OBJ_TREE, "", hex);
    snprintf(body, sizeof(body), "tree %s\nauthor A <a@b> 1 +0000\ncommitter A <a@b> 1 +0000\n\nbase\n", hex);
    check_loose(&odb, "commit", SOURCE_OBJ_COMMIT, body, hex);
    snprintf(body, sizeof(body), "object %s\ntype commit\ntag v1\ntagger A <a@b> 1 +0000\n\nrelease\n", hex);
    check_loose(&odb, "tag", SOURCE_OBJ_TAG, body, hex);
    source_oid oid;
    uint64_t size;
    write_loose(&odb, "blob", NULL, 0, &oid);
    assert(source_odb_blob_size(&odb, &oid, &size) == SOURCE_OK && size == 0);
    static const uint8_t invalid[][10] = {"blob 1234", "blob 01\0x", "blobs 1\0x"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); i++) {
        source_obj_type type;
        uint8_t *data;
        size_t len;
        write_raw_loose(&odb, invalid[i], sizeof(invalid[i]) - 1, &oid);
        assert(source_odb_read_header(&odb, &oid, &type) == SOURCE_ERR_FORMAT);
        assert(source_odb_blob_size(&odb, &oid, &size) == SOURCE_ERR_FORMAT);
        assert(source_odb_read(&odb, &oid, &type, &data, &len) == SOURCE_ERR_FORMAT);
    }
    source_odb_close(&odb);
    (void)source_rm_rf(dir);
}

static void test_index_hardening(void) {
    char dir[] = "source-unit-idx-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    char idx_path[SOURCE_PATH_MAX];
    assert(source_path_join(idx_path, sizeof(idx_path), dir, "index") == SOURCE_OK);

    uint8_t huge_cnt[32] = {'D', 'I', 'R', 'C', 0, 0, 0, 2, 0xff, 0xff, 0xff, 0xff};
    assert(source_write_file_atomic(idx_path, huge_cnt, sizeof(huge_cnt), 0644) == SOURCE_OK);
    source_index idx;
    assert(source_index_read(idx_path, SOURCE_HASH_SHA1, &idx) == SOURCE_ERR_FORMAT);

    uint8_t v4_ovf[12 + 62 + 10 + 2 + 20] = {'D', 'I', 'R', 'C', 0, 0, 0, 4, 0, 0, 0, 1};
    static const uint8_t ovf_varint[10] = {0x80, 0xfe, 0xfe, 0xfe, 0xfe, 0xfe, 0xfe, 0xfe, 0xff, 0x00};
    memcpy(v4_ovf + 12 + 62, ovf_varint, sizeof(ovf_varint));
    v4_ovf[12 + 62 + 10] = 'a';
    v4_ovf[12 + 62 + 11] = '\0';
    assert(source_write_file_atomic(idx_path, v4_ovf, sizeof(v4_ovf), 0644) == SOURCE_OK);
    assert(source_index_read(idx_path, SOURCE_HASH_SHA1, &idx) == SOURCE_ERR_FORMAT);

    uint8_t empty_path[12 + 64 + 20] = {'D', 'I', 'R', 'C', 0, 0, 0, 2, 0, 0, 0, 1};
    assert(source_write_file_atomic(idx_path, empty_path, sizeof(empty_path), 0644) == SOURCE_OK);
    assert(source_index_read(idx_path, SOURCE_HASH_SHA1, &idx) == SOURCE_ERR_FORMAT);

    uint8_t trunc_ext[12 + 8 + 20] = {'D', 'I', 'R', 'C', 0, 0, 0, 2, 0, 0, 0, 0, 'l', 'i', 'n', 'k', 0, 0, 0, 99};
    assert(source_write_file_atomic(idx_path, trunc_ext, sizeof(trunc_ext), 0644) == SOURCE_OK);
    assert(source_index_read(idx_path, SOURCE_HASH_SHA1, &idx) == SOURCE_ERR_FORMAT);

    uint8_t tail_junk[12 + 3 + 20] = {'D', 'I', 'R', 'C', 0, 0, 0, 2, 0, 0, 0, 0, 1, 2, 3};
    assert(source_write_file_atomic(idx_path, tail_junk, sizeof(tail_junk), 0644) == SOURCE_OK);
    assert(source_index_read(idx_path, SOURCE_HASH_SHA1, &idx) == SOURCE_ERR_FORMAT);

    source_index_entry ent = {0};
    ent.mode = 0100644u;
    ent.oid.len = SOURCE_OID_SHA1_RAWSZ;
    ent.oid.bytes[0] = 0x11;
    ent.ext_flags = SOURCE_CE_EXT_INTENT_TO_ADD;
    ent.path = "a.txt";
    ent.path_len = 5;
    assert(source_index_write(idx_path, 4, SOURCE_HASH_SHA1, &ent, 1, true) == SOURCE_OK);
    assert(source_index_read(idx_path, SOURCE_HASH_SHA1, &idx) == SOURCE_OK);
    assert(idx.count == 1 && !idx.has_root_tree && strcmp(idx.entries[0].path, "a.txt") == 0);
    source_index_free(&idx);

    (void)source_rm_rf(dir);
}

static void test_tree_hardening(void) {
    char dir[] = "source-unit-tree-XXXXXX";
    assert(mkdtemp(dir) != NULL);
    source_odb odb;
    assert(source_odb_open(&odb, dir, SOURCE_HASH_SHA1) == SOURCE_OK);
    source_index empty_idx = {0};
    source_diff diff;
    source_oid bad_oid;

    uint8_t mode_ovf[19 + 1 + 1 + 1 + 20] = "1000000000000100644 a";
    write_loose(&odb, "tree", mode_ovf, sizeof(mode_ovf), &bad_oid);
    memset(&diff, 0, sizeof(diff));
    assert(source_tree_diff(&odb, NULL, &bad_oid, &empty_idx, &diff) == SOURCE_ERR_FORMAT);
    source_diff_free(&diff);

    uint8_t bad_mode[7 + 1 + 1 + 1 + 20] = "0104755 a";
    write_loose(&odb, "tree", bad_mode, sizeof(bad_mode), &bad_oid);
    memset(&diff, 0, sizeof(diff));
    assert(source_tree_diff(&odb, NULL, &bad_oid, &empty_idx, &diff) == SOURCE_ERR_FORMAT);
    source_diff_free(&diff);

    uint8_t slash_name[6 + 1 + 3 + 1 + 20] = "100644 a/b";
    write_loose(&odb, "tree", slash_name, sizeof(slash_name), &bad_oid);
    memset(&diff, 0, sizeof(diff));
    assert(source_tree_diff(&odb, NULL, &bad_oid, &empty_idx, &diff) == SOURCE_ERR_FORMAT);
    source_diff_free(&diff);

    uint8_t dup_tree[2 * (6 + 1 + 1 + 1 + 20)];
    memset(dup_tree, 0, sizeof(dup_tree));
    memcpy(dup_tree, "100644 a\0", 9);
    memcpy(dup_tree + 29, "100644 a\0", 9);
    write_loose(&odb, "tree", dup_tree, sizeof(dup_tree), &bad_oid);
    memset(&diff, 0, sizeof(diff));
    assert(source_tree_diff(&odb, NULL, &bad_oid, &empty_idx, &diff) == SOURCE_ERR_FORMAT);
    source_diff_free(&diff);

    source_oid child;
    uint8_t leaf[6 + 1 + 1 + 1 + 20] = "100644 f";
    write_loose(&odb, "tree", leaf, sizeof(leaf), &child);
    for (int d = 0; d < 260; d++) {
        uint8_t node[5 + 1 + 1 + 1 + 20];
        memcpy(node, "40000 a\0", 8);
        memcpy(node + 8, child.bytes, 20);
        write_loose(&odb, "tree", node, sizeof(node), &child);
    }
    memset(&diff, 0, sizeof(diff));
    assert(source_tree_diff(&odb, NULL, &child, &empty_idx, &diff) == SOURCE_ERR_FORMAT);
    source_diff_free(&diff);

    source_odb_close(&odb);
    (void)source_rm_rf(dir);
}

int main(void) {
    test_hashes();
    test_sha1_dc_collision();
    test_inflate();
    test_path_safety();
    test_loose_objects(SOURCE_HASH_SHA1);
    test_loose_objects(SOURCE_HASH_SHA256);
    test_odb_corruption();
    test_symlink_containment();
    test_index_hardening();
    test_tree_hardening();
    return 0;
}
