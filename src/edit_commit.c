#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "edit.h"
#include "config.h"
#include "deflate.h"
#include "refs.h"
#include "tree.h"
#include "util.h"
#include "worktree.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    const char *path, *file;
    uint32_t mode;
    bool remove;
} change;

typedef struct {
    source_repo repo;
    source_odb odb;
    source_config_extra extra;
    source_arena arena;
    source_buf message, author, committer;
    const char *file, *author_arg, *date, *base, *ref;
    bool direct, amend, verify_off, empty, empty_message, quiet, json;
    change *changes;
    size_t count;
    source_oid old, tree, oid, *parents;
    size_t nparents;
    char branch[SOURCE_PATH_MAX];
} commit;

static int change_cmp(const void *va, const void *vb) {
    const change *a = va, *b = vb;
    return strcmp(a->path, b->path);
}

static bool add_change(commit *c, const char *flag, const char *arg) {
    const char *eq = !strcmp(flag, "--rm") ? NULL : strchr(arg, '=');
    size_t n = eq ? (size_t)(eq - arg) : strlen(arg);
    if (!source_path_is_safe(arg, n)) return false;
    change *d = &c->changes[c->count++];
    d->path = source_arena_strndup(&c->arena, arg, n);
    if (!d->path) return false;
    if (!strcmp(flag, "--rm")) d->remove = true;
    else if (!eq || !eq[1]) return false;
    else if (!strcmp(flag, "--put")) d->file = eq + 1;
    else if (source_word_index(eq + 1, "100644\0" "100755\0" "120000\0") >= 0)
        d->mode = (uint32_t)strtoul(eq + 1, NULL, 8);
    else return false;
    return true;
}

static bool parse(commit *c, int argc, char **argv) {
    for (int i = 0; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--tree-only")) c->direct = true;
        else if (!strcmp(arg, "--amend")) c->amend = true;
        else if (!strcmp(arg, "--allow-empty")) c->empty = true;
        else if (!strcmp(arg, "--allow-empty-message")) c->empty_message = true;
        else if (!strcmp(arg, "--no-verify")) c->verify_off = true;
        else if (!strcmp(arg, "--json")) c->json = true;
        else if (!strcmp(arg, "-q") || !strcmp(arg, "--quiet")) c->quiet = true;
        else if (!strncmp(arg, "--author=", 9)) c->author_arg = arg + 9;
        else if (!strncmp(arg, "--date=", 7)) c->date = arg + 7;
        else if (!strncmp(arg, "-m", 2) || !strncmp(arg, "-qm", 3)) {
            if (arg[1] == 'q') {
                c->quiet = true;
                arg++;
            }
            const char *text = arg[2] ? arg + 2 : argv[++i];
            if (!text || c->file || (c->message.len && source_buf_append_ch(&c->message, '\n')) ||
                source_buf_append_str(&c->message, text) || source_buf_append_ch(&c->message, '\n')) return false;
        } else {
            if (++i == argc) return false;
            if (!strcmp(arg, "-F") && !c->message.len) c->file = argv[i];
            else if (!strcmp(arg, "--from")) c->base = argv[i];
            else if (!strcmp(arg, "--ref")) c->ref = argv[i];
            else if (source_word_index(arg, "--put\0--mode\0--rm\0") >= 0) {
                if (!c->changes) c->changes = calloc((size_t)argc, sizeof(change));
                if (!c->changes || !add_change(c, arg, argv[i])) return false;
            } else return false;
        }
    }
    if (!c->file && !c->message.len) return false;
    if (!c->direct) return !c->base && !c->ref && !c->count;
    if (!c->base || c->amend) return false;
    if (c->count > 1) qsort(c->changes, c->count, sizeof(change), change_cmp);
    size_t n = 0;
    for (size_t i = 0; i < c->count; i++) {
        change d = c->changes[i];
        if (n && !strcmp(d.path, c->changes[n - 1].path)) {
            change *prev = c->changes + n - 1;
            if (d.remove || prev->remove || (prev->file && d.file) || (prev->mode && d.mode)) return false;
            if (d.file) prev->file = d.file;
            if (d.mode) prev->mode = d.mode;
        } else c->changes[n++] = d;
    }
    c->count = n;
    return true;
}

static bool write_object(source_odb *odb, const char *type, const void *data, size_t len, source_oid *oid) {
    return !source_hash_git_object(odb->hash_alg, type, data, len, true, oid) &&
           source_store_object(odb->objects_dir, oid, type, data, len);
}

static bool emit(source_buf *buf, uint32_t mode, const char *name, size_t len, const source_oid *oid) {
    const char *text = mode == 040000 ? "40000 " : mode == 0100644 ? "100644 " : mode == 0100755 ? "100755 " :
                       mode == 0120000 ? "120000 " : mode == 0160000 ? "160000 " : NULL;
    return text && !source_buf_append_str(buf, text) && !source_buf_append(buf, name, len) &&
           !source_buf_append_ch(buf, 0) && !source_buf_append(buf, oid->bytes, oid->len);
}

static bool put_blob(source_odb *odb, const change *d, source_tree_item *item) {
    if (item->mode == 040000 || item->mode == 0160000) return false;
    if (d->mode) item->mode = d->mode;
    if (item->mode == 0120000 && source_str_eq_ci_n(item->name, item->name_len, ".gitmodules")) return false;
    if (!d->file) return item->oid.len != 0;
    uint8_t *data;
    size_t len;
    if (source_read_entire_file(d->file, &data, &len)) return false;
    bool ok = write_object(odb, "blob", data, len, &item->oid);
    free(data);
    return ok;
}

static bool reserved_name(const char *name, size_t len) {
    char key[5];
    size_t n = 0, end = 0;
    for (size_t i = 0; i < len && name[i] != ':' && name[i] != '\\'; i++) {
        const uint8_t *p = (const uint8_t *)name + i;
        if (len - i >= 3) {
            unsigned code = (unsigned)p[0] << 16 | (unsigned)p[1] << 8 | p[2];
            if (code == 0xefbbbf || (code >= 0xe2808c && code <= 0xe2808f) ||
                (code >= 0xe280aa && code <= 0xe280ae) || (code >= 0xe281aa && code <= 0xe281af)) {
                i += 2;
                continue;
            }
        }
        if (n < sizeof(key)) key[n] = name[i];
        n++;
        if (name[i] != ' ' && name[i] != '.') end = n;
    }
    return end <= sizeof(key) && (source_str_eq_ci_n(key, end, ".git") || source_str_eq_ci_n(key, end, "git~1"));
}

static bool patch_tree(source_odb *odb, source_oid *id, change *edits, size_t count, size_t prefix, unsigned depth) {
    if (depth >= 256) return false;
    source_tree tree = {0};
    if (id->len && source_tree_read(odb, id, &tree)) return false;
    source_buf raw = {0};
    size_t total = tree.count, cap = total;
    bool ok = false;
    for (size_t i = 0; i < count;) {
        change *d = edits + i;
        const char *name = d->path + prefix;
        size_t len = strcspn(name, "/"), end = i + 1;
        if (reserved_name(name, len)) goto done;
        bool dir = name[len] == '/';
        if (dir) {
            size_t plen = prefix + len + 1;
            while (end < count && !strncmp(d->path, edits[end].path, plen)) end++;
            char *leaf = source_strdup_n(d->path, plen - 1);
            if (!leaf) goto done;
            bool conflict = i && bsearch(&(change){.path = leaf}, edits, i, sizeof(change), change_cmp);
            free(leaf);
            if (conflict) goto done;
        }
        source_tree_item key = {.name = name, .name_len = len, .mode = 0100644};
        source_tree_item *item = NULL;
        if (tree.count) {
            item = bsearch(&key, tree.items, tree.count, sizeof(key), source_tree_item_cmp);
            if (!item) {
                key.mode = 040000;
                item = bsearch(&key, tree.items, tree.count, sizeof(key), source_tree_item_cmp);
            }
        }
        if (!item) {
            if (d->remove && !dir) goto done;
            if (!source_vec_grow((void **)&tree.items, &cap, total + 1, sizeof(key), 8)) goto done;
            item = &tree.items[total++];
            *item = key;
            item->mode = dir ? 040000 : 0100644;
        }
        if (dir) {
            if (item->mode != 040000 || !patch_tree(odb, &item->oid, d, end - i, prefix + len + 1, depth + 1)) goto done;
        } else if (d->remove) item->oid.len = 0;
        else if (!put_blob(odb, d, item)) goto done;
        i = end;
    }
    for (size_t i = 0, j = tree.count; i < tree.count || j < total;) {
        bool insert = j < total && (i == tree.count || source_tree_item_cmp(tree.items + j, tree.items + i) < 0);
        source_tree_item *item = tree.items + (insert ? j++ : i++);
        if (item->oid.len && !emit(&raw, item->mode, item->name, item->name_len, &item->oid)) goto done;
    }
    id->len = 0;
    ok = (prefix && !raw.len) || write_object(odb, "tree", raw.data, raw.len, id);
done:
    source_buf_free(&raw);
    source_tree_free(&tree);
    return ok;
}

typedef struct {
    size_t prefix, count;
    source_oid oid;
    const uint8_t *raw;
    size_t len;
} cache_entry;

typedef struct {
    source_index idx;
    cache_entry **cache;
    source_buf records;
    bool refresh;
    source_odb *odb;
    char path[SOURCE_PATH_MAX];
} staged;

static bool cache_read(staged *s, const uint8_t **cursor, const uint8_t *end, size_t prefix, unsigned depth) {
    const uint8_t *p = *cursor, *nul = memchr(p, 0, (size_t)(end - p));
    if (!nul || depth >= 256) return false;
    size_t len = (size_t)(nul - p);
    if (depth) {
        if (!len || prefix + len + 1 >= sizeof(s->path) || memchr(p, '/', len)) return false;
        memcpy(s->path + prefix, p, len);
        prefix += len;
        s->path[prefix++] = '/';
    } else if (len) return false;
    const char *num = (const char *)nul + 1;
    const uint8_t *nl = memchr(num, '\n', (size_t)(end - nul - 1));
    if (!nl || (*num != '-' && (*num < '0' || *num > '9'))) return false;
    char *tail;
    long n = strtol(num, &tail, 10);
    if (n < -1 || n > UINT32_MAX || *tail != ' ' || tail[1] < '0' || tail[1] > '9') return false;
    long children = strtol(tail + 1, &tail, 10);
    if ((uint8_t *)tail != nl || children < 0 || children > UINT32_MAX) return false;
    cache_entry *entry = NULL;
    *cursor = nl + 1;
    if (n >= 0) {
        size_t raw = source_oid_rawsz(s->odb->hash_alg);
        if ((size_t)(end - *cursor) < raw) return false;
        size_t start = source_index_lower_bound(&s->idx, s->path, prefix);
        size_t stop = start + (size_t)n;
        const source_index_entry *e = s->idx.entries;
        if (stop > s->idx.count || (n && strncmp(e[stop - 1].path, s->path, prefix)) ||
            (stop < s->idx.count && !strncmp(e[stop].path, s->path, prefix))) return false;
        if (n && !s->cache[start]) {
            entry = source_arena_alloc(&s->idx.arena, sizeof(*entry), _Alignof(cache_entry));
            if (!entry) return false;
            *entry = (cache_entry){.prefix = prefix, .count = (size_t)n, .oid.len = (uint8_t)raw, .raw = p};
            memcpy(entry->oid.bytes, *cursor, raw);
            s->cache[start] = entry;
        }
        *cursor += raw;
    }
    for (long i = 0; i < children; i++) {
        if (!cache_read(s, cursor, end, prefix, depth + 1)) return false;
    }
    if (entry) entry->len = (size_t)(*cursor - p);
    return true;
}

static bool index_ready(staged *s, const char *git_dir) {
    source_index *idx = &s->idx;
    if (source_path_join(s->path, sizeof(s->path), git_dir, "index")) return false;
    int rc = source_index_read(s->path, s->odb->hash_alg, idx);
    if (rc) return rc == SOURCE_ERR_NOTFOUND;
    if (!source_index_verified(idx, s->odb->hash_alg)) return false;
    size_t end = idx->mmap_len - source_oid_rawsz(s->odb->hash_alg);
    for (size_t i = 0; i < idx->count; i++) {
        source_index_entry *e = idx->entries + i;
        if (e->ext_flags || !source_path_is_safe(e->path, e->path_len) || source_oid_is_zero(&e->oid) ||
            (i && strcmp(e[-1].path, e->path) >= 0)) return false;
    }
    s->refresh = idx->count && !idx->has_root_tree;
    for (size_t pos = idx->entries_end; pos < end;) {
        const uint8_t *ext = idx->mmap_base + pos, *p = ext + 8;
        size_t len = source_get_be32(ext + 4);
        if (!memcmp(ext, "TREE", 4) && idx->count) {
            if (s->cache) return false;
            s->cache = calloc(idx->count, sizeof(*s->cache));
            if (!s->cache || !cache_read(s, &p, ext + 8 + len, 0, 0) || p != ext + 8 + len) return false;
        } else s->refresh = false;
        pos += 8 + len;
    }
    return true;
}

static bool object_type(source_odb *odb, const source_oid *oid, source_obj_type want) {
    source_obj_type type;
    return !source_odb_read_header(odb, oid, &type) && type == want;
}

static int record_cmp(const void *va, const void *vb) {
    const source_buf *a = va, *b = vb;
    size_t alen = strlen(a->data), blen = strlen(b->data);
    return alen == blen ? memcmp(a->data, b->data, alen) : (alen < blen ? -1 : 1);
}

static bool index_tree(staged *s, size_t *pos, size_t prefix, unsigned depth, source_oid *id, source_buf *records) {
    if (depth >= 256) return false;
    cache_entry *cached = s->cache ? s->cache[*pos] : NULL;
    if (cached && cached->prefix == prefix && object_type(s->odb, &cached->oid, SOURCE_OBJ_TREE)) {
        *id = cached->oid;
        *pos += cached->count;
        return !records || !source_buf_append(records, cached->raw, cached->len);
    }
    source_buf raw = {0}, *children = NULL;
    size_t count = 0, cap = 0;
    bool ok = false;
    size_t start = *pos;
    while (*pos < s->idx.count) {
        const source_index_entry *e = s->idx.entries + *pos;
        if (prefix && strncmp(e->path, s->idx.entries[start].path, prefix)) break;
        const char *name = e->path + prefix;
        size_t len = strcspn(name, "/");
        uint32_t mode = e->mode;
        source_oid oid = e->oid;
        if (name[len]) {
            mode = 040000;
            source_buf *child = NULL;
            if (records) {
                if (!source_vec_grow((void **)&children, &cap, count + 1, sizeof(*child), 4)) goto done;
                child = &children[count++];
                *child = (source_buf){0};
            }
            if (!index_tree(s, pos, prefix + len + 1, depth + 1, &oid, child)) goto done;
        } else {
            if (mode != 0160000 && !object_type(s->odb, &oid, SOURCE_OBJ_BLOB)) goto done;
            (*pos)++;
        }
        if (!emit(&raw, mode, name, len, &oid)) goto done;
    }
    if (!write_object(s->odb, "tree", raw.data, raw.len, id)) goto done;
    if (records) {
        const char *path = s->idx.entries[start].path;
        size_t end = prefix ? prefix - 1 : 0, begin = end;
        while (begin && path[begin - 1] != '/') begin--;
        if (source_buf_append(records, path + begin, end - begin) ||
            source_buf_appendf(records, "%c%zu %zu\n", 0, *pos - start, count) ||
            source_buf_append(records, id->bytes, id->len)) goto done;
        if (count > 1) qsort(children, count, sizeof(*children), record_cmp);
        for (size_t i = 0; i < count; i++) {
            if (source_buf_append(records, children[i].data, children[i].len)) goto done;
        }
    }
    ok = true;
done:
    for (size_t i = 0; i < count; i++) source_buf_free(children + i);
    free(children);
    source_buf_free(&raw);
    return ok;
}

static bool refresh_index(staged *s, int fd) {
    if (!s->records.len || s->records.len > UINT32_MAX) return false;
    uint8_t hdr[8] = "TREE";
    source_put_be32(hdr + 4, (uint32_t)s->records.len);
    source_hash_ctx hash;
    source_oid sum;
    source_hash_init(&hash, s->odb->hash_alg, false);
    source_hash_update(&hash, s->idx.mmap_base, s->idx.entries_end);
    source_hash_update(&hash, hdr, sizeof(hdr));
    source_hash_update(&hash, s->records.data, s->records.len);
    struct timespec times[] = {{.tv_nsec = UTIME_OMIT}, s->idx.index_mtime};
    return !source_hash_final(&hash, &sum) && !source_write_all(fd, s->idx.mmap_base, s->idx.entries_end) &&
           !source_write_all(fd, hdr, sizeof(hdr)) && !source_write_all(fd, s->records.data, s->records.len) &&
           !source_write_all(fd, sum.bytes, sum.len) && !futimens(fd, times);
}

static bool whitespace(char ch) {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

static bool message(commit *c) {
    source_buf *b = &c->message;
    if (c->file) {
        if (!strcmp(c->file, "-")) {
            char data[8192];
            size_t n;
            while ((n = fread(data, 1, sizeof(data), stdin))) {
                if (source_buf_append(b, data, n)) return false;
            }
            if (ferror(stdin)) return false;
        } else {
            uint8_t *data;
            if (source_read_entire_file(c->file, &data, &b->len)) return false;
            b->data = (char *)data;
            b->cap = b->len + 1;
        }
        if (b->len && memchr(b->data, 0, b->len)) return false;
    }
    if (source_buf_reserve(b, 1)) return false;
    size_t dst = 0;
    bool blank = false;
    for (size_t pos = 0; pos < b->len;) {
        size_t start = pos;
        while (pos < b->len && b->data[pos] != '\n') pos++;
        size_t end = pos++;
        while (end > start && whitespace(b->data[end - 1])) end--;
        if (end == start) {
            blank = dst != 0;
            continue;
        }
        if (blank) b->data[dst++] = '\n';
        blank = false;
        memmove(b->data + dst, b->data + start, end - start);
        dst += end - start;
        b->data[dst++] = '\n';
    }
    b->data[dst] = 0;
    b->len = dst;
    return true;
}

static bool ident_part(source_buf *out, const char *text, size_t len) {
    const char *trim = " \t\r\n.,:;<>\\\"'";
    while (len && strchr(trim, *text)) {
        text++;
        len--;
    }
    while (len && strchr(trim, text[len - 1])) len--;
    return len && !memchr(text, '\n', len) && !memchr(text, '<', len) && !memchr(text, '>', len) &&
           !source_buf_append(out, text, len);
}

static bool identity(commit *c, bool author, const char *original, time_t now) {
    source_buf *out = author ? &c->author : &c->committer;
    const char *name = getenv(author ? "GIT_AUTHOR_NAME" : "GIT_COMMITTER_NAME");
    const char *email = getenv(author ? "GIT_AUTHOR_EMAIL" : "GIT_COMMITTER_EMAIL");
    const char *date = getenv(author ? "GIT_AUTHOR_DATE" : "GIT_COMMITTER_DATE");
    if (!name) name = c->extra.user_name;
    if (!email) email = c->extra.user_email[0] ? c->extra.user_email : getenv("EMAIL");
    const char *override = author && c->author_arg ? c->author_arg : original;
    if (override) {
        const char *lt = strchr(override, '<'), *gt = lt ? strchr(lt, '>') : NULL;
        if (!gt || (override != original && gt[1]) || !ident_part(out, override, (size_t)(lt - override)) ||
            source_buf_append_str(out, " <") || !ident_part(out, lt + 1, (size_t)(gt - lt - 1))) return false;
    } else if (!email || !ident_part(out, name, strlen(name)) || source_buf_append_str(out, " <") ||
               !ident_part(out, email, strlen(email))) return false;
    if (source_buf_append_str(out, "> ")) return false;
    if (author && c->date) date = c->date;
    else if (original) {
        const char *gt = strchr(original, '>');
        return gt && gt[1] == ' ' && gt[2] && !source_buf_append_str(out, gt + 2);
    }
    return source_ident_date(out, date, now);
}

static bool exists_any(const char *dir, const char *names) {
    for (const char *name = names; *name; name += strlen(name) + 1) {
        if (source_joined_stat(dir, name, NULL, false) || errno != ENOENT) return true;
    }
    return false;
}

static bool commit_setting(const char *section, const char *sub, const char *key, const char *value) {
    if (*sub) return true;
    switch (source_word_index_ci(section, "commit\0author\0i18n\0extensions\0")) {
    case 0:
        if (source_str_eq_ci(key, "gpgsign")) return !source_parse_git_bool(value, false);
        return !source_str_eq_ci(key, "cleanup");
    case 1: return source_word_index_ci(key, "name\0email\0") < 0;
    case 2: return !source_str_eq_ci(key, "commitencoding");
    case 3: return !source_str_eq_ci(key, "compatobjectformat");
    default: return true;
    }
}

static bool supported(commit *c) {
    source_repo *r = &c->repo;
    if (source_repo_env() || source_env_any("GIT_OBJECT_DIRECTORY\0GIT_ALTERNATE_OBJECT_DIRECTORIES\0GIT_NAMESPACE\0"
                                            "GIT_QUARANTINE_PATH\0GIT_REFLOG_ACTION\0") ||
        (!c->direct && getenv("GIT_INDEX_FILE")) || source_repo_discover(NULL, r) ||
        (!c->direct && r->is_bare)) return false;
    source_config cfg;
    source_config_extra *x = &c->extra;
    source_read_symref_joined(r->git_dir, "HEAD", c->branch, sizeof(c->branch));
    const char *branch = !strncmp(c->branch, "refs/heads/", 11) ? c->branch + 11 : NULL;
    if ((!c->direct && *c->branch && !branch) ||
        source_config_scan(r->git_dir, r->common_dir, &cfg, x, branch, NULL, commit_setting) ||
        cfg.has_reftable || cfg.has_include_if || cfg.has_promisor || x->has_invalid_config ||
        x->needs_git_ident || x->shared_repository ||
        (!c->direct && (cfg.is_bare || cfg.sparse_checkout || x->has_worktree)) ||
        exists_any(r->git_dir, "MERGE_HEAD\0CHERRY_PICK_HEAD\0REVERT_HEAD\0")) return false;
    if (!x->log_all_ref_updates_explicit) x->log_all_ref_updates = !cfg.is_bare;
    if (!c->verify_off && strcmp(cfg.hooks_path, "/dev/null")) {
        char dir[SOURCE_PATH_MAX];
        if (cfg.has_config_hooks) return false;
        if (!*cfg.hooks_path) {
            if (source_path_join(dir, sizeof(dir), r->common_dir, "hooks")) return false;
        } else if ((c->direct && cfg.hooks_path[0] != '/') ||
                   !source_path_join_rel(r->top_level, cfg.hooks_path, dir, sizeof(dir))) return false;
        if (exists_any(dir, "pre-commit\0prepare-commit-msg\0commit-msg\0post-commit\0reference-transaction\0") ||
            (c->amend && exists_any(dir, "post-rewrite\0"))) return false;
    }
    if (!c->direct || (c->ref && !strcmp(c->ref, "HEAD"))) c->ref = *c->branch ? c->branch : "HEAD";
    if (c->ref && strcmp(c->ref, "HEAD")) {
        if (strncmp(c->ref, "refs/", 5) || !source_refs_is_valid_branch_name(c->ref) ||
            !strncmp(c->ref, "refs/bisect/", 12) || !strncmp(c->ref, "refs/worktree/", 14) ||
            !strncmp(c->ref, "refs/rewritten/", 15) || source_refs_has_df_conflict(r->common_dir, c->ref) ||
            source_read_symref_joined(r->common_dir, c->ref, NULL, 0)) return false;
    }
    return !source_odb_prepare(&c->odb, r->common_dir, cfg.hash_alg);
}

static bool direct_base(commit *c) {
    const char *base = c->base;
    const char *git = c->repo.git_dir, *common = c->repo.common_dir;
    source_hash_alg alg = c->odb.hash_alg;
    if (source_oid_from_hex(base, strlen(base), alg, &c->old)) {
        if (!strcmp(base, "HEAD") || !strcmp(base, "@")) {
            if (source_refs_read_head(git, common, alg, &c->old, NULL, 0)) return false;
        } else {
            if (!source_refs_is_valid_branch_name(base)) return false;
            if (!strncmp(base, "refs/", 5)) {
                if (source_refs_resolve_ref(git, common, alg, base, &c->old)) return false;
            } else {
                char full[SOURCE_PATH_MAX];
                const char *prefixes[] = {"refs/tags/", "refs/heads/", "refs/remotes/", NULL};
                for (int i = 0;; i++) {
                    if (!prefixes[i] || source_path_join(full, sizeof(full), prefixes[i], base)) return false;
                    if (!source_refs_resolve_ref(git, common, alg, full, &c->old)) break;
                }
            }
        }
    }
    return !source_refs_peel_tip(&c->odb, &c->old);
}

static bool ancestry(commit *c, source_oid *compare, const char **original) {
    if (c->direct) {
        if (!direct_base(c)) return false;
    } else {
        int rc = source_refs_read_head(c->repo.git_dir, c->repo.common_dir, c->odb.hash_alg, &c->old, NULL, 0);
        if (rc) return rc == SOURCE_ERR_NOTFOUND && *c->branch && !c->amend;
    }
    if (!c->amend) {
        c->parents = &c->old;
        c->nparents = 1;
        return !source_refs_commit_tree(&c->odb, &c->old, compare, NULL, NULL);
    }
    uint8_t *raw = NULL;
    size_t len, cap = 0;
    bool ok = false;
    if (source_odb_read_commit(&c->odb, &c->old, &raw, &len)) goto done;
    const uint8_t *p = raw;
    source_oid oid;
    if (!source_refs_take_oid(&c->odb, &p, &len, "tree ", &oid)) goto done;
    while (source_refs_take_oid(&c->odb, &p, &len, "parent ", &oid)) {
        if (!source_vec_grow((void **)&c->parents, &cap, c->nparents + 1, sizeof(oid), 2)) goto done;
        c->parents[c->nparents++] = oid;
    }
    if (len < 8 || memcmp(p, "author ", 7)) goto done;
    const uint8_t *end = memchr(p, '\n', len);
    if (!end || end < p + 7) goto done;
    *original = source_arena_strndup(&c->arena, (const char *)p + 7, (size_t)(end - p - 7));
    ok = *original && (c->nparents != 1 || !source_refs_commit_tree(&c->odb, c->parents, compare, NULL, NULL));
done:
    free(raw);
    return ok;
}

static bool make_commit(commit *c) {
    source_buf raw = {0};
    char hex[SOURCE_OID_MAX_HEXSZ + 1];
    source_oid_to_hex(&c->tree, hex);
    bool ok = !source_buf_appendf(&raw, "tree %s\n", hex);
    for (size_t i = 0; ok && i < c->nparents; i++) {
        source_oid_to_hex(c->parents + i, hex);
        ok = !source_buf_appendf(&raw, "parent %s\n", hex);
    }
    ok = ok && !source_buf_appendf(&raw, "author %s\ncommitter %s\n\n", c->author.data, c->committer.data) &&
         !source_buf_append(&raw, c->message.data, c->message.len) &&
         write_object(&c->odb, "commit", raw.data, raw.len, &c->oid);
    source_buf_free(&raw);
    return ok;
}

static bool current(commit *c) {
    source_oid old;
    const char *dir = !strcmp(c->ref, "HEAD") ? c->repo.git_dir : c->repo.common_dir;
    if (source_read_symref_joined(dir, c->ref, NULL, 0)) return false;
    int rc = source_refs_resolve_ref(c->repo.git_dir, c->repo.common_dir, c->odb.hash_alg, c->ref, &old);
    return c->old.len ? !rc && source_oid_eq(&c->old, &old) : rc == SOURCE_ERR_NOTFOUND;
}

static bool reflog_line(commit *c, source_buf *line) {
    char old[SOURCE_OID_MAX_HEXSZ + 1], hex[SOURCE_OID_MAX_HEXSZ + 1];
    if (c->old.len) source_oid_to_hex(&c->old, old);
    else source_oid_zero_hex(c->odb.hash_alg, old);
    source_oid_to_hex(&c->oid, hex);
    const char *suffix = c->amend ? " (amend)" : !c->old.len ? " (initial)" : "";
    if (source_buf_appendf(line, "%s %s %s\tcommit%s:", old, hex, c->committer.data, suffix)) return false;
    bool space = true;
    for (const char *p = c->message.data; *p && *p != '\n'; p++) {
        if (whitespace(*p)) space = true;
        else {
            if ((space && source_buf_append_ch(line, ' ')) || source_buf_append_ch(line, *p)) return false;
            space = false;
        }
    }
    return !source_buf_append_ch(line, '\n');
}

typedef struct {
    int fd;
    off_t size;
} log_file;

static bool open_log(log_file *log, const char *dir, const char *ref, bool create) {
    char path[SOURCE_PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/logs/%s", dir, ref) >= SOURCE_PATH_MAX ||
        (create && source_mkdir_parent(path))) return false;
    log->fd = open(path, O_WRONLY | O_APPEND | O_NOFOLLOW | O_NONBLOCK | (create ? O_CREAT : 0), 0666);
    if (log->fd < 0) return !create && errno == ENOENT;
    struct stat st;
    if (fstat(log->fd, &st) || !S_ISREG(st.st_mode)) return false;
    log->size = st.st_size;
    return true;
}

static bool publish(commit *c) {
    bool detached = !strcmp(c->ref, "HEAD");
    bool attached = !strcmp(c->ref, c->branch);
    const char *git = c->repo.git_dir, *dir = detached ? git : c->repo.common_dir;
    source_ref_lock head = {0}, target = {0};
    char hex[SOURCE_OID_MAX_HEXSZ + 2], branch[SOURCE_PATH_MAX];
    source_oid_to_hex(&c->oid, hex);
    size_t n = (size_t)c->oid.len * 2;
    hex[n++] = '\n';
    if (source_refs_stage(&target, dir, c->ref, hex, n)) return false;
    bool guard = attached && !source_refs_stage(&head, git, "HEAD", "", 0);
    bool ok = (!attached || (guard && source_read_symref_joined(git, "HEAD", branch, sizeof(branch)) &&
                             !strcmp(c->branch, branch))) && current(c);
    log_file logs[2] = {{.fd = -1}, {.fd = -1}};
    source_buf line = {0};
    bool create = c->extra.log_all_ref_updates;
    ok = ok && reflog_line(c, &line) && open_log(&logs[0], dir, c->ref, create) &&
         (!attached || open_log(&logs[1], git, "HEAD", create));
    size_t written = 0;
    while (ok && written < 2) {
        int fd = logs[written++].fd;
        if (fd >= 0 && source_write_all(fd, line.data, line.len)) ok = false;
    }
    if (source_refs_finish(&target, ok)) ok = false;
    for (size_t i = 0; i < 2; i++) {
        if (logs[i].fd < 0) continue;
        if (!ok && i < written && ftruncate(logs[i].fd, logs[i].size)) perror("reflog");
        close(logs[i].fd);
    }
    if (guard) source_refs_finish(&head, false);
    source_buf_free(&line);
    return ok;
}

static void output(commit *c) {
    char hex[SOURCE_OID_MAX_HEXSZ + 1], tree[SOURCE_OID_MAX_HEXSZ + 1];
    source_oid_to_hex(&c->oid, hex);
    if (c->json) {
        source_oid_to_hex(&c->tree, tree);
        source_buf out = {0};
        source_buf_appendf(&out, "{\"oid\":\"%s\",\"tree\":\"%s\",\"parents\":[", hex, tree);
        for (size_t i = 0; i < c->nparents; i++) {
            source_oid_to_hex(c->parents + i, hex);
            source_buf_appendf(&out, "%s\"%s\"", i ? "," : "", hex);
        }
        source_json_append_kv(&out, "],\"ref\":", c->ref);
        source_buf_append_str(&out, "}\n");
        source_flush_buf_stdout(&out);
    } else if (!c->quiet) {
        if (c->direct) puts(hex);
        else {
            const char *name = *c->branch ? c->branch + 11 : "detached HEAD";
            printf("[%s%s %.7s] %.*s\n", name, c->nparents ? "" : " (root-commit)", hex,
                   (int)strcspn(c->message.data, "\n"), c->message.data);
        }
    }
}

static int execute(commit *c, staged *s) {
    source_oid compare = {0};
    const char *original = NULL;
    time_t now = time(NULL);
    if (source_odb_index(&c->odb) || c->odb.has_promisor_pack || !ancestry(c, &compare, &original) ||
        !identity(c, true, original, now) || !identity(c, false, NULL, now) ||
        (!c->direct && !index_ready(s, c->repo.git_dir))) return -1;
    if (c->ref && !current(c)) return source_error(c->json, "The target ref has changed.", 128);
    if (!message(c)) return source_error(c->json, "Cannot read commit message.", 128);
    if (!c->message.len && !c->empty_message) return source_error(c->json, "Empty commit message.", 1);
    if (c->direct) {
        c->tree = compare;
        if (c->count && !patch_tree(&c->odb, &c->tree, c->changes, c->count, 0, 0))
            return source_error(c->json, "Cannot apply tree edits.", 128);
    } else {
        size_t pos = 0;
        if (!index_tree(s, &pos, 0, 0, &c->tree, s->refresh ? &s->records : NULL))
            return source_error(c->json, "Cannot write staged tree.", 128);
        if (!c->empty && (c->nparents ? source_oid_eq(&c->tree, &compare) : !pos))
            return source_git_wrapper_active() ? -1 : source_error(c->json, "Nothing to commit.", 1);
    }
    if (!make_commit(c)) return source_error(c->json, "Cannot write commit object.", 128);
    if (c->ref && !publish(c)) return source_error(c->json, "Cannot update the target ref.", 128);
    return 0;
}

static int commit_index(commit *c) {
    char path[SOURCE_PATH_MAX], lock[SOURCE_PATH_MAX];
    if (source_path_join(path, sizeof(path), c->repo.git_dir, "index") ||
        source_path_join(lock, sizeof(lock), c->repo.git_dir, "index.lock")) return -1;
    int fd = open(lock, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW, 0666);
    if (fd < 0) return source_error(c->json, "Cannot lock the index.", 128);
    staged s = {.odb = &c->odb};
    int rc = execute(c, &s);
    bool refresh = !rc && refresh_index(&s, fd);
    if (close(fd)) refresh = false;
    source_finish_lock(lock, path, refresh);
    source_buf_free(&s.records);
    free(s.cache);
    source_index_free(&s.idx);
    return rc;
}

int source_edit_commit(int argc, char **argv) {
    commit c = {.arena = {.default_block_size = 1024}};
    int rc = -1;
    if (parse(&c, argc, argv) && supported(&c)) {
        rc = c.direct ? execute(&c, NULL) : commit_index(&c);
        if (!rc) output(&c);
        source_odb_close(&c.odb);
    }
    source_buf_free(&c.message);
    source_buf_free(&c.author);
    source_buf_free(&c.committer);
    source_arena_free(&c.arena);
    if (c.amend) free(c.parents);
    free(c.changes);
    return rc;
}
