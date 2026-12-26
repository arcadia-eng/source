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

int source_graph_count(history *h, commit **tips, size_t count);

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

typedef struct {
    list tips, excluded;
    bool first, reverse, ancestor, symmetric, split, left, right;
    uint64_t limit, after, before;
} query;

typedef struct {
    source_hash_alg hash_alg;
    size_t abbrev;
    bool worktree_config;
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
    while (q->len) {
        if (!q->active) {
            if (!q->merge && min_pos_date == UINT64_MAX)
                break;
            if (q->items[0].node->generation < 0x3fffffff)
                break;
            if (q->merge) {
                if (bases->len <= 1)
                    break;
            } else if (q->items[0].node->date < min_pos_date) {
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
            if (r->first && i && marks == POSITIVE)
                break;
            commit *p = c->parents[i];
            if ((p->marks & marks) == marks)
                continue;
            if (!q->merge && marks == excluded && p->marks && active(q, p))
                slop = 5;
            if (!p->record && !source_graph_load(h, p))
                return false;
            if (h->format == COUNT && p->date > c->date && (marks == excluded || (q->symmetric && !p->record)))
                return false;
            if (!push(q, p, marks))
                return false;
        }
    }
    return true;
}

static bool reachable(history *h, list *walk, list *targets, bool first, uint64_t limit) {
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
        if (++count == limit)
            break;
        if (targets && (c->generation < min || (c->generation == min && min < 0x3fffffff)))
            continue;
        if (!source_graph_load(h, c))
            return false;
        if (priority <= i)
            priority = i + 1;
        for (size_t j = 0; j < c->count && (!first || !j); j++) {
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
    size_t len = (size_t)c->oid.len * 2;
    hex[len] = '\n';
    return source_buf_append(&h->out, hex, len + 1);
}

static int execute(history *h, query *r, list *rows) {
    if (r->ancestor) {
        if (!reachable(h, &r->excluded, &r->tips, false, UINT64_MAX))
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
            size_t left = r->symmetric && !r->right ? q.negative : 0;
            size_t right = r->left ? 0 : q.positive;
            if (r->split)
                return source_buf_appendf(&h->out, "%zu\t%zu\n", left, right);
            size_t count = left + right;
            if (count > r->limit)
                count = (size_t)r->limit;
            return source_buf_appendf(&h->out, "%zu\n", count);
        }
    }
    if (h->format == COUNT && !r->first && r->limit == UINT64_MAX)
        return source_graph_count(h, r->tips.items, r->tips.len);
    if (h->format == COUNT)
        return reachable(h, &r->tips, NULL, r->first, r->limit) ? 0 : -1;
    queue q = {.display = true};
    bool ok = display(h, r, &q, rows);
    clear(&q);
    if (!ok)
        return -1;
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
        h->cache_left = 0;
        r->excluded.len = 0;
        ok = append(&r->excluded, h->upstream) && reachable(h, &r->excluded, rows, false, UINT64_MAX);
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
    static const char *const prefixes[] = {
        NULL, "refs", "refs/tags", "refs/heads", "refs/remotes", "refs/remotes"
    };
    bool found = false;
    size_t first = name[strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZ_")] ? 1 : 0;
    for (size_t i = first; i < sizeof(prefixes) / sizeof(*prefixes); i++) {
        char ref[SOURCE_PATH_MAX];
        source_oid id;
        if ((i && source_path_join(ref, sizeof(ref), prefixes[i], name)) ||
            (i == 5 && source_path_join(ref, sizeof(ref), ref, "HEAD")))
            return false;
        int rc = source_refs_resolve_ref(git, common, alg, i ? ref : name, &id);
        if (rc == SOURCE_ERR_NOTFOUND)
            continue;
        if (rc || found)
            return false;
        *oid = id;
        found = true;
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
        return args[0] && args[1] && !args[2] && args[0][0] != '-' && args[1][0] != '-' &&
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
        static const char options[] = "--\0--first-parent\0--reverse\0--not\0--count\0-z\0"
                                      "--oneline\0--format=raw\0--format=%H%x00%s%x00%an%x00%at\0"
                                      "--left-right\0--left-only\0--right-only\0";
        int opt = *s == '-' ? source_word_index(s, options) : -1;
        switch (opt) {
        case 0:
            if (args[i + 1]) return false;
            continue;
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
        case 6:
        case 7:
        case 8:
            if (!log || h->format != IDS) return false;
            h->format = opt == 6 ? ONELINE : opt == 7 ? RAW : REVIEW;
            continue;
        case 9: r->split = true; continue;
        case 10: r->left = true; continue;
        case 11: r->right = true; continue;
        }
        if (log && !strncmp(s, "--upstream=", 11)) {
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
                if (dots == s || (size_t)(dots - s) >= sizeof(left))
                    return false;
                bool symmetric = dots[2] == '.';
                if (symmetric && negative)
                    return false;
                r->symmetric |= symmetric;
                memcpy(left, s, (size_t)(dots - s));
                left[dots - s] = 0;
                if (!tip(h, r, left, !negative) || !tip(h, r, dots + 2 + symmetric, negative))
                    return false;
            } else if (!tip(h, r, *s == '^' ? s + 1 : s, negative != (*s == '^')))
                return false;
        }
    }
    if (r->symmetric || r->split || r->left || r->right)
        return h->format == COUNT && r->tips.len == 1 && r->excluded.len == 1 &&
               !(r->right && r->left) && !r->first && r->limit == UINT64_MAX;
    if (h->upstream && h->format != REVIEW)
        return false;
    if (!r->tips.len && !r->excluded.len && (!log || !tip(h, r, "HEAD", false)))
        return false;
    return !log || h->format != IDS;
}

static char *skip_space(char *p) {
    return p + strspn(p, " \t");
}

static char *name_end(char *p) {
    return p + strspn(p, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-");
}

static bool config_value(char *p) {
    static const char escapes[] = "\\\"ntb";
    char *out = p, *trim = p;
    bool quoted = false;
    while (*p) {
        char c = *p++;
        if (c == '"') {
            quoted = !quoted;
        } else if (c == '\\') {
            const char *escape = strchr(escapes, *p);
            if (!escape || !*p)
                return false;
            p++;
            *out++ = "\\\"\n\t\b"[escape - escapes];
        } else {
            if (!quoted && (c == '#' || c == ';' || c == '\r'))
                break;
            *out++ = c;
            if (!quoted && (c == ' ' || c == '\t'))
                continue;
        }
        trim = out;
    }
    *trim = 0;
    return !quoted;
}

static bool settings(hist_cfg *cfg, const char *path, unsigned depth, bool conditional) {
    uint8_t *raw;
    size_t len;
    int rc = source_read_entire_file(path, &raw, &len);
    if (rc)
        return rc == SOURCE_ERR_NOTFOUND;
    char *section = NULL;
    bool has_sub = false;
    bool ok = depth <= 10 && !memchr(raw, 0, len);
    for (char *line = (char *)raw; ok && line;) {
        char *p = skip_space(strsep(&line, "\n"));
        if (!*p || *p == '\r' || *p == '#' || *p == ';')
            continue;
        ok = false;
        if (*p == '[') {
            section = p + 1;
            char *e = name_end(section);
            if (e == section)
                break;
            has_sub = *e == ' ' || *e == '\t';
            if (has_sub) {
                *e++ = 0;
                e = skip_space(e);
                if (*e++ != '"')
                    break;
                while (*e && *e != '"' && *e != '\r') {
                    if (*e == '\\' && (!e[1] || e[1] == '\r'))
                        break;
                    e += *e == '\\' ? 2 : 1;
                }
                if (*e++ != '"')
                    break;
            }
            if (*e != ']')
                break;
            *e++ = 0;
            ok = !e[strspn(e, " \t\r")];
            continue;
        }
        if (!section || (unsigned)((*p | 32) - 'a') >= 26)
            break;
        char *k = p, *end = name_end(k);
        char *q = skip_space(end);
        char sep = *q;
        *end = 0;
        char *val = NULL;
        if (sep == '=') {
            val = skip_space(q + 1);
            if (!config_value(val))
                break;
        } else if (sep && sep != '\r' && sep != '#' && sep != ';') {
            break;
        }
        ok = true;
        static const char keys[] =
            "include.path\0core.abbrev\0i18n.commitencoding\0i18n.logoutputencoding\0"
            "core.repositoryformatversion\0extensions.objectformat\0extensions.refstorage\0"
            "extensions.worktreeconfig\0extensions.relativeworktrees\0log.decorate\0log.showsignature\0";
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
            } else if (number(val, &n) && n >= 4 && n <= SOURCE_OID_MAX_HEXSZ) {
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
        } else if (index == 7 || index == 8) {
            int b = val ? source_parse_git_bool(val, false) : 1;
            ok = !conditional && b >= 0;
            if (index == 7)
                cfg->worktree_config = b > 0;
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

static bool load_config(history *h, hist_cfg *cfg) {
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
        if (home && (source_path_join(path, sizeof(path), home, ".gitconfig") || !settings(cfg, path, 0, false)))
            return false;
    }
    if (source_path_join(path, sizeof(path), h->repo.common_dir, "config") || !settings(cfg, path, 0, false))
        return false;
    if (cfg->requires_v1 && !cfg->repo_fmt_ver)
        return false;
    if (cfg->worktree_config &&
        (source_path_join(path, sizeof(path), h->repo.git_dir, "config.worktree") || !settings(cfg, path, 0, false)))
        return false;
    size_t full = source_oid_hexsz(cfg->hash_alg);
    h->abbrev = cfg->abbrev == SIZE_MAX ? full : cfg->abbrev;
    return h->abbrev <= full;
}

static bool missing_file(const char *dir, const char *name) {
    char path[SOURCE_PATH_MAX];
    struct stat st;
    return !source_path_join(path, sizeof(path), dir, name) && lstat(path, &st) && errno == ENOENT;
}

static int command(history *h, char **args) {
    if (source_env_any("GIT_NO_REPLACE_OBJECTS\0GIT_OBJECT_DIRECTORY\0GIT_GRAFT_FILE\0GIT_SHALLOW_FILE\0"
                       "GIT_CONFIG_PARAMETERS\0GIT_REPLACE_REF_BASE\0GIT_PAGER_IN_USE\0") ||
        source_repo_env() || !source_safe_config_keys(true) || source_repo_discover(NULL, &h->repo))
        return -1;
    const char *common = h->repo.common_dir;
    for (const char *name = "shallow\0info/grafts\0reftable\0"; *name; name += strlen(name) + 1)
        if (!missing_file(common, name))
            return -1;
    hist_cfg cfg = {.hash_alg = SOURCE_HASH_SHA1};
    if (!load_config(h, &cfg) || source_odb_prepare(&h->odb, common, cfg.hash_alg))
        return -1;
    query r = {0};
    list rows = {0};
    int result = -1;
    if (source_graph_open(h) && parse(h, &r, args))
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
