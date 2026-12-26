#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "edit.h"
#include "config.h"
#include "refs.h"
#include "util.h"
#include "worktree.h"
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct folder {
    struct folder *next;
    int parent, fd;
    const char *name;
    bool created;
} folder;

typedef struct change {
    struct change *next;
    const char *name;
    source_oid old, new, before;
    struct ref_lock *target;
    bool no_deref, changed;
} change;

typedef struct ref_lock {
    struct ref_lock *next;
    change *op;
    const char *name, *base, *lock;
    int dir, fd, log_dir;
    off_t log_size;
    bool symbolic, appended;
} ref_lock;

typedef struct {
    source_arena arena;
    change *first, *last;
    folder *dirs;
    ref_lock *locks;
    int packed;
    bool deletes, prepared, packed_changed;
} transaction;

typedef struct {
    source_repo repo;
    source_odb odb;
    source_config_extra cfg;
    source_buf ident, updated;
    source_oid zero;
    int common, git;
    bool json, create_log, no_deref, nul, log_refs;
    transaction tx;
} session;

static volatile sig_atomic_t interrupted;

static void interrupt(int sig) {
    interrupted = sig;
}

static bool starts(const char *s, const char *prefix) {
    return !strncmp(s, prefix, strlen(prefix));
}

static bool valid_ref(const char *name) {
    return !strcmp(name, "HEAD") || (starts(name, "refs/") && source_refs_is_valid_branch_name(name));
}

static bool local_ref(const char *name) {
    return !strcmp(name, "HEAD") || starts(name, "refs/bisect/") || starts(name, "refs/worktree/") || starts(name, "refs/rewritten/");
}

static int subdir(transaction *t, int parent, const char *name, size_t len, bool create) {
    for (folder *d = t->dirs; d; d = d->next)
        if (d->parent == parent && !strncmp(name, d->name, len) && !d->name[len]) return d->fd;
    folder *d = source_arena_alloc(&t->arena, sizeof(*d), _Alignof(folder));
    char *part = source_arena_strndup(&t->arena, name, len);
    if (!d || !part) {
        errno = ENOMEM;
        return -1;
    }
    int flags = O_DIRECTORY | O_RDONLY | O_NOFOLLOW;
    int fd = openat(parent, part, flags);
    bool created = false;
    if (fd < 0 && errno == ENOENT && create) {
        created = !mkdirat(parent, part, 0777);
        if (created || errno == EEXIST) fd = openat(parent, part, flags);
    }
    if (fd >= 0) {
        *d = (folder){t->dirs, parent, fd, part, created};
        t->dirs = d;
    }
    return fd;
}

static int parent_dir(session *s, const char *name, bool log, bool create) {
    int fd = local_ref(name) ? s->git : s->common;
    if (log) fd = subdir(&s->tx, fd, "logs", 4, create);
    const char *p;
    while (fd >= 0 && (p = strchr(name, '/'))) {
        fd = subdir(&s->tx, fd, name, (size_t)(p - name), create);
        name = p + 1;
    }
    return fd;
}

static void release(session *s, bool committed) {
    transaction *t = &s->tx;
    for (ref_lock *r = t->locks; r; r = r->next) {
        if (r->appended && !committed) {
            if (r->log_size < 0) unlinkat(r->log_dir, r->base, 0);
            else if (ftruncate(r->fd, r->log_size)) perror("Cannot restore reflog");
        }
        if (r->fd >= 0) close(r->fd);
        if (r->lock) unlinkat(r->dir, r->lock, 0);
    }
    if (t->packed >= 0) {
        close(t->packed);
        unlinkat(s->common, "packed-refs.lock", 0);
    }
    for (folder *d = t->dirs; d; d = d->next) {
        close(d->fd);
        if ((!committed && d->created) || (committed && t->deletes && d->parent != s->common && d->parent != s->git &&
            strcmp(d->name, "heads") && strcmp(d->name, "tags") && strcmp(d->name, "refs")))
            unlinkat(d->parent, d->name, AT_REMOVEDIR);
    }
    source_arena_free(&t->arena);
    *t = (transaction){.arena.default_block_size = 8192, .packed = -1};
}

static ref_lock *acquire(session *s, change *op, const char *name) {
    transaction *t = &s->tx;
    int dir = parent_dir(s, name, false, true);
    if (dir < 0) return NULL;
    const char *base = strrchr(name, '/');
    base = base ? base + 1 : name;
    size_t n = strlen(base);
    char *lock = source_arena_alloc(&t->arena, n + 6, 1);
    ref_lock *r = source_arena_alloc(&t->arena, sizeof(*r), _Alignof(ref_lock));
    if (!r || !lock) return NULL;
    memcpy(lock, base, n);
    memcpy(lock + n, ".lock", 6);
    int fd = openat(dir, lock, O_WRONLY | O_CREAT | O_EXCL, 0666);
    if (fd < 0) return NULL;
    *r = (ref_lock){.op = op, .name = name, .base = base, .dir = dir, .fd = fd, .lock = lock, .next = t->locks};
    t->locks = r;
    return r;
}

static bool lock_target(session *s, change *op, const char *head) {
    const char *name = op->name;
    for (int depth = 0; depth < 16; depth++) {
        ref_lock *r = acquire(s, op, name);
        if (!r) return false;
        op->target = r;
        if (!strcmp(name, head) && strcmp(op->name, "HEAD") && op->new.len) {
            ref_lock *h = acquire(s, op, "HEAD");
            char now[SOURCE_PATH_MAX];
            if (!h || !source_read_symref_joined(s->repo.git_dir, "HEAD", now, sizeof(now)) || strcmp(now, name)) return false;
        }
        char buf[SOURCE_PATH_MAX];
        int fd = openat(r->dir, r->base, O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return errno == ENOENT;
        ssize_t n = read(fd, buf, sizeof(buf));
        close(fd);
        if (n < 0 && errno == EISDIR) return !unlinkat(r->dir, r->base, AT_REMOVEDIR);
        if (n <= 0 || (size_t)n == sizeof(buf) || memchr(buf, 0, (size_t)n)) return false;
        buf[n] = 0;
        source_trim_ws_end(buf);
        const char *sym = source_strip_key_prefix(buf, "ref:");
        if (!sym) return !source_oid_from_hex(buf, strlen(buf), s->odb.hash_alg, &op->before);
        if (!valid_ref(sym)) return false;
        r->symbolic = true;
        if (op->no_deref) {
            int rc = source_refs_resolve_ref(s->repo.git_dir, s->repo.common_dir, s->odb.hash_alg, sym, &op->before);
            return !rc || rc == SOURCE_ERR_NOTFOUND;
        }
        name = source_arena_strndup(&s->tx.arena, sym, strlen(sym));
        if (!name) return false;
    }
    return false;
}

static bool deleting(const change *op) {
    return op->new.len && source_oid_is_zero(&op->new);
}

static bool filter_packed(session *s, uint8_t *raw, size_t len) {
    transaction *t = &s->tx;
    size_t pos = 0, kept = 0, hex = source_oid_hexsz(s->odb.hash_alg);
    bool skip = false;
    while (pos < len) {
        uint8_t *line = raw + pos, *end = memchr(line, '\n', len - pos);
        if (!end) return false;
        size_t n = (size_t)(end - line);
        if (*line != '^') skip = false;
        if (*line != '#' && *line != '^') {
            source_oid oid;
            if (n <= hex + 1 || line[hex] != ' ' || source_oid_from_hex((char *)line, hex, s->odb.hash_alg, &oid)) return false;
            const char *name = (char *)line + hex + 1;
            size_t size = n - hex - 1;
            for (change *op = t->first; op; op = op->next) {
                const char *ref = op->target->name;
                size_t m = strlen(ref), common = m < size ? m : size;
                if (memcmp(name, ref, common) || local_ref(ref)) continue;
                if (size == m) {
                    if (!op->before.len) op->before = oid;
                    skip = deleting(op);
                } else if ((size > m ? name : ref)[common] == '/' && op->new.len && !deleting(op)) return false;
            }
        }
        if (!skip) {
            if (kept != pos) memmove(raw + kept, line, n + 1);
            kept += n + 1;
        }
        pos += n + 1;
    }
    t->packed_changed = kept != len;
    return !t->packed_changed || !source_write_all(t->packed, raw, kept);
}

static bool packed_refs(session *s) {
    transaction *t = &s->tx;
    if (t->deletes) {
        t->packed = openat(s->common, "packed-refs.lock", O_WRONLY | O_CREAT | O_EXCL, 0666);
        if (t->packed < 0) return false;
    }
    uint8_t *raw;
    size_t len;
    int rc = source_read_joined_file(s->repo.common_dir, "packed-refs", &raw, &len);
    if (rc) return rc == SOURCE_ERR_NOTFOUND;
    bool ok = filter_packed(s, raw, len);
    free(raw);
    return ok;
}

static bool absent(const ref_lock *r) {
    struct stat st;
    return fstatat(r->dir, r->base, &st, AT_SYMLINK_NOFOLLOW) && errno == ENOENT;
}

static const char *prepare(session *s) {
    transaction *t = &s->tx;
    if (t->prepared) return "Transaction already prepared";
    char head[SOURCE_PATH_MAX] = "";
    source_read_symref_joined(s->repo.git_dir, "HEAD", head, sizeof(head));
    for (change *op = t->first; op; op = op->next) {
        if (interrupted || !lock_target(s, op, head)) return "Cannot lock ref";
    }
    if (!packed_refs(s)) return "Cannot prepare packed refs";
    source_oid previous = {0};
    source_obj_type type = SOURCE_OBJ_NONE;
    for (change *op = t->first; op; op = op->next) {
        ref_lock *r = op->target;
        if (!op->before.len) {
            if (!r->symbolic && !absent(r)) return "Ref directory conflict";
            op->before = s->zero;
        }
        if (op->old.len && !source_oid_eq(&op->before, &op->old)) return "Ref does not match expected old value";
        if (!op->new.len) continue;
        op->changed = r->symbolic || !source_oid_eq(&op->new, &op->before);
        if (!op->changed || deleting(op)) continue;
        if (!source_oid_eq(&previous, &op->new)) {
            if (source_odb_read_header(&s->odb, &op->new, &type)) return "Cannot update ref to missing object";
            previous = op->new;
        }
        if (type != SOURCE_OBJ_COMMIT && (!strcmp(r->name, "HEAD") || starts(r->name, "refs/heads/")))
            return "Branch must point to a commit";
        char hex[SOURCE_OID_MAX_HEXSZ + 2];
        source_oid_to_hex(&op->new, hex);
        size_t n = (size_t)op->new.len * 2;
        hex[n++] = '\n';
        if (source_write_all(r->fd, hex, n) || (s->cfg.fsync_refs && fsync(r->fd))) return "Cannot stage ref";
    }
    for (ref_lock *r = t->locks; r; r = r->next) {
        int rc = close(r->fd);
        r->fd = -1;
        if (rc) return "Cannot close ref lock";
    }
    if (t->packed_changed && s->cfg.fsync_refs && fsync(t->packed)) return "Cannot sync packed refs";
    t->prepared = true;
    return NULL;
}

static bool log_update(session *s, ref_lock *r, source_buf *line) {
    change *op = r->op;
    bool remove = op->target == r && deleting(op);
    bool create = !remove && (s->create_log || s->cfg.log_always || (s->log_refs && (!strcmp(r->name, "HEAD") ||
                  starts(r->name, "refs/heads/") || starts(r->name, "refs/remotes/") || starts(r->name, "refs/notes/"))));
    int dir = parent_dir(s, r->name, true, create);
    r->log_dir = dir;
    if (dir < 0) return !create && errno == ENOENT;
    if (remove) {
        struct stat st;
        return fstatat(dir, r->base, &st, AT_SYMLINK_NOFOLLOW) ? errno == ENOENT : S_ISREG(st.st_mode);
    }
    int flags = O_WRONLY | O_APPEND | O_NOFOLLOW | O_NONBLOCK;
    int fd = openat(dir, r->base, flags);
    if (fd < 0 && errno == ENOENT && create) {
        fd = openat(dir, r->base, flags | O_CREAT | O_EXCL, 0666);
        r->log_size = -1;
    } else if (fd >= 0) {
        r->log_size = lseek(fd, 0, SEEK_END);
        if (r->log_size < 0) {
            close(fd);
            return false;
        }
    }
    if (fd < 0) return !create && errno == ENOENT;
    r->fd = fd;
    r->appended = true;
    char from[SOURCE_OID_MAX_HEXSZ + 1], to[SOURCE_OID_MAX_HEXSZ + 1];
    source_oid_to_hex(&op->before, from);
    source_oid_to_hex(&op->new, to);
    source_buf_reset(line);
    return !source_buf_appendf(line, "%s %s %s", from, to, s->ident.data) && !source_write_all(fd, line->data, line->len);
}

static const char *commit(session *s) {
    transaction *t = &s->tx;
    if (t->prepared) {
        for (ref_lock *r = t->locks; r; r = r->next) {
            if (faccessat(r->dir, r->lock, F_OK, 0)) return "Ref lock lost";
            if (r == r->op->target && !r->symbolic && source_oid_is_zero(&r->op->before) && !absent(r))
                return "Ref directory conflict";
        }
    } else {
        const char *err = prepare(s);
        if (err) return err;
    }
    source_buf line = {0};
    for (ref_lock *r = t->locks; r; r = r->next) {
        change *op = r->op;
        if (!op->new.len || (!op->changed && r == op->target)) continue;
        if (!log_update(s, r, &line)) {
            source_buf_free(&line);
            return "Cannot write reflog";
        }
    }
    source_buf_free(&line);
    if (interrupted) return "Interrupted";
    if (t->packed_changed) {
        if (renameat(s->common, "packed-refs.lock", s->common, "packed-refs")) return "Cannot replace packed refs";
        close(t->packed);
        t->packed = -1;
    }
    for (change *op = t->first; op; op = op->next) {
        if (!op->changed) continue;
        ref_lock *r = op->target;
        if (deleting(op)) {
            if (unlinkat(r->dir, r->base, 0) && errno != ENOENT) return "Cannot delete ref";
            if (r->log_dir >= 0 && unlinkat(r->log_dir, r->base, 0) && errno != ENOENT) return "Cannot delete reflog";
        } else {
            if (renameat(r->dir, r->lock, r->dir, r->base)) return "Cannot publish ref";
            r->lock = NULL;
        }
        if (s->json) source_json_append_kv(&s->updated, s->updated.len ? "," : "", op->name);
    }
    release(s, true);
    return NULL;
}

static bool object_id(session *s, const char *spec, source_oid *oid) {
    if (!*spec) {
        *oid = s->zero;
        return true;
    }
    if (!source_oid_from_hex(spec, strlen(spec), s->odb.hash_alg, oid)) return true;
    const source_repo *repo = &s->repo;
    if (valid_ref(spec)) return !source_refs_resolve_ref(repo->git_dir, repo->common_dir, s->odb.hash_alg, spec, oid);
    if (!source_refs_is_valid_branch_name(spec)) return false;
    const char *prefix[] = {"refs/", "refs/tags/", "refs/heads/", "refs/remotes/", NULL};
    for (int i = 0; prefix[i]; i++) {
        char name[SOURCE_PATH_MAX];
        if (!source_path_join(name, sizeof(name), prefix[i], spec) &&
            !source_refs_resolve_ref(repo->git_dir, repo->common_dir, s->odb.hash_alg, name, oid)) return true;
    }
    return false;
}

enum { UPDATE, CREATE, DELETE, VERIFY, START, PREPARE, COMMIT, ABORT };

static const char *queue(session *s, int kind, const char *name, const char *new, const char *old, bool single, bool no_deref) {
    transaction *t = &s->tx;
    if (!name || !valid_ref(name)) return "Invalid ref name";
    change *op = source_arena_alloc(&t->arena, sizeof(*op), _Alignof(change));
    if (!op) return "Out of memory";
    *op = (change){.name = source_arena_strndup(&t->arena, name, strlen(name)), .no_deref = no_deref};
    if (!op->name) return "Out of memory";
    if (kind == DELETE) op->new = s->zero;
    else if (kind != VERIFY && (!new || (single && !*new) || !object_id(s, new, &op->new))) return "Invalid new object ID";
    if (old && !object_id(s, old, &op->old)) return "Invalid old object ID";
    if (kind == CREATE || (kind == VERIFY && !old)) op->old = s->zero;
    if (kind == CREATE && deleting(op)) return "Cannot create a ref with a zero object ID";
    if (kind == DELETE && old && source_oid_is_zero(&op->old)) {
        if (!single) return "Invalid zero old object ID for delete";
        op->old.len = 0;
    }
    if (deleting(op)) t->deletes = true;
    if (t->last) t->last->next = op;
    else t->first = op;
    t->last = op;
    return NULL;
}

static int record(char **buf, size_t *cap, int delim) {
    ssize_t n = getdelim(buf, cap, delim, stdin);
    if (n < 0 && feof(stdin) && !ferror(stdin)) return 0;
    if (n <= 0 || (*buf)[n - 1] != delim || memchr(*buf, 0, (size_t)n - 1)) return -1;
    (*buf)[n - 1] = 0;
    return 1;
}

static char *field(char **rest) {
    char *start = *rest;
    if (!start) return NULL;
    if (*start != '"') return strsep(rest, " ");
    start++;
    char *dst = start, *p = start;
    while (*p && *p != '"') {
        if (*p == '\\') {
            p++;
            if (*p != '"' && *p != '\\') return NULL;
        }
        *dst++ = *p++;
    }
    if (*p != '"' || (p[1] && p[1] != ' ')) return NULL;
    *rest = p[1] ? p + 2 : NULL;
    *dst = 0;
    return start;
}

static const char *batch(session *s) {
    char *line = NULL, *value = NULL, *guard = NULL;
    size_t cap = 0, vcap = 0, gcap = 0;
    const char *err = NULL;
    bool started = false, closed = false, no_deref = s->no_deref;
    while (!interrupted) {
        int status = record(&line, &cap, s->nul ? 0 : '\n');
        if (status <= 0) {
            if (status < 0) err = "Invalid input";
            else if (!closed && !started && !s->tx.prepared) err = commit(s);
            break;
        }
        char *rest = line;
        const char *cmd = strsep(&rest, " ");
        int kind = source_word_index(cmd, "update\0create\0delete\0verify\0start\0prepare\0commit\0abort\0option\0");
        err = "Invalid transaction command";
        if (kind < 0 || (closed && kind != START) || (s->tx.prepared && kind != COMMIT && kind != ABORT)) break;
        if (kind == 8) {
            if (!rest || strcmp(rest, "no-deref")) break;
            no_deref = true;
            err = NULL;
        } else if (kind < START) {
            if (!rest) break;
            char *name = s->nul ? rest : field(&rest);
            char *new = NULL, *old = NULL;
            if (s->nul) {
                if (kind <= CREATE) {
                    if (record(&value, &vcap, 0) != 1) break;
                    new = value;
                }
                if (kind != CREATE) {
                    if (record(&guard, &gcap, 0) != 1) break;
                    if (*guard) old = guard;
                }
            } else {
                if (kind <= CREATE && (!rest || !*rest || !(new = field(&rest)))) break;
                if (kind != CREATE && rest && !(old = field(&rest))) break;
                if (rest) break;
            }
            err = queue(s, kind, name, new, old, false, no_deref);
            no_deref = s->no_deref;
        } else {
            if (rest) break;
            err = NULL;
            if (kind == START) {
                if (started) {
                    err = "Transaction already started";
                    break;
                }
                started = true;
                closed = false;
            } else if (kind == PREPARE) err = prepare(s);
            else {
                if (kind == COMMIT) err = commit(s);
                else release(s, false);
                started = false;
                closed = true;
            }
            if (!err && !s->json && (printf("%s: ok\n", cmd) < 0 || fflush(stdout))) err = "Cannot acknowledge transaction";
        }
        if (err) break;
    }
    free(line);
    free(value);
    free(guard);
    return interrupted ? "Interrupted" : err;
}

static bool environment(void) {
    if (source_repo_env() || source_env_any("GIT_CONFIG_PARAMETERS\0GIT_NAMESPACE\0GIT_OBJECT_DIRECTORY\0"
                                            "GIT_ALTERNATE_OBJECT_DIRECTORIES\0GIT_QUARANTINE_PATH\0")) return false;
    const char *count = source_getenv_nonempty("GIT_CONFIG_COUNT");
    if (!count) return true;
    char *end;
    long n = strtol(count, &end, 10);
    if (*end || n < 0 || n > 4096) return false;
    for (long i = 0; i < n; i++) {
        char key[48];
        snprintf(key, sizeof(key), "GIT_CONFIG_KEY_%ld", i);
        const char *name = getenv(key);
        snprintf(key, sizeof(key), "GIT_CONFIG_VALUE_%ld", i);
        const char *val = getenv(key);
        if (!name || !val) return false;
        int k = source_word_index_ci(name, "core.hooksPath\0core.fsmonitor\0maintenance.auto\0gc.auto\0core.quotepath\0"
                                           "core.lockfilePid\0core.fsync\0core.fsyncMethod\0core.logAllRefUpdates\0user.name\0user.email\0");
        static const char safe[][10] = {"/dev/null", "false", "false", "0", "false", "true", "committed", "batch"};
        if (k < 0 || (k < 8 && !source_str_eq_ci(val, safe[k]))) return false;
    }
    return true;
}

static bool identity(session *s, const char *reason) {
    source_buf *b = &s->ident;
    if (!source_reflog_ident(&s->cfg, b)) return false;
    char space = '\t';
    for (const char *p = reason; p && *p; p++) {
        if (isspace((unsigned char)*p)) {
            if (!space) space = ' ';
        } else {
            if ((space && source_buf_append_ch(b, space)) || source_buf_append_ch(b, *p)) return false;
            space = 0;
        }
    }
    return !source_buf_append_ch(b, '\n');
}

static bool setup(session *s, const char *reason) {
    source_repo *r = &s->repo;
    source_config cfg;
    source_config_extra *e = &s->cfg;
    if (!environment() || source_repo_discover(NULL, r) || source_config_load(r->git_dir, r->common_dir, r->top_level, NULL, &cfg, e) ||
        cfg.has_reftable || cfg.has_promisor || cfg.has_config_hooks || e->unsupported_ref_config || e->shared_repository ||
        e->has_invalid_config || e->has_onbranch_include || e->needs_git_ident ||
        (*e->repository_version && source_word_index(e->repository_version, "0\0" "1\0") < 0)) return false;
    s->common = open(r->common_dir, O_RDONLY | O_DIRECTORY);
    s->git = !strcmp(r->common_dir, r->git_dir) ? s->common : open(r->git_dir, O_RDONLY | O_DIRECTORY);
    if (s->common < 0 || s->git < 0) return false;
    if (cfg.hooks_path[0] ? strcmp(cfg.hooks_path, "/dev/null") != 0 : !faccessat(s->common, "hooks/reference-transaction", X_OK, 0))
        return false;
    s->zero.len = (uint8_t)source_oid_rawsz(cfg.hash_alg);
    s->log_refs = e->log_all_ref_updates_explicit ? e->log_all_ref_updates : !cfg.is_bare;
    return identity(s, reason) && !source_odb_prepare(&s->odb, r->common_dir, cfg.hash_alg);
}

SOURCE_COLD int source_update_ref(int argc, char **argv) {
    session s = {.common = -1, .git = -1, .tx = {.packed = -1, .arena.default_block_size = 8192}};
    bool stream = false, del = false;
    const char *reason = NULL;
    int i = 0;
    while (i < argc && argv[i][0] == '-') {
        const char *flag = argv[i++];
        if (!strcmp(flag, "--")) break;
        if (!strcmp(flag, "--json")) s.json = true;
        else if (!strcmp(flag, "--no-deref")) s.no_deref = true;
        else if (!strcmp(flag, "--create-reflog")) s.create_log = true;
        else if (!strcmp(flag, "--stdin")) stream = true;
        else if (!strcmp(flag, "-z")) s.nul = true;
        else if (!strcmp(flag, "-d")) del = true;
        else if (!strcmp(flag, "-m") && i < argc) reason = argv[i++];
        else return -1;
    }
    int nargs = argc - i;
    if ((reason && !*reason) || (stream ? del || nargs : s.nul || nargs < 2 - del || nargs > 3 - del))
        return source_error(s.json, "Invalid update-ref arguments", 129);
    if (!stream && !valid_ref(argv[i]) && !starts(argv[i], "refs/"))
        return s.json ? source_error(true, "Invalid ref name", 128) : -1;
    if (!stream && !s.json) {
        for (int j = i + 1; j < argc; j++)
            if (*argv[j] == '-' || strpbrk(argv[j], "~^:{}")) return -1;
    }
    int rc = -1;
    if (setup(&s, reason)) {
        source_bump_nofile();
        struct sigaction action = {.sa_handler = interrupt};
        sigemptyset(&action.sa_mask);
        sigaction(SIGINT, &action, NULL);
        sigaction(SIGTERM, &action, NULL);
        sigaction(SIGHUP, &action, NULL);
        sigaction(SIGPIPE, &action, NULL);
        const char *err;
        if (stream) err = batch(&s);
        else {
            err = queue(&s, del ? DELETE : UPDATE, argv[i], del ? NULL : argv[i + 1], argv[i + 2 - del], true, s.no_deref);
            if (!err) err = commit(&s);
        }
        rc = err ? source_error(s.json, err, del ? 1 : 128) : 0;
        if (s.json && !err) printf("{\"ok\":true,\"updated\":[%s]}\n", s.updated.data ? s.updated.data : "");
        release(&s, false);
        source_odb_close(&s.odb);
    }
    if (s.git >= 0 && s.git != s.common) close(s.git);
    if (s.common >= 0) close(s.common);
    source_buf_free(&s.updated);
    source_buf_free(&s.ident);
    return rc;
}
