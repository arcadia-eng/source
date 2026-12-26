#ifndef SOURCE_DEFLATE_H
#define SOURCE_DEFLATE_H

#include "source.h"

bool source_deflate_block(source_buf *b, const uint8_t *data, size_t len, bool delta, uint32_t *adler);

int source_zlib_store(const uint8_t *data, size_t len, source_buf *out);
bool source_write_loose(const char *dir, const source_oid *oid, const source_buf *raw, source_buf *z, bool *written);
bool source_store_object(const char *dir, const source_oid *oid, const char *type, const void *data, size_t len);

#endif
