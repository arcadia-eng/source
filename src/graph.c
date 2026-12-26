#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "history.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

struct graph_layer {
    uint8_t *map;
    size_t len, base, count, edges;
    commit **nodes;
    const uint8_t *fan, *oids, *data, *edge;
};

static const uint32_t none = 0x70000000u;
static const uint32_t last = 0x80000000u;

static bool layer_read(history *h, graph_layer *g, const source_oid *id) {
    size_t width = source_oid_rawsz(h->odb.hash_alg);
    const uint8_t *p = g->map;
    size_t depth = h->depth - 1;
    if (memcmp(p, "CGPH", 4) || p[4] != 1 || p[5] != h->odb.hash_alg || p[7] != depth ||
        (id && memcmp(p + g->len - width, id->bytes, width)))
        return false;
    size_t chunks = p[6], start = 8 + (chunks + 1) * 12;
    if (start > g->len - width || source_get_be64(p + 12) != start)
        return false;
    enum { FAN, OIDS, DATA, EDGE, BASES, KINDS };
    static const char tags[] = "OIDFOIDLCDATEDGEBASE";
    const uint8_t *chunk[KINDS] = {0};
    size_t size[KINDS] = {0};
    const uint8_t *entry = p + 8;
    for (size_t i = 0; i < chunks; i++, entry += 12) {
        uint64_t end = source_get_be64(entry + 16);
        if (!source_get_be32(entry) || end < start || end > g->len - width)
            return false;
        for (size_t j = 0; j < KINDS; j++) {
            if (memcmp(entry, tags + j * 4, 4))
                continue;
            if (chunk[j])
                return false;
            chunk[j] = p + start;
            size[j] = (size_t)(end - start);
        }
        start = (size_t)end;
    }
    if (source_get_be32(entry) || start != g->len - width || size[FAN] != 1024 || !chunk[OIDS] || !chunk[DATA] ||
        size[EDGE] % 4 || size[BASES] != depth * width)
        return false;
    for (size_t i = 0; i < 1024; i += 4) {
        size_t n = source_get_be32(chunk[FAN] + i);
        if (n < g->count || n >= none - g->base)
            return false;
        g->count = n;
    }
    for (size_t i = 0; i < depth; i++) {
        graph_layer *base = &h->layers[i];
        if (memcmp(chunk[BASES] + i * width, base->map + base->len - width, width))
            return false;
    }
    g->fan = chunk[FAN];
    g->oids = chunk[OIDS];
    g->data = chunk[DATA];
    g->edge = chunk[EDGE];
    g->edges = size[EDGE] / 4;
    return g->count <= SIZE_MAX / (width + 16) && size[OIDS] == g->count * width &&
           size[DATA] == g->count * (width + 16);
}

static int add_layer(history *h, const char *name, const source_oid *id) {
    char path[SOURCE_PATH_MAX];
    if (source_path_join(path, sizeof(path), h->odb.objects_dir, name))
        return SOURCE_ERR_FORMAT;
    uint8_t *map = NULL;
    size_t len = 0;
    int rc = source_mmap_readonly(path, 8 + source_oid_rawsz(h->odb.hash_alg), &map, &len, NULL);
    if (rc)
        return rc;
    if (!source_vec_grow((void **)&h->layers, &h->layers_cap, h->depth + 1, sizeof(graph_layer), 8)) {
        munmap(map, len);
        return SOURCE_ERR_NOMEM;
    }
    graph_layer *g = h->layers + h->depth;
    *g = (graph_layer){.map = map, .len = len};
    if (h->depth)
        g->base = g[-1].base + g[-1].count;
    h->depth++;
    return layer_read(h, g, id) ? 0 : SOURCE_ERR_FORMAT;
}

bool source_graph_open(history *h) {
    int rc = add_layer(h, "info/commit-graph", NULL);
    if (rc != SOURCE_ERR_NOTFOUND)
        return !rc;
    char *chain = source_read_joined_trimmed_alloc(h->odb.objects_dir, "info/commit-graphs/commit-graph-chain");
    if (!chain)
        return true;
    bool ok = true;
    for (char *s = chain; s && ok;) {
        char *next = strchr(s, '\n');
        if (next)
            *next++ = 0;
        source_oid id;
        char name[128];
        ok = h->depth < 256 && !source_oid_from_hex(s, strlen(s), h->odb.hash_alg, &id);
        if (ok) {
            snprintf(name, sizeof(name), "info/commit-graphs/graph-%.*s.graph", SOURCE_OID_MAX_HEXSZ, s);
            ok = !add_layer(h, name, &id);
        }
        s = next;
    }
    free(chain);
    return ok;
}

void source_graph_close(history *h) {
    for (size_t i = 0; i < h->depth; i++) {
        munmap(h->layers[i].map, h->layers[i].len);
        free(h->layers[i].nodes);
    }
    free(h->layers);
    for (size_t i = 0; i < h->capacity; i++)
        if (h->table[i] && h->table[i]->text)
            free(h->table[i]->text->data);
    free(h->table);
    source_arena_free(&h->arena);
}

static commit **slot(commit **table, size_t cap, const source_oid *oid) {
    size_t mask = cap - 1;
    size_t i = source_get_be32(oid->bytes) & mask;
    while (table[i] && !source_oid_eq(&table[i]->oid, oid))
        i = (i + 1) & mask;
    return &table[i];
}

size_t source_oid_lower_bound(const source_oid *id, const uint8_t *fan, const uint8_t *list) {
    size_t b = id->bytes[0] * 4u;
    size_t lo = b ? source_get_be32(fan + b - 4) : 0;
    size_t hi = source_get_be32(fan + b);
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (memcmp(list + mid * id->len, id->bytes, id->len) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static commit *allocate(history *h, commit **ptr, const source_oid *oid) {
    typedef struct {
        commit node;
        commit *parents[2];
    } entry;
    entry *e = source_arena_alloc(&h->arena, sizeof(*e), _Alignof(entry));
    if (!e)
        return NULL;
    e->node = (commit){.oid = *oid, .generation = UINT32_MAX, .parents = e->parents};
    *ptr = &e->node;
    return *ptr;
}

static commit *indexed(history *h, graph_layer *g, size_t pos) {
    if (!g->nodes) {
        g->nodes = calloc(g->count, sizeof(*g->nodes));
        if (!g->nodes)
            return NULL;
    }
    commit **ptr = g->nodes + pos;
    if (*ptr)
        return *ptr;
    size_t width = source_oid_rawsz(h->odb.hash_alg);
    const uint8_t *r = g->data + pos * (width + 16) + width;
    uint64_t times = source_get_be64(r + 8);
    uint32_t generation = (uint32_t)(times >> 34);
    if (!generation)
        return NULL;
    source_oid id = {.len = (uint8_t)width};
    memcpy(id.bytes, g->oids + pos * width, width);
    commit *c = allocate(h, ptr, &id);
    if (c) {
        c->record = r;
        c->layer = g;
        c->date = times & 0x3ffffffffull;
        c->generation = generation;
    }
    return c;
}

commit *source_graph_commit(history *h, const source_oid *oid) {
    if (h->used * 2 >= h->capacity) {
        size_t cap = h->capacity ? h->capacity * 2 : 256;
        commit **table = calloc(cap, sizeof(*table));
        if (!table)
            return NULL;
        for (size_t i = 0; i < h->capacity; i++) {
            commit *c = h->table[i];
            if (c)
                *slot(table, cap, &c->oid) = c;
        }
        free(h->table);
        h->table = table;
        h->capacity = cap;
    }
    commit **ptr = slot(h->table, h->capacity, oid);
    if (*ptr)
        return *ptr;
    for (size_t i = h->depth; i;) {
        graph_layer *g = &h->layers[--i];
        size_t pos = source_oid_lower_bound(oid, g->fan, g->oids);
        if (pos < g->count && !memcmp(g->oids + pos * oid->len, oid->bytes, oid->len))
            return indexed(h, g, pos);
    }
    h->used++;
    return allocate(h, ptr, oid);
}

static bool parent(history *h, commit *c, commit *node) {
    size_t n = c->count;
    if (n >= 2 && !(n & (n - 1))) {
        size_t bytes = sizeof(commit *) * n * 2;
        commit **p = source_arena_alloc(&h->arena, bytes, _Alignof(commit *));
        if (!p)
            return false;
        memcpy(p, c->parents, n * sizeof(*p));
        c->parents = p;
    }
    if (!node || node == c || (c->record && (node->generation > c->generation ||
        (node->generation == c->generation && c->generation != 0x3fffffff))))
        return false;
    c->parents[c->count++] = node;
    return true;
}

static bool by_position(history *h, commit *c, uint32_t pos) {
    graph_layer *g = c->layer;
    while (pos < g->base)
        g--;
    if (pos - g->base >= g->count)
        return false;
    return parent(h, c, indexed(h, g, pos - g->base));
}

static bool indexed_parents(history *h, commit *c) {
    uint32_t a = source_get_be32(c->record), b = source_get_be32(c->record + 4);
    if (a == none)
        return b == none;
    if (!by_position(h, c, a))
        return false;
    if (!(b & last))
        return b == none || by_position(h, c, b);
    graph_layer *g = c->layer;
    for (size_t i = b & ~last; i < g->edges; i++) {
        uint32_t edge = source_get_be32(g->edge + i * 4);
        if (!by_position(h, c, edge & ~last))
            return false;
        if (edge & last)
            return true;
    }
    return false;
}

static bool identity(commit_text *t, const char *p, const char *end, bool author) {
    const char *lt = memchr(p, '<', (size_t)(end - p));
    const char *gt = lt ? memchr(lt, '>', (size_t)(end - lt)) : NULL;
    if (!gt || end - gt < 4 || gt[1] != ' ' || gt[2] < '0' || gt[2] > '9')
        return false;
    const char *ts = gt + 2, *q = ts;
    uint64_t date = 0;
    while (q < end && *q >= '0' && *q <= '9') {
        uint64_t d = (uint64_t)(*q++ - '0');
        if (date > (UINT64_MAX - 1 - d) / 10)
            return false;
        date = date * 10 + d;
    }
    if (q >= end || *q != ' ')
        return false;
    if (author) {
        while (lt > p && (lt[-1] == ' ' || lt[-1] == '\t'))
            lt--;
        t->author = p;
        t->author_len = (size_t)(lt - p);
        t->timestamp = ts;
        t->timestamp_len = (size_t)(q - ts);
    } else {
        t->date = date;
    }
    return true;
}

bool source_graph_text(history *h, commit *c, commit_text *t) {
    if (c->text) {
        *t = *c->text;
        c->text = NULL;
        return true;
    }
    if (source_odb_read_commit(&h->odb, &c->oid, &t->data, &t->len) || memchr(t->data, 0, t->len))
        return false;
    bool committer = false;
    const uint8_t *line;
    size_t len;
    while (source_next_line(t->data, t->len, &t->body, &line, &len)) {
        const char *p = (const char *)line;
        if (!len)
            return t->author && committer;
        if (len >= 7 && !memcmp(p, "parent ", 7) && !c->loaded) {
            source_oid id;
            if (source_oid_from_hex(p + 7, len - 7, h->odb.hash_alg, &id) ||
                !parent(h, c, source_graph_commit(h, &id)))
                return false;
        } else if (len >= 7 && !memcmp(p, "author ", 7)) {
            if (!identity(t, p + 7, p + len, true))
                return false;
        } else if (len >= 10 && !memcmp(p, "committer ", 10)) {
            if (!identity(t, p + 10, p + len, false))
                return false;
            committer = true;
        } else if (len >= 9 && !memcmp(p, "encoding ", 9)) {
            return false;
        }
    }
    return false;
}

bool source_graph_load(history *h, commit *c) {
    if (c->loaded)
        return true;
    if (c->record)
        return c->loaded = indexed_parents(h, c);
    commit_text t = {0};
    c->loaded = source_graph_text(h, c, &t);
    c->date = t.date;
    if (c->loaded && h->cache_left >= t.len) {
        c->text = source_arena_alloc(&h->arena, sizeof(t), _Alignof(commit_text));
        if (c->text) {
            h->cache_left -= t.len;
            *c->text = t;
            return true;
        }
    }
    free(t.data);
    return c->loaded;
}
