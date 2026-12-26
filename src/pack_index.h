#ifndef SOURCE_PACK_INDEX_H
#define SOURCE_PACK_INDEX_H
#include "odb.h"
typedef struct source_pack_writer source_pack_writer;
int source_pack_writer_begin(source_pack_writer **out, const char *objects_dir, source_hash_alg alg);
int source_pack_writer_feed(source_pack_writer *w, const uint8_t *data, size_t len);
int source_pack_writer_finish(source_pack_writer *w, source_odb *odb, source_oid *pack_oid_out, uint32_t *obj_count_out);
void source_pack_writer_abort(source_pack_writer *w);
#endif
