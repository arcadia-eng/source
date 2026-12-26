#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE
#endif
#include "push.h"
#include "config.h"
#include "hash.h"
#include "net.h"
#include "refs.h"
#include "util.h"
#include "worktree.h"

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define HEADS "refs/heads/"
#define TAGS "refs/tags/"
#define TIMEOUT 120000

typedef struct {
    const char *spec;
    char src[512], dst[512], tracking[1024];
    source_oid old, tip;
    bool force, sent, ok;
} update;

typedef struct {
    source_oid oid;
    uint32_t next;
    bool leaf;
} object;

typedef struct {
    object *items;
    size_t cap;
    uint32_t count, buckets[65536];
} graph;

typedef struct {
    source_repo repo;
    source_odb odb;
    source_hash_alg alg;
    source_net_url url;
    source_net_conn *http;
    FILE *input;
    pid_t pid;
    source_buf request, response;
    const char *remote, *lease;
    update *refs;
    int count;
    bool force, dry, quiet, json, remove, upstream, atomic, auth, sideband, deletes, format;
    graph objects;
} push;

static bool starts(const char *s, const char *prefix) {
    return !strncmp(s, prefix, strlen(prefix));
}

static bool config(push *p, const char *path) {
    uint8_t *raw;
    size_t n;
    int rc = source_read_entire_file(path, &raw, &n);
    if (rc) return rc == SOURCE_ERR_NOTFOUND;
    bool remote = false, valid = false;
    char *save;
    if (memchr(raw, 0, n) || (n && raw[0] == 0xef)) goto done;
    for (char *s = strtok_r((char *)raw, "\n", &save); s; s = strtok_r(NULL, "\n", &save)) {
        s += strspn(s, " \t");
        source_trim_ws_end(s);
        if (!*s || *s == '#' || *s == ';') continue;
        if (s[strlen(s) - 1] == '\\') goto done;
        if (*s == '[') {
            char *end = strchr(++s, ']');
            if (!end) goto done;
            const char *tail = end + 1 + strspn(end + 1, " \t");
            if (*tail && *tail != '#' && *tail != ';') goto done;
            *end = 0;
            char *sub = s + strcspn(s, " \t.");
            if (*sub) *sub++ = 0;
            sub += strspn(sub, " \t");
            if (*sub == '"') {
                char *quote = strchr(++sub, '"');
                if (!quote) goto done;
                *quote = 0;
            }
            if (source_word_index_ci(s, "include\0includeif\0url\0hook\0http\0protocol\0push\0") >= 0) goto done;
            remote = !strcasecmp(s, "remote") && !strcmp(sub, p->remote);
            continue;
        }
        char *val = strchr(s, '=');
        if (val) {
            *val++ = 0;
            source_trim_ws_end(s);
            val += strspn(val, " \t");
        }
        if (source_word_index_ci(s, "hookspath\0refstorage\0worktreeconfig\0"
                "pushurl\0receivepack\0mirror\0push\0pushdefault\0pushremote\0sshcommand\0") >= 0) goto done;
        if (!strcasecmp(s, "objectformat")) {
            if (!val || strcasecmp(val, "sha256")) goto done;
            p->alg = SOURCE_HASH_SHA256;
        }
        if (remote && !strcasecmp(s, "url")) {
            if (!val || p->url.scheme || strpbrk(val, "\\;\"") || source_net_parse_url(val, &p->url)) goto done;
        }
    }
    valid = true;
done:
    free(raw);
    return valid;
}

static bool setup(push *p) {
    char path[SOURCE_PATH_MAX];
    source_repo *r = &p->repo;
    const char *global = getenv("GIT_CONFIG_GLOBAL"), *home = getenv("HOME"), *sys = getenv("GIT_CONFIG_SYSTEM");
    if (source_repo_env() || source_env_any("GIT_CONFIG_PARAMETERS\0GIT_CONFIG_COUNT\0GIT_SSH\0GIT_SSH_COMMAND\0"
            "GIT_OBJECT_DIRECTORY\0GIT_NAMESPACE\0") || source_repo_discover(NULL, r) ||
        source_path_join(path, sizeof path, r->common_dir, "hooks/pre-push") || !access(path, X_OK) ||
        (errno != ENOENT && errno != EACCES) ||
        ((!getenv("GIT_CONFIG_NOSYSTEM") || !source_config_parse_bool(getenv("GIT_CONFIG_NOSYSTEM"), false)) &&
         !config(p, sys ? sys : "/etc/gitconfig")) ||
        (global ? !config(p, global) :
            ((source_xdg_git_path("config", path, sizeof path) && !config(p, path)) ||
             (home && (source_path_join(path, sizeof path, home, ".gitconfig") || !config(p, path))))) ||
        source_path_join(path, sizeof path, r->common_dir, "config") || !config(p, path)) return false;
    if (p->url.scheme) return source_refs_is_valid_branch_name(p->remote);
    if (!strpbrk(p->remote, ":/") || source_net_parse_url(p->remote, &p->url)) return false;
    p->remote = NULL;
    return !p->upstream;
}

static int resolve(push *p, const char *name, source_oid *oid) {
    return source_refs_resolve_ref(p->repo.git_dir, p->repo.common_dir, p->alg, name, oid);
}

static bool refspec(push *p, update *u) {
    const char *arg = u->spec;
    u->force = p->force || *arg == '+';
    arg += *arg == '+';
    size_t len = strcspn(arg, ":");
    const char *dst = arg[len] ? arg + len + 1 : NULL;
    if (p->remove) {
        if (dst) return false;
        dst = arg;
        len = 0;
    }
    u->old.len = u->tip.len = (uint8_t)source_oid_rawsz(p->alg);
    const char *prefix = HEADS;
    if (len) {
        char name[sizeof u->src];
        if (len >= sizeof name) return false;
        memcpy(name, arg, len);
        name[len] = 0;
        if (!strcmp(name, "HEAD")) {
            if (source_refs_read_head(p->repo.git_dir, p->repo.common_dir, p->alg, &u->tip, u->src, sizeof u->src)) return false;
        } else if (source_oid_from_hex(name, len, p->alg, &u->tip)) {
            if (!source_refs_is_valid_branch_name(name)) return false;
            if (starts(name, "refs/")) {
                strcpy(u->src, name);
                if (resolve(p, name, &u->tip)) return false;
            } else {
                source_oid tag;
                if (source_path_join(u->src, sizeof u->src, TAGS, name)) return false;
                int tr = resolve(p, u->src, &tag);
                if (source_path_join(u->src, sizeof u->src, HEADS, name)) return false;
                int br = resolve(p, u->src, &u->tip);
                if ((!br && !tr) || (br && tr)) return false;
                if (!tr) {
                    u->tip = tag;
                    source_path_join(u->src, sizeof u->src, TAGS, name);
                }
            }
        }
        if (!dst) dst = u->src;
        if (starts(u->src, TAGS)) prefix = TAGS;
        if (source_oid_is_zero(&u->tip)) return false;
    }
    if (!dst || !source_refs_is_valid_branch_name(dst)) return false;
    if (starts(dst, "refs/")) {
        if (strlen(dst) >= sizeof u->dst) return false;
        strcpy(u->dst, dst);
    } else if (source_path_join(u->dst, sizeof u->dst, prefix, dst)) return false;
    if (starts(u->dst, HEADS) && p->remote) {
        int n = snprintf(u->tracking, sizeof u->tracking, "refs/remotes/%s/%s", p->remote, u->dst + 11);
        if (n < 0 || (size_t)n >= sizeof u->tracking || !strcmp(u->dst + 11, "HEAD")) return false;
    }
    if (p->upstream && (!starts(u->src, HEADS) || !*u->tracking || strpbrk(u->src, "\"") ||
        strpbrk(p->remote, "\"#;"))) return false;
    return true;
}

static bool enqueue(graph *g, const source_oid *oid, bool leaf) {
    uint32_t *head = &g->buckets[source_get_be16(oid->bytes)];
    for (uint32_t i = *head; i; i = g->items[i - 1].next)
        if (source_oid_eq(&g->items[i - 1].oid, oid)) return true;
    if (g->count >= (1u << 22) || !source_vec_grow((void **)&g->items, &g->cap,
            g->count + 1, sizeof(object), 128)) return false;
    g->items[g->count] = (object){*oid, *head, leaf};
    *head = ++g->count;
    return true;
}

static bool children(push *p, graph *g, source_obj_type type, const uint8_t *s, size_t n, bool parents) {
    source_oid oid;
    if (type == SOURCE_OBJ_COMMIT) {
        if (!source_refs_take_oid(&p->odb, &s, &n, "tree ", &oid) || (!parents && !enqueue(g, &oid, false))) return false;
        while (source_refs_take_oid(&p->odb, &s, &n, "parent ", &oid))
            if (!enqueue(g, &oid, false)) return false;
        return true;
    }
    if (parents) return false;
    if (type == SOURCE_OBJ_TAG)
        return source_refs_take_oid(&p->odb, &s, &n, "object ", &oid) && enqueue(g, &oid, false);
    if (type != SOURCE_OBJ_TREE) return type == SOURCE_OBJ_BLOB;
    size_t raw = source_oid_rawsz(p->alg);
    oid.len = (uint8_t)raw;
    while (n) {
        const uint8_t *end = memchr(s, 0, n);
        if (!end || (size_t)(end - s) + 1 + raw > n) return false;
        size_t used = (size_t)(end - s) + 1 + raw;
        if (memcmp(s, "160000 ", 7)) {
            memcpy(oid.bytes, end + 1, raw);
            if (!enqueue(g, &oid, *s != '4' && *s != '0')) return false;
        }
        s += used;
        n -= used;
    }
    return true;
}

static bool walk(push *p, graph *g, uint32_t start, bool remote, const source_oid *ancestor) {
    for (uint32_t i = start; i < g->count; i++) {
        object *o = &g->items[i];
        if (ancestor && source_oid_eq(ancestor, &o->oid)) return true;
        if (o->leaf) continue;
        source_obj_type type;
        uint8_t *data;
        size_t len;
        if (source_odb_read(&p->odb, &o->oid, &type, &data, &len)) {
            if (remote) continue;
            return false;
        }
        bool ok = children(p, g, type, data, len, ancestor != NULL);
        free(data);
        if (!ok) return false;
    }
    return !ancestor;
}

static const char *check(push *p, update *u) {
    if (p->lease) {
        size_t n = strcspn(p->lease, ":");
        const char *name = starts(u->dst, HEADS) ? u->dst + 11 : u->dst;
        if (!n || (strlen(name) == n && !memcmp(name, p->lease, n)) ||
            (strlen(u->dst) == n && !memcmp(u->dst, p->lease, n))) {
            source_oid expect = {.len = u->old.len};
            const char *value = p->lease + n;
            if (*value) {
                ++value;
                if (*value && source_oid_from_hex(value, strlen(value), p->alg, &expect) &&
                    (strcmp(value, "HEAD") || resolve(p, value, &expect))) return "Invalid lease";
            } else {
                if (!*u->tracking) return "Missing tracking ref";
                int rc = resolve(p, u->tracking, &expect);
                if (rc && rc != SOURCE_ERR_NOTFOUND) return "Cannot read tracking ref";
            }
            if (!source_oid_eq(&expect, &u->old)) return "Stale lease";
            u->force = true;
        }
    }
    if (source_oid_is_zero(&u->tip)) return source_oid_is_zero(&u->old) ? "Remote ref not found" : NULL;
    if (u->force || source_oid_is_zero(&u->old) || source_oid_eq(&u->old, &u->tip)) return NULL;
    graph *g = calloc(1, sizeof *g);
    if (!g) return "Out of memory";
    bool ff = !starts(u->dst, TAGS) && enqueue(g, &u->tip, false) && walk(p, g, 0, false, &u->old);
    free(g->items);
    free(g);
    return ff ? NULL : "Rejected: non-fast-forward";
}

static bool entry(source_buf *b, source_obj_type type, const uint8_t *data, size_t len) {
    size_t size = len >> 4;
    uint8_t header[16];
    size_t n = 0;
    uint8_t byte = (uint8_t)(((unsigned)type << 4) | (len & 15));
    while (size) {
        header[n++] = byte | 128;
        byte = (uint8_t)(size & 127);
        size >>= 7;
    }
    header[n++] = byte;
    header[n++] = 0x78;
    header[n++] = 1;
    if (source_buf_append(b, header, n)) return false;
    uint32_t a = 1, sum = 0;
    do {
        size_t k = len > 65535 ? 65535 : len;
        uint8_t lo = (uint8_t)k, hi = (uint8_t)(k >> 8);
        uint8_t block[] = {k == len, lo, hi, (uint8_t)~lo, (uint8_t)~hi};
        if (source_buf_append(b, block, sizeof block) || source_buf_append(b, data, k)) return false;
        for (size_t i = 0; i < k; i++) {
            a = (a + data[i]) % 65521;
            sum = (sum + a) % 65521;
        }
        len -= k;
        data += k;
    } while (len);
    source_put_be32(header, sum << 16 | a);
    return !source_buf_append(b, header, 4);
}

static bool send_buffer(push *p) {
    if (p->http) return true;
    if (source_write_all(fileno(p->input), p->request.data, p->request.len)) return false;
    source_buf_reset(&p->request);
    return true;
}

static bool pack(push *p, uint32_t first) {
    source_buf *b = &p->request;
    source_hash_ctx hash;
    source_hash_init(&hash, p->alg, false);
    uint8_t hdr[12] = "PACK\0\0\0\2";
    source_put_be32(hdr + 8, p->objects.count - first);
    size_t pos = b->len;
    if (source_buf_append(b, hdr, sizeof hdr)) return false;
    for (uint32_t i = first; i < p->objects.count; i++) {
        uint8_t *data;
        size_t len;
        source_obj_type type;
        if (source_odb_read(&p->odb, &p->objects.items[i].oid, &type, &data, &len)) return false;
        bool ok = entry(b, type, data, len);
        free(data);
        if (!ok) return false;
        if (!p->http && b->len >= 65536) {
            source_hash_update(&hash, b->data + pos, b->len - pos);
            if (!send_buffer(p)) return false;
            pos = 0;
        }
    }
    source_oid digest;
    source_hash_update(&hash, b->data + pos, b->len - pos);
    return !source_hash_final(&hash, &digest) && !source_buf_append(b, digest.bytes, digest.len);
}

static bool authorize(push *p) {
    const char *args[] = {"credential", "fill", NULL};
    source_buf query = {0}, answer = {0}, token = {0};
    bool ok = false;
    if (source_buf_appendf(&query, "url=%s\n\n", p->url.base_url) ||
        source_run_git(NULL, args, &answer, NULL, query.data, query.len) || !answer.len) goto done;
    char *user = NULL, *pass = NULL, *save;
    for (char *s = strtok_r(answer.data, "\n", &save); s; s = strtok_r(NULL, "\n", &save)) {
        if (starts(s, "username=")) user = s + 9;
        if (starts(s, "password=")) pass = s + 9;
    }
    if (!user || !pass || source_buf_appendf(&token, "%s:%s", user, pass)) goto done;
    source_buf_reset(&query);
    if (source_buf_append_str(&query, "Basic ")) goto done;
    const char *alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (size_t i = 0; i < token.len; i += 3) {
        const uint8_t *s = (const uint8_t *)token.data + i;
        size_t n = token.len - i;
        unsigned v = ((unsigned)s[0] << 16) | (n > 1 ? (unsigned)s[1] << 8 : 0) | (n > 2 ? s[2] : 0);
        char block[] = {alphabet[v >> 18], alphabet[(v >> 12) & 63],
                        n > 1 ? alphabet[(v >> 6) & 63] : '=', n > 2 ? alphabet[v & 63] : '='};
        if (source_buf_append(&query, block, sizeof block)) goto done;
    }
    ok = !source_net_set_auth(p->http, query.data);
done:
    source_buf_free(&query);
    source_buf_free(&answer);
    source_buf_free(&token);
    return ok;
}

static int collect(void *ctx, const uint8_t *data, size_t n) {
    return source_buf_append(ctx, data, n);
}

static bool exchange(push *p, bool post) {
    source_buf *b = &p->response;
    if (p->input) {
        fclose(p->input);
        p->input = NULL;
    }
    for (;;) {
        int status = 0;
        source_buf_reset(b);
        int rc = post ? source_net_http_post_stream(p->http, "git-receive-pack",
                    "application/x-git-receive-pack-request", NULL, (const uint8_t *)p->request.data,
                    p->request.len, &status, collect, b, TIMEOUT) :
            source_net_http_get(p->http, "info/refs?service=git-receive-pack", NULL, &status, b, TIMEOUT);
        if (rc) return false;
        if (status == 200) break;
        if (status != 401 || p->auth || !authorize(p)) return false;
        p->auth = true;
    }
    if (b->len) p->input = fmemopen(b->data, b->len, "r");
    return p->input != NULL;
}

static bool connect_remote(push *p) {
    source_net_url *u = &p->url;
    if (u->scheme <= SOURCE_NET_HTTPS)
        return !source_net_connect(&p->http, u, NULL, TIMEOUT) && exchange(p, false);
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair)) return false;
    p->pid = fork();
    if (!p->pid) {
        close(pair[0]);
        if (dup2(pair[1], 0) < 0 || dup2(pair[1], 1) < 0 || unsetenv("GIT_PROTOCOL")) _exit(127);
        if (pair[1] > 1) close(pair[1]);
        if (u->scheme == SOURCE_NET_LOCAL) {
            execl("/usr/bin/git-receive-pack", "git-receive-pack", u->path, (char *)NULL);
        } else {
            char host[384], cmd[SOURCE_PATH_MAX + 32];
            snprintf(host, sizeof host, "%s%s%s", u->user, *u->user ? "@" : "", u->host);
            snprintf(cmd, sizeof cmd, "git-receive-pack '%s'", u->path);
            char *args[12] = {"ssh", "-T", "-oBatchMode=yes", "-oClearAllForwardings=yes", "-oControlMaster=auto"};
            int i = 5;
            if (*u->port) {
                args[i++] = "-p";
                args[i++] = u->port;
            }
            args[i++] = host;
            args[i] = cmd;
            execv("/usr/bin/ssh", args);
        }
        _exit(127);
    }
    close(pair[1]);
    if (p->pid > 0) p->input = fdopen(pair[0], "r");
    if (!p->input) close(pair[0]);
    return p->input != NULL;
}

static int packet(FILE *input, char *line) {
    if (fread(line, 1, 4, input) != 4) return -1;
    line[4] = 0;
    if (strspn(line, "0123456789abcdefABCDEF") != 4) return -1;
    int n = (int)strtol(line, NULL, 16);
    if (!n) return 0;
    if (n <= 4 || n > 65520) return -1;
    n -= 4;
    if (fread(line, 1, (size_t)n, input) != (size_t)n) return -1;
    line[n] = 0;
    return n;
}

static bool advertise(push *p) {
    char line[65536];
    if (p->http && (packet(p->input, line) <= 0 || strcmp(line, "# service=git-receive-pack\n") || packet(p->input, line)))
        return false;
    size_t hex = source_oid_hexsz(p->alg);
    bool report = false;
    for (;;) {
        int n = packet(p->input, line);
        if (!n) return report;
        if (n < 0) return false;
        if (!strcmp(line, "version 1\n")) continue;
        source_oid oid;
        if ((size_t)n <= hex + 1 || line[hex] != ' ' || source_oid_from_hex(line, hex, p->alg, &oid)) return false;
        char *name = line + hex + 1, *caps = line + strlen(line);
        if (caps < line + n) {
            char *save;
            for (char *s = strtok_r(caps + 1, " \n", &save); s; s = strtok_r(NULL, " \n", &save)) {
                if (!strcmp(s, "report-status")) report = true;
                if (!strcmp(s, "side-band-64k")) p->sideband = true;
                if (!strcmp(s, "delete-refs")) p->deletes = true;
                if (!strcmp(s, "atomic")) p->atomic = true;
                if (starts(s, "object-format=")) {
                    if (strcmp(s + 14, source_hash_name(p->alg))) return false;
                    p->format = true;
                }
            }
        }
        source_trim_ws_end(name);
        if (!source_oid_is_zero(&oid) && !enqueue(&p->objects, &oid, false)) return false;
        for (int i = 0; i < p->count; i++)
            if (!strcmp(p->refs[i].dst, name)) p->refs[i].old = oid;
    }
}

static bool report(push *p) {
    char line[65536];
    if (p->sideband) {
        source_buf *b = &p->request;
        source_buf_reset(b);
        int n;
        while ((n = packet(p->input, line)) > 0) {
            if (*line == 2) {
                if (!p->quiet && !p->json) fputs(line + 1, stderr);
            } else if (*line != 1 || source_buf_append(b, line + 1, (size_t)n - 1)) return false;
        }
        if (n || !b->len) return false;
        fclose(p->input);
        p->input = fmemopen(b->data, b->len, "r");
        if (!p->input) return false;
    }
    if (packet(p->input, line) <= 0 || strcmp(line, "unpack ok\n")) return false;
    int n;
    while ((n = packet(p->input, line)) > 0) {
        source_trim_ws_end(line);
        if (starts(line, "ng ")) {
            if (!p->json) fprintf(stderr, "%s\n", line + 3);
        } else if (starts(line, "ok ")) {
            for (int i = 0; i < p->count; i++)
                if (!strcmp(p->refs[i].dst, line + 3)) p->refs[i].ok = true;
        } else return false;
    }
    return n == 0;
}

static bool rewrite(push *p, const update *u, bool upstream) {
    source_ref_lock lock = {0};
    const char *path = upstream ? "config" : "packed-refs";
    if (source_refs_stage(&lock, p->repo.common_dir, path, NULL, 0)) return false;
    FILE *in = fopen(lock.path, "r"), *out = fopen(lock.lock.data, "w");
    char *s = NULL;
    size_t cap = 0;
    struct stat st;
    bool branch = false, skip = false;
    bool ok = in && out && !lstat(lock.path, &st) && S_ISREG(st.st_mode) && !fchmod(fileno(out), st.st_mode & 0777);
    while (ok && getline(&s, &cap, in) >= 0) {
        char *key = s + strspn(s, " \t");
        if (upstream) {
            if (*key == '[') {
                char *name = strchr(key, '"');
                branch = !strncasecmp(key, "[branch", 7) && (key[7] == ' ' || key[7] == '\t') &&
                         name && starts(name + 1, u->src + 11) &&
                         name[1 + strlen(u->src + 11)] == '"';
            }
            size_t n = strcspn(key, " \t=");
            if (branch && (source_str_eq_ci_n(key, n, "remote") || source_str_eq_ci_n(key, n, "merge"))) continue;
        } else {
            if (skip && *s == '^') continue;
            char *ref = strchr(s, ' ');
            skip = ref && starts(ref + 1, u->tracking) && ref[1 + strlen(u->tracking)] == '\n';
            if (skip) continue;
        }
        ok = fputs(s, out) >= 0;
    }
    free(s);
    if (ok) ok = feof(in) && !ferror(in);
    if (ok && upstream)
        ok = fprintf(out, "\n[branch \"%s\"]\n\tremote = %s\n\tmerge = \"%s\"\n", u->src + 11, p->remote, u->dst) > 0;
    if (in) fclose(in);
    if (ok && (fflush(out) || fsync(fileno(out)))) ok = false;
    if (out && fclose(out)) ok = false;
    return !source_refs_finish(&lock, ok) && ok;
}

static bool publish(push *p, const update *u) {
    if (!*u->tracking) return true;
    const char *dir = p->repo.common_dir;
    if (!source_oid_is_zero(&u->tip))
        return !source_refs_write_branch(dir, u->tracking, &u->tip, true) && (!p->upstream || rewrite(p, u, true));
    source_ref_lock lock = {0};
    if (source_refs_has_df_conflict(dir, u->tracking) || source_refs_stage(&lock, dir, u->tracking, NULL, 0)) return false;
    source_oid old;
    int rc = source_scan_packed_refs(dir, u->tracking, 0, (int)p->alg, &old);
    bool ok = (rc == SOURCE_ERR_NOTFOUND || (!rc && rewrite(p, u, false))) &&
              (!unlink(lock.path) || errno == ENOENT);
    source_refs_finish(&lock, false);
    return ok;
}

static int execute(push *p, bool atomic) {
    if (!connect_remote(p) || !advertise(p)) return source_error(p->json, "Cannot read receive-pack advertisement", 1);
    if (atomic && !p->atomic) return SOURCE_ERR_FALLBACK;
    bool need_pack = false;
    source_buf *b = &p->request;
    for (int i = 0; i < p->count; i++) {
        update *u = &p->refs[i];
        const char *error = check(p, u);
        if (error) {
            if (!p->http) (void)source_write_all(fileno(p->input), "0000", 4);
            return source_error(p->json, error, 1);
        }
        if (source_oid_eq(&u->old, &u->tip)) {
            u->ok = true;
            continue;
        }
        if (source_oid_is_zero(&u->tip)) {
            if (!p->deletes) return SOURCE_ERR_FALLBACK;
        } else need_pack = true;
        char old[65], tip[65];
        source_oid_to_hex(&u->old, old);
        source_oid_to_hex(&u->tip, tip);
        size_t pos = b->len;
        if (source_buf_appendf(b, "0000%s %s %s", old, tip, u->dst) ||
            (!pos && source_buf_appendf(b, "%creport-status%s%s", 0, p->sideband ? " side-band-64k" : "", atomic ? " atomic" : "")) ||
            (!pos && p->format && source_buf_appendf(b, " object-format=%s", source_hash_name(p->alg))) ||
            source_buf_append_ch(b, '\n')) return 1;
        char hdr[5];
        snprintf(hdr, sizeof hdr, "%04x", (unsigned)(b->len - pos) & 65535u);
        memcpy(b->data + pos, hdr, 4);
        u->sent = true;
    }
    graph *g = &p->objects;
    if (need_pack && !walk(p, g, 0, true, NULL)) return SOURCE_ERR_FALLBACK;
    uint32_t first = g->count;
    for (int i = 0; i < p->count; i++) {
        update *u = &p->refs[i];
        if (u->sent && !source_oid_is_zero(&u->tip) && !enqueue(g, &u->tip, false)) return 1;
    }
    if (!walk(p, g, first, false, NULL)) return source_error(p->json, "Cannot read local objects", 1);
    if (!b->len || p->dry) {
        if (!p->http && source_write_all(fileno(p->input), "0000", 4)) return 1;
    } else if (source_buf_append_str(b, "0000") || (need_pack && !pack(p, first)) ||
               !send_buffer(p) || (p->http && !exchange(p, true)) || !report(p)) {
        return source_error(p->json, "Receive-pack failed", 1);
    }
    bool rejected = false, failed = false;
    for (int i = 0; i < p->count; i++) {
        update *u = &p->refs[i];
        if (!p->dry && !u->ok) rejected = true;
        else if (!p->dry && !publish(p, u)) failed = true;
        else if (!p->json && !p->quiet) fprintf(stderr, "%s%s\n", p->dry ? "Dry run: " : "", u->dst);
    }
    if (failed) return source_error(p->json, "Remote accepted push, but local tracking update failed", 1);
    if (rejected) return source_error(p->json, "Remote rejected push", 1);
    if (p->json) printf("{\"ok\":true,\"dryRun\":%s,\"objects\":%u}\n", p->dry ? "true" : "false", g->count - first);
    return 0;
}

static int command(push *p, int argc, char **argv) {
    bool atomic = false;
    p->refs = calloc((size_t)argc + 1, sizeof *p->refs);
    if (!p->refs) return 1;
    for (int i = 1; i < argc; i++) {
        char *arg = argv[i];
        switch (source_word_index(arg, "-q\0--quiet\0-f\0--force\0-n\0--dry-run\0-u\0--set-upstream\0--delete\0--json\0--atomic\0")) {
        case 0: case 1: p->quiet = true; break;
        case 2: case 3: p->force = true; break;
        case 4: case 5: p->dry = true; break;
        case 6: case 7: p->upstream = true; break;
        case 8: p->remove = true; break;
        case 9: p->json = true; break;
        case 10: atomic = true; break;
        default:
            if (*arg != '-') {
                if (!p->remote) p->remote = arg;
                else p->refs[p->count++].spec = arg;
            } else if (!p->lease && (!strcmp(arg, "--force-with-lease") || starts(arg, "--force-with-lease="))) {
                p->lease = arg + 18;
                if (*p->lease) ++p->lease;
                if (*p->lease == ':') return SOURCE_ERR_FALLBACK;
            } else return SOURCE_ERR_FALLBACK;
        }
    }
    if (!p->remote) p->remote = "origin";
    if (!p->count) {
        if (p->remove) return SOURCE_ERR_FALLBACK;
        p->refs[p->count++].spec = "HEAD";
    }
    if (!setup(p)) return SOURCE_ERR_FALLBACK;
    for (int i = 0; i < p->count; i++) {
        if (!refspec(p, &p->refs[i])) return SOURCE_ERR_FALLBACK;
        for (int j = 0; j < i; j++)
            if (!strcmp(p->refs[i].dst, p->refs[j].dst)) return SOURCE_ERR_FALLBACK;
    }
    if (source_odb_prepare(&p->odb, p->repo.common_dir, p->alg)) return SOURCE_ERR_FALLBACK;
    void (*prev)(int) = signal(SIGPIPE, SIG_IGN);
    int rc = execute(p, atomic);
    if (prev != SIG_ERR) signal(SIGPIPE, prev);
    source_odb_close(&p->odb);
    return rc;
}

int source_cmd_push(int argc, char **argv) {
    push *p = calloc(1, sizeof *p);
    if (!p) return 1;
    p->alg = SOURCE_HASH_SHA1;
    int rc = command(p, argc, argv);
    if (p->input) fclose(p->input);
    if (p->pid > 0) {
        int status;
        while (waitpid(p->pid, &status, 0) < 0 && errno == EINTR) {}
    }
    source_net_close(p->http);
    source_buf_free(&p->request);
    source_buf_free(&p->response);
    free(p->objects.items);
    free(p->refs);
    free(p);
    return rc;
}
