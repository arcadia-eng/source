#ifndef SOURCE_HISTORY_H
#define SOURCE_HISTORY_H

#include "odb.h"
#include "util.h"
#include "worktree.h"

typedef struct commit commit;
struct commit {
    source_oid oid;
    uint64_t date;
    uint32_t generation;
    unsigned marks;
    const uint8_t *record;
    struct graph_layer *layer;
    struct commit_text *text;
    commit **parents;
    size_t count;
    bool loaded, queued, seen;
};

typedef struct graph_layer graph_layer;
typedef enum { IDS, COUNT, RAW, MEDIUM, REVIEW, BASE } history_format;

typedef struct {
    source_repo repo;
    source_odb odb;
    source_arena arena;
    graph_layer *layers;
    size_t depth, layers_cap;
    commit **table;
    size_t capacity, used;
    history_format format;
    size_t abbrev, cache_left;
    bool zero;
    commit *upstream;
    source_buf out;
} history;

typedef struct commit_text {
    uint8_t *data;
    size_t len, body;
    const char *author, *timestamp;
    size_t author_len, timestamp_len;
    uint64_t date;
} commit_text;

size_t source_oid_lower_bound(const source_oid *id, const uint8_t *fan, const uint8_t *list);
bool source_graph_open(history *h);
void source_graph_close(history *h);
commit *source_graph_commit(history *h, const source_oid *oid);
bool source_graph_load(history *h, commit *c);
bool source_graph_text(history *h, commit *c, commit_text *text);
bool source_history_id(history *h, const source_oid *id, size_t width);
bool source_history_pretty(history *h, commit **rows, size_t count, const char *format, bool separator);

enum { POSITIVE = 1, NEGATIVE = 2, STALE = 4, PUSHED = 8, WANT = 16 };

#endif
