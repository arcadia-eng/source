#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "history.h"
#include "config.h"
#include "refs.h"
#include "sync.h"
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    commit *node;
    size_t order;
} item;

typedef struct {
    item *items;
    size_t len, cap, serial, active;
    bool display, merge;
} queue;

typedef struct {
    commit **items;
    size_t len, cap;
} list;

typedef struct {
    list tips, excluded;
    bool first, reverse, ancestor;
    uint64_t limit, after, before;
} query;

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
    return q->merge ? !(c->marks & STALE) : c->marks == POSITIVE;
}

static bool push(queue *q, commit *c, unsigned marks) {
    if (q->display ? c->seen : (c->marks & marks) == marks)
        return true;
    if (c->queued && active(q, c))
        q->active--;
    c->marks |= marks;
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
    uint32_t level = 0;
    while (q->len && (q->active || q->items[0].node->generation == level)) {
        commit *c = pop(q);
        level = c->generation;
        unsigned marks = c->marks;
        if (q->merge && marks == (POSITIVE | NEGATIVE)) {
            if (!append(bases, c))
                return false;
            marks = STALE;
        }
        if (!q->merge && marks == (POSITIVE | NEGATIVE))
            marks = NEGATIVE;
        if (!source_graph_load(h, c))
            return false;
        for (size_t i = 0; i < c->count; i++) {
            if (r->first && i && marks == POSITIVE)
                break;
            if (!push(q, c->parents[i], marks))
                return false;
        }
    }
    return true;
}

static bool membership(history *h, commit *tip, list *rows, queue *q) {
    uint32_t min = UINT32_MAX;
    for (size_t i = 0; i < rows->len; i++)
        if (rows->items[i]->generation < min)
            min = rows->items[i]->generation;
    if (!push(q, tip, PUSHED))
        return false;
    while (q->len && !(rows->len == 1 && (rows->items[0]->marks & PUSHED))) {
        commit *c = pop(q);
        if (c->generation < min || (c->generation == min && min < 0x3fffffff))
            break;
        if (!source_graph_load(h, c))
            return false;
        for (size_t i = 0; i < c->count; i++)
            if (!push(q, c->parents[i], PUSHED))
                return false;
    }
    return true;
}

static bool enqueue(history *h, queue *q, commit *c) {
    if (c->marks & NEGATIVE)
        return true;
    return (c->record || source_graph_load(h, c)) && push(q, c, 0);
}

static bool display(history *h, query *r, queue *q, list *rows) {
    for (size_t i = 0; i < r->tips.len; i++)
        if (!enqueue(h, q, r->tips.items[i]))
            return false;
    while (q->len && rows->len < r->limit) {
        commit *c = pop(q);
        if (c->date < r->after)
            continue;
        if (c->date <= r->before && !append(rows, c))
            return false;
        if (rows->len == r->limit)
            break;
        if (!source_graph_load(h, c))
            return false;
        for (size_t i = 0; i < c->count && (!r->first || !i); i++)
            if (!enqueue(h, q, c->parents[i]))
                return false;
    }
    return true;
}

static int emit_id(history *h, commit *c) {
    char hex[SOURCE_OID_MAX_HEXSZ + 1];
    source_oid_to_hex(&c->oid, hex);
    return source_buf_appendf(&h->out, "%s\n", hex);
}

static int execute(history *h, query *r, list *rows) {
    if (h->format == BASE) {
        commit *a = r->tips.items[0], *b = r->excluded.items[0];
        for (size_t side = 0; side < 2; side++) {
            commit *goal = side ? a : b;
            commit *c = side ? b : a;
            for (size_t i = 0; i < h->used; i++) {
                if (c == goal)
                    return r->ancestor ? !side && a != b : emit_id(h, goal);
                if (!c->loaded || !c->count)
                    break;
                c = c->parents[0];
            }
        }
    }
    if (r->ancestor) {
        queue q = {0};
        bool ok = membership(h, r->excluded.items[0], &r->tips, &q);
        clear(&q);
        return ok ? !(r->tips.items[0]->marks & PUSHED) : -1;
    }
    size_t count = 0;
    if (r->excluded.len || (h->format == COUNT && r->limit == UINT64_MAX)) {
        queue q = {.merge = h->format == BASE};
        bool ok = paint(h, r, &q, rows);
        clear(&q);
        if (!ok)
            return -1;
        if (q.merge) {
            commit *best = NULL;
            bool tied = false;
            for (size_t i = 0; i < rows->len; i++) {
                commit *c = rows->items[i];
                if (c->marks & STALE || (best && c->date < best->date))
                    continue;
                tied = best && c->date == best->date;
                best = c;
            }
            return tied ? -1 : best ? emit_id(h, best) : 1;
        }
        if (h->format == COUNT) {
            for (size_t i = 0; i < h->capacity && count < r->limit; i++)
                if (h->table[i] && h->table[i]->marks == POSITIVE)
                    count++;
            return source_buf_appendf(&h->out, "%zu\n", count);
        }
    }
    queue q = {.display = true};
    bool ok = display(h, r, &q, rows);
    clear(&q);
    if (!ok)
        return -1;
    if (h->format == COUNT)
        return source_buf_appendf(&h->out, "%zu\n", rows->len);
    for (size_t i = 0, j = rows->len; r->reverse && i + 1 < j; i++) {
        commit *tmp = rows->items[i];
        rows->items[i] = rows->items[--j];
        rows->items[j] = tmp;
    }
    if (h->format == IDS) {
        for (size_t i = 0; i < rows->len; i++)
            if (emit_id(h, rows->items[i]))
                return -1;
        return 0;
    }
    if (h->upstream && rows->len) {
        queue flags = {0};
        ok = membership(h, h->upstream, rows, &flags);
        clear(&flags);
    }
    return ok && source_history_log(h, rows->items, rows->len) ? 0 : -1;
}

static bool number(const char *s, uint64_t *n) {
    if (!s || !*s || s[strspn(s, "0123456789")])
        return false;
    *n = strtoull(s, NULL, 10);
    return *n < UINT64_MAX;
}

static bool resolve_ref(history *h, const char *name, source_oid *oid) {
    source_hash_alg alg = h->odb.hash_alg;
    const char *git = h->repo.git_dir, *common = h->repo.common_dir;
    if (!strcmp(name, "HEAD"))
        return !source_refs_read_head(git, common, alg, oid, NULL, 0);
    if (!source_oid_from_hex(name, strlen(name), alg, oid))
        return true;
    if (!source_refs_is_valid_branch_name(name))
        return false;
    if (!strncmp(name, "refs/", 5))
        return !source_refs_resolve_ref(git, common, alg, name, oid);
    const char *prefix[] = {"refs/", "refs/tags/", "refs/heads/", "refs/remotes/"};
    bool found = false;
    for (size_t i = 0; i < sizeof(prefix) / sizeof(*prefix); i++) {
        char ref[SOURCE_PATH_MAX];
        source_oid id;
        if (source_path_join(ref, sizeof(ref), prefix[i], name))
            return false;
        int rc = source_refs_resolve_ref(git, common, alg, ref, &id);
        if (!rc) {
            if (found)
                return false;
            found = true;
            *oid = id;
        } else if (rc != SOURCE_ERR_NOTFOUND)
            return false;
    }
    return found;
}

static commit *resolve(history *h, const char *spec) {
    char name[SOURCE_PATH_MAX];
    size_t n = strcspn(spec, "^~");
    if (!n || n >= sizeof(name))
        return NULL;
    memcpy(name, spec, n);
    name[n] = 0;
    source_oid id;
    if (!resolve_ref(h, name, &id))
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
            count = strtoull(s, &end, 10);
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

static bool tip(history *h, query *r, const char *s, bool negative) {
    commit *c = resolve(h, s);
    return c && append(negative ? &r->excluded : &r->tips, c);
}

static bool parse(history *h, query *r, char **args) {
    if (!strcmp(*args, "merge-base")) {
        h->format = BASE;
        args++;
        if (*args && !strcmp(*args, "--is-ancestor")) {
            r->ancestor = true;
            args++;
        }
        return args[0] && args[1] && !args[2] &&
               tip(h, r, args[0], false) && tip(h, r, args[1], true);
    }
    bool log = !strcmp(*args, "log"), negative = false;
    if (log && isatty(STDOUT_FILENO))
        return false;
    if (log)
        h->cache_left = 8 * 1024 * 1024;
    r->limit = r->before = UINT64_MAX;
    bool explicit_end = false;
    for (size_t i = 1; args[i]; i++)
        explicit_end |= !strcmp(args[i], "--");
    for (size_t i = 1; args[i]; i++) {
        const char *s = args[i];
        if (!strcmp(s, "--")) {
            if (args[i + 1])
                return false;
            break;
        }
        if (!strcmp(s, "--first-parent"))
            r->first = true;
        else if (!strcmp(s, "--reverse"))
            r->reverse = true;
        else if (!strcmp(s, "--not"))
            negative = !negative;
        else if (!log && !strcmp(s, "--count"))
            h->format = COUNT;
        else if (log && !strcmp(s, "-z"))
            h->zero = true;
        else if (log && h->format == IDS && !strcmp(s, "--oneline"))
            h->format = ONELINE;
        else if (log && h->format == IDS && !strcmp(s, "--format=raw"))
            h->format = RAW;
        else if (log && h->format == IDS && !strcmp(s, "--format=%H%x00%s%x00%an%x00%at"))
            h->format = REVIEW;
        else if (log && !strncmp(s, "--upstream=", 11)) {
            if (h->upstream || !(h->upstream = resolve(h, s + 11)))
                return false;
        } else if (log && (!strncmp(s, "--max-age=", 10) || !strncmp(s, "--min-age=", 10))) {
            if (!number(s + 10, s[3] == 'a' ? &r->after : &r->before))
                return false;
        } else if (*s == '-') {
            const char *value = !strcmp(s, "-n") ? args[++i] :
                                !strncmp(s, "--max-count=", 12) ? s + 12 : s + 1;
            if (!number(value, &r->limit) || r->limit > INT_MAX)
                return false;
        } else {
            if (!explicit_end && !access(s, F_OK))
                return false;
            const char *dots = strstr(s, "..");
            if (dots) {
                char left[SOURCE_PATH_MAX];
                if (dots == s || (size_t)(dots - s) >= sizeof(left) || dots[2] == '.')
                    return false;
                memcpy(left, s, (size_t)(dots - s));
                left[dots - s] = 0;
                if (!tip(h, r, left, !negative) || !tip(h, r, dots + 2, negative))
                    return false;
            } else if (!tip(h, r, *s == '^' ? s + 1 : s, negative != (*s == '^')))
                return false;
        }
    }
    if (h->upstream && h->format != REVIEW)
        return false;
    if (!r->tips.len && !r->excluded.len && (!log || !tip(h, r, "HEAD", false)))
        return false;
    return !log || h->format != IDS;
}

static bool settings(history *h, const char *path, unsigned depth, bool conditional) {
    uint8_t *raw;
    size_t len;
    int rc = source_read_entire_file(path, &raw, &len);
    if (rc)
        return rc == SOURCE_ERR_NOTFOUND;
    char *save = NULL, *section = NULL;
    bool ok = depth <= 10 && !memchr(raw, 0, len);
    for (char *p = strtok_r((char *)raw, "\n", &save); ok && p; p = strtok_r(NULL, "\n", &save)) {
        p += strspn(p, " \t");
        if (*p == '[') {
            section = p + 1;
            char *end = strchr(section, ']');
            ok = end && !end[1 + strspn(end + 1, " \t\r")];
            section[strcspn(section, " \t]")] = 0;
            continue;
        }
        if (!section || !*p || *p == '#' || *p == ';')
            continue;
        char *value = p + strcspn(p, "= \t\r");
        if (*value) {
            *value++ = 0;
            value += strspn(value, " \t=\"");
            value[strcspn(value, "\"#;\r")] = 0;
            source_trim_ws_end(value);
        }
        static const char keys[] =
            "include.path\0includeif.path\0core.abbrev\0i18n.commitencoding\0i18n.logoutputencoding\0"
            "core.repositoryformatversion\0extensions.objectformat\0extensions.refstorage\0"
            "extensions.worktreeconfig\0extensions.relativeworktrees\0log.decorate\0log.showsignature\0";
        char key[128];
        snprintf(key, sizeof(key), "%s.%s", section, p);
        int index = source_word_index_ci(key, keys);
        if (index == 0 || index == 1) {
            char dir[SOURCE_PATH_MAX], file[SOURCE_PATH_MAX];
            ok = !source_path_dirname(path, dir, sizeof(dir)) &&
                 source_resolve_tilde_path(value, dir, true, file, sizeof(file)) &&
                 settings(h, file, depth + 1, conditional || index);
        } else if (index == 2) {
            uint64_t n = 0;
            if (conditional || !*value || !strcmp(value, "0"))
                ok = false;
            else if (source_str_eq_ci(value, "auto"))
                h->abbrev = 0;
            else {
                size_t full = source_oid_hexsz(h->odb.hash_alg);
                ok = source_parse_git_bool(value, false) ? number(value, &n) && n >= 4 && n <= full : (n = full);
                h->abbrev = n;
            }
        } else if (index >= 3 && index <= 7) {
            static const char *const allowed[] = {"utf-8\0utf8\0", "utf-8\0utf8\0", "0\0001\0", "sha1\0sha256\0", "files\0"};
            ok = source_word_index_ci(value, allowed[index - 3]) >= 0;
        } else if (index < 0) {
            ok = !source_str_eq_ci(section, "extensions") &&
                 (!source_str_eq_ci(section, "color") || !source_str_eq_ci(value, "always"));
        } else {
            ok = index < 10;
        }
    }
    free(raw);
    return ok;
}

static bool supported(history *h, bool worktree) {
    char path[SOURCE_PATH_MAX];
    const char *system = getenv("GIT_CONFIG_SYSTEM"), *global = getenv("GIT_CONFIG_GLOBAL");
    if (!getenv("GIT_CONFIG_NOSYSTEM") && !settings(h, system ? system : "/etc/gitconfig", 0, false))
        return false;
    if (global) {
        if (!settings(h, global, 0, false))
            return false;
    } else {
        if (source_xdg_git_path("config", path, sizeof(path)) && !settings(h, path, 0, false))
            return false;
        if (getenv("HOME") && (source_path_join(path, sizeof(path), getenv("HOME"), ".gitconfig") ||
                               !settings(h, path, 0, false)))
            return false;
    }
    return !source_path_join(path, sizeof(path), h->repo.common_dir, "config") && settings(h, path, 0, false) &&
           (!worktree || (!source_path_join(path, sizeof(path), h->repo.git_dir, "config.worktree") &&
                          settings(h, path, 0, false)));
}

static int command(history *h, char **args) {
    if (source_env_any("GIT_NO_REPLACE_OBJECTS\0GIT_OBJECT_DIRECTORY\0GIT_GRAFT_FILE\0GIT_SHALLOW_FILE\0"
                       "GIT_CONFIG_PARAMETERS\0GIT_REPLACE_REF_BASE\0GIT_PAGER_IN_USE\0") ||
        source_repo_env() || !source_safe_config_keys(true) || source_repo_discover(NULL, &h->repo))
        return -1;
    source_config cfg;
    struct stat st;
    const char *common = h->repo.common_dir;
    if (source_joined_stat(common, "shallow", &st, false) || errno != ENOENT ||
        source_joined_stat(common, "info/grafts", &st, false) || errno != ENOENT ||
        source_config_load(h->repo.git_dir, common, NULL, NULL, &cfg, NULL) || cfg.has_reftable ||
        source_odb_prepare(&h->odb, common, cfg.hash_alg))
        return -1;
    query r = {0};
    list rows = {0};
    int result = -1;
    if (supported(h, cfg.worktree_config) && source_graph_open(h) && parse(h, &r, args))
        result = execute(h, &r, &rows);
    free(rows.items);
    free(r.tips.items);
    free(r.excluded.items);
    source_graph_close(h);
    source_odb_close(&h->odb);
    return result;
}

int source_history_main(char **args) {
    history h = {.arena.default_block_size = 16384};
    int result = command(&h, args);
    if (!result && source_write_all(STDOUT_FILENO, h.out.data, h.out.len))
        result = 128;
    source_buf_free(&h.out);
    return result;
}
