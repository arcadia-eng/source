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
#define HEADS_LEN (sizeof HEADS - 1)
#define TAGS "refs/tags/"
#define TIMEOUT 120000

typedef struct {
    const char *spec;
    source_oid old, tip;
    bool force, ok;
    char src[512], dst[512], tracking[1024];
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

enum { QUIET, FORCE, DRY, UPSTREAM, REMOVE, JSON, ATOMIC, OPTIONS };
enum { REPORT, SIDEBAND, DELETES, TRANSACTION, CAPS };

typedef struct {
    const char *remote, *lease;
    update *refs, *end;
    bool opt[OPTIONS], cap[CAPS], auth, format;
    source_hash_alg alg;
    source_net_conn *http;
    FILE *input;
    pid_t pid;
    source_buf request, response;
    source_net_url url;
    source_repo repo;
    source_odb odb;
    graph objects;
    char line[65536];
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
            int section = source_word_index_ci(s, "remote\0include\0includeif\0url\0hook\0http\0protocol\0push\0");
            if (section > 0) goto done;
            remote = !section && !strcmp(sub, p->remote);
            continue;
        }
        char *val = strchr(s, '=');
        if (val) {
            *val++ = 0;
            source_trim_ws_end(s);
            val += strspn(val, " \t");
        }
        int key = source_word_index_ci(s, "objectformat\0url\0hookspath\0refstorage\0worktreeconfig\0"
                "pushurl\0receivepack\0mirror\0push\0pushdefault\0pushremote\0sshcommand\0");
        if (key > 1) goto done;
        if (key == 0) {
            if (!val || strcasecmp(val, "sha256")) goto done;
            p->alg = SOURCE_HASH_SHA256;
        }
        if (remote && key == 1 && (!val || p->url.scheme || strpbrk(val, "\\;\"") ||
            source_net_parse_url(val, &p->url))) goto done;
    }
    valid = true;
done:
    free(raw);
    return valid;
}

static bool setup(push *p) {
    char *path = p->line;
    source_repo *r = &p->repo;
    const char *global = getenv("GIT_CONFIG_GLOBAL"), *home = getenv("HOME"), *sys = getenv("GIT_CONFIG_SYSTEM");
    const char *nosys = getenv("GIT_CONFIG_NOSYSTEM");
    if (source_repo_env() || source_env_any("GIT_CONFIG_PARAMETERS\0GIT_CONFIG_COUNT\0GIT_SSH\0GIT_SSH_COMMAND\0"
            "GIT_OBJECT_DIRECTORY\0GIT_NAMESPACE\0") || source_repo_discover(NULL, r) ||
        source_path_join(path, SOURCE_PATH_MAX, r->common_dir, "hooks/pre-push") || !access(path, X_OK) ||
        (errno != ENOENT && errno != EACCES) ||
        ((!nosys || !source_config_parse_bool(nosys, false)) &&
         !config(p, sys ? sys : "/etc/gitconfig")) ||
        (global ? !config(p, global) :
            ((source_xdg_git_path("config", path, SOURCE_PATH_MAX) && !config(p, path)) ||
             (home && (source_path_join(path, SOURCE_PATH_MAX, home, ".gitconfig") || !config(p, path))))) ||
        source_path_join(path, SOURCE_PATH_MAX, r->common_dir, "config") || !config(p, path)) return false;
    if (p->url.scheme) return source_refs_is_valid_branch_name(p->remote);
    if (!strpbrk(p->remote, ":/") || source_net_parse_url(p->remote, &p->url)) return false;
    p->remote = NULL;
    return !p->opt[UPSTREAM];
}

static int resolve(push *p, const char *name, source_oid *oid) {
    return source_refs_resolve_ref(p->repo.git_dir, p->repo.common_dir, p->alg, name, oid);
}

static bool refspec(push *p, update *u) {
    const char *arg = u->spec;
    u->force = p->opt[FORCE] || *arg == '+';
    arg += *arg == '+';
    size_t len = strcspn(arg, ":");
    const char *dst = arg[len] ? arg + len + 1 : NULL;
    if (p->opt[REMOVE]) {
        if (dst) return false;
        dst = arg;
        len = 0;
    }
    u->old.len = u->tip.len = (uint8_t)source_oid_rawsz(p->alg);
    const char *prefix = HEADS;
    if (len) {
        char *name = p->line;
        if (len >= sizeof u->src) return false;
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
        int n = snprintf(u->tracking, sizeof u->tracking, "refs/remotes/%s/%s", p->remote, u->dst + HEADS_LEN);
        if ((size_t)n >= sizeof u->tracking || !strcmp(u->dst + HEADS_LEN, "HEAD")) return false;
    }
    if (p->opt[UPSTREAM] && (!starts(u->src, HEADS) || !*u->tracking || strpbrk(u->src, "\"") ||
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
        const char *name = starts(u->dst, HEADS) ? u->dst + HEADS_LEN : u->dst;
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
    uint32_t a = 1;
    uint64_t sum = 0;
    do {
        size_t k = len > 65535 ? 65535 : len;
        uint8_t lo = (uint8_t)k, hi = (uint8_t)(k >> 8);
        uint8_t block[] = {k == len, lo, hi, (uint8_t)~lo, (uint8_t)~hi};
        if (source_buf_append(b, block, sizeof block) || source_buf_append(b, data, k)) return false;
        for (size_t i = 0; i < k; i++) {
            a += *data++;
            sum += a;
        }
        a %= 65521;
        sum %= 65521;
        len -= k;
    } while (len);
    source_put_be32(header, (uint32_t)sum << 16 | a);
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
    source_buf *b = &p->response, answer = {0};
    const char *args[] = {"credential", "fill", NULL};
    source_buf_reset(b);
    bool ok = !source_buf_appendf(b, "url=%s\n\n", p->url.base_url) &&
              !source_run_git(NULL, args, &answer, NULL, b->data, b->len) && answer.len;
    if (ok) {
        char *user = NULL, *pass = NULL, *save;
        for (char *s = strtok_r(answer.data, "\n", &save); s; s = strtok_r(NULL, "\n", &save)) {
            if (starts(s, "username=")) user = s + 9;
            if (starts(s, "password=")) pass = s + 9;
        }
        source_buf_reset(b);
        ok = user && pass && !source_buf_appendf(b, "%s:%s", user, pass);
    }
    source_buf_free(&answer);
    if (!ok) return false;
    size_t len = b->len;
    if (source_buf_append(b, "\0\0Basic ", 8)) return false;
    const char *alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (size_t i = 0; i < len; i += 3) {
        unsigned v = source_get_be32((const uint8_t *)b->data + i);
        for (unsigned j = 0; j < 4; j++, v <<= 6)
            if (source_buf_append_ch(b, j > len - i ? '=' : alphabet[v >> 26])) return false;
    }
    return !source_net_set_auth(p->http, b->data + len + 2);
}

static int collect(void *ctx, const uint8_t *data, size_t n) {
    return source_buf_append(ctx, data, n);
}

static bool read_buffer(push *p, source_buf *b) {
    p->input = b->len ? fmemopen(b->data, b->len, "r") : NULL;
    return p->input != NULL;
}

static bool exchange(push *p, bool post) {
    source_buf *b = &p->response;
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
    return read_buffer(p, b);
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
            char host[384], *cmd = p->line;
            snprintf(host, sizeof host, "%s%s%s", u->user, *u->user ? "@" : "", u->host);
            snprintf(cmd, sizeof p->line, "git-receive-pack '%s'", u->path);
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

static update *lookup(push *p, const char *name) {
    for (update *u = p->refs; u < p->end; u++)
        if (!strcmp(u->dst, name)) return u;
    return NULL;
}

static bool receive(push *p, bool status) {
    char *line = p->line;
    if (status && p->cap[SIDEBAND]) {
        source_buf *b = &p->request;
        source_buf_reset(b);
        int n;
        while ((n = packet(p->input, line)) > 0) {
            if (*line == 2) {
                if (!p->opt[QUIET] && !p->opt[JSON]) fputs(line + 1, stderr);
            } else if (*line != 1 || source_buf_append(b, line + 1, (size_t)n - 1)) return false;
        }
        fclose(p->input);
        if (!read_buffer(p, b) || n) return false;
    }
    if (status || p->http) {
        if (packet(p->input, line) <= 0 || strcmp(line, status ? "unpack ok\n" : "# service=git-receive-pack\n"))
            return false;
        if (!status && packet(p->input, line)) return false;
    }
    size_t hex = source_oid_hexsz(p->alg);
    int n;
    while ((n = packet(p->input, line)) > 0) {
        if (status) {
            source_trim_ws_end(line);
            if (starts(line, "ng ")) {
                if (!p->opt[JSON]) fprintf(stderr, "%s\n", line + 3);
            } else if (starts(line, "ok ")) {
                update *u = lookup(p, line + 3);
                if (u) u->ok = true;
            } else return false;
            continue;
        }
        if (!strcmp(line, "version 1\n")) continue;
        source_oid oid;
        if ((size_t)n <= hex + 1 || line[hex] != ' ' || source_oid_from_hex(line, hex, p->alg, &oid)) return false;
        char *name = line + hex + 1, *caps = name + strlen(name);
        if (caps < line + n) {
            char *save;
            for (char *s = strtok_r(caps + 1, " \n", &save); s; s = strtok_r(NULL, " \n", &save)) {
                int k = source_word_index(s, "report-status\0side-band-64k\0delete-refs\0atomic\0");
                if (k >= 0) p->cap[k] = true;
                else if (starts(s, "object-format=")) {
                    if (strcmp(s + 14, source_hash_name(p->alg))) return false;
                    p->format = true;
                }
            }
        }
        source_trim_ws_end(name);
        if (!source_oid_is_zero(&oid) && !enqueue(&p->objects, &oid, false)) return false;
        update *u = lookup(p, name);
        if (u) u->old = oid;
    }
    return !n && p->cap[REPORT];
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
                         name && starts(name + 1, u->src + HEADS_LEN) &&
                         name[1 + strlen(u->src + HEADS_LEN)] == '"';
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
        ok = fprintf(out, "\n[branch \"%s\"]\n\tremote = %s\n\tmerge = \"%s\"\n", u->src + HEADS_LEN, p->remote, u->dst) > 0;
    if (in) fclose(in);
    if (ok && (fflush(out) || fsync(fileno(out)))) ok = false;
    if (out && fclose(out)) ok = false;
    return !source_refs_finish(&lock, ok) && ok;
}

static bool publish(push *p, const update *u) {
    if (!*u->tracking) return true;
    const char *dir = p->repo.common_dir;
    if (!source_oid_is_zero(&u->tip))
        return !source_refs_write_branch(dir, u->tracking, &u->tip, true) && (!p->opt[UPSTREAM] || rewrite(p, u, true));
    source_ref_lock lock = {0};
    if (source_refs_has_df_conflict(dir, u->tracking) || source_refs_stage(&lock, dir, u->tracking, NULL, 0)) return false;
    int rc = source_scan_packed_refs(dir, u->tracking, 0, (int)p->alg, NULL);
    bool ok = (rc == SOURCE_ERR_NOTFOUND || (!rc && rewrite(p, u, false))) &&
              (!unlink(lock.path) || errno == ENOENT);
    source_refs_finish(&lock, false);
    return ok;
}

static int execute(push *p, bool atomic) {
    if (!connect_remote(p) || !receive(p, false)) return source_error(p->opt[JSON], "Cannot read receive-pack advertisement", 1);
    if (p->http) {
        fclose(p->input);
        p->input = NULL;
    }
    if (atomic && !p->cap[TRANSACTION]) return SOURCE_ERR_FALLBACK;
    bool need_pack = false;
    source_buf *b = &p->request;
    for (update *u = p->refs; u < p->end; u++) {
        const char *error = check(p, u);
        if (error) {
            if (!p->http) (void)source_write_all(fileno(p->input), "0000", 4);
            return source_error(p->opt[JSON], error, 1);
        }
        if (source_oid_eq(&u->old, &u->tip)) {
            u->ok = true;
            continue;
        }
        if (source_oid_is_zero(&u->tip)) {
            if (!p->cap[DELETES]) return SOURCE_ERR_FALLBACK;
        } else need_pack = true;
        char old[65], tip[65];
        source_oid_to_hex(&u->old, old);
        source_oid_to_hex(&u->tip, tip);
        size_t pos = b->len;
        if (source_buf_appendf(b, "0000%s %s %s", old, tip, u->dst) ||
            (!pos && source_buf_appendf(b, "%creport-status%s%s%s%s", 0,
                p->cap[SIDEBAND] ? " side-band-64k" : "", atomic ? " atomic" : "",
                p->format ? " object-format=" : "", p->format ? source_hash_name(p->alg) : "")) ||
            source_buf_append_ch(b, '\n')) return 1;
        char hdr[5];
        snprintf(hdr, sizeof hdr, "%04x", (unsigned)(b->len - pos) & 65535u);
        memcpy(b->data + pos, hdr, 4);
    }
    graph *g = &p->objects;
    if (need_pack && !walk(p, g, 0, true, NULL)) return SOURCE_ERR_FALLBACK;
    uint32_t first = g->count;
    for (update *u = p->refs; u < p->end; u++) {
        if (!u->ok && !source_oid_is_zero(&u->tip) && !enqueue(g, &u->tip, false)) return 1;
    }
    if (!walk(p, g, first, false, NULL)) return source_error(p->opt[JSON], "Cannot read local objects", 1);
    if (!b->len || p->opt[DRY]) {
        if (!p->http && source_write_all(fileno(p->input), "0000", 4)) return 1;
    } else if (source_buf_append_str(b, "0000") || (need_pack && !pack(p, first)) ||
               !send_buffer(p) || (p->http && !exchange(p, true)) || !receive(p, true)) {
        return source_error(p->opt[JSON], "Receive-pack failed", 1);
    }
    bool rejected = false, failed = false;
    for (update *u = p->refs; u < p->end; u++) {
        if (!p->opt[DRY] && !u->ok) rejected = true;
        else if (!p->opt[DRY] && !publish(p, u)) failed = true;
        else if (!p->opt[JSON] && !p->opt[QUIET]) fprintf(stderr, "%s%s\n", p->opt[DRY] ? "Dry run: " : "", u->dst);
    }
    if (failed) return source_error(p->opt[JSON], "Remote accepted push, but local tracking update failed", 1);
    if (rejected) return source_error(p->opt[JSON], "Remote rejected push", 1);
    if (p->opt[JSON]) printf("{\"ok\":true,\"dryRun\":%s,\"objects\":%u}\n", p->opt[DRY] ? "true" : "false", g->count - first);
    return 0;
}

static int command(push *p, int argc, char **argv) {
    p->refs = calloc((size_t)argc + 1, sizeof *p->refs);
    if (!p->refs) return 1;
    update *next = p->refs;
    for (int i = 1; i < argc; i++) {
        char *arg = argv[i];
        int k = source_word_index(arg, "--quiet\0--force\0--dry-run\0--set-upstream\0--delete\0--json\0--atomic\0-q\0-f\0-n\0-u\0");
        if (k >= 0) p->opt[k % OPTIONS] = true;
        else if (*arg != '-') {
            if (!p->remote) p->remote = arg;
            else next++->spec = arg;
        } else {
            if (p->lease || !starts(arg, "--force-with-lease")) return SOURCE_ERR_FALLBACK;
            arg += sizeof "--force-with-lease" - 1;
            if (*arg && (*arg++ != '=' || *arg == ':')) return SOURCE_ERR_FALLBACK;
            p->lease = arg;
        }
    }
    if (!p->remote) p->remote = "origin";
    if (next == p->refs) {
        if (p->opt[REMOVE]) return SOURCE_ERR_FALLBACK;
        next++->spec = "HEAD";
    }
    if (!setup(p)) return SOURCE_ERR_FALLBACK;
    for (p->end = p->refs; p->end < next; p->end++)
        if (!refspec(p, p->end) || lookup(p, p->end->dst)) return SOURCE_ERR_FALLBACK;
    if (source_odb_prepare(&p->odb, p->repo.common_dir, p->alg)) return SOURCE_ERR_FALLBACK;
    void (*prev)(int) = signal(SIGPIPE, SIG_IGN);
    int rc = execute(p, p->opt[ATOMIC]);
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
    if (p->pid > 0) while (waitpid(p->pid, NULL, 0) < 0 && errno == EINTR) {}
    source_net_close(p->http);
    source_buf_free(&p->request);
    source_buf_free(&p->response);
    free(p->objects.items);
    free(p->refs);
    free(p);
    return rc;
}
