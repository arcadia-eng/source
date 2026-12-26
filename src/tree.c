#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "tree.h"
#include "config.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__clang__)
#define SOURCE_TREE_COLD __attribute__((cold, minsize))
#else
#define SOURCE_TREE_COLD __attribute__((cold))
#endif

typedef struct {
    const source_index_entry *entry;
    union {
        uint16_t donor_wt_idx;
        const source_index_entry *donor;
    };
} oid_map_slot;

typedef struct {
    oid_map_slot *slots;
    size_t mask;
} oid_map;

static size_t next_pow2_cap(size_t expected) {
    if (expected > SIZE_MAX / 4) {
        return 0;
    }
    size_t cap = 1024;
    while (cap < expected * 2) {
        cap *= 2;
    }
    return cap;
}

static int oid_map_init(oid_map *m, size_t expected) {
    size_t cap = next_pow2_cap(expected);
    if (cap == 0) {
        return SOURCE_ERR_NOMEM;
    }
    m->slots = calloc(cap, sizeof(oid_map_slot));
    if (m->slots == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    m->mask = cap - 1;
    return SOURCE_OK;
}

static oid_map_slot *oid_map_slot_for(const oid_map *m, const source_oid *oid) {
    size_t idx = (size_t)source_get_be64(oid->bytes) & m->mask;
    for (;;) {
        oid_map_slot *s = &m->slots[idx];
        if (s->entry == NULL || source_oid_eq(&s->entry->oid, oid)) {
            return s;
        }
        idx = (idx + 1) & m->mask;
    }
}

int source_plan_sort_cmp_paths(const char *a, size_t alen, const char *b, size_t blen) {
    size_t minl = alen < blen ? alen : blen;
    int c = memcmp(a, b, minl);
    return c != 0 ? c : (alen > blen) - (alen < blen);
}

static bool path_is_gitattributes(const char *path, size_t len) {
    return len >= 14 &&
           (len == 14 || (len > 15 && path[len - 15] == '/')) &&
           memcmp(path + len - 14, ".gitattributes", 14) == 0;
}

static int plan_push(source_plan *plan, const char *path, size_t path_len, uint32_t mode, const source_oid *oid) {
    if (!source_path_is_safe(path, path_len)) {
        return SOURCE_ERR_FORMAT;
    }
    if (!source_vec_grow((void **)&plan->entries, &plan->cap, plan->count + 1, sizeof(source_target_entry), 1024)) {
        return SOURCE_ERR_NOMEM;
    }
    char *copy = source_arena_strndup(&plan->arena, path, path_len);
    if (copy == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    source_target_entry *te = &plan->entries[plan->count++];
    memset(te, 0, sizeof(*te));
    te->path = copy;
    te->path_len = (uint32_t)path_len;
    const char *sl = strrchr(copy, '/');
    te->dir_len = sl != NULL ? (uint32_t)(sl - copy) : 0;
    te->mode = mode;
    te->oid = *oid;
    if (path_is_gitattributes(copy, path_len)) {
        plan->has_gitattributes = true;
    }
    return SOURCE_OK;
}

int source_tree_item_cmp(const void *va, const void *vb) {
    const source_tree_item *a = va, *b = vb;
    size_t minl = a->name_len < b->name_len ? a->name_len : b->name_len;
    int c = memcmp(a->name, b->name, minl);
    if (c != 0) {
        return c;
    }
    int ca = a->name_len > minl ? (unsigned char)a->name[minl] : (a->mode == 040000u ? '/' : 0);
    int cb = b->name_len > minl ? (unsigned char)b->name[minl] : (b->mode == 040000u ? '/' : 0);
    return ca - cb;
}

void source_tree_free(source_tree *tree) {
    free(tree->items);
    free(tree->buf);
}

static int parse_tree_items(uint8_t *buf, size_t len, size_t rawsz, source_obj_type type, source_tree *tree) {
    size_t cap = 0;
    size_t cnt = 0;
    source_tree_item *items = NULL;
    int rc = SOURCE_ERR_FORMAT;
    if (type != SOURCE_OBJ_TREE) goto fail;
    size_t pos = 0;
    while (pos < len) {
        uint32_t mode = 0;
        size_t mstart = pos;
        while (pos < len && buf[pos] != ' ') {
            if (buf[pos] < '0' || buf[pos] > '7' || pos - mstart >= 7) {
                goto fail;
            }
            mode = (mode << 3) | (uint32_t)(buf[pos++] - '0');
        }
        if (pos == mstart || pos >= len ||
            (mode != 040000u && mode != 0100644u && mode != 0100664u &&
             mode != 0100755u && mode != 0120000u && mode != 0160000u)) {
            goto fail;
        }
        pos++;
        const uint8_t *nul = memchr(buf + pos, '\0', len - pos);
        if (nul == NULL) {
            goto fail;
        }
        const char *name = (const char *)(buf + pos);
        size_t nlen = (size_t)(nul - (buf + pos));
        pos = (size_t)(nul - buf) + 1;
        if (rawsz > len - pos || nlen == 0 || memchr(name, '/', nlen) != NULL || !source_path_is_safe(name, nlen)) {
            goto fail;
        }
        if (cnt == cap && !source_vec_grow((void **)&items, &cap, cnt + 1, sizeof(*items), 16)) {
            rc = SOURCE_ERR_NOMEM;
            goto fail;
        }
        items[cnt] = (source_tree_item){mode, name, nlen, {.len = (uint8_t)rawsz}};
        if (cnt > 0 && source_tree_item_cmp(&items[cnt - 1], &items[cnt]) >= 0) {
            goto fail;
        }
        memcpy(items[cnt].oid.bytes, buf + pos, rawsz);
        cnt++;
        pos += rawsz;
    }
    *tree = (source_tree){buf, items, cnt};
    return SOURCE_OK;
fail:
    free(items);
    return rc;
}

bool source_tree_valid(uint8_t *data, size_t len, source_hash_alg alg) {
    source_tree tree;
    if (parse_tree_items(data, len, source_oid_rawsz(alg), SOURCE_OBJ_TREE, &tree)) return false;
    free(tree.items);
    return true;
}

int source_tree_read(source_odb *odb, const source_oid *oid, source_tree *tree) {
    source_obj_type type;
    uint8_t *buf;
    size_t len;
    int rc = source_odb_read(odb, oid, &type, &buf, &len);
    if (rc) return rc;
    rc = parse_tree_items(buf, len, source_oid_rawsz(odb->hash_alg), type, tree);
    if (rc) free(buf);
    return rc;
}

static bool visit_tree(source_odb *odb, const source_oid *oid, char *path, size_t base, unsigned depth,
                       const char *prefix, bool recursive, source_tree_visitor visit, void *ctx) {
    source_tree tree;
    if (depth >= 256 || source_tree_read(odb, oid, &tree)) return false;
    bool ok = true;
    for (size_t i = 0; ok && i < tree.count; i++) {
        source_tree_item *e = tree.items + i;
        size_t len = base + e->name_len;
        if (len + 1 >= SOURCE_PATH_MAX) {
            ok = false;
            break;
        }
        memcpy(path + base, e->name, e->name_len + 1);
        if (recursive && e->mode == 040000) {
            path[len] = '/';
            path[len + 1] = 0;
            if (!strncmp(prefix, path, len + 1) || !strncmp(path, prefix, strlen(prefix)))
                ok = visit_tree(odb, &e->oid, path, len + 1, depth + 1, prefix, true, visit, ctx);
        } else if (!strncmp(path, prefix, strlen(prefix))) {
            ok = visit(ctx, path, e->mode, &e->oid);
        }
    }
    source_tree_free(&tree);
    return ok;
}

bool source_tree_visit(source_odb *odb, const source_oid *tree, const char *prefix, bool recursive,
                       source_tree_visitor visit, void *ctx) {
    char path[SOURCE_PATH_MAX];
    return visit_tree(odb, tree, path, 0, 0, prefix, recursive, visit, ctx);
}

bool source_tree_lookup(source_odb *odb, source_oid id, const char *path, source_tree_key *key) {
    *key = (source_tree_key){0};
    uint32_t mode = 040000;
    do {
        source_tree tree;
        if (source_tree_read(odb, &id, &tree)) return false;
        size_t len = strcspn(path, "/");
        bool found = !len && tree.count;
        for (size_t i = 0; !found && i < tree.count; i++) {
            source_tree_item *item = tree.items + i;
            if (item->name_len != len || memcmp(item->name, path, len)) continue;
            mode = item->mode;
            id = item->oid;
            found = !path[len] || mode == 040000;
            break;
        }
        source_tree_free(&tree);
        if (!found) return true;
        path += len + (path[len] == '/');
    } while (*path);
    key->mode = mode;
    memcpy(key->bytes, id.bytes, id.len);
    return true;
}

__attribute__((noinline)) static int path_byte(unsigned char c) {
    if (!c) return 0;
    if (c == '/') return 1;
    return (c >= 'A' && c <= 'Z' ? c + 'a' - 'A' : c) + 1;
}

static int path_order(const void *a, const void *b, bool overlap) {
    const char *x = *(const char *const *)a, *y = *(const char *const *)b;
    for (;;) {
        while (*x && *x == *y) {
            x++;
            y++;
        }
        int l = path_byte((unsigned char)*x++), r = path_byte((unsigned char)*y++);
        if (overlap && l + r <= 1) return 0;
        if (l != r || !l) return l - r;
    }
}

static int compare_paths(const void *a, const void *b) {
    return path_order(a, b, false);
}

static int compare_targets(const void *a, const void *b) {
    return path_order(a, b, true);
}

bool source_paths_disjoint(const source_index *idx, const char **paths, size_t n, const source_diff *diff) {
    size_t deleted = diff ? diff->count - n : 0;
    qsort(paths, n, sizeof(*paths), compare_paths);
    qsort(paths + n, deleted, sizeof(*paths), compare_paths);
    bool ok = true;
    for (size_t i = 1; ok && i < n; i++)
        ok = compare_targets(paths + i - 1, paths + i) != 0;
    for (size_t i = 0, j = 0; ok && i < idx->count; i++) {
        const char *path = idx->entries[i].path;
        int order = 1;
        while (diff && j < diff->count && (order = strcmp(diff->items[j].after.path, path)) < 0) j++;
        if (!order) continue;
        ok = !bsearch(&path, paths, n, sizeof(*paths), compare_targets) &&
             (!deleted || !bsearch(&path, paths + n, deleted, sizeof(*paths), compare_targets));
    }
    return ok;
}

size_t source_index_lower_bound(const source_index *idx, const char *prefix, size_t plen) {
    size_t lo = 0;
    size_t hi = idx->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const source_index_entry *e = &idx->entries[mid];
        int cmp = source_plan_sort_cmp_paths(e->path, e->path_len, prefix, plen);
        if (cmp < 0) {
            lo = mid + 1;
        } else {
            hi = mid;
        }
    }
    return lo;
}

static int copy_subtree_from_index(source_plan *plan, const source_index *src_idx, char *path_buf, size_t plen) {
    size_t blen = 0;
    size_t start = 0;
    if (plen > 0) {
        if (plen + 2 > SOURCE_PATH_MAX) {
            return SOURCE_ERR_FORMAT;
        }
        path_buf[plen] = '/';
        blen = plen + 1;
        start = source_index_lower_bound(src_idx, path_buf, blen);
    }
    int rc = SOURCE_OK;
    for (size_t i = start; i < src_idx->count; i++) {
        const source_index_entry *e = &src_idx->entries[i];
        if (blen > 0 && (e->path_len <= blen || memcmp(e->path, path_buf, blen) != 0)) {
            break;
        }
        rc = plan_push(plan, e->path, e->path_len, e->mode, &e->oid);
        if (rc != SOURCE_OK) {
            break;
        }
    }
    path_buf[plen] = '\0';
    return rc;
}

static int walk_tree_diff(
    source_odb *odb,
    const source_index *src_idx,
    const source_oid *src_tree_oid,
    const source_oid *dst_tree_oid,
    char *path_buf,
    size_t prefix_len,
    size_t depth,
    source_plan *plan
) {
    if (depth >= 256) {
        return SOURCE_ERR_FORMAT;
    }
    if (src_tree_oid && source_oid_eq(src_tree_oid, dst_tree_oid)) {
        return copy_subtree_from_index(plan, src_idx, path_buf, prefix_len);
    }

    source_tree dst, src = {0};
    int rc = source_tree_read(odb, dst_tree_oid, &dst);
    if (rc) return rc;
    if (src_tree_oid) (void)source_tree_read(odb, src_tree_oid, &src);
    size_t si = 0;
    size_t off = prefix_len > 0 ? prefix_len + 1 : 0;
    for (size_t di = 0; di < dst.count; di++) {
        const source_tree_item *d = &dst.items[di];
        int scmp = 1;
        while (si < src.count && (scmp = source_tree_item_cmp(&src.items[si], d)) < 0) {
            si++;
        }
        const source_oid *matched_src_sub = (si < src.count && scmp == 0 && src.items[si].mode == 040000u)
            ? &src.items[si].oid : NULL;
        size_t cplen = off + d->name_len;
        if (cplen >= SOURCE_PATH_MAX) {
            rc = SOURCE_ERR_FORMAT;
            break;
        }
        if (prefix_len > 0) {
            path_buf[prefix_len] = '/';
        }
        memcpy(path_buf + off, d->name, d->name_len + 1);

        if (d->mode == 040000u) {
            rc = walk_tree_diff(odb, src_idx, matched_src_sub, &d->oid, path_buf, cplen, depth + 1, plan);
        } else {
            rc = plan_push(plan, path_buf, cplen, d->mode == 0100664u ? 0100644u : d->mode, &d->oid);
        }
        path_buf[prefix_len] = '\0';
        if (rc != SOURCE_OK) {
            break;
        }
    }

    source_tree_free(&src);
    source_tree_free(&dst);
    return rc;
}

static int target_entry_cmp(const void *va, const void *vb) {
    const source_target_entry *a = (const source_target_entry *)va;
    const source_target_entry *b = (const source_target_entry *)vb;
    return source_plan_sort_cmp_paths(a->path, a->path_len, b->path, b->path_len);
}

static const source_index_entry *match_sorted_path(
    const source_index *idx, size_t *cursor, const char *path, size_t len
) {
    while (*cursor < idx->count) {
        const source_index_entry *e = &idx->entries[*cursor];
        int cmp = source_plan_sort_cmp_paths(e->path, e->path_len, path, len);
        if (cmp >= 0) {
            return cmp == 0 ? e : NULL;
        }
        (*cursor)++;
    }
    return NULL;
}

typedef struct {
    char *dir;
    size_t len;
    bool parent;
} cone_rule;

typedef struct {
    bool full_cone;
    size_t nrules;
    cone_rule *rules;
} cone_ruleset;

static SOURCE_TREE_COLD bool cone_unescape_dir(const char *p, size_t len, char *out, size_t *out_len) {
    if (len == 0) {
        return false;
    }
    static const char k_sp[] = "\\*?[";
    size_t w = 0;
    for (size_t i = 0; i < len; i++) {
        char c = p[i];
        if (c == '\\') {
            if (++i >= len || p[i] == '\0' || strchr(k_sp, p[i]) == NULL) {
                return false;
            }
            c = p[i];
        } else if (c != '\0' && strchr(k_sp + 1, c) != NULL) {
            return false;
        }
        if (w + 1 >= SOURCE_PATH_MAX) {
            return false;
        }
        out[w++] = c;
    }
    *out_len = w;
    return true;
}

static SOURCE_TREE_COLD cone_rule *cone_find_dir(const cone_ruleset *cs, bool parent, const char *dir, size_t len) {
    for (size_t j = cs->nrules; j; j--) {
        cone_rule *cr = &cs->rules[j - 1];
        if (cr->parent == parent && cr->len == len && !memcmp(cr->dir, dir, len)) return cr;
    }
    return NULL;
}

static SOURCE_TREE_COLD bool build_cone_ruleset(const source_pattern_rule *rules, size_t nrules, bool has_empty_slash, cone_ruleset *cs, char *unesc, size_t remaining) {
    if (has_empty_slash) {
        return false;
    }
    if (nrules == 0) {
        return true;
    }
    cs->rules = calloc(nrules, sizeof(*cs->rules));
    if (cs->rules == NULL) {
        return false;
    }
    for (size_t i = 0; i < nrules; i++) {
        const source_pattern_rule *r = &rules[i];
        if (!r->leading_slash) {
            return false;
        }
        if (r->pat_len == 1 && r->pat[0] == '*') {
            if (!r->dir_only) {
                if (r->negated) {
                    return false;
                }
                cs->full_cone = true;
            } else if (r->negated) {
                cs->full_cone = false;
            }
            continue;
        }
        if (!r->dir_only) {
            return false;
        }
        size_t src_len = r->pat_len;
        if (r->negated) {
            if (src_len < 3 || r->pat[src_len - 1] != '*' || r->pat[src_len - 2] != '/') {
                return false;
            }
            src_len -= 2;
        }
        size_t ulen = 0;
        if (src_len > remaining || !cone_unescape_dir(r->pat, src_len, unesc, &ulen)) {
            return false;
        }
        cone_rule *hit = cone_find_dir(cs, !r->negated, unesc, ulen);
        if (r->negated) {
            if (!hit) return false;
            hit->parent = true;
        } else {
            if (hit) return false;
            cs->rules[cs->nrules++] = (cone_rule){unesc, ulen, false};
            unesc += ulen;
            remaining -= ulen;
        }
    }
    return true;
}

SOURCE_TREE_COLD const source_pattern_rule *source_pattern_last_rule(const char *path, bool is_dir, const source_pattern_rule *rules, size_t nrules) {
    while (nrules) {
        const source_pattern_rule *r = &rules[--nrules];
        if (source_gitignore_match_path(r->pat, path, r->anchored, is_dir, r->dir_only)) return r;
    }
    return NULL;
}

SOURCE_TREE_COLD int source_pattern_last_match(const char *path, bool is_dir, const source_pattern_rule *rules, size_t nrules) {
    const source_pattern_rule *r = source_pattern_last_rule(path, is_dir, rules, nrules);
    return !r ? 0 : r->negated ? -1 : 1;
}

static SOURCE_TREE_COLD bool sparse_match_path(
    const char *path,
    bool use_cone,
    const cone_ruleset *cs,
    const source_pattern_rule *rules,
    size_t nrules,
    bool ignore_case,
    char *buf
) {
    if (use_cone && cs->full_cone) {
        return true;
    }
    if (!use_cone && nrules == 0) {
        return false;
    }
    size_t plen = strlen(path);
    if (plen >= SOURCE_PATH_MAX) {
        return false;
    }
    memcpy(buf, path, plen + 1);
    if (ignore_case) {
        source_ascii_tolower_buf(buf, plen);
    }
    if (use_cone) {
        const char *last_slash = strrchr(buf, '/');
        if (last_slash == NULL) {
            return true;
        }
        size_t parent_len = (size_t)(last_slash - buf);
        for (size_t i = 0; i < cs->nrules; i++) {
            const cone_rule *cr = &cs->rules[i];
            if ((cr->parent ? cr->len == parent_len : cr->len <= parent_len) &&
                buf[cr->len] == '/' &&
                memcmp(buf, cr->dir, cr->len) == 0) {
                return true;
            }
        }
        return false;
    }
    int decision = 0;
    for (size_t pos = plen;;) {
        decision = source_pattern_last_match(buf, pos < plen, rules, nrules);
        if (decision != 0) {
            break;
        }
        while (pos > 0 && buf[pos - 1] != '/') {
            pos--;
        }
        if (pos == 0) {
            break;
        }
        buf[--pos] = '\0';
    }
    return decision > 0;
}

static SOURCE_TREE_COLD bool sparse_load_rules(
    const uint8_t *raw,
    size_t len,
    bool cone,
    bool ignore_case,
    source_pattern_rule **rules_out,
    size_t *nrules_out,
    cone_ruleset *cs,
    char *dirs
) {
    bool has_empty_slash = false;
    *rules_out = NULL;
    *nrules_out = 0;
    (void)source_parse_pattern_rules(
        raw, len,
        SOURCE_RULE_SPARSE_MODE | (ignore_case ? SOURCE_RULE_IGNORE_CASE : 0u),
        rules_out, nrules_out, &has_empty_slash
    );
    memset(cs, 0, sizeof(*cs));
    return cone && build_cone_ruleset(*rules_out, *nrules_out, has_empty_slash, cs, dirs, len);
}

static SOURCE_TREE_COLD void sparse_free(cone_ruleset *cs, source_pattern_rule *rules, size_t nrules) {
    free(cs->rules);
    source_free_pattern_rules(rules, nrules);
}

bool source_sparse_match_rules(const char *rules_text, size_t rules_len, bool cone, bool ignore_case, const char *path) {
    char *scratch = malloc(SOURCE_PATH_MAX);
    if (scratch == NULL) {
        return false;
    }
    source_pattern_rule *rules = NULL;
    size_t nrules = 0;
    cone_ruleset cs;
    char *dirs = cone && rules_len ? malloc(rules_len) : NULL;
    bool use_cone = sparse_load_rules((const uint8_t *)rules_text, rules_len, cone && (!rules_len || dirs),
                                      ignore_case, &rules, &nrules, &cs, dirs);
    bool keep = sparse_match_path(path, use_cone, &cs, rules, nrules, ignore_case, scratch);
    sparse_free(&cs, rules, nrules);
    free(dirs);
    free(scratch);
    return keep;
}

static SOURCE_TREE_COLD int apply_sparse_checkout(const source_config *cfg, const char *src_git_dir, const char *common_dir, source_plan *plan, char *scratch) {
    if (!cfg->sparse_checkout) {
        return SOURCE_OK;
    }
    uint8_t *raw = NULL;
    size_t len = 0;
    if (source_read_joined_file(src_git_dir, "info/sparse-checkout", &raw, &len) != SOURCE_OK) {
        (void)source_read_joined_file(common_dir, "info/sparse-checkout", &raw, &len);
    }
    if (raw == NULL) {
        return SOURCE_OK;
    }
    source_pattern_rule *rules = NULL;
    size_t nrules = 0;
    cone_ruleset cs;
    bool use_cone = sparse_load_rules(raw, len, cfg->sparse_checkout_cone, cfg->ignore_case, &rules, &nrules, &cs, (char *)raw);
    int rc = SOURCE_OK;
    if (!use_cone) {
        for (size_t r = 0; r < nrules; r++) {
            if (rules[r].pat[0] == '/' ||
                rules[r].pat[rules[r].pat_len - 1] == '/' ||
                source_has_complex_wildmatch(rules[r].pat, rules[r].pat_len, cfg->ignore_case)) {
                rc = SOURCE_ERR_FALLBACK;
                goto done;
            }
        }
    }
    for (size_t k = 0; k < plan->count; k++) {
        source_target_entry *te = &plan->entries[k];
        if (!sparse_match_path(te->path, use_cone, &cs, rules, nrules, cfg->ignore_case, scratch)) {
            te->action = SOURCE_ACT_SKIP_SPARSE;
        }
    }
done:
    free(raw);
    sparse_free(&cs, rules, nrules);
    return rc;
}

static size_t fold_path_hash(const char *path, size_t len, bool *non_ascii_out) {
    size_t h = 5381u;
    bool na = false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)path[i];
        if (c >= 0x80u) {
            na = true;
        } else if (c >= 'A' && c <= 'Z') {
            c = (unsigned char)(c + ('a' - 'A'));
        }
        h = ((h << 5) + h) + c;
    }
    *non_ascii_out = na;
    return h;
}

static SOURCE_TREE_COLD void detect_case_collisions(source_plan *plan) {
    if (plan->count < 2) {
        return;
    }
    size_t cap = next_pow2_cap(plan->count);
    size_t *table = cap != 0 ? malloc(cap * sizeof(size_t)) : NULL;
    if (table == NULL) {
        return;
    }
    memset(table, 0xff, cap * sizeof(size_t));
    size_t mask = cap - 1;
    for (size_t i = 0; i < plan->count; i++) {
        source_target_entry *te = &plan->entries[i];
        if (te->action == SOURCE_ACT_SKIP_SPARSE) {
            continue;
        }
        bool na = false;
        size_t slot = (size_t)fold_path_hash(te->path, te->path_len, &na) & mask;
        if (na) {
            te->case_collision = true;
            plan->has_case_collisions = true;
        }
        for (;;) {
            if (table[slot] == SIZE_MAX) {
                table[slot] = i;
                break;
            }
            size_t prev_idx = table[slot];
            source_target_entry *pe = &plan->entries[prev_idx];
            if (pe->path_len == te->path_len && source_str_eq_ci_n(pe->path, pe->path_len, te->path)) {
                pe->case_collision = true;
                te->case_collision = true;
                plan->has_case_collisions = true;
                break;
            }
            slot = (slot + 1) & mask;
        }
    }
    free(table);
}

static SOURCE_TREE_COLD unsigned attr_token_rules(const char *tok, size_t len, bool crlf_checkout) {
    if (len == 0 || tok[0] == '-' || tok[0] == '!') {
        return 0u;
    }
    static const char k_rules[] = "eol=lf\0ident\0filter=\0working-tree-encoding\0eol=\0text\0crlf";
    const char *p = k_rules;
    for (int i = 0; i < 7; i++) {
        size_t kl = strlen(p);
        bool len_ok = i < 2 ? (len == kl)
            : (i < 5 ? len >= kl : (len == kl || (len > kl + 1 && tok[kl] == '=')));
        if (len_ok && memcmp(tok, p, kl) == 0) {
            return (i > 0 && (i < 5 || crlf_checkout)) ? SOURCE_ATTR_RULE_CHECKOUT : SOURCE_ATTR_RULE_TEXT_CLEAN;
        }
        p += kl + 1;
    }
    return 0u;
}

static bool is_attr_ws(uint8_t c) {
    return c == ' ' || c == '\t';
}

unsigned source_attr_blob_rules(const uint8_t *data, size_t len, bool crlf_checkout) {
    unsigned mask = 0u;
    size_t i = 0;
    const uint8_t *line_p = NULL;
    size_t l = 0;
    while (source_next_line(data, len, &i, &line_p, &l)) {
        const uint8_t *p = line_p;
        const uint8_t *end = p + l;
        while (p < end && is_attr_ws(*p)) {
            p++;
        }
        if (p == end || *p == '#') {
            continue;
        }
        if ((size_t)(end - p) >= 6 && memcmp(p, "[attr]", 6) == 0) {
            return mask | SOURCE_ATTR_RULE_CHECKOUT;
        }
        while (p < end && !is_attr_ws(*p)) {
            p += (*p == '\\' && p + 1 < end) ? 2 : 1;
        }
        while (p < end) {
            while (p < end && is_attr_ws(*p)) {
                p++;
            }
            if (p == end) {
                break;
            }
            const uint8_t *tstart = p;
            while (p < end && !is_attr_ws(*p)) {
                p++;
            }
            mask |= attr_token_rules((const char *)tstart, (size_t)(p - tstart), crlf_checkout);
            if ((mask & SOURCE_ATTR_RULE_CHECKOUT) != 0u) {
                return mask;
            }
        }
    }
    return mask;
}

static SOURCE_TREE_COLD bool global_attributes_path(const source_config *cfg, const char *base_dir, char *out, size_t out_sz) {
    if (cfg->attributes_file[0] != '\0') {
        return source_resolve_tilde_path(cfg->attributes_file, base_dir, true, out, out_sz);
    }
    return source_xdg_git_path("attributes", out, out_sz);
}

static SOURCE_TREE_COLD __attribute__((noinline)) unsigned attr_file_rules(const char *path, bool reg_only) {
    struct stat st;
    if (reg_only && (stat(path, &st) != 0 || !S_ISREG(st.st_mode))) {
        return 0u;
    }
    uint8_t *raw = NULL;
    size_t len = 0;
    if (source_read_entire_file(path, &raw, &len) != SOURCE_OK) {
        return 0u;
    }
    unsigned mask = source_attr_blob_rules(raw, len, false);
    free(raw);
    return mask;
}

static SOURCE_TREE_COLD unsigned attr_oid_rules(source_odb *odb, const source_oid *oid) {
    source_obj_type type = SOURCE_OBJ_NONE;
    uint8_t *buf = NULL;
    size_t len = 0;
    unsigned mask = SOURCE_ATTR_RULE_CHECKOUT;
    if (source_odb_read(odb, oid, &type, &buf, &len) == SOURCE_OK && type == SOURCE_OBJ_BLOB) {
        mask = source_attr_blob_rules(buf, len, false);
    }
    free(buf);
    return mask;
}

static SOURCE_TREE_COLD int git_attr_nosystem_state(void) {
    const char *v = source_getenv_nonempty("GIT_ATTR_NOSYSTEM");
    return v == NULL ? 0 : source_parse_git_bool(v, true);
}

static SOURCE_TREE_COLD unsigned system_attr_rules(char *scratch) {
    if (git_attr_nosystem_state() > 0) {
        return 0u;
    }
    unsigned mask = attr_file_rules("/etc/gitattributes", true);
    const char *p = source_getenv_nonempty("PATH");
    char *dir_buf = scratch;
    char *cand = scratch + SOURCE_PATH_MAX;
    while (p != NULL && (mask & SOURCE_ATTR_RULE_CHECKOUT) == 0u) {
        const char *colon = strchr(p, ':');
        size_t elen = colon != NULL ? (size_t)(colon - p) : strlen(p);
        const char *esrc = elen == 0 ? "." : p;
        size_t clen = elen == 0 ? 1 : elen;
        if (clen < SOURCE_PATH_MAX) {
            memcpy(dir_buf, esrc, clen);
            dir_buf[clen] = '\0';
        } else {
            dir_buf[0] = '\0';
        }
        struct stat st;
        if (dir_buf[0] != '\0' &&
            source_path_join(cand, SOURCE_PATH_MAX, dir_buf, "git") == SOURCE_OK &&
            stat(cand, &st) == 0 && S_ISREG(st.st_mode) && access(cand, X_OK) == 0) {
            for (int pass = 0; pass < 2 && (mask & SOURCE_ATTR_RULE_CHECKOUT) == 0u; pass++) {
                if (pass == 1 &&
                    (source_path_join(dir_buf, SOURCE_PATH_MAX, dir_buf, "git") != SOURCE_OK ||
                     source_path_realpath(dir_buf, cand, SOURCE_PATH_MAX) != SOURCE_OK ||
                     strcmp(cand, dir_buf) == 0 ||
                     source_path_dirname(cand, dir_buf, SOURCE_PATH_MAX) != SOURCE_OK)) {
                    break;
                }
                size_t len = source_path_trim_len(dir_buf);
                bool is_core = len >= 13 && memcmp(dir_buf + len - 9, "/git-core", 9) == 0 &&
                               (memcmp(dir_buf + len - 13, "/lib", 4) == 0 ||
                                (len >= 17 && memcmp(dir_buf + len - 17, "/libexec", 8) == 0));
                for (int i = 0; i <= (int)is_core && (mask & SOURCE_ATTR_RULE_CHECKOUT) == 0u; i++) {
                    const char *rel = "../../etc/gitattributes";
                    if (source_path_join(cand, SOURCE_PATH_MAX, dir_buf, i == 0 ? rel + 3 : rel) == SOURCE_OK) {
                        mask |= attr_file_rules(cand, true);
                    }
                }
            }
        }
        p = colon != NULL ? colon + 1 : NULL;
    }
    return mask;
}

static bool checkout_uses_crlf(const source_config *cfg) {
    return cfg->autocrlf || (!cfg->autocrlf_input && cfg->eol_crlf);
}

static SOURCE_TREE_COLD unsigned repo_external_attr_rules(const source_config *cfg, const char *common_dir, const char *wt_dir, char *scratch) {
    if (checkout_uses_crlf(cfg)) {
        return SOURCE_ATTR_RULE_CHECKOUT;
    }
    unsigned mask = system_attr_rules(scratch);
    if ((mask & SOURCE_ATTR_RULE_CHECKOUT) == 0u && global_attributes_path(cfg, wt_dir, scratch, SOURCE_PATH_MAX)) {
        mask |= attr_file_rules(scratch, false);
    }
    if ((mask & SOURCE_ATTR_RULE_CHECKOUT) == 0u &&
        common_dir != NULL && common_dir[0] != '\0' &&
        source_path_join(scratch, SOURCE_PATH_MAX, common_dir, "info/attributes") == SOURCE_OK) {
        mask |= attr_file_rules(scratch, false);
    }
    return mask;
}

static SOURCE_TREE_COLD unsigned donor_attr_rules(source_odb *odb, const source_donor_wt *donor, unsigned mask, char *scratch) {
    const source_index *index = &donor->index;
    const char *prev = NULL;
    for (size_t i = 0; i < index->count && (mask & SOURCE_ATTR_RULE_CHECKOUT) == 0u; i++) {
        const source_index_entry *e = &index->entries[i];
        const char *dir = e->path;
        for (;;) {
            size_t prefix = (size_t)(dir - e->path);
            if (prev == NULL || strncmp(prev, e->path, prefix) != 0) {
                int n = snprintf(scratch, SOURCE_PATH_MAX, "%s/%.*s.gitattributes", donor->root_dir, (int)prefix, e->path);
                if (n < 0 || n >= SOURCE_PATH_MAX) {
                    return SOURCE_ATTR_RULE_CHECKOUT;
                }
                mask |= attr_file_rules(scratch, true);
            }
            dir = strchr(dir, '/');
            if (dir == NULL) {
                break;
            }
            dir++;
        }
        prev = e->path;
        if (path_is_gitattributes(e->path, e->path_len)) {
            mask |= attr_oid_rules(odb, &e->oid);
        }
    }
    return mask;
}



static SOURCE_TREE_COLD void load_donor_config(
    const source_config *fallback_cfg,
    const char *common_dir,
    const source_donor_wt *donor,
    source_config *out_cfg,
    char *scratch
) {
    char *donor_git_dir = scratch;
    char *donor_branch = scratch + SOURCE_PATH_MAX;
    bool ok = false;
    if (common_dir != NULL && common_dir[0] != '\0' &&
        donor->index_path[0] != '\0' &&
        source_path_dirname(donor->index_path, donor_git_dir, SOURCE_PATH_MAX) == SOURCE_OK) {
        const char *branch_arg = source_read_head_symref(donor_git_dir, donor_branch, SOURCE_PATH_MAX, NULL, 0) ? donor_branch : NULL;
        ok = source_config_load(donor_git_dir, common_dir, donor->root_dir, branch_arg, out_cfg, NULL) == SOURCE_OK;
    }
    if (!ok) {
        *out_cfg = *fallback_cfg;
    }
}

static SOURCE_TREE_COLD bool attr_config_requires_fallback(const source_config *cfg) {
    return source_getenv_nonempty("GIT_ATTR_SOURCE") != NULL ||
           git_attr_nosystem_state() < 0 ||
           (cfg->attributes_file[0] != '\0' && !source_path_is_abs_or_tilde(cfg->attributes_file));
}

static SOURCE_TREE_COLD int apply_gitattributes(
    const source_config *cfg,
    source_odb *odb,
    const char *common_dir,
    const char *src_wt_dir,
    const source_oid *target_commit_oid,
    source_plan *plan,
    char *scratch
) {
    bool crlf_checkout = checkout_uses_crlf(cfg);
    unsigned rules = repo_external_attr_rules(cfg, common_dir, src_wt_dir, scratch);
    if (plan->has_gitattributes) {
        for (size_t i = 0; i < plan->count && (rules & SOURCE_ATTR_RULE_CHECKOUT) == 0u; i++) {
            const source_target_entry *te = &plan->entries[i];
            if (path_is_gitattributes(te->path, te->path_len)) {
                rules |= attr_oid_rules(odb, &te->oid);
            }
        }
    }
    if ((rules & SOURCE_ATTR_RULE_CHECKOUT) == 0u) {
        return SOURCE_OK;
    }

    source_buf stdin_paths = {0};
    for (size_t i = 0; i < plan->count; i++) {
        const source_target_entry *te = &plan->entries[i];
        if (te->action == SOURCE_ACT_SKIP_SPARSE || (te->mode != 0100644u && te->mode != 0100755u)) {
            continue;
        }
        if (source_buf_append(&stdin_paths, te->path, te->path_len + 1) != SOURCE_OK) {
            source_buf_free(&stdin_paths);
            return SOURCE_ERR_NOMEM;
        }
    }
    if (stdin_paths.len == 0) {
        source_buf_free(&stdin_paths);
        return SOURCE_OK;
    }

    char *attr_cfg_arg = scratch + SOURCE_PATH_MAX;
    char *commit_hex = attr_cfg_arg + SOURCE_PATH_MAX + 32;
    source_oid_to_hex(target_commit_oid, commit_hex);

    const char *af = NULL;
    bool have_global = global_attributes_path(cfg, src_wt_dir, scratch, SOURCE_PATH_MAX);
    if (cfg->attributes_file[0] != '\0') {
        if (have_global) {
            if (scratch[0] != '/') {
                (void)source_path_make_abs(scratch, scratch, SOURCE_PATH_MAX);
            }
            af = scratch;
        }
    } else {
        struct stat ast;
        af = (have_global && stat(scratch, &ast) == 0) ? scratch : "/dev/null";
    }
    if (af != NULL) {
        snprintf(attr_cfg_arg, SOURCE_PATH_MAX + 32, "core.attributesFile=%s", af);
    }
    static const char *const k_argv[16] = {
        "-c", NULL, "-c", NULL, "check-attr", "--source", NULL, "-z", "--stdin",
        "filter", "ident", "working-tree-encoding", "eol", "text", "crlf", NULL
    };
    const char *argv_all[16];
    memcpy(argv_all, k_argv, sizeof(k_argv));
    argv_all[1] = attr_cfg_arg;
    argv_all[3] = cfg->ignore_case ? "core.ignoreCase=true" : "core.ignoreCase=false";
    argv_all[6] = commit_hex;
    const char *const *argv_src = af != NULL ? argv_all : argv_all + 2;

    source_buf out = {0};
    int rc = source_run_git(src_wt_dir, argv_src, &out, NULL, stdin_paths.data, stdin_paths.len);
    source_buf_free(&stdin_paths);
    if (rc != 0) {
        source_buf_free(&out);
        return SOURCE_ERR_FALLBACK;
    }

    size_t pos = 0;
    size_t cur_idx = 0;
    bool cur_needs_conv = false;
    bool cur_text_unset = false;
    const char *cur_path = NULL;

    for (;;) {
        const char *tok[3];
        int got = 0;
        while (got < 3 && pos < out.len) {
            tok[got++] = out.data + pos;
            pos += strlen(out.data + pos) + 1;
        }
        if (got < 3 || cur_path == NULL || strcmp(cur_path, tok[0]) != 0) {
            if (cur_path != NULL && (cur_needs_conv || (crlf_checkout && !cur_text_unset))) {
                plan->entries[cur_idx].action = SOURCE_ACT_ATTR_CHECKOUT;
                plan->attr_checkout_count++;
            }
            if (got < 3) {
                break;
            }
            cur_path = tok[0];
            cur_needs_conv = false;
            cur_text_unset = false;
            while (cur_idx < plan->count && strcmp(plan->entries[cur_idx].path, cur_path) != 0) {
                cur_idx++;
            }
            if (cur_idx >= plan->count) {
                break;
            }
        }
        static const char *const k_vals[4] = {"unset", "unspecified", "set", "crlf"};
        int ai = source_str_index(tok[1], argv_all + 9, 6, false);
        int vi = source_str_index(tok[2], k_vals, 4, false);
        if (vi == 0) {
            if (ai >= 4) {
                cur_text_unset = true;
            }
        } else if (vi != 1 &&
                   (ai == 0 || ai == 2 ||
                    (ai == 1 && vi == 2) ||
                    (ai == 3 && vi == 3) ||
                    (ai == 4 && crlf_checkout))) {
            cur_needs_conv = true;
        }
    }

    source_buf_free(&out);
    return SOURCE_OK;
}

static bool entry_is_certifiable_reg(const source_index_entry *e, const struct timespec *mt) {
    return (e->mode == 0100644u || e->mode == 0100755u) && source_index_entry_is_certifiable(e, mt);
}

static SOURCE_TREE_COLD int set_donor_verification(
    const source_config *cfg, source_odb *odb, const char *common_dir,
    const source_donor_wt *donors, size_t count, source_plan *plan, char *scratch
) {
    if (count == 0) {
        return SOURCE_OK;
    }
    enum { UNCHECKED, STAT_ONLY, HASH };
    uint8_t *modes = calloc(count, sizeof(*modes));
    source_config *dc = malloc(sizeof(*dc));
    if (modes == NULL || dc == NULL) {
        free(modes);
        free(dc);
        return SOURCE_ERR_NOMEM;
    }
    for (size_t i = 0; i < plan->count; i++) {
        source_target_entry *te = &plan->entries[i];
        if (te->action != SOURCE_ACT_CLONE_PATH && te->action != SOURCE_ACT_CLONE_OID) {
            continue;
        }
        size_t d = te->donor_wt_idx;
        if (modes[d] == UNCHECKED) {
            load_donor_config(cfg, common_dir, &donors[d], dc, scratch);
            unsigned ext = repo_external_attr_rules(dc, common_dir, donors[d].root_dir, scratch);
            modes[d] = dc->has_content_filter ||
                       (donor_attr_rules(odb, &donors[d], ext, scratch) & SOURCE_ATTR_RULE_CHECKOUT) != 0u
                           ? HASH : STAT_ONLY;
        }
        te->verify_donor = modes[d] == HASH;
    }
    free(dc);
    free(modes);
    return SOURCE_OK;
}

static int build_donor_map(oid_map *omap, const source_donor_wt *donors, size_t donor_count) {
    size_t total_donor_entries = 0;
    for (size_t d = 0; d < donor_count; d++) {
        if (donors[d].loaded) {
            total_donor_entries += donors[d].index.count;
        }
    }
    if (total_donor_entries == 0) {
        return SOURCE_OK;
    }
    int rc = oid_map_init(omap, total_donor_entries);
    if (rc != SOURCE_OK) {
        return rc;
    }
    for (size_t d = 0; d < donor_count; d++) {
        if (!donors[d].loaded) {
            continue;
        }
        const source_index *didx = &donors[d].index;
        for (size_t i = 0; i < didx->count; i++) {
            const source_index_entry *e = &didx->entries[i];
            if (entry_is_certifiable_reg(e, &didx->index_mtime)) {
                oid_map_slot *s = oid_map_slot_for(omap, &e->oid);
                if (s->entry == NULL) {
                    s->donor_wt_idx = (uint16_t)d;
                    s->entry = e;
                }
            }
        }
    }
    return SOURCE_OK;
}

__attribute__((noinline)) int source_plan_build(
    const source_config *cfg,
    source_odb *odb,
    const char *common_dir,
    const char *src_git_dir,
    const char *src_wt_dir,
    const source_oid *head_tree_oid,
    const source_oid *target_commit_oid,
    const source_oid *target_tree_oid,
    const source_donor_wt *donors,
    size_t donor_count,
    source_plan *plan
) {
    memset(plan, 0, sizeof(*plan));
    if (attr_config_requires_fallback(cfg)) {
        return SOURCE_ERR_FALLBACK;
    }
    char *scratch = malloc(SOURCE_PATH_MAX * 2u + 128u);
    if (scratch == NULL) {
        return SOURCE_ERR_NOMEM;
    }
    scratch[0] = '\0';
    plan->arena = (source_arena){.default_block_size = 262144};

    const source_index *src_idx = (donor_count > 0 && donors[0].loaded) ? &donors[0].index : NULL;
    bool src_idx_matches_head = src_idx != NULL &&
                                !src_idx->has_unmerged &&
                                !src_idx->has_split_or_sparse &&
                                src_idx->has_root_tree &&
                                head_tree_oid != NULL &&
                                source_oid_eq(&src_idx->root_tree_oid, head_tree_oid);

    int rc = walk_tree_diff(
        odb,
        src_idx,
        src_idx_matches_head ? head_tree_oid : NULL,
        target_tree_oid,
        scratch,
        0,
        0,
        plan
    );
    if (rc != SOURCE_OK) {
        goto fail;
    }

    for (size_t i = 1; i < plan->count; i++) {
        if (target_entry_cmp(&plan->entries[i - 1], &plan->entries[i]) > 0) {
            qsort(plan->entries, plan->count, sizeof(source_target_entry), target_entry_cmp);
            break;
        }
    }

    rc = apply_sparse_checkout(cfg, src_git_dir, common_dir, plan, scratch);
    if (rc != SOURCE_OK) {
        goto fail;
    }

    oid_map omap = {0};
    bool map_ready = false;
    size_t path_cursor = 0;
    for (size_t i = 0; i < plan->count; i++) {
        source_target_entry *te = &plan->entries[i];
        if (te->action == SOURCE_ACT_SKIP_SPARSE) {
            continue;
        }
        if (te->mode == 0120000u) {
            te->action = SOURCE_ACT_SYMLINK;
            continue;
        }
        if (te->mode == 0160000u) {
            te->action = SOURCE_ACT_GITLINK;
            continue;
        }
        te->action = SOURCE_ACT_MATERIALIZE;
        const source_index_entry *cand = src_idx != NULL
            ? match_sorted_path(src_idx, &path_cursor, te->path, te->path_len) : NULL;
        if (cand != NULL &&
            (!entry_is_certifiable_reg(cand, &src_idx->index_mtime) ||
             !source_oid_eq(&cand->oid, &te->oid))) {
            cand = NULL;
        }
        bool have_sz = false;
        bool sz_ok = false;
        uint64_t blob_sz = 0;
        for (int pass = 0; pass < 2; pass++) {
            uint16_t wt_idx = 0;
            if (pass == 1) {
                if (!map_ready) {
                    rc = build_donor_map(&omap, donors, donor_count);
                    if (rc != SOURCE_OK) {
                        goto fail;
                    }
                    map_ready = true;
                }
                const oid_map_slot *slot = omap.slots != NULL ? oid_map_slot_for(&omap, &te->oid) : NULL;
                cand = slot != NULL ? slot->entry : NULL;
                if (cand != NULL) {
                    wt_idx = slot->donor_wt_idx;
                }
            }
            if (cand != NULL) {
                if (!have_sz) {
                    have_sz = true;
                    sz_ok = source_odb_blob_size(odb, &te->oid, &blob_sz) == SOURCE_OK;
                }
                if (sz_ok && blob_sz == (uint64_t)cand->file_size) {
                    te->action = pass == 0 ? SOURCE_ACT_CLONE_PATH : SOURCE_ACT_CLONE_OID;
                    te->donor_wt_idx = wt_idx;
                    te->donor_entry = cand;
                    break;
                }
            }
        }
    }

    free(omap.slots);

    if (cfg->ignore_case) {
        detect_case_collisions(plan);
    }

    rc = apply_gitattributes(cfg, odb, common_dir, src_wt_dir, target_commit_oid, plan, scratch);
    if (rc == SOURCE_OK) {
        rc = set_donor_verification(cfg, odb, common_dir, donors, donor_count, plan, scratch);
    }
fail:
    free(scratch);
    if (rc != SOURCE_OK) {
        source_plan_free(plan);
    }
    return rc;
}

void source_plan_free(source_plan *plan) {
    free(plan->entries);
    source_arena_free(&plan->arena);
    memset(plan, 0, sizeof(*plan));
}

static int diff_walk(source_odb *odb, const source_oid *from, const source_oid *to,
                     char *path, size_t prefix, size_t depth, source_diff *diff) {
    if (depth >= 256) return SOURCE_ERR_FORMAT;
    if (from && to && source_oid_eq(from, to)) return SOURCE_OK;
    source_tree left = {0}, right = {0};
    int rc = from ? source_tree_read(odb, from, &left) : SOURCE_OK;
    if (!rc && to) rc = source_tree_read(odb, to, &right);
    for (size_t i = 0, j = 0; !rc && (i < left.count || j < right.count);) {
        int cmp = i == left.count ? 1 : j == right.count ? -1 : source_tree_item_cmp(left.items + i, right.items + j);
        source_tree_item *a = cmp <= 0 ? &left.items[i++] : NULL;
        source_tree_item *b = cmp >= 0 ? &right.items[j++] : NULL;
        bool same_oid = !cmp && source_oid_eq(&a->oid, &b->oid);
        if (same_oid && a->mode == b->mode) continue;
        source_tree_item *item = b ? b : a;
        size_t len = prefix + item->name_len;
        if (len + 1 >= SOURCE_PATH_MAX) {
            rc = SOURCE_ERR_FORMAT;
            break;
        }
        memcpy(path + prefix, item->name, item->name_len);
        if (item->mode == 040000) {
            path[len] = '/';
            rc = diff_walk(odb, a ? &a->oid : NULL, b ? &b->oid : NULL, path, len + 1, depth + 1, diff);
            continue;
        }
        char *name = source_arena_strndup(&diff->paths, path, len);
        if (!name || !source_vec_grow((void **)&diff->items, &diff->cap, diff->count + 1, sizeof(source_change), 32)) {
            rc = SOURCE_ERR_NOMEM;
            break;
        }
        source_change *change = &diff->items[diff->count++];
        memset(change, 0, sizeof(*change));
        change->kind = !a ? SOURCE_ADD : !b ? SOURCE_DELETE :
                       ((a->mode ^ b->mode) & 0170000) ? SOURCE_TYPE_CHANGE :
                       same_oid ? SOURCE_MODE_CHANGE : SOURCE_MODIFY;
        change->before.path = change->after.path = name;
        change->before.path_len = change->after.path_len = (uint32_t)len;
        if (a) {
            change->before.mode = a->mode;
            change->before.oid = a->oid;
        }
        if (b) {
            change->after.mode = b->mode;
            change->after.oid = b->oid;
        }
    }
    source_tree_free(&left);
    source_tree_free(&right);
    return rc;
}

int source_tree_diff(source_odb *odb, const source_oid *from, const source_oid *to, const source_index *idx, source_diff *diff) {
    char path[SOURCE_PATH_MAX];
    diff->paths = (source_arena){.default_block_size = 4096};
    int rc = diff_walk(odb, from, to, path, 0, 0, diff);
    if (rc || !diff->count || !idx || !idx->count) return rc;
    oid_map map = {0};
    rc = oid_map_init(&map, diff->count);
    if (rc) return rc;
    for (size_t i = 0; i < diff->count; i++) {
        const source_index_entry *e = &diff->items[i].after;
        if (S_ISREG(e->mode)) oid_map_slot_for(&map, &e->oid)->entry = e;
    }
    for (size_t i = 0; i < idx->count; i++) {
        const source_index_entry *e = &idx->entries[i];
        oid_map_slot *slot = oid_map_slot_for(&map, &e->oid);
        if (slot->entry && !slot->donor && entry_is_certifiable_reg(e, &idx->index_mtime)) slot->donor = e;
    }
    for (size_t i = 0; i < diff->count; i++) {
        source_change *c = &diff->items[i];
        if (!S_ISREG(c->after.mode)) continue;
        c->donor = oid_map_slot_for(&map, &c->after.oid)->donor;
    }
    free(map.slots);
    return rc;
}

void source_diff_free(source_diff *diff) {
    free(diff->items);
    source_arena_free(&diff->paths);
}
