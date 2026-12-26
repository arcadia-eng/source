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
        char *name_part = strsep(&s, "\n");
        source_oid id;
        char name[128];
        ok = h->depth < 256 && !source_oid_from_hex(name_part, strlen(name_part), h->odb.hash_alg, &id);
        if (ok) {
            snprintf(name, sizeof(name), "info/commit-graphs/graph-%.*s.graph", SOURCE_OID_MAX_HEXSZ, name_part);
            ok = !add_layer(h, name, &id);
        }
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

static bool older(uint32_t generation, uint32_t child) {
    return generation && (generation < child || (generation == child && child == 0x3fffffff));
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
    if (!node || node == c || (c->record && !older(node->generation, c->generation)))
        return false;
    c->parents[c->count++] = node;
    return true;
}

typedef struct {
    uint8_t *seen;
    uint32_t *items;
    size_t len, cap;
} positions;

static bool visit(positions *v, uint32_t pos) {
    if (v->seen[pos])
        return true;
    if (!source_vec_grow((void **)&v->items, &v->cap, v->len + 1, sizeof(pos), 256))
        return false;
    v->seen[pos] = 1;
    v->items[v->len++] = pos;
    return true;
}

static bool by_position(history *h, commit *c, uint32_t pos, positions *v) {
    graph_layer *g = c->layer;
    while (pos < g->base)
        g--;
    if (pos - g->base >= g->count)
        return false;
    if (!v)
        return parent(h, c, indexed(h, g, pos - g->base));
    size_t width = source_oid_rawsz(h->odb.hash_alg);
    const uint8_t *r = g->data + (pos - g->base) * (width + 16) + width;
    uint32_t generation = source_get_be32(r + 8) >> 2;
    return r != c->record && older(generation, c->generation) && visit(v, pos);
}

static bool indexed_parents(history *h, commit *c, positions *v) {
    uint32_t a = source_get_be32(c->record), b = source_get_be32(c->record + 4);
    if (a == none)
        return b == none;
    if (!by_position(h, c, a, v))
        return false;
    if (!(b & last))
        return b == none || by_position(h, c, b, v);
    graph_layer *g = c->layer;
    for (size_t i = b & ~last; i < g->edges; i++) {
        uint32_t edge = source_get_be32(g->edge + i * 4);
        if (!by_position(h, c, edge & ~last, v))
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

static bool read_text(source_odb *odb, commit *c, commit_text *t) {
    return !source_odb_read_commit(odb, &c->oid, &t->data, &t->len) && !memchr(t->data, 0, t->len);
}

static bool parse_text(history *h, commit *c, commit_text *t) {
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

bool source_graph_text(history *h, commit *c, commit_text *t) {
    if (c->text) {
        *t = *c->text;
        c->text = NULL;
        return true;
    }
    return read_text(&h->odb, c, t) && parse_text(h, c, t);
}

bool source_graph_load(history *h, commit *c) {
    if (c->loaded)
        return true;
    if (c->record)
        return c->loaded = indexed_parents(h, c, NULL);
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

typedef struct {
    history *h;
    positions graph;
    commit **pending;
    size_t len, cap, count, busy;
    pthread_mutex_t lock;
    pthread_cond_t ready;
    bool failed;
} counter;

static bool schedule(counter *w, commit *c) {
    if (c->record) {
        graph_layer *g = c->layer;
        size_t width = c->oid.len;
        size_t pos = g->base + (size_t)(c->record - g->data) / (width + 16);
        return visit(&w->graph, (uint32_t)pos);
    }
    if (c->seen)
        return true;
    if (!source_vec_grow((void **)&w->pending, &w->cap, w->len + 1, sizeof(c), 64))
        return false;
    c->seen = true;
    w->pending[w->len++] = c;
    w->count++;
    return true;
}

static void count_pending(counter *w, source_odb *odb) {
    pthread_mutex_lock(&w->lock);
    while (!w->failed && (w->len || w->busy)) {
        if (!w->len) {
            pthread_cond_wait(&w->ready, &w->lock);
            continue;
        }
        commit *c = w->pending[--w->len];
        if (!c->loaded) {
            w->busy++;
            pthread_mutex_unlock(&w->lock);
            commit_text t = {0};
            bool ok = read_text(odb, c, &t);
            pthread_mutex_lock(&w->lock);
            w->busy--;
            if (!ok || !parse_text(w->h, c, &t))
                w->failed = true;
            free(t.data);
        }
        for (size_t i = 0; !w->failed && i < c->count; i++)
            if (!schedule(w, c->parents[i]))
                w->failed = true;
        if (w->len > 1)
            pthread_cond_signal(&w->ready);
    }
    pthread_cond_broadcast(&w->ready);
    pthread_mutex_unlock(&w->lock);
}

static void *read_objects(void *arg) {
    counter *w = arg;
    source_odb odb;
    if (!source_odb_prepare(&odb, w->h->repo.common_dir, w->h->odb.hash_alg)) {
        count_pending(w, &odb);
        source_odb_close(&odb);
    }
    return NULL;
}

static bool count_objects(counter *w) {
    if (!w->len)
        return true;
    pthread_t workers[4];
    size_t started = 0;
    while (started < sizeof(workers) / sizeof(*workers) && !pthread_create(&workers[started], NULL, read_objects, w))
        started++;
    count_pending(w, &w->h->odb);
    while (started)
        pthread_join(workers[--started], NULL);
    return !w->failed;
}

int source_graph_count(history *h, commit **tips, size_t count);

int source_graph_count(history *h, commit **tips, size_t count) {
    counter w = {.h = h, .lock = PTHREAD_MUTEX_INITIALIZER, .ready = PTHREAD_COND_INITIALIZER};
    graph_layer *top = h->depth ? &h->layers[h->depth - 1] : NULL;
    if (top) {
        w.graph.seen = calloc(top->base + top->count, 1);
        if (!w.graph.seen)
            return -1;
    }
    bool ok = true;
    for (size_t i = 0; ok && i < count; i++)
        ok = schedule(&w, tips[i]);
    ok = ok && count_objects(&w);
    pthread_cond_destroy(&w.ready);
    pthread_mutex_destroy(&w.lock);
    size_t width = source_oid_rawsz(h->odb.hash_alg);
    for (size_t i = 0; ok && i < w.graph.len; i++) {
        uint32_t pos = w.graph.items[i];
        graph_layer *g = top;
        while (pos < g->base)
            g--;
        const uint8_t *r = g->data + (pos - g->base) * (width + 16) + width;
        commit c = {.layer = g, .record = r, .generation = source_get_be32(r + 8) >> 2};
        ok = indexed_parents(h, &c, &w.graph);
    }
    free(w.graph.seen);
    free(w.graph.items);
    free(w.pending);
    return ok ? source_buf_appendf(&h->out, "%zu\n", w.count + w.graph.len) : -1;
}
