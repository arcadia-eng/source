#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "fetch_refs.h"
#include "config.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern bool source_fetch_append;
extern const char *source_clone_filter;
bool source_net_ref(const char *name);
bool source_fetch_is_shallow(const source_oid *oid);
bool source_fetch_publish_shallow(void);
bool source_is_ancestor(source_odb *odb, const source_oid *old, const source_oid *tip);

typedef struct {
    source_odb *odb;
    source_oid *tips;
    size_t count, limit;
} have_list;

static bool promised(source_obj_type type) {
    return source_clone_filter && (type == SOURCE_OBJ_BLOB ||
           (type == SOURCE_OBJ_TREE && !strcmp(source_clone_filter, "tree:0")));
}

static bool has_type(source_odb *odb, const source_oid *oid, source_obj_type want) {
    if (promised(want)) return true;
    source_obj_type type;
    return !source_odb_read_header(odb, oid, &type) && type == want;
}

static bool loose_oid(const char *path, source_hash_alg alg, source_oid *oid) {
    char hex[SOURCE_OID_MAX_HEXSZ + 3];
    return source_read_trimmed_file(path, hex, sizeof(hex)) && !source_oid_from_hex(hex, strlen(hex), alg, oid);
}

static bool known_have(const have_list *list, const source_oid *oid) {
    for (size_t i = 0; i < list->count; i++)
        if (source_oid_eq(list->tips + i, oid)) return true;
    return false;
}

static void add_have(have_list *list, source_oid *oid) {
    source_obj_type type;
    if (known_have(list, oid) || source_odb_read_header(list->odb, oid, &type)) return;
    if (type != SOURCE_OBJ_COMMIT &&
        (type != SOURCE_OBJ_TAG || source_refs_peel_tip(list->odb, oid) || known_have(list, oid))) return;
    list->tips[list->count++] = *oid;
}

static void loose_haves(have_list *list, const char *dir, unsigned depth) {
    DIR *d = source_opendir_at(AT_FDCWD, dir);
    if (!d) return;
    char path[SOURCE_PATH_MAX];
    struct stat st;
    source_oid oid;
    const char *name;
    while (list->count < list->limit && (name = source_readdir_joined(d, dir, path, sizeof(path)))) {
        if (!source_refs_is_valid_branch_name(name) || lstat(path, &st)) continue;
        if (depth && S_ISDIR(st.st_mode))
            loose_haves(list, path, depth - 1);
        else if (S_ISREG(st.st_mode) && loose_oid(path, list->odb->hash_alg, &oid))
            add_have(list, &oid);
    }
    closedir(d);
}

int source_fetch_collect_haves(const source_repo *repo, source_odb *odb, source_hash_alg alg,
                               const char *priority_ref, source_oid *out, size_t max_tips, size_t *count_out) {
    have_list list = {odb, out, 0, max_tips};
    source_oid oid;
    const char *refs[] = {priority_ref, "HEAD", "refs/remotes", "refs/heads"};
    for (size_t i = 0; i < 4 && list.count < max_tips; i++) {
        if (!refs[i]) continue;
        if (i < 2) {
            if (!source_refs_resolve_ref(repo->git_dir, repo->common_dir, alg, refs[i], &oid))
                add_have(&list, &oid);
        } else {
            char path[SOURCE_PATH_MAX];
            if (!source_path_join(path, sizeof(path), repo->common_dir, refs[i]))
                loose_haves(&list, path, 32);
        }
    }
    if (list.count < max_tips) {
        char *raw = source_read_joined_trimmed_alloc(repo->common_dir, "packed-refs"), *lines = raw, *line;
        size_t hex = source_oid_hexsz(alg);
        while (list.count < max_tips && (line = strsep(&lines, "\r\n"))) {
            if (strlen(line) > hex + 6 && !memcmp(line + hex, " refs/", 6) &&
                !source_oid_from_hex(line, hex, alg, &oid) && !source_joined_stat(repo->common_dir, line + hex + 1, NULL, false))
                add_have(&list, &oid);
        }
        free(raw);
    }
    *count_out = list.count;
    return SOURCE_OK;
}

typedef struct {
    source_oid oid;
    uint32_t next;
} visit;

typedef struct {
    visit *items;
    size_t count, cap;
    uint32_t *buckets;
} commit_queue;

static bool enqueue(commit_queue *q, const source_oid *oid) {
    uint32_t *bucket = &q->buckets[source_get_be16(oid->bytes)];
    for (uint32_t i = *bucket; i; i = q->items[i - 1].next)
        if (source_oid_eq(&q->items[i - 1].oid, oid)) return true;
    if (q->count == 2000000 || !source_vec_grow((void **)&q->items, &q->cap, q->count + 1, sizeof(visit), 64))
        return false;
    q->items[q->count++] = (visit){*oid, *bucket};
    *bucket = (uint32_t)q->count;
    return true;
}

bool source_is_ancestor(source_odb *odb, const source_oid *old, const source_oid *tip) {
    commit_queue q = {.buckets = calloc(65536, sizeof(uint32_t))};
    if (!q.buckets) return false;
    bool found = false;
    bool ok = enqueue(&q, tip);
    for (size_t i = 0; ok && !found && i < q.count; i++) {
        const source_oid *oid = &q.items[i].oid;
        if (source_fetch_is_shallow(oid)) continue;
        uint8_t *raw = NULL;
        size_t len;
        if (source_odb_read_commit(odb, oid, &raw, &len)) {
            free(raw);
            break;
        }
        const uint8_t *p = raw;
        source_oid id;
        ok = source_refs_take_oid(odb, &p, &len, "tree ", &id);
        while (ok && source_refs_take_oid(odb, &p, &len, "parent ", &id)) {
            found = source_oid_eq(old, &id);
            if (found) break;
            ok = enqueue(&q, &id);
        }
        free(raw);
    }
    free(q.items);
    free(q.buckets);
    return found;
}

static const char types[][sizeof("commit")] = {"", "commit", "tree", "blob", "tag"};

static bool check_entries(source_odb *odb, const uint8_t *p, size_t len) {
    source_oid entry = {.len = (uint8_t)source_oid_rawsz(odb->hash_alg)};
    while (len) {
        const uint8_t *nul = memchr(p, 0, len);
        if (!nul) return false;
        size_t n = (size_t)(nul - p) + 1;
        if (len - n < entry.len || n < 8) return false;
        bool tree = !memcmp(p, "40000 ", 6);
        memcpy(entry.bytes, p + n, entry.len);
        if (memcmp(p, "160000 ", 7) && !has_type(odb, &entry, tree ? SOURCE_OBJ_TREE : SOURCE_OBJ_BLOB))
            return false;
        p += n + entry.len;
        len -= n + entry.len;
    }
    return true;
}

static bool identities(const uint8_t *p, size_t len) {
    size_t off = 0, n;
    const uint8_t *line;
    const char *key = "author \0committer \0";
    while (*key) {
        size_t prefix = strlen(key);
        if (!source_next_line(p, len, &off, &line, &n) || n <= prefix || memcmp(line, key, prefix)) return false;
        key += prefix + 1;
    }
    return true;
}

static bool unchanged(const source_fetch_ref_update *u) {
    return u->has_old && source_oid_eq(&u->new_oid, &u->old_oid);
}

static int walk(source_odb *odb, const source_fetch_ref_update *u, commit_queue *q) {
    bool stop_at_parents = unchanged(u);
    size_t pos = q->count;
    const source_oid *oid = &u->new_oid;
    source_oid next;
    source_obj_type want = u->is_tag ? SOURCE_OBJ_NONE : SOURCE_OBJ_COMMIT;
    unsigned tags = 0;
    bool tip = true;
    for (;;) {
        uint8_t *raw;
        size_t len;
        source_obj_type type;
        source_oid actual;
        if (source_odb_read(odb, oid, &type, &raw, &len)) return SOURCE_ERR_FORMAT;
        const uint8_t *p = raw;
        bool ok = (!want || type == want) && type >= SOURCE_OBJ_COMMIT && type <= SOURCE_OBJ_TAG &&
                  !source_hash_git_object(odb->hash_alg, types[type], raw, len, false, &actual) &&
                  source_oid_eq(oid, &actual);
        if (ok && type == SOURCE_OBJ_TAG) {
            static const char headers[][sizeof("type commit\ntag ")] = {
                "", "type commit\ntag ", "type tree\ntag ", "type blob\ntag ", "type tag\ntag "
            };
            ok = ++tags <= 16 && source_refs_take_oid(odb, &p, &len, "object ", &next);
            for (want = SOURCE_OBJ_COMMIT; want <= SOURCE_OBJ_TAG; want++) {
                size_t n = strlen(headers[want]);
                if (len >= n && !memcmp(p, headers[want], n)) break;
            }
            ok = ok && want <= SOURCE_OBJ_TAG;
        } else if (ok && type == SOURCE_OBJ_COMMIT) {
            ok = source_refs_take_oid(odb, &p, &len, "tree ", &next) && (tip || has_type(odb, &next, SOURCE_OBJ_TREE));
            bool boundary = source_fetch_is_shallow(&actual);
            source_oid id;
            while (ok && source_refs_take_oid(odb, &p, &len, "parent ", &id)) {
                if (boundary) continue;
                if (stop_at_parents || (u->has_old && source_oid_eq(&id, &u->old_oid))) ok = has_type(odb, &id, SOURCE_OBJ_COMMIT);
                else ok = enqueue(q, &id);
            }
            ok = ok && identities(p, len);
            want = SOURCE_OBJ_TREE;
        } else if (ok && type == SOURCE_OBJ_TREE) ok = check_entries(odb, raw, len);
        free(raw);
        if (!ok) return SOURCE_ERR_FORMAT;
        if ((type == SOURCE_OBJ_TAG || (type == SOURCE_OBJ_COMMIT && tip)) && !promised(want)) {
            oid = &next;
            continue;
        }
        if (pos == q->count) return SOURCE_OK;
        oid = &q->items[pos++].oid;
        want = SOURCE_OBJ_COMMIT;
        tip = false;
    }
}

int source_fetch_verify_connectivity(source_odb *odb, const source_fetch_ref_update *updates, size_t count) {
    commit_queue q = {.buckets = calloc(65536, sizeof(uint32_t))};
    if (!q.buckets) return SOURCE_ERR_NOMEM;
    int rc = SOURCE_OK;
    for (size_t i = 0; i < count && !rc; i++)
        rc = walk(odb, &updates[i], &q);
    free(q.items);
    free(q.buckets);
    return rc;
}

static int log_message(const source_repo *repo, const char *remote, source_buf *msg) {
    source_config cfg;
    source_config_extra extra;
    const char *name = source_getenv_nonempty("GIT_COMMITTER_NAME");
    const char *email = source_getenv_nonempty("GIT_COMMITTER_EMAIL");
    if (!name || !email) {
        source_config_load(repo->git_dir, repo->common_dir, NULL, NULL, &cfg, &extra);
        if (!name) name = extra.user_name;
        if (!email) email = extra.user_email[0] ? extra.user_email : source_getenv_nonempty("EMAIL");
    }
    if (!*name || strpbrk(name, "<>\r\n\t")) name = "source";
    if (!email || strpbrk(email, "<>\r\n\t")) email = "source@localhost";
    return source_buf_appendf(msg, "%s <%s> %lld +0000\tfetch %s\n", name, email, (long long)time(NULL), remote);
}

typedef struct {
    source_ref_lock lock;
    const source_fetch_ref_update *update;
    int log_fd;
} pending_ref;

static int open_log(pending_ref *ref, const char *dir, bool create) {
    char name[sizeof(ref->update->local_ref) + 5], path[SOURCE_PATH_MAX];
    snprintf(name, sizeof name, "logs/%s", ref->update->local_ref);
    if (source_path_join(path, sizeof(path), dir, name)) return SOURCE_ERR_IO;
    struct stat st;
    if (!lstat(path, &st)) {
        if (!S_ISREG(st.st_mode)) return SOURCE_ERR_IO;
    } else if (errno != ENOENT) return SOURCE_ERR_IO;
    else if (!create) return SOURCE_OK;
    if (source_refs_has_df_conflict(dir, name) || source_mkdir_parent(path)) return SOURCE_ERR_IO;
    ref->log_fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0666);
    return ref->log_fd < 0 ? SOURCE_ERR_IO : SOURCE_OK;
}

static int append_log(const pending_ref *ref, source_hash_alg alg, const char *msg) {
    const source_fetch_ref_update *u = ref->update;
    char old[SOURCE_OID_MAX_HEXSZ + 1], hex[SOURCE_OID_MAX_HEXSZ + 1];
    if (u->has_old) source_oid_to_hex(&u->old_oid, old);
    else source_oid_zero_hex(alg, old);
    source_oid_to_hex(&u->new_oid, hex);
    return dprintf(ref->log_fd, "%s %s %s", old, hex, msg) < 0 ? SOURCE_ERR_IO : SOURCE_OK;
}

static bool matches(const char *dir, const source_fetch_ref_update *u, const char *path, source_hash_alg alg) {
    source_oid oid;
    struct stat st;
    if (!lstat(path, &st)) {
        if (!u->has_old || !S_ISREG(st.st_mode) || !loose_oid(path, alg, &oid)) return false;
    } else {
        if (errno != ENOENT) return false;
        int rc = source_scan_packed_refs(dir, u->local_ref, 0, (int)alg, &oid);
        if (!u->has_old) return rc == SOURCE_ERR_NOTFOUND;
        if (rc) return false;
    }
    return source_oid_eq(&oid, &u->old_oid);
}

static int fetch_head(source_buf *head, const source_fetch_ref_update *u, const char *hex, const char *url) {
    const char *kind = u->is_tag ? "tag " : "branch ";
    const char *scheme = strstr(url, "://");
    const char *host = scheme ? scheme + 3 : url;
    const char *at = memchr(host, '@', strcspn(host, scheme ? "/" : ":/"));
    if (at) host = at + 1;
    size_t n = source_path_trim_len(host);
    if (n >= 4 && !memcmp(host + n - 4, ".git", 4)) n -= 4;
    if (source_buf_appendf(head, "%s\t%s\t", hex, u->not_for_merge ? "not-for-merge" : "")) return SOURCE_ERR_NOMEM;
    if (strcmp(u->remote_ref, "HEAD") && source_buf_appendf(head, "%s'%s' of ", kind, u->remote_ref + (u->is_tag ? 10 : 11)))
        return SOURCE_ERR_NOMEM;
    return source_buf_appendf(head, "%.*s%.*s\n", scheme ? (int)(scheme + 3 - url) : 0, url, (int)n, host);
}

int source_fetch_publish_refs(const source_repo *repo, source_hash_alg alg,
                              const char *remote, const char *display_url,
                              const source_fetch_ref_update *updates, size_t count,
                              bool no_write_fetch_head, bool log_all_ref_updates,
                              source_buf *result) {
    if (count == SIZE_MAX || strpbrk(remote, "\r\n\t") || (!no_write_fetch_head && strpbrk(display_url, "\r\n\t")))
        return SOURCE_ERR_FORMAT;
    int rc = SOURCE_OK;
    pending_ref *locks = calloc(count + 1, sizeof(*locks));
    if (!locks) return SOURCE_ERR_NOMEM;
    size_t start = result->len;
    if (source_fetch_append && !no_write_fetch_head) {
        uint8_t *previous = NULL;
        size_t len;
        rc = source_read_joined_file(repo->git_dir, "FETCH_HEAD", &previous, &len);
        if (!rc) rc = source_buf_append(result, previous, len);
        free(previous);
    }
    source_buf msg = {0};
    pending_ref *end = locks;
    const char *dir = repo->common_dir;
    for (size_t i = 0; i <= count && !rc; i++) {
        const char *base = dir, *ref, *data;
        size_t len;
        char hex[SOURCE_OID_MAX_HEXSZ + 2];
        if (i == count) {
            if (no_write_fetch_head) break;
            base = repo->git_dir;
            ref = "FETCH_HEAD";
            data = result->data ? result->data + start : NULL;
            len = result->len - start;
        } else {
            const source_fetch_ref_update *u = &updates[i];
            ref = u->local_ref;
            source_oid_to_hex(&u->new_oid, hex);
            if (strpbrk(u->remote_ref, "\r\n\t")) rc = SOURCE_ERR_FORMAT;
            else if (!no_write_fetch_head && *u->remote_ref) rc = fetch_head(result, u, hex, display_url);
            if (rc || !*ref || unchanged(u)) continue;
            if (!source_net_ref(ref) || !source_refs_is_valid_branch_name(ref)) rc = SOURCE_ERR_FORMAT;
            else if (source_refs_has_df_conflict(dir, ref)) rc = SOURCE_ERR_EXISTS;
            if (rc) break;
            len = source_oid_hexsz(alg);
            hex[len++] = '\n';
            data = hex;
            end->update = u;
        }
        end->log_fd = -1;
        rc = source_refs_stage(&end->lock, base, ref, data, len);
        if (!rc) end++;
    }
    for (pending_ref *ref = locks; ref < end && !rc; ref++) {
        if (!ref->update) continue;
        if (!matches(dir, ref->update, ref->lock.path, alg)) rc = SOURCE_ERR_EXISTS;
        else rc = open_log(ref, dir, log_all_ref_updates);
        if (!rc && ref->log_fd >= 0 && !msg.len) rc = log_message(repo, remote, &msg);
    }
    if (!rc && !source_fetch_publish_shallow()) rc = SOURCE_ERR_IO;
    for (pending_ref *ref = locks; ref < end; ref++) {
        if (ref->log_fd >= 0) {
            if (!rc) rc = append_log(ref, alg, msg.data);
            if (close(ref->log_fd)) rc = SOURCE_ERR_IO;
        }
        if (source_refs_finish(&ref->lock, !rc)) rc = SOURCE_ERR_IO;
    }
    source_buf_free(&msg);
    free(locks);
    return rc;
}
