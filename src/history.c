#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "history.h"
#include "config.h"
#include "refs.h"
#include "sync.h"
#include "tree.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

void source_graph_cache(history *h, commit *c, commit_text *t);
int source_graph_count(history *h, commit **tips, size_t count);
bool source_history_number(const char *s, char delimiter, uint64_t *n);
int source_history_prefix(const char **s, const char *words);
SOURCE_COLD int source_history_expand(source_odb *odb, const char *name, size_t n, source_oid *oid);

typedef struct {
    commit *node;
    size_t order;
} item;

typedef struct {
    item *items;
    size_t len, cap, serial, active, positive, negative;
    bool display, merge, symmetric;
} queue;

typedef struct {
    commit **items;
    size_t len, cap;
} list;

typedef struct path_filter {
    struct path_filter *next;
    source_tree_key key[2];
    char name[];
} path_filter;

typedef struct {
    list tips, excluded;
    path_filter *paths;
    bool first, reverse, ancestor, symmetric, split, left, right;
    bool merges, no_merges, all, separator;
    const char *pretty, *author, *grep;
    uint64_t limit, after, before;
} query;

typedef struct {
    source_hash_alg hash_alg;
    size_t abbrev;
    bool worktree_config, bare;
    bool requires_v1;
    int repo_fmt_ver;
} hist_cfg;

static bool append(list *v, commit *c) {
    if (!source_vec_grow((void **)&v->items, &v->cap, v->len + 1, sizeof(c), 8))
        return false;
    v->items[v->len++] = c;
    return true;
}

static bool earlier(queue *q, item a, item b) {
    if (!q->display && a.node->generation != b.node->generation)
        return a.node->generation > b.node->generation;
    if (a.node->date != b.node->date)
        return a.node->date > b.node->date;
    return a.order < b.order;
}

static bool active(queue *q, commit *c) {
    if (q->symmetric)
        return c->marks == NEGATIVE || c->marks == POSITIVE;
    return q->merge ? !(c->marks & STALE) : c->marks == POSITIVE;
}

static bool push(queue *q, commit *c, unsigned marks) {
    if (q->display ? c->seen : (c->marks & marks) == marks)
        return true;
    if (c->queued && active(q, c))
        q->active--;
    if (!q->display) {
        q->positive -= c->marks == POSITIVE;
        q->negative -= c->marks == NEGATIVE;
        c->marks |= marks;
        q->negative += c->marks == NEGATIVE;
        q->positive += c->marks == POSITIVE;
    }
    if (active(q, c))
        q->active++;
    if (c->queued)
        return true;
    if (!source_vec_grow((void **)&q->items, &q->cap, q->len + 1, sizeof(item), 16))
        return false;
    c->queued = true;
    c->seen = q->display;
    size_t i = q->len++;
    item e = {c, q->serial++};
    while (i && earlier(q, e, q->items[(i - 1) / 2])) {
        q->items[i] = q->items[(i - 1) / 2];
        i = (i - 1) / 2;
    }
    q->items[i] = e;
    return true;
}

static commit *pop(queue *q) {
    commit *c = q->items[0].node;
    c->queued = false;
    if (active(q, c))
        q->active--;
    item e = q->items[--q->len];
    size_t i = 0;
    while (i * 2 + 1 < q->len) {
        size_t j = i * 2 + 1;
        if (j + 1 < q->len && earlier(q, q->items[j + 1], q->items[j]))
            j++;
        if (earlier(q, e, q->items[j]))
            break;
        q->items[i] = q->items[j];
        i = j;
    }
    q->items[i] = e;
    return c;
}

static void clear(queue *q) {
    for (size_t i = 0; i < q->len; i++)
        q->items[i].node->queued = false;
    free(q->items);
}

static bool paint(history *h, query *r, queue *q, list *bases) {
    for (size_t i = 0; i < r->tips.len; i++)
        if (!push(q, r->tips.items[i], POSITIVE))
            return false;
    for (size_t i = 0; i < r->excluded.len; i++)
        if (!push(q, r->excluded.items[i], NEGATIVE))
            return false;
    unsigned both = POSITIVE | NEGATIVE;
    unsigned excluded = q->symmetric ? both : NEGATIVE;
    uint64_t min_pos_date = UINT64_MAX;
    int slop = 5;
    bool skew = false;
    while (q->len) {
        if (!q->active) {
            if (!q->merge && min_pos_date == UINT64_MAX)
                break;
            if (q->items[0].node->generation < 0x3fffffff)
                break;
            if (q->merge) {
                if (bases->len <= 1)
                    break;
            } else if (!skew && q->items[0].node->date < min_pos_date) {
                if (!slop--)
                    break;
            }
        }
        commit *c = pop(q);
        unsigned marks = c->marks;
        if (!q->merge && active(q, c) && c->date < min_pos_date)
            min_pos_date = c->date;
        if (q->merge && marks == both) {
            bool tip = c == r->tips.items[0] || c == r->excluded.items[0];
            if (tip)
                bases->len = 0;
            if (!append(bases, c))
                return false;
            if (tip)
                return true;
            marks = STALE;
        }
        if (!q->merge && marks == both)
            marks = excluded;
        if (!source_graph_load(h, c))
            return false;
        for (size_t i = 0; i < c->count; i++) {
            if (r->first && !r->symmetric && i && marks == POSITIVE)
                break;
            commit *p = c->parents[i];
            if ((p->marks & marks) == marks)
                continue;
            if (!q->merge && marks == excluded && p->marks && active(q, p))
                slop = 5;
            if (!p->record && !source_graph_load(h, p))
                return false;
            if (p->date > c->date) {
                if (q->symmetric)
                    skew = true;
                else if (h->format == COUNT && marks == excluded)
                    return false;
            }
            if (!push(q, p, marks))
                return false;
        }
    }
    return true;
}

static bool selected(const query *r, const commit *c) {
    return c->count > 1 ? !r->no_merges : !r->merges;
}

static bool reachable(history *h, list *walk, list *targets, query *r) {
    uint64_t limit = targets ? UINT64_MAX : r->limit;
    uint32_t min = UINT32_MAX;
    size_t need = targets ? targets->len : 0;
    for (size_t i = 0; i < need; i++) {
        commit *c = targets->items[i];
        c->marks |= WANT;
        if (c->generation < min)
            min = c->generation;
    }
    size_t count = 0, priority = 0;
    for (size_t i = 0; i < walk->len && count < limit; i++) {
        commit *c = walk->items[i];
        if (c->marks & PUSHED)
            continue;
        c->marks |= PUSHED;
        if ((c->marks & WANT) && !--need)
            break;
        if (targets && (c->generation < min || (c->generation == min && min < 0x3fffffff)))
            continue;
        if (!source_graph_load(h, c))
            return false;
        if (!targets && selected(r, c) && ++count == limit)
            break;
        if (priority <= i)
            priority = i + 1;
        for (size_t j = 0; j < c->count && (targets || !r->first || !j); j++) {
            commit *p = c->parents[j];
            if (p->marks & PUSHED)
                continue;
            if (!append(walk, p))
                return false;
            if (p->marks & WANT) {
                walk->items[walk->len - 1] = walk->items[priority];
                walk->items[priority++] = p;
            }
        }
    }
    return targets || !source_buf_appendf(&h->out, "%zu\n", count);
}

static bool enqueue(history *h, queue *q, commit *c) {
    if ((c->marks & NEGATIVE) && (!q->symmetric || (c->marks & POSITIVE)))
        return true;
    return (c->record || source_graph_load(h, c)) && push(q, c, 0);
}

static bool collect(history *h, query *r, list *rows, commit *c) {
    if (!r->author && !r->grep)
        return append(rows, c);
    commit_text text = {0};
    commit_text *t = c->text ? c->text : &text;
    bool ok = c->text || source_graph_text(h, c, t);
    bool match = ok && (!r->grep || strstr((const char *)t->data + t->body, r->grep));
    if (match && r->author) {
        const char *hit = strstr(t->author, r->author);
        match = hit && hit + strlen(r->author) < t->timestamp;
    }
    if (match) {
        ok = append(rows, c);
        if (ok && !c->text)
            source_graph_cache(h, c, t);
    } else if (c->text) {
        h->cache_left += t->len;
        free(t->data);
        c->text = NULL;
    }
    free(text.data);
    return ok;
}

static bool lookup(history *h, path_filter *paths, commit *c, bool slot) {
    source_oid tree;
    if (c->record) {
        tree.len = c->oid.len;
        memcpy(tree.bytes, c->record - tree.len, tree.len);
    } else if (c->text) {
        const uint8_t *p = c->text->data;
        size_t len = c->text->len;
        if (!source_refs_take_oid(&h->odb, &p, &len, "tree ", &tree)) return false;
    } else if (source_refs_commit_tree(&h->odb, &c->oid, &tree, NULL, NULL)) return false;
    for (; paths; paths = paths->next)
        if (!source_tree_lookup(&h->odb, tree, paths->name, &paths->key[slot])) return false;
    return true;
}

static bool display(history *h, query *r, queue *q, list *rows) {
    commit *cached = NULL;
    bool slot = false;
    if (r->symmetric && !enqueue(h, q, r->excluded.items[0]))
        return false;
    for (size_t i = 0; i < r->tips.len; i++)
        if (!enqueue(h, q, r->tips.items[i]))
            return false;
    while (q->len && rows->len < r->limit) {
        commit *c = pop(q);
        if (c->date < r->after)
            continue;
        if (!source_graph_load(h, c))
            return false;
        size_t parents = r->first && c->count ? 1 : c->count;
        if (r->paths) {
            if (cached != c && !lookup(h, r->paths, c, slot)) return false;
            slot = !slot;
            bool same;
            size_t i = 0;
            do {
                cached = parents ? c->parents[i] : NULL;
                if (cached && !lookup(h, r->paths, cached, slot)) return false;
                same = true;
                for (path_filter *p = r->paths; p; p = p->next)
                    if (cached ? memcmp(p->key, p->key + 1, sizeof(*p->key)) : p->key[!slot].mode != 0) {
                        same = false;
                        break;
                    }
            } while (!same && ++i < parents);
            if (same) {
                if (cached && !enqueue(h, q, cached)) return false;
                continue;
            }
        }
        if (c->date <= r->before && selected(r, c) && !(c->marks == NEGATIVE ? r->right : r->left) &&
            !collect(h, r, rows, c))
            return false;
        if (rows->len == r->limit)
            break;
        for (size_t i = 0; i < parents; i++)
            if (!enqueue(h, q, c->parents[i]))
                return false;
    }
    return true;
}

static int emit_id(history *h, commit *c) {
    return source_history_id(h, &c->oid, SIZE_MAX) ? source_buf_append_ch(&h->out, '\n') : -1;
}

static int emit_count(history *h, const query *r, size_t left, size_t right) {
    if (r->split)
        return source_buf_appendf(&h->out, "%zu\t%zu\n", left, right);
    size_t count = left + right;
    if (count > r->limit)
        count = (size_t)r->limit;
    return source_buf_appendf(&h->out, "%zu\n", count);
}

static int execute(history *h, query *r, list *rows) {
    bool filtered = r->paths || r->author || r->grep || r->after || r->before != UINT64_MAX;
    if (r->ancestor) {
        if (!reachable(h, &r->excluded, &r->tips, r))
            return -1;
        return !(r->tips.items[0]->marks & PUSHED);
    }
    if (r->excluded.len) {
        queue q = {.merge = h->format == BASE, .symmetric = r->symmetric};
        bool ok = paint(h, r, &q, rows);
        clear(&q);
        if (!ok)
            return -1;
        if (q.merge) {
            do {
                commit *best = NULL;
                bool tied = false;
                for (size_t i = 0; i < rows->len; i++) {
                    commit *c = rows->items[i];
                    if (c->marks & STALE || (best && c->date < best->date))
                        continue;
                    tied = best && c->date == best->date;
                    if (!tied)
                        best = c;
                }
                if (!best)
                    return !h->out.len;
                if ((!r->all && tied) || emit_id(h, best))
                    return -1;
                best->marks |= STALE;
            } while (r->all);
            return 0;
        }
        if (h->format == COUNT && !filtered && !r->merges && !r->no_merges && !(r->symmetric && r->first) && (!r->split || r->limit == UINT64_MAX)) {
            size_t left = r->symmetric && !r->right ? q.negative : 0;
            size_t right = r->left ? 0 : q.positive;
            return emit_count(h, r, left, right);
        }
    }
    if (h->format == COUNT && !r->excluded.len && !filtered) {
        if (!r->first && !r->merges && !r->no_merges && r->limit == UINT64_MAX)
            return source_graph_count(h, r->tips.items, r->tips.len);
        return reachable(h, &r->tips, NULL, r) ? 0 : -1;
    }
    queue q = {.display = true, .symmetric = r->symmetric};
    bool ok = display(h, r, &q, rows);
    clear(&q);
    if (!ok)
        return -1;
    if (h->format == COUNT) {
        size_t left = 0;
        for (size_t i = 0; r->split && i < rows->len; i++)
            left += rows->items[i]->marks == NEGATIVE;
        return emit_count(h, r, left, rows->len - left);
    }
    for (size_t i = 0, j = rows->len; r->reverse && i + 1 < j; i++) {
        commit *tmp = rows->items[i];
        rows->items[i] = rows->items[--j];
        rows->items[j] = tmp;
    }
    if (h->format == IDS) {
        for (size_t i = 0; i < rows->len; i++) {
            commit *c = rows->items[i];
            if ((r->split && source_buf_append_ch(&h->out, c->marks == NEGATIVE ? '<' : '>')) || emit_id(h, c))
                return -1;
        }
        return 0;
    }
    if (h->upstream && rows->len) {
        h->cache_left = 0;
        r->excluded.len = 0;
        ok = append(&r->excluded, h->upstream) && reachable(h, &r->excluded, rows, r);
    }
    if (!ok) return -1;
    return source_history_pretty(h, rows->items, rows->len, r->pretty, r->separator) ? 0 : -1;
}

bool source_history_number(const char *s, char delimiter, uint64_t *n) {
    if (!s) return false;
    uint64_t value = 0;
    do {
        unsigned digit = (unsigned)(*s++ - '0');
        if (digit > 9 || value > (UINT64_MAX - 1 - digit) / 10)
            return false;
        value = value * 10 + digit;
    } while (*s != delimiter);
    *n = value;
    return true;
}

static SOURCE_COLD bool date_limit(const char *s, uint64_t *value) {
    if (source_history_number(s, 0, value))
        return true;
    size_t n = strlen(s);
    if (n != 10 && n != 20)
        return false;
    struct tm tm = {0};
    const char *end = strptime(s, n == 10 ? "%Y-%m-%d" : "%Y-%m-%dT%H:%M:%SZ", &tm);
    if (!end || *end) return false;
    int day = tm.tm_mday, hour = tm.tm_hour;
    time_t when = timegm(&tm);
    if (when < 0 || day != tm.tm_mday || hour != tm.tm_hour) return false;
    if (n == 10) {
        time_t now = time(NULL);
        if (!localtime_r(&now, &tm))
            return false;
        when += tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec - tm.tm_gmtoff;
    }
    *value = (uint64_t)when;
    return true;
}

static SOURCE_COLD int read_ref(history *h, const char *name, source_oid *oid) {
    return source_refs_resolve_ref(h->repo.git_dir, h->repo.common_dir, h->odb.hash_alg, name, oid);
}

static SOURCE_COLD int scan_refs(history *h, const char *name, source_oid *oid, bool verify) {
    static const char prefixes[][14] = {"", "refs/", "refs/tags/", "refs/heads/", "refs/remotes/", "refs/remotes/"};
    bool found = false;
    size_t first = oid && name[strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZ_")];
    for (size_t i = first; i < sizeof(prefixes) / sizeof(*prefixes); i++) {
        char ref[SOURCE_PATH_MAX];
        source_oid id;
        int len = snprintf(ref, sizeof(ref), "%s%s%s", prefixes[i], name, i == 5 ? "/HEAD" : "");
        if (len <= 0 || (size_t)len >= sizeof(ref))
            return SOURCE_ERR_UNSUPPORTED;
        int rc = read_ref(h, ref, &id);
        if (rc == SOURCE_ERR_NOTFOUND || (!oid && rc && rc != SOURCE_ERR_IO && rc != SOURCE_ERR_NOMEM))
            continue;
        if (rc)
            return rc;
        if (found) {
            if (!verify)
                return SOURCE_ERR_UNSUPPORTED;
            fprintf(stderr, "warning: refname '%s' is ambiguous.\n", name);
            break;
        }
        if (oid)
            *oid = id;
        found = true;
    }
    return found && oid ? 0 : SOURCE_ERR_NOTFOUND;
}

static SOURCE_COLD int resolve_ref(history *h, const char *spec, size_t n, source_oid *oid, bool verify) {
    char name[SOURCE_PATH_MAX];
    if (!n || n >= sizeof(name))
        return SOURCE_ERR_UNSUPPORTED;
    memcpy(name, spec, n);
    name[n] = 0;
    if (!strcmp(name, "HEAD") || !strcmp(name, "@"))
        return read_ref(h, "HEAD", oid);
    if (!source_oid_from_hex(name, n, h->odb.hash_alg, oid))
        return 0;
    if (!source_refs_is_valid_branch_name(name))
        return SOURCE_ERR_UNSUPPORTED;
    if (!strncmp(name, "refs/", 5))
        return read_ref(h, name, oid);
    int rc = scan_refs(h, name, oid, verify);
    return rc == SOURCE_ERR_NOTFOUND ? source_history_expand(&h->odb, name, n, oid) : rc;
}

static SOURCE_COLD commit *resolve(history *h, const char *spec) {
    size_t n = strcspn(spec, "^~");
    source_oid id;
    if (resolve_ref(h, spec, n, &id, false))
        return NULL;
    commit *c = source_graph_commit(h, &id);
    if (!c || !source_graph_load(h, c))
        return NULL;
    const char *s = spec + n;
    while (*s) {
        char op = *s++;
        if (op != '~' && op != '^')
            return NULL;
        uint64_t count = 1;
        if (*s >= '0' && *s <= '9') {
            char *end;
            count = strtoul(s, &end, 10);
            if (count > INT_MAX)
                return NULL;
            s = end;
        }
        while (count) {
            size_t i = op == '^' ? count - 1 : 0;
            if (i >= c->count)
                return NULL;
            c = c->parents[i];
            if (!source_graph_load(h, c))
                return NULL;
            count = op == '^' ? 0 : count - 1;
        }
    }
    return c;
}

static SOURCE_COLD bool tip(history *h, query *r, const char *s, bool negative) {
    commit *c = resolve(h, s);
    return c && append(negative ? &r->excluded : &r->tips, c);
}

int source_history_prefix(const char **s, const char *words) {
    for (int i = 0; *words; i++) {
        const char *p = *s;
        while (*words && *words == *p) {
            p++;
            words++;
        }
        if (!*words) {
            *s = p;
            return i;
        }
        words += strlen(words) + 1;
    }
    return -1;
}

static SOURCE_COLD bool parse_paths(history *h, query *r, char **args) {
    char base[SOURCE_PATH_MAX], buf[SOURCE_PATH_MAX + 1];
    const char *root = h->repo.is_bare ? h->repo.git_dir : h->repo.top_level;
    if (!getcwd(base, sizeof(base)) || source_env_any("GIT_ICASE_PATHSPECS\0GIT_GLOB_PATHSPECS\0")) return false;
    for (; *args; args++) {
        const char *s = *args;
        if (!*s || *s == ':' || strpbrk(s, "*?[\\") ||
            !source_path_join_rel(h->repo.is_bare ? root : base, s, buf, SOURCE_PATH_MAX)) return false;
        source_normalize_abs(buf);
        if (!source_path_is_within(root, buf)) return false;
        char *name = buf + strlen(root);
        if (*name == '/') name++;
        size_t len = strlen(name);
        if (len && s[strlen(s) - 1] == '/') name[len++] = '/';
        path_filter *p = source_arena_alloc(&h->arena, sizeof(*p) + len + 1, _Alignof(path_filter));
        if (!p) return false;
        memcpy(p->name, name, len);
        p->name[len] = 0;
        p->next = r->paths;
        r->paths = p;
    }
    return true;
}

static SOURCE_COLD bool parse(history *h, query *r, char **args) {
    if (!strcmp(*args, "merge-base")) {
        h->format = BASE;
        args++;
        if (*args) {
            int mode = source_word_index(*args, "--is-ancestor\0--all\0");
            r->all = mode == 1;
            r->ancestor = mode == 0;
            args += mode >= 0;
        }
        if (*args && !strcmp(*args, "--")) args++;
        return args[0] && args[1] && !args[2] &&
               tip(h, r, args[0], false) && tip(h, r, args[1], true);
    }
    bool log = !strcmp(*args, "log"), negative = false;
    if (log && isatty(STDOUT_FILENO))
        return false;
    r->limit = r->before = UINT64_MAX;
    size_t end = 1;
    while (args[end] && strcmp(args[end], "--")) end++;
    bool explicit_end = args[end] != NULL;
    if (explicit_end && args[end + 1] && !parse_paths(h, r, args + end + 1)) return false;
    if (log) h->cache_left = 8 * 1024 * 1024;
    for (size_t i = 1; i < end; i++) {
        const char *s = args[i];
        static const char options[] = "--first-parent\0--reverse\0--not\0--count\0-z\0--oneline\0"
                                      "--left-right\0--left-only\0--right-only\0--merges\0--no-merges\0"
                                      "--format=\0--pretty=\0--author=\0--grep=\0--since=\0--after=\0"
                                      "--until=\0--before=\0--max-age=\0--min-age=\0--upstream=\0--max-count=\0";
        const char *value = s;
        int opt = *s == '-' ? source_history_prefix(&value, options) + 1 : 0;
        if (opt && opt < 12 && *value) return false;
        switch (opt) {
        case 1: r->first = true; continue;
        case 2: r->reverse = true; continue;
        case 3: negative = !negative; continue;
        case 4:
            if (log) return false;
            h->format = COUNT;
            continue;
        case 5:
            if (!log) return false;
            h->zero = true;
            continue;
        case 7: r->split = true; continue;
        case 8: r->left = true; continue;
        case 9: r->right = true; continue;
        case 10: r->merges = true; continue;
        case 11: r->no_merges = true; continue;
        case 6:
        case 12:
        case 13:
            if ((!log && opt != 6) || h->format != IDS) return false;
            if (!strcmp(value, "raw")) h->format = RAW;
            else {
                h->format = REVIEW;
                if (opt == 6) value = "%h %s";
                else if (!strcmp(value, "oneline")) value = "%H %s";
                else {
                    int kind = source_history_prefix(&value, "format:\0tformat:\0");
                    if (kind < 0 && !strchr(value, '%')) return false;
                    r->separator = kind == 0;
                }
                r->pretty = value;
            }
            continue;
        case 14:
        case 15: {
            const char **match = opt == 14 ? &r->author : &r->grep;
            if (*match || strpbrk(value, ".*+?[]()^$|\\\n")) return false;
            *match = value;
            continue;
        }
        case 16:
        case 17:
        case 18:
        case 19:
            if (!date_limit(value, opt < 18 ? &r->after : &r->before)) return false;
            continue;
        case 20:
        case 21:
            if (!source_history_number(value, 0, opt == 20 ? &r->after : &r->before)) return false;
            continue;
        case 22:
            if (!log || h->upstream || !(h->upstream = resolve(h, value))) return false;
            continue;
        }
        if (*s == '-') {
            if (opt != 23) value = !strcmp(s, "-n") ? args[++i] : s + 1 + (s[1] == 'n');
            if (!source_history_number(value, 0, &r->limit) || r->limit > INT_MAX)
                return false;
        } else {
            if (!explicit_end && !access(s, F_OK))
                return false;
            char *dots = strstr(args[i], "..");
            if (dots) {
                if ((size_t)(dots - s) >= SOURCE_PATH_MAX) return false;
                bool symmetric = dots[2] == '.';
                if (symmetric && negative)
                    return false;
                r->symmetric |= symmetric;
                *dots = 0;
                bool ok = tip(h, r, s, !negative);
                *dots = '.';
                if (!ok || !tip(h, r, dots + 2 + symmetric, negative))
                    return false;
            } else if (!tip(h, r, *s == '^' ? s + 1 : s, negative != (*s == '^')))
                return false;
        }
    }
    if ((r->symmetric || r->split || r->left || r->right) &&
        (r->tips.len != 1 || r->excluded.len != 1 || (r->right && r->left) || (log && r->split)))
        return false;
    if (h->upstream && (!r->pretty || strcmp(r->pretty, "%H%x00%s%x00%an%x00%at")))
        return false;
    if (!r->tips.len && !r->excluded.len && (!log || !tip(h, r, "HEAD", false)))
        return false;
    if (log && h->format == IDS) {
        if (!r->paths || source_joined_stat(h->repo.top_level, ".mailmap", NULL, false)) return false;
        h->format = MEDIUM;
    }
    return true;
}

static SOURCE_COLD bool settings(hist_cfg *cfg, const char *path, unsigned depth, bool conditional) {
    uint8_t *raw;
    size_t len;
    int rc = source_read_entire_file(path, &raw, &len);
    if (rc)
        return rc == SOURCE_ERR_NOTFOUND;
    source_config_cursor it = {.next = (char *)raw};
    bool ok = depth <= 10 && !memchr(raw, 0, len);
    while (ok) {
        ok = source_config_read(&it);
        if (!ok || !it.key) break;
        const char *section = it.section, *k = it.key, *val = it.value;
        bool has_sub = it.sub != NULL;
        if (!section || strchr(section, '.')) {
            ok = false;
            break;
        }
        static const char keys[] =
            "include.path\0core.abbrev\0i18n.commitencoding\0i18n.logoutputencoding\0"
            "core.repositoryformatversion\0extensions.objectformat\0extensions.refstorage\0"
            "extensions.worktreeconfig\0extensions.relativeworktrees\0log.decorate\0log.showsignature\0core.bare\0core.worktree\0";
        char key[128];
        int index = -1;
        if (has_sub) {
            if (source_str_eq_ci(section, "includeif") && source_str_eq_ci(k, "path"))
                index = 0;
        } else {
            snprintf(key, sizeof(key), "%s.%s", section, k);
            index = source_word_index_ci(key, keys);
        }
        if (index == 0) {
            char dir[SOURCE_PATH_MAX], file[SOURCE_PATH_MAX];
            ok = val && !source_path_dirname(path, dir, sizeof(dir)) &&
                 source_resolve_tilde_path(val, dir, true, file, sizeof(file)) &&
                 settings(cfg, file, depth + 1, conditional || has_sub);
        } else if (index == 1) {
            uint64_t n = 0;
            if (conditional || !val || !*val || !strcmp(val, "0"))
                ok = false;
            else if (source_str_eq_ci(val, "auto")) {
                cfg->abbrev = 0;
            } else if (source_parse_git_bool(val, false) == 0) {
                cfg->abbrev = SIZE_MAX;
            } else if (source_history_number(val, 0, &n) && n >= 4 && n <= SOURCE_OID_MAX_HEXSZ) {
                cfg->abbrev = (size_t)n;
            } else {
                ok = false;
            }
        } else if (index == 2 || index == 3) {
            ok = val && source_word_index_ci(val, "utf-8\0utf8\0") >= 0;
        } else if (index == 4) {
            if (conditional || !val || (*val != '0' && *val != '1') || val[1])
                ok = false;
            else
                cfg->repo_fmt_ver = val[0] - '0';
        } else if (index == 5) {
            int alg = val ? source_word_index_ci(val, "sha1\0sha256\0") : -1;
            ok = !conditional && alg >= 0;
            cfg->hash_alg = alg ? SOURCE_HASH_SHA256 : SOURCE_HASH_SHA1;
            cfg->requires_v1 = true;
        } else if (index == 6) {
            ok = !conditional && val && source_str_eq_ci(val, "files");
            cfg->requires_v1 = true;
        } else if (index == 7 || index == 8 || index == 11) {
            int b = val ? source_parse_git_bool(val, false) : 1;
            ok = !conditional && b >= 0;
            if (index == 7)
                cfg->worktree_config = b > 0;
            else if (index == 11)
                cfg->bare = b > 0;
            else
                cfg->requires_v1 = true;
        } else if (index < 0) {
            ok = (has_sub || !source_str_eq_ci(section, "extensions")) &&
                 (!source_str_eq_ci(section, "color") || !val || !source_str_eq_ci(val, "always"));
        } else {
            ok = false;
        }
    }
    free(raw);
    return ok;
}

static SOURCE_COLD bool joined_settings(hist_cfg *cfg, const char *dir, const char *name) {
    char path[SOURCE_PATH_MAX];
    return !source_path_join(path, sizeof(path), dir, name) && settings(cfg, path, 0, false);
}

static SOURCE_COLD bool load_config(history *h, hist_cfg *cfg) {
    char path[SOURCE_PATH_MAX];
    const char *nosys = source_getenv_nonempty("GIT_CONFIG_NOSYSTEM");
    if (!nosys || !source_config_parse_bool(nosys, false)) {
        const char *sys = getenv("GIT_CONFIG_SYSTEM");
        if ((!sys || *sys) && !settings(cfg, sys ? sys : "/etc/gitconfig", 0, false))
            return false;
    }
    const char *global = getenv("GIT_CONFIG_GLOBAL");
    if (global) {
        if (*global && !settings(cfg, global, 0, false))
            return false;
    } else {
        if (source_xdg_git_path("config", path, sizeof(path)) && !settings(cfg, path, 0, false))
            return false;
        const char *home = getenv("HOME");
        if (home && !joined_settings(cfg, home, ".gitconfig"))
            return false;
    }
    if (!joined_settings(cfg, h->repo.common_dir, "config"))
        return false;
    if (cfg->requires_v1 && !cfg->repo_fmt_ver)
        return false;
    if (cfg->worktree_config && !joined_settings(cfg, h->repo.git_dir, "config.worktree"))
        return false;
    size_t full = source_oid_hexsz(cfg->hash_alg);
    h->abbrev = cfg->abbrev == SIZE_MAX ? full : cfg->abbrev;
    return h->abbrev <= full;
}

static SOURCE_COLD bool missing_file(const char *dir, const char *name) {
    return !source_joined_stat(dir, name, NULL, false) && errno == ENOENT;
}

static SOURCE_COLD int peel(source_odb *odb, source_oid *id, int want) {
    for (unsigned depth = 0; depth < 16; depth++) {
        source_obj_type type;
        int rc = source_odb_read_header(odb, id, &type);
        if (rc)
            return rc;
        if (type != SOURCE_OBJ_TAG) {
            if (!want || (int)type == want)
                return 0;
            if (want != SOURCE_OBJ_TREE || type != SOURCE_OBJ_COMMIT)
                return SOURCE_ERR_NOTFOUND;
        }
        uint8_t *raw;
        size_t len;
        rc = source_odb_read(odb, id, &type, &raw, &len);
        if (rc)
            return rc;
        const uint8_t *p = raw;
        bool ok = source_refs_take_oid(odb, &p, &len, type == SOURCE_OBJ_TAG ? "object " : "tree ", id);
        free(raw);
        if (!ok)
            return SOURCE_ERR_FORMAT;
    }
    return SOURCE_ERR_UNSUPPORTED;
}

static SOURCE_COLD int emit_line(history *h, const char *value) {
    return source_buf_appendf(&h->out, "%s\n", value);
}

static SOURCE_COLD int verify_rev(history *h, const char *spec, bool quiet, size_t width) {
    size_t n = strcspn(spec, "^~");
    int want = source_word_index(spec + n, "^{}\0^{commit}\0^{tree}\0");
    source_oid id;
    int rc = 0;
    if (spec[n] && want < 0) {
        commit *c = source_graph_open(h) ? resolve(h, spec) : NULL;
        if (!c)
            return -1;
        id = c->oid;
    } else {
        rc = *spec == '-' ? SOURCE_ERR_NOTFOUND : resolve_ref(h, spec, n, &id, true);
        if (!rc && spec[n])
            rc = peel(&h->odb, &id, want);
    }
    if (!rc)
        return source_history_id(h, &id, width) ? source_buf_append_ch(&h->out, '\n') : -1;
    if (rc != SOURCE_ERR_NOTFOUND && (rc != SOURCE_ERR_EXISTS || spec[n]))
        return -1;
    if (quiet)
        return 1;
    fputs("fatal: Needed a single revision\n", stderr);
    return 128;
}

static SOURCE_COLD const char *short_ref(history *h, const char *ref) {
    if (strncmp(ref, "refs/", 5))
        return ref;
    ref += 5;
    const char *name = ref;
    source_history_prefix(&name, "heads/\0remotes/\0tags/\0");
    return scan_refs(h, name, NULL, false) == SOURCE_ERR_NOTFOUND ? name : ref;
}

static SOURCE_COLD int rev_parse(history *h, char **args, bool bare) {
    const source_repo *repo = &h->repo;
    const char *root = repo->is_bare ? repo->git_dir : repo->top_level;
    char cwd[SOURCE_PATH_MAX], ref[SOURCE_PATH_MAX];
    bool verify = false, quiet = false, abbrev = false;
    size_t width = SIZE_MAX;
    if (!*args || !getcwd(cwd, sizeof(cwd)))
        return -1;
    bool linked = strcmp(repo->git_dir, repo->common_dir) != 0;
    bool inside = !repo->is_bare && (!bare || linked);
    size_t root_len = strlen(root);
    const char *suffix = cwd + root_len;
    bool at_root = !*suffix;
    for (; *args; args++) {
        static const char options[] = "--verify\0--quiet\0-q\0--end-of-options\0--show-toplevel\0--git-dir\0"
                                      "--git-common-dir\0--is-inside-work-tree\0--is-bare-repository\0"
                                      "--abbrev-ref\0--symbolic-full-name\0--short\0--show-prefix\0"
                                      "--show-cdup\0--is-inside-git-dir\0--absolute-git-dir\0";
        const char *out, *value = *args;
        int opt = source_history_prefix(&value, "--short=\0") == 0 ? 16 : source_word_index(*args, options);
        switch (opt) {
        case 11:
        case 16:
            width = h->abbrev;
            if (opt == 16) {
                long n = strtol(value, NULL, 10);
                width = n < 4 ? 4 : (size_t)n;
            }
            verify = true;
            continue;
        case 0: verify = true; continue;
        case 1:
        case 2: quiet = true; continue;
        case 3:
        case -1:
            args += opt == 3;
            if (!verify || !*args || args[1] || h->out.len || (opt < 0 && **args == '-'))
                return -1;
            return verify_rev(h, *args, quiet, width);
        case 4:
            if (!inside) {
                fputs("fatal: this operation must be run in a work tree\n", stderr);
                return 128;
            }
            out = root;
            break;
        case 5:
        case 6:
        case 13:
            if (opt == 13) {
                if (!inside) continue;
                out = "";
            } else {
                out = opt == 5 ? repo->git_dir : repo->common_dir;
                if (linked || (!at_root && (opt == 5 || repo->is_bare))) break;
                if (!repo->is_bare && strcmp(repo->git_dir + root_len, "/.git")) return -1;
                out = repo->is_bare ? "." : ".git";
            }
            for (const char *s = suffix; *s; s++)
                if (*s == '/' && source_buf_append_str(&h->out, "../")) return -1;
            break;
        case 7:
        case 8:
        case 14:
            out = (opt == 7 ? inside : opt == 14 ? repo->is_bare : bare && !inside) ? "true" : "false";
            break;
        case 12:
            if (inside && !at_root && source_buf_appendf(&h->out, "%s/", suffix + 1)) return -1;
            out = "";
            break;
        case 15:
            out = repo->git_dir;
            break;
        default: {
            if (!args[1] || strcmp(*++args, "HEAD"))
                return -1;
            source_oid id;
            int rc = source_refs_read_head(repo->git_dir, repo->common_dir, h->odb.hash_alg, &id, ref, sizeof(ref));
            if (rc == SOURCE_ERR_NOTFOUND && !args[1]) {
                if (emit_line(h, "HEAD"))
                    return -1;
                fputs("fatal: ambiguous argument 'HEAD': unknown revision or path not in the working tree.\n"
                      "Use '--' to separate paths from revisions, like this:\n"
                      "'git <command> [<revision>...] -- [<file>...]'\n", stderr);
                return 128;
            }
            if (rc)
                return -1;
            out = *ref ? ref : "HEAD";
            abbrev |= opt == 9;
            if (abbrev)
                out = short_ref(h, out);
        }
        }
        if (emit_line(h, out))
            return -1;
    }
    return verify ? -1 : 0;
}

static SOURCE_COLD int symbolic_ref(history *h, const char *name, bool shorten, bool quiet) {
    char ref[SOURCE_PATH_MAX];
    const char *target = name;
    for (unsigned depth = 0; depth < 16; depth++) {
        if (strcmp(target, "HEAD") && !source_refs_is_valid_branch_name(target))
            return -1;
        const char *p = target;
        int kind = source_history_prefix(&p, "refs/worktree/\0refs/bisect/\0refs/rewritten/\0refs/\0");
        const char *dir = kind == 3 ? h->repo.common_dir : h->repo.git_dir;
        if (!source_read_symref_joined(dir, target, ref, sizeof(ref))) {
            if (!depth) {
                if (quiet)
                    return 1;
                fprintf(stderr, "fatal: ref %s is not a symbolic ref\n", name);
                return 128;
            }
            return emit_line(h, shorten ? short_ref(h, target) : target);
        }
        target = ref;
    }
    return -1;
}

static SOURCE_COLD int ref_query(history *h, char **args, bool show) {
    bool quiet = false, shorten = false, verify = false;
    while (*args && **args == '-') {
        int opt = source_word_index(*args++, "-q\0--quiet\0--short\0--verify\0--\0");
        if (opt == 4)
            break;
        if (opt < 0 || (show ? opt == 2 : opt == 3))
            return -1;
        quiet |= opt < 2;
        shorten |= opt == 2;
        verify |= opt == 3;
    }
    if (!*args || **args == '-')
        return -1;
    if (!show)
        return args[1] ? -1 : symbolic_ref(h, *args, shorten, quiet);
    if (!verify)
        return -1;
    for (; *args; args++) {
        const char *name = *args;
        source_oid id;
        if ((name[strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZ_")] &&
             (strncmp(name, "refs/", 5) || !source_refs_is_valid_branch_name(name))) ||
            read_ref(h, name, &id)) {
            if (quiet)
                return 1;
            fprintf(stderr, "fatal: '%s' - not a valid ref\n", name);
            return 128;
        }
        char hex[SOURCE_OID_MAX_HEXSZ + 1];
        source_oid_to_hex(&id, hex);
        source_obj_type type;
        if (source_odb_index(&h->odb))
            return -1;
        if (source_odb_read_header(&h->odb, &id, &type) == SOURCE_ERR_NOTFOUND) {
            fprintf(stderr, "fatal: git show-ref: bad ref %s (%s)\n", name, hex);
            return 128;
        }
        if (!quiet && source_buf_appendf(&h->out, "%s %s\n", hex, name))
            return -1;
    }
    return 0;
}

static SOURCE_COLD int command(history *h, char **args) {
    int which = source_word_index(*args, "show-ref\0symbolic-ref\0rev-parse\0check-ref-format\0");
    if (which == 3) {
        const char *name = args[1];
        if (!name)
            return -1;
        if (!strcmp(name, "--")) {
            fputs("usage: git check-ref-format [--normalize] [<options>] <refname>\n"
                  "   or: git check-ref-format --branch <branchname-shorthand>\n", stderr);
            return 129;
        }
        if (*name == '-' || args[2])
            return -1;
        return !strchr(name, '/') || !source_refs_is_valid_branch_name(name);
    }
    if (source_env_any("GIT_NO_REPLACE_OBJECTS\0GIT_OBJECT_DIRECTORY\0GIT_GRAFT_FILE\0GIT_SHALLOW_FILE\0"
                       "GIT_CONFIG_PARAMETERS\0GIT_REPLACE_REF_BASE\0GIT_PAGER_IN_USE\0") ||
        source_repo_env() || !source_safe_config_keys(false) || source_repo_discover(NULL, &h->repo))
        return -1;
    const char *common = h->repo.common_dir;
    if (!missing_file(common, "reftable") ||
        ((unsigned)which >= 2 && (!missing_file(common, "shallow") || !missing_file(common, "info/grafts"))))
        return -1;
    hist_cfg cfg = {.hash_alg = SOURCE_HASH_SHA1, .bare = h->repo.is_bare};
    if (!load_config(h, &cfg) || source_odb_prepare(&h->odb, common, cfg.hash_alg))
        return -1;
    query r = {0};
    list rows = {0};
    int result = -1;
    if ((unsigned)which < 2)
        result = ref_query(h, args + 1, which == 0);
    else if (which == 2)
        result = rev_parse(h, args + 1, cfg.bare);
    else if (source_graph_open(h) && parse(h, &r, args))
        result = execute(h, &r, &rows);
    for (size_t i = 0; i < rows.len; i++) {
        commit *c = rows.items[i];
        if (c->record && c->text)
            free(c->text->data);
    }
    free(rows.items);
    free(r.tips.items);
    free(r.excluded.items);
    source_graph_close(h);
    source_odb_close(&h->odb);
    return result;
}

SOURCE_COLD int source_history_main(char **args) {
    history h = {.arena.default_block_size = 16384};
    int result = command(&h, args);
    if (result >= 0 && h.out.len && source_write_all(STDOUT_FILENO, h.out.data, h.out.len))
        result = 128;
    source_buf_free(&h.out);
    return result;
}
