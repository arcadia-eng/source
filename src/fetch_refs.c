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
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    source_odb *odb;
    source_oid *tips;
    size_t count, limit;
} have_list;

static bool has_type(source_odb *odb, const source_oid *oid, source_obj_type want) {
    source_obj_type type;
    return !source_odb_read_header(odb, oid, &type) && type == want;
}

static void add_have(have_list *list, source_oid oid) {
    source_obj_type type;
    if (source_odb_read_header(list->odb, &oid, &type) ||
        (type != SOURCE_OBJ_COMMIT && (type != SOURCE_OBJ_TAG || source_refs_peel_tip(list->odb, &oid)))) return;
    for (size_t i = 0; i < list->count; i++)
        if (source_oid_eq(list->tips + i, &oid)) return;
    list->tips[list->count++] = oid;
}

static void loose_haves(have_list *list, const char *dir, unsigned depth) {
    DIR *d = source_opendir_at(AT_FDCWD, dir);
    if (!d) return;
    char path[SOURCE_PATH_MAX], hex[SOURCE_OID_MAX_HEXSZ + 3];
    struct stat st;
    source_oid oid;
    const char *name;
    while (list->count < list->limit && (name = source_readdir_joined(d, dir, path, sizeof(path)))) {
        if (!source_refs_is_valid_branch_name(name) || lstat(path, &st)) continue;
        if (depth && S_ISDIR(st.st_mode))
            loose_haves(list, path, depth - 1);
        else if (S_ISREG(st.st_mode) && source_read_trimmed_file(path, hex, sizeof(hex)) &&
                 !source_oid_from_hex(hex, strlen(hex), list->odb->hash_alg, &oid))
            add_have(list, oid);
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
                add_have(&list, oid);
        } else {
            char path[SOURCE_PATH_MAX];
            if (!source_path_join(path, sizeof(path), repo->common_dir, refs[i]))
                loose_haves(&list, path, 32);
        }
    }
    uint8_t *raw;
    size_t len, pos = 0, n, hex = source_oid_hexsz(alg);
    const uint8_t *line;
    if (list.count < max_tips && !source_read_joined_file(repo->common_dir, "packed-refs", &raw, &len)) {
        while (list.count < max_tips && source_next_line(raw, len, &pos, &line, &n)) {
            raw[(size_t)(line - raw) + n] = 0;
            if (n > hex + 6 && !memcmp(line + hex, " refs/", 6) &&
                !source_oid_from_hex((const char *)line, hex, alg, &oid) &&
                !source_joined_stat(repo->common_dir, (const char *)line + hex + 1, NULL, false))
                add_have(&list, oid);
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

static const char *const types[] = {"", "commit", "tree", "blob", "tag"};

static bool read_object(source_odb *odb, const source_oid *oid, source_obj_type want,
                        source_obj_type *type, uint8_t **raw, size_t *len) {
    source_oid actual;
    if (source_odb_read(odb, oid, type, raw, len)) return false;
    if ((!want || *type == want) && *type >= SOURCE_OBJ_COMMIT && *type <= SOURCE_OBJ_TAG &&
        !source_hash_git_object(odb->hash_alg, types[*type], *raw, *len, false, &actual) &&
        source_oid_eq(oid, &actual)) return true;
    free(*raw);
    return false;
}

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

static bool check_root(source_odb *odb, source_oid *tree, bool tip) {
    if (!tip) return has_type(odb, tree, SOURCE_OBJ_TREE);
    uint8_t *raw;
    size_t len;
    source_obj_type type;
    if (!read_object(odb, tree, SOURCE_OBJ_TREE, &type, &raw, &len)) return false;
    bool ok = check_entries(odb, raw, len);
    free(raw);
    return ok;
}

static int walk(source_odb *odb, const source_fetch_ref_update *u, commit_queue *q, bool publish) {
    bool unchanged = u->has_old && source_oid_eq(&u->new_oid, &u->old_oid);
    bool need_ancestor = publish && u->local_ref[0] && u->has_old && !u->force && !unchanged;
    if (need_ancestor && q->count) {
        memset(q->buckets, 0, 65536 * sizeof(*q->buckets));
        q->count = 0;
    }
    size_t pos = q->count;
    source_oid oid = u->new_oid;
    source_obj_type want = SOURCE_OBJ_NONE;
    unsigned tags = 0;
    bool tip = true;
    for (;;) {
        uint8_t *raw;
        size_t len;
        source_obj_type type;
        if (!read_object(odb, &oid, want, &type, &raw, &len)) return SOURCE_ERR_FORMAT;
        const uint8_t *p = raw;
        if (type != SOURCE_OBJ_COMMIT && (need_ancestor || !strncmp(u->local_ref, "refs/heads/", 11))) {
            free(raw);
            return need_ancestor ? SOURCE_ERR_EXISTS : SOURCE_ERR_FORMAT;
        }
        if (type == SOURCE_OBJ_TAG) {
            bool ok = source_refs_take_oid(odb, &p, &len, "object ", &oid);
            for (want = SOURCE_OBJ_COMMIT; want <= SOURCE_OBJ_TAG; want++) {
                size_t n = strlen(types[want]);
                if (len > 9 + n && !memcmp(p, "type ", 5) && !memcmp(p + 5, types[want], n) &&
                    !memcmp(p + 5 + n, "\ntag ", 5)) break;
            }
            free(raw);
            if (!ok || want > SOURCE_OBJ_TAG || ++tags > 16) return SOURCE_ERR_FORMAT;
            continue;
        }
        if (type != SOURCE_OBJ_COMMIT) {
            bool ok = type != SOURCE_OBJ_TREE || check_entries(odb, raw, len);
            free(raw);
            return ok ? SOURCE_OK : SOURCE_ERR_FORMAT;
        }
        source_oid id;
        bool ok = source_refs_take_oid(odb, &p, &len, "tree ", &id) && check_root(odb, &id, tip);
        while (ok && len >= 7 && !memcmp(p, "parent ", 7)) {
            ok = source_refs_take_oid(odb, &p, &len, "parent ", &id);
            if (!ok) break;
            if (unchanged || (u->has_old && source_oid_eq(&id, &u->old_oid))) {
                ok = has_type(odb, &id, SOURCE_OBJ_COMMIT);
                need_ancestor = false;
            } else ok = enqueue(q, &id);
        }
        size_t off = 0, n;
        const uint8_t *line;
        ok = ok && source_next_line(p, len, &off, &line, &n) && n > 7 && !memcmp(line, "author ", 7) &&
             source_next_line(p, len, &off, &line, &n) && n > 10 && !memcmp(line, "committer ", 10);
        free(raw);
        if (!ok) return SOURCE_ERR_FORMAT;
        if (pos == q->count) return need_ancestor ? SOURCE_ERR_EXISTS : SOURCE_OK;
        oid = q->items[pos++].oid;
        want = SOURCE_OBJ_COMMIT;
        tip = false;
    }
}

static int verify(source_odb *odb, const source_fetch_ref_update *updates, size_t count, bool publish) {
    commit_queue q = {.buckets = calloc(65536, sizeof(uint32_t))};
    if (!q.buckets) return SOURCE_ERR_NOMEM;
    int rc = SOURCE_OK;
    for (size_t i = 0; i < count && !rc; i++)
        rc = walk(odb, &updates[i], &q, publish);
    free(q.items);
    free(q.buckets);
    return rc;
}

int source_fetch_verify_connectivity(source_odb *odb, const source_fetch_ref_update *updates, size_t count) {
    return verify(odb, updates, count, false);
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
    strcpy(name, "logs/");
    strcat(name, ref->update->local_ref);
    struct stat st;
    if (source_joined_stat(dir, name, &st, false)) {
        if (!S_ISREG(st.st_mode)) return SOURCE_ERR_IO;
    } else if (errno != ENOENT) return SOURCE_ERR_IO;
    else if (!create) return SOURCE_OK;
    if (source_refs_has_df_conflict(dir, name) || source_path_join(path, sizeof(path), dir, name))
        return SOURCE_ERR_IO;
    char *slash = strrchr(path, '/');
    *slash = 0;
    if (source_mkdir_p(path, 0777)) return SOURCE_ERR_IO;
    *slash = '/';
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
        char hex[SOURCE_OID_MAX_HEXSZ + 3];
        return u->has_old && S_ISREG(st.st_mode) && source_read_trimmed_file(path, hex, sizeof(hex)) &&
               !source_oid_from_hex(hex, strlen(hex), alg, &oid) && source_oid_eq(&oid, &u->old_oid);
    }
    if (errno != ENOENT) return false;
    int rc = source_scan_packed_refs(dir, u->local_ref, 0, (int)alg, &oid);
    return u->has_old ? !rc && source_oid_eq(&oid, &u->old_oid) : rc == SOURCE_ERR_NOTFOUND;
}

static int fetch_head(source_buf *head, const source_fetch_ref_update *u, const char *hex, const char *url) {
    const char *ref = u->remote_ref, *kind = "";
    if (!strncmp(ref, "refs/heads/", 11)) {
        ref += 11;
        kind = "branch ";
    } else if (!strncmp(ref, "refs/tags/", 10)) {
        ref += 10;
        kind = "tag ";
    }
    const char *scheme = strstr(url, "://");
    const char *host = scheme ? scheme + 3 : url;
    const char *at = memchr(host, '@', strcspn(host, scheme ? "/" : ":/"));
    if (at) host = at + 1;
    size_t n = source_path_trim_len(host);
    if (n >= 4 && !memcmp(host + n - 4, ".git", 4)) n -= 4;
    return source_buf_appendf(head, "%s\t%s\t%s'%s' of %.*s%.*s\n", hex, u->not_for_merge ? "not-for-merge" : "",
                              kind, ref, scheme ? (int)(scheme + 3 - url) : 0, url, (int)n, host);
}

int source_fetch_publish_refs(const source_repo *repo, source_hash_alg alg,
                              const char *remote, const char *display_url,
                              const source_fetch_ref_update *updates, size_t count,
                              bool no_write_fetch_head, bool log_all_ref_updates,
                              int head_lock_fd) {
    if (count == SIZE_MAX || strpbrk(remote, "\r\n\t") || (!no_write_fetch_head && strpbrk(display_url, "\r\n\t")))
        return SOURCE_ERR_FORMAT;
    source_odb odb;
    int rc = source_odb_open(&odb, repo->common_dir, alg);
    if (rc) return rc;
    rc = verify(&odb, updates, count, true);
    source_odb_close(&odb);
    if (rc) return rc;
    pending_ref *locks = calloc(count + 1, sizeof(*locks));
    if (!locks) return SOURCE_ERR_NOMEM;
    source_buf head = {0}, msg = {0};
    int fd = -1;
    if (!no_write_fetch_head && head_lock_fd < 0) {
        fd = open(repo->git_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0 || flock(fd, LOCK_EX)) rc = SOURCE_ERR_IO;
    }
    size_t staged = 0;
    for (size_t i = 0; i < count && !rc; i++) {
        const source_fetch_ref_update *u = &updates[i];
        const char *ref = u->local_ref;
        char hex[SOURCE_OID_MAX_HEXSZ + 2];
        source_oid_to_hex(&u->new_oid, hex);
        if (strpbrk(u->remote_ref, "\r\n\t")) rc = SOURCE_ERR_FORMAT;
        else if (!no_write_fetch_head) rc = fetch_head(&head, u, hex, display_url);
        if (rc || !*ref) continue;
        if (strncmp(ref, "refs/", 5) || !source_refs_is_valid_branch_name(ref)) rc = SOURCE_ERR_FORMAT;
        else if (source_refs_has_df_conflict(repo->common_dir, ref)) rc = SOURCE_ERR_EXISTS;
        else {
            size_t len = source_oid_hexsz(alg);
            hex[len++] = '\n';
            locks[staged] = (pending_ref){.update = u, .log_fd = -1};
            rc = source_refs_stage(&locks[staged].lock, repo->common_dir, ref, hex, len);
            if (!rc) staged++;
        }
    }
    if (!rc && !no_write_fetch_head) {
        locks[staged].log_fd = -1;
        rc = source_refs_stage(&locks[staged].lock, repo->git_dir, "FETCH_HEAD", head.data, head.len);
        if (!rc) staged++;
    }
    for (size_t i = 0; i < staged && !rc; i++) {
        pending_ref *ref = &locks[i];
        if (!ref->update) continue;
        if (!matches(repo->common_dir, ref->update, ref->lock.path, alg)) rc = SOURCE_ERR_EXISTS;
        else rc = open_log(ref, repo->common_dir, log_all_ref_updates);
        if (!rc && ref->log_fd >= 0 && !msg.len) rc = log_message(repo, remote, &msg);
    }
    for (size_t i = 0; i < staged; i++) {
        pending_ref *ref = &locks[i];
        if (ref->log_fd >= 0) {
            if (!rc) rc = append_log(ref, alg, msg.data);
            if (close(ref->log_fd)) rc = SOURCE_ERR_IO;
        }
        if (source_refs_finish(&ref->lock, !rc)) rc = SOURCE_ERR_IO;
    }
    if (fd >= 0) close(fd);
    source_buf_free(&head);
    source_buf_free(&msg);
    free(locks);
    return rc;
}
