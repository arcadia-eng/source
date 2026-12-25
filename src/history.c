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

typedef struct {
    source_hash_alg hash_alg;
    size_t abbrev;
    bool abbrev_full;
    bool worktree_config;
    bool saw_ext;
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
    bool saw_pos = false;
    uint64_t min_pos_date = UINT64_MAX;
    int slop = 5;
    while (q->len) {
        if (!q->active) {
            if (!q->merge && !saw_pos)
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
        if (!q->merge && marks == POSITIVE) {
            saw_pos = true;
            if (c->date < min_pos_date)
                min_pos_date = c->date;
        }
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
            commit *p = c->parents[i];
            if ((p->marks & marks) == marks)
                continue;
            if (!q->merge && marks == NEGATIVE && p->marks == POSITIVE)
                slop = 5;
            if (!p->record && !source_graph_load(h, p))
                return false;
            if (!push(q, p, marks))
                return false;
        }
    }
    return true;
}

static bool membership(history *h, commit *tip, list *rows, queue *q) {
    size_t need = 0;
    uint32_t min = UINT32_MAX;
    for (size_t i = 0; i < rows->len; i++) {
        commit *c = rows->items[i];
        if (!(c->marks & WANT)) {
            c->marks |= WANT;
            need++;
        }
        if (c->generation < min)
            min = c->generation;
    }
    if (!need)
        return true;
    if (tip->marks & WANT)
        need--;
    if (!push(q, tip, PUSHED))
        return false;
    while (q->len && need) {
        commit *c = pop(q);
        if (c->generation < min || (c->generation == min && min < 0x3fffffff))
            break;
        if (!source_graph_load(h, c))
            return false;
        for (size_t i = 0; i < c->count; i++) {
            commit *p = c->parents[i];
            bool hit = (p->marks & (WANT | PUSHED)) == WANT;
            if (!push(q, p, PUSHED))
                return false;
            if (hit) {
                if (!--need)
                    return true;
                if (p->generation == min) {
                    min = UINT32_MAX;
                    for (size_t j = 0; j < rows->len; j++)
                        if (!(rows->items[j]->marks & PUSHED) && rows->items[j]->generation < min)
                            min = rows->items[j]->generation;
                }
            }
        }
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
    return source_buf_append(&h->out, hex, (size_t)c->oid.len * 2) ||
           source_buf_append_ch(&h->out, '\n');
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

static bool is_pseudoref_name(const char *s) {
    if (!*s)
        return false;
    for (; *s; s++)
        if (!((*s >= 'A' && *s <= 'Z') || *s == '_'))
            return false;
    return true;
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
    bool found = false;
    if (is_pseudoref_name(name)) {
        source_oid id;
        int rc = source_refs_resolve_ref(git, common, alg, name, &id);
        if (!rc) {
            found = true;
            *oid = id;
        } else if (rc != SOURCE_ERR_NOTFOUND)
            return false;
    }
    const char *prefix[] = {"refs/", "refs/tags/", "refs/heads/", "refs/remotes/"};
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
    char remote_head[SOURCE_PATH_MAX];
    source_oid id;
    if (snprintf(remote_head, sizeof(remote_head), "refs/remotes/%s/HEAD", name) >= (int)sizeof(remote_head))
        return false;
    int rc = source_refs_resolve_ref(git, common, alg, remote_head, &id);
    if (!rc) {
        if (found)
            return false;
        found = true;
        *oid = id;
    } else if (rc != SOURCE_ERR_NOTFOUND)
        return false;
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

static bool is_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static bool is_name_char(char c) {
    return is_alpha(c) || (c >= '0' && c <= '9') || c == '-';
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
        char *nl = strchr(line, '\n');
        if (nl)
            *nl++ = 0;
        char *p = line + strspn(line, " \t");
        line = nl;
        if (!*p || *p == '\r' || *p == '#' || *p == ';')
            continue;
        if (*p == '[') {
            char *sec = p + 1, *e = sec;
            while (is_name_char(*e))
                e++;
            if (e == sec) {
                ok = false;
                break;
            }
            if (*e == ']') {
                has_sub = false;
                *e++ = 0;
            } else if (*e == ' ' || *e == '\t') {
                has_sub = true;
                *e++ = 0;
                e += strspn(e, " \t");
                if (*e++ != '"') {
                    ok = false;
                    break;
                }
                while (*e && *e != '"' && *e != '\r') {
                    if (*e == '\\' && (!e[1] || e[1] == '\r')) {
                        ok = false;
                        break;
                    }
                    e += *e == '\\' ? 2 : 1;
                }
                if (!ok || *e != '"' || e[1] != ']') {
                    ok = false;
                    break;
                }
                e += 2;
            } else {
                ok = false;
                break;
            }
            if (e[strspn(e, " \t\r")]) {
                ok = false;
                break;
            }
            section = sec;
            continue;
        }
        if (!section || !is_alpha(*p)) {
            ok = false;
            break;
        }
        char *k = p, *q = p + 1;
        while (is_name_char(*q))
            q++;
        char *ke = q;
        q += strspn(q, " \t");
        char sep = *q;
        *ke = 0;
        char *val = NULL;
        if (sep == '=') {
            q++;
            q += strspn(q, " \t");
            char *dst = q, *out = dst, *trim = dst;
            bool in_q = false;
            while (*q) {
                if (!in_q && (*q == '#' || *q == ';' || *q == '\r'))
                    break;
                if (*q == '"') {
                    in_q = !in_q;
                    q++;
                    trim = out;
                    continue;
                }
                if (*q == '\\') {
                    q++;
                    char esc = *q == '\\' || *q == '"' ? *q : *q == 'n' ? '\n' : *q == 't' ? '\t' : *q == 'b' ? '\b' : 0;
                    if (!esc) {
                        ok = false;
                        break;
                    }
                    q++;
                    *out++ = esc;
                    trim = out;
                    continue;
                }
                char ch = *q++;
                *out++ = ch;
                if (in_q || (ch != ' ' && ch != '\t'))
                    trim = out;
            }
            if (!ok || in_q) {
                ok = false;
                break;
            }
            *trim = 0;
            val = dst;
        } else if (sep && sep != '\r' && sep != '#' && sep != ';') {
            ok = false;
            break;
        }
        if (has_sub) {
            if (source_str_eq_ci(section, "includeif") && source_str_eq_ci(k, "path")) {
                char dir[SOURCE_PATH_MAX], file[SOURCE_PATH_MAX];
                ok = val && !source_path_dirname(path, dir, sizeof(dir)) &&
                     source_resolve_tilde_path(val, dir, true, file, sizeof(file)) &&
                     settings(cfg, file, depth + 1, true);
            } else if (source_str_eq_ci(section, "color") && val && source_str_eq_ci(val, "always")) {
                ok = false;
            }
            continue;
        }
        static const char keys[] =
            "include.path\0core.abbrev\0i18n.commitencoding\0i18n.logoutputencoding\0"
            "core.repositoryformatversion\0extensions.objectformat\0extensions.refstorage\0"
            "extensions.worktreeconfig\0extensions.relativeworktrees\0log.decorate\0log.showsignature\0";
        char key[128];
        snprintf(key, sizeof(key), "%s.%s", section, k);
        int index = source_word_index_ci(key, keys);
        if (index == 0) {
            char dir[SOURCE_PATH_MAX], file[SOURCE_PATH_MAX];
            ok = val && !source_path_dirname(path, dir, sizeof(dir)) &&
                 source_resolve_tilde_path(val, dir, true, file, sizeof(file)) &&
                 settings(cfg, file, depth + 1, conditional);
        } else if (index == 1) {
            uint64_t n = 0;
            if (conditional || !val || !*val || !strcmp(val, "0"))
                ok = false;
            else if (source_str_eq_ci(val, "auto")) {
                cfg->abbrev = 0;
                cfg->abbrev_full = false;
            } else if (source_parse_git_bool(val, false) == 0) {
                cfg->abbrev_full = true;
            } else if (number(val, &n) && n >= 4 && n <= SOURCE_OID_MAX_HEXSZ) {
                cfg->abbrev = (size_t)n;
                cfg->abbrev_full = false;
            } else {
                ok = false;
            }
        } else if (index == 2 || index == 3) {
            ok = val && source_word_index_ci(val, "utf-8\0utf8\0") >= 0;
        } else if (index == 4) {
            if (conditional || !val || (strcmp(val, "0") && strcmp(val, "1")))
                ok = false;
            else
                cfg->repo_fmt_ver = val[0] - '0';
        } else if (index == 5) {
            if (conditional || !val)
                ok = false;
            else if (source_str_eq_ci(val, "sha1"))
                cfg->hash_alg = SOURCE_HASH_SHA1;
            else if (source_str_eq_ci(val, "sha256"))
                cfg->hash_alg = SOURCE_HASH_SHA256;
            else
                ok = false;
            cfg->saw_ext = true;
        } else if (index == 6) {
            ok = !conditional && val && source_str_eq_ci(val, "files");
            cfg->saw_ext = true;
        } else if (index == 7 || index == 8) {
            int b = val ? source_parse_git_bool(val, false) : 1;
            ok = !conditional && b >= 0;
            if (index == 7)
                cfg->worktree_config = b > 0;
            cfg->saw_ext = true;
        } else if (index < 0) {
            ok = !source_str_eq_ci(section, "extensions") &&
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
        if (sys) {
            if (*sys && !settings(cfg, sys, 0, false))
                return false;
        } else if (!settings(cfg, "/etc/gitconfig", 0, false)) {
            return false;
        }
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
    if (cfg->saw_ext && !cfg->repo_fmt_ver)
        return false;
    if (cfg->worktree_config &&
        (source_path_join(path, sizeof(path), h->repo.git_dir, "config.worktree") || !settings(cfg, path, 0, false)))
        return false;
    size_t full = source_oid_hexsz(cfg->hash_alg);
    if (cfg->abbrev_full)
        h->abbrev = full;
    else if (cfg->abbrev > full)
        return false;
    else
        h->abbrev = cfg->abbrev;
    return true;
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
    char reftable[SOURCE_PATH_MAX];
    struct stat st;
    if (!missing_file(common, "shallow") || !missing_file(common, "info/grafts") ||
        source_path_join(reftable, sizeof(reftable), common, "reftable") ||
        (stat(reftable, &st) ? errno != ENOENT : S_ISDIR(st.st_mode)))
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
