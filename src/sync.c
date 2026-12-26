#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "config.h"
#include "sync.h"
#include "fetch_refs.h"
#include "net.h"
#include "pack_index.h"
#include "util.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

enum { ERROR, UNCHANGED, FETCHED, DELEGATE };
typedef struct {
    uint64_t finished;
    int32_t status, outcome;
    char oid[65];
    uint8_t reserved[7];
} Result;
static source_repo repo;
static source_hash_alg alg;
static source_net_url endpoint;
static source_net_conn *conn;
static source_odb odb;
static source_fetch_ref_update *updates;
static size_t count, capacity;
static char *remote, *url, *branch, *tag, *mapping, *merge_ref, *head, *result_path;
static char **fetch_args;
static bool no_write, no_tags, json, quiet, log_refs;
static int lock_fd, head_fd, peer;
static uint64_t start;
static source_arena arena;
static source_buf request, result;

static uint64_t now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + (uint64_t)t.tv_nsec;
}
static char *str(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static char *str(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    char *s = n < 0 ? NULL : source_arena_alloc(&arena, (size_t)n + 1, 1);
    if (!s)
        exit(1);
    va_start(ap, fmt);
    vsnprintf(s, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return s;
}
static bool eq(const char *a, const char *b) { return a && b && !strcmp(a, b); }
static void digest(char *out, const char *s) {
    if (source_sha256_hex(s, strlen(s), out))
        exit(1);
}
static char *runtime_dir(void) {
    const char *base = source_getenv_nonempty("XDG_RUNTIME_DIR");
    if (!base)
        base = getenv("TMPDIR");
    if (!base || *base != '/' ||
        strlen(base) + 76 >= sizeof(((struct sockaddr_un *)0)->sun_path))
        base = "/tmp";
    char *dir = str("%s/source-%u", base, (unsigned)getuid());
    return source_private_dir(dir, getuid()) ? dir : NULL;
}
static bool lock_head(void) {
    if (no_write)
        return true;
    head_fd = open(repo.git_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    return head_fd >= 0 && !flock(head_fd, LOCK_EX);
}
static int delegate(void) {
    if (head && !lock_head())
        return 1;
    signal(SIGPIPE, SIG_DFL);
    if (!json && head_fd < 0) {
        execvp("git", fetch_args);
        return 1;
    }
    source_buf output = {0};
    const char *const *args = (const char *const *)(fetch_args + 1);
    int rc = json ? source_run_git_capture(NULL, args, false, &output)
                  : source_run_git(NULL, args, NULL, NULL, NULL, 0);
    source_buf_free(&output);
    if (rc < 0)
        rc = 1;
    if (json)
        printf("{\"outcome\":\"delegated\",\"exit_code\":%d}\n", rc);
    return rc;
}
static void hash_text(source_hash_ctx *ctx, const char *s) {
    source_hash_update(ctx, s, strlen(s) + 1);
}
static bool hash_end(source_hash_ctx *ctx, char *out) {
    source_oid oid;
    if (source_hash_final(ctx, &oid))
        return false;
    source_oid_to_hex(&oid, out);
    return true;
}
extern char **environ;
static bool shell_entry(const char *entry) {
    return !strncmp(entry, "PWD=", 4) || !strncmp(entry, "OLDPWD=", 7) || !strncmp(entry, "_=", 2);
}

static char *branch_remote, *spec;
static bool custom_ssh;

static bool config_file(const char *path, const char *current, source_hash_ctx *key) {
    uint8_t *raw;
    size_t len;
    int rc = source_read_entire_file(path, &raw, &len);
    if (rc) return rc == SOURCE_ERR_NOTFOUND;
    hash_text(key, (char *)raw);
    char *data = source_arena_strndup(&arena, (char *)raw, len);
    free(raw);
    if (!data || strlen(data) != len) return false;
    char *save, *section = "", *subsection = NULL;
    for (char *p = strtok_r(data, "\n", &save); p; p = strtok_r(NULL, "\n", &save)) {
        p += strspn(p, " \t");
        source_trim_ws_end(p);
        if (!*p || *p == '#' || *p == ';') continue;
        if (p[strlen(p) - 1] == '\\') return false;
        if (*p == '[') {
            section = ++p;
            p += strcspn(p, " \t]");
            if (!*p || strchr(section, ']') == NULL || memchr(section, '.', (size_t)(p - section))) return false;
            subsection = strchr(p, '"');
            if (subsection) {
                char *end = strchr(++subsection, '"');
                if (!end) return false;
                *end = 0;
            }
            *p = 0;
            if (source_word_index_ci(section, "include\0includeif\0url\0http\0protocol\0submodule\0") >= 0)
                return false;
            continue;
        }
        char *value = strchr(p, '=');
        if (value) {
            *value++ = 0;
            source_trim_ws_end(p);
            value += strspn(value, " \t");
        } else value = "true";
        if (source_str_eq_ci(section, "remote") && eq(subsection, remote)) {
            if (strpbrk(value, "\\\"#;")) return false;
            if (source_str_eq_ci(p, "url")) {
                if (url) return false;
                url = value;
            } else if (source_str_eq_ci(p, "fetch")) {
                if (spec) return false;
                spec = value + (*value == '+');
            } else if (source_str_eq_ci(p, "tagopt") && eq(value, "--no-tags")) no_tags = true;
            else if (!source_str_eq_ci(p, "pushurl")) return false;
        } else if (source_str_eq_ci(section, "branch") && eq(subsection, current)) {
            if (source_str_eq_ci(p, "remote")) branch_remote = value;
            if (source_str_eq_ci(p, "merge")) merge_ref = value;
        } else if (source_str_eq_ci(section, "extensions")) {
            if (source_str_eq_ci(p, "objectformat") && eq(value, "sha256")) alg = SOURCE_HASH_SHA256;
            else if (!source_str_eq_ci(p, "refstorage") || !eq(value, "files")) return false;
        } else if (source_str_eq_ci(section, "fetch") && source_parse_git_bool(value, false)) return false;
        else if (source_str_eq_ci(section, "core")) {
            if (source_str_eq_ci(p, "sshcommand")) custom_ssh = true;
            if (source_str_eq_ci(p, "logallrefupdates")) log_refs = source_parse_git_bool(value, false) != 0;
        }
    }
    return true;
}

static bool configure(char *key) {
    if (source_env_any("GIT_CONFIG\0GIT_CONFIG_PARAMETERS\0GIT_CONFIG_COUNT\0GIT_OBJECT_DIRECTORY\0"
                       "GIT_ALLOW_PROTOCOL\0GIT_PROTOCOL_FROM_USER\0GIT_SHALLOW_FILE\0") ||
        source_joined_stat(repo.common_dir, "shallow", NULL, false) ||
        source_joined_stat(repo.common_dir, "modules", NULL, false) ||
        source_joined_stat(repo.common_dir, "reftable", NULL, false)) return false;
    source_hash_ctx ctx;
    source_hash_init(&ctx, SOURCE_HASH_SHA256, false);
    for (char **e = environ; *e; e++) if (!shell_entry(*e)) hash_text(&ctx, *e);
    hash_text(&ctx, repo.common_dir);
    hash_text(&ctx, remote);
    alg = SOURCE_HASH_SHA1;
    char buf[SOURCE_PATH_MAX], current[512] = {0};
    source_read_head_symref(repo.git_dir, current, sizeof(current), NULL, 0);
    const char *system = getenv("GIT_CONFIG_SYSTEM"), *global = getenv("GIT_CONFIG_GLOBAL"), *home = getenv("HOME");
    if (!getenv("GIT_CONFIG_NOSYSTEM") &&
        !config_file(system ? system : "/etc/gitconfig", current, &ctx)) return false;
    if (global) {
        if (!config_file(global, current, &ctx)) return false;
    } else if ((source_xdg_git_path("config", buf, sizeof(buf)) && !config_file(buf, current, &ctx)) ||
               (home && !config_file(str("%s/.gitconfig", home), current, &ctx))) return false;
    if (!config_file(str("%s/config", repo.common_dir), current, &ctx)) return false;
    if (!eq(branch_remote, remote)) merge_ref = NULL;
    if (url) {
        if (!spec || strncmp(spec, "refs/heads/", 11)) return false;
        char *colon = strchr(spec, ':');
        if (!colon) return false;
        *colon = 0;
        mapping = str("refs/remotes/%s/", remote);
        if (!eq(colon + 1, str("%s%s", mapping, spec + 11)) ||
            (!eq(spec + 11, "*") && !source_refs_is_valid_branch_name(spec + 11))) return false;
        if (eq(spec + 11, "*")) spec = NULL;
    } else {
        if (!branch || !strpbrk(remote, "/:")) return false;
        url = remote;
    }
    if (source_net_parse_url(url, &endpoint)) return false;
    if (endpoint.scheme == SOURCE_NET_SSH && (custom_ssh || source_env_any("GIT_SSH\0GIT_SSH_COMMAND\0GIT_SSH_VARIANT\0")))
        return false;
    return hash_end(&ctx, key);
}

enum { TIMEOUT = 60000 };

static bool receive(int fd, void *data, size_t size) {
    char *p = data;
    while (size) {
        struct pollfd f = {fd, POLLIN, 0};
        if (poll(&f, 1, TIMEOUT + 5000) <= 0) return false;
        ssize_t n = read(fd, p, size);
        if (n <= 0) return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

static int frame(void *ctx, const uint8_t *data, size_t len) {
    int fd = *(int *)ctx;
    return source_write_all(fd, &len, sizeof(len)) || (len && source_write_all(fd, data, len));
}

static int save_advert(void *ctx, const uint8_t *data, size_t size) {
    source_buf *b = ctx;
    return b->len + size > 32768 || source_buf_append(b, data, size);
}

static bool exchange(int fd, source_buf *advert) {
    if (!conn) {
        if (source_net_connect(&conn, &endpoint, NULL, TIMEOUT)) return false;
        source_buf_reset(advert);
        if (source_net_http(conn, NULL, save_advert, advert, TIMEOUT)) return false;
    }
    if (!advert->len || frame(&fd, (uint8_t *)advert->data, advert->len) || frame(&fd, NULL, 0)) return false;
    size_t n;
    while (receive(fd, &n, sizeof(n))) {
        source_buf_reset(&request);
        if (n > 67108864 || source_buf_reserve(&request, n) || !receive(fd, request.data, n)) return false;
        request.len = n;
        if (source_net_http(conn, &request, frame, &fd, TIMEOUT) || frame(&fd, NULL, 0)) return false;
    }
    return true;
}

static void serve(int listener, const char *dir, const char *path,
                  const struct stat *bound, source_wait *wait_ready) {
    int guard = open(dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (guard < 0)
        _exit(1);
    source_buf advert = {0};
    for (;;) {
        if (!wait_ready(listener, path, bound, NULL, 120000, -1)) {
            if (flock(guard, LOCK_EX))
                break;
            if (!wait_ready(listener, path, bound, NULL, 0, -1)) {
                struct stat st;
                if (!lstat(path, &st) && st.st_dev == bound->st_dev && st.st_ino == bound->st_ino)
                    unlink(path);
                break;
            }
            flock(guard, LOCK_UN);
        }
        int fd = accept(listener, NULL, NULL);
        if (fd < 0)
            break;
        if (source_peer_ok(fd) && !exchange(fd, &advert)) {
            source_net_close(conn);
            conn = NULL;
        }
        close(fd);
    }
    close(guard);
    source_net_close(conn);
}

static bool connect_remote(const char *key) {
    char *dir = runtime_dir();
    if (!dir) return false;
    if (endpoint.scheme > SOURCE_NET_HTTPS)
        return !source_net_connect(&conn, &endpoint, str("%s/ssh-%.32s", dir, key), TIMEOUT);
    peer = source_service_connect(dir, str("fetch-%.24s", key), serve);
    return peer >= 0;
}

static size_t pos, end;
static uint8_t input[32768];

static bool take(void *dst, size_t n) {
    while (n) {
        if (pos == end) {
            pos = 0;
            if (conn) {
                ssize_t got = source_net_stream_read(conn, input, sizeof(input), TIMEOUT);
                if (got <= 0) return false;
                end = (size_t)got;
            } else if (!receive(peer, &end, sizeof(end)) || !end || end > sizeof(input) || !receive(peer, input, end))
                return false;
        }
        size_t part = end - pos < n ? end - pos : n;
        memcpy(dst, input + pos, part);
        pos += part;
        n -= part;
        dst = (char *)dst + part;
    }
    return true;
}

static bool response_end(void) {
    size_t n;
    return conn || (pos == end && receive(peer, &n, sizeof(n)) && !n);
}

static char line[65521];
static int packet(bool binary) {
    char h[5] = {0};
    if (!take(h, 4) || strspn(h, "0123456789abcdefABCDEF") != 4) return -1;
    int n = (int)strtol(h, NULL, 16);
    if (n <= 2) return n;
    if (n <= 4 || n > 65520 || !take(line, (size_t)n - 4)) return -1;
    if (!binary) {
        int len = n - 4;
        if (line[len - 1] == '\n') len--;
        line[len] = 0;
        if (strcspn(line, "\r\n") != (size_t)len) return -1;
    }
    return n;
}

static bool format_advertised;
static int capabilities(void) {
    int n = packet(true);
    if (n == 30 && !memcmp(line, "# service=git-upload-pack\n", 26) && !packet(false)) n = packet(true);
    if (n < 0) return ERROR;
    if (n != 14 || memcmp(line, "version 2\n", 10)) return DELEGATE;
    bool refs = false, fetch = false, match = alg == SOURCE_HASH_SHA1;
    while ((n = packet(false)) > 4) {
        char *value = strchr(line, '=');
        if (value) *value++ = 0;
        if (eq(line, "ls-refs")) refs = true;
        if (eq(line, "fetch")) fetch = true;
        if (eq(line, "object-format")) {
            format_advertised = true;
            match = eq(value, source_hash_name(alg));
        }
    }
    if (n || !response_end()) return ERROR;
    return refs && fetch && match ? UNCHANGED : DELEGATE;
}

static void emit(const char *prefix, const char *value) {
    size_t n = strlen(prefix) + strlen(value) + 5;
    if (n > 65520 || source_buf_appendf(&request, "%04x%s%s\n", (unsigned)n, prefix, value)) exit(1);
}

static void command(const char *name) {
    source_buf_reset(&request);
    emit("command=", name);
    if (format_advertised) emit("object-format=", source_hash_name(alg));
    if (source_buf_append_str(&request, "0001")) exit(1);
}

static bool send_command(void) {
    if (source_buf_append_str(&request, "0000")) return false;
    if (conn) return !source_net_stream_write(conn, request.data, request.len, TIMEOUT);
    return !frame(&peer, (uint8_t *)request.data, request.len);
}

static bool listed(char *ref, const source_oid *oid) {
    bool is_tag = eq(ref, tag);
    if (!is_tag && (strncmp(ref, "refs/heads/", 11) || (branch && !eq(ref, branch)) ||
                    (!branch && spec && !eq(ref, spec)))) return true;
    if (count && updates[0].is_tag) return !is_tag;
    if (is_tag) count = 0;
    if (strlen(ref) >= sizeof(updates->remote_ref) || !source_refs_is_valid_branch_name(ref) ||
        !source_vec_grow((void **)&updates, &capacity, count + 1, sizeof(*updates), 8)) return false;
    source_fetch_ref_update *u = &updates[count++];
    *u = (source_fetch_ref_update){.new_oid = *oid, .is_tag = is_tag,
                                   .not_for_merge = !branch && !eq(ref, merge_ref)};
    strcpy(u->remote_ref, ref);
    if (!is_tag && mapping && (!spec || eq(ref, spec))) {
        if (strlen(mapping) + strlen(ref + 11) >= sizeof(u->local_ref)) return false;
        strcpy(u->local_ref, mapping);
        strcat(u->local_ref, ref + 11);
        if (source_read_symref_joined(repo.common_dir, u->local_ref, NULL, 0)) return false;
        u->has_old = !source_refs_resolve_ref(repo.git_dir, repo.common_dir, alg, u->local_ref, &u->old_oid);
    }
    if (!u->not_for_merge && count > 1) {
        source_fetch_ref_update first = updates[0];
        updates[0] = *u;
        *u = first;
    }
    return true;
}

static bool list_refs(void) {
    command("ls-refs");
    emit("symrefs", "");
    emit("peel", "");
    emit("ref-prefix ", branch ? branch : spec ? spec : "refs/heads/");
    if (tag) emit("ref-prefix ", tag);
    if (!send_command()) return false;
    int n;
    while ((n = packet(false)) > 4) {
        char *ref = strchr(line, ' ');
        if (!ref) return false;
        *ref++ = 0;
        ref[strcspn(ref, " ")] = 0;
        source_oid oid;
        if (source_oid_from_hex(line, strlen(line), alg, &oid) || source_oid_is_zero(&oid) || !listed(ref, &oid))
            return false;
    }
    return !n && response_end() && (count || !branch);
}

static void emit_oid(const char *prefix, const source_oid *oid) {
    char hex[65];
    source_oid_to_hex(oid, hex);
    emit(prefix, hex);
}

static bool receive_pack(void) {
    source_oid haves[64];
    size_t tips;
    if (source_fetch_collect_haves(&repo, &odb, alg, updates->local_ref, haves, 64, &tips)) return false;
    for (size_t i = 0; i < tips; i++) emit_oid("have ", haves + i);
    emit("done", "");
    if (!send_command()) return false;
    int n = packet(false);
    if (n > 4 && eq(line, "acknowledgments")) {
        while ((n = packet(false)) > 4) {}
        if (n == 1) n = packet(false);
    }
    source_pack_writer *writer;
    if (n <= 4 || !eq(line, "packfile") || source_pack_writer_begin(&writer, odb.objects_dir, alg)) return false;
    while ((n = packet(true)) > 4) {
        size_t len = (size_t)n - 5;
        if (line[0] == 1) {
            if (source_pack_writer_feed(writer, (uint8_t *)line + 1, len)) break;
        } else {
            if (!quiet && !json) fwrite(line + 1, 1, len, stderr);
            if (line[0] != 2) break;
        }
    }
    if (n || !response_end()) {
        source_pack_writer_abort(writer);
        return false;
    }
    if (source_pack_writer_finish(writer, &odb, NULL, NULL)) return false;
    source_odb_close(&odb);
    return !source_odb_open(&odb, repo.common_dir, alg);
}

static int update(Result *r, const char *key) {
    if (!no_write) {
        if (!lock_head() || source_write_file_atomic(head, "", 0, 0666)) return 1;
        close(head_fd);
        head_fd = -1;
    }
    if (!connect_remote(key)) return 1;
    r->outcome = capabilities();
    if (r->outcome == DELEGATE) return 0;
    if (r->outcome == ERROR || !list_refs()) return 1;
    command("fetch");
    emit("ofs-delta", "");
    emit("thin-pack", "");
    if (quiet || json) emit("no-progress", "");
    bool need_pack = false;
    for (size_t i = 0; i < count; i++) {
        source_fetch_ref_update *u = updates + i;
        source_obj_type type;
        if (source_odb_read_header(&odb, &u->new_oid, &type)) {
            emit_oid("want ", &u->new_oid);
            need_pack = true;
        }
        if (need_pack || !u->has_old || !source_oid_eq(&u->new_oid, &u->old_oid)) r->outcome = FETCHED;
    }
    if (need_pack && !receive_pack()) return 1;
    if (r->outcome == FETCHED && source_fetch_verify_connectivity(&odb, updates, count)) return 1;
    if (count) source_oid_to_hex(&updates->new_oid, r->oid);
    return !lock_head() || source_fetch_publish_refs(&repo, alg, remote, url, updates, count, no_write, log_refs, &result) != 0;
}
static Result previous(void) {
    Result r = {0};
    int fd = open(result_path, O_RDONLY | O_NOFOLLOW);
    if (fd >= 0) {
        if (read(fd, &r, sizeof(r)) != (ssize_t)sizeof(r) || r.oid[64] || r.outcome < ERROR ||
            r.outcome > DELEGATE)
            r = (Result){0};
        close(fd);
    }
    return r;
}
static int finish(Result r, bool shared) {
    if (r.outcome == DELEGATE)
        return delegate();
    int rc = r.status;
    if (!rc && shared && !no_write) {
        uint8_t *raw;
        size_t len;
        if (source_read_entire_file(result_path, &raw, &len) || len < sizeof(r) || memcmp(raw, &r, sizeof(r)) ||
            !lock_head() || source_write_file_atomic(head, raw + sizeof(r), len - sizeof(r), 0666)) rc = 1;
        free(raw);
    }
    if (lock_fd >= 0)
        close(lock_fd);
    if (rc && !json)
        fputs("src fetch failed\n", stderr);
    if (json)
        printf("{\"outcome\":\"%s\",\"shared\":%s,\"exit_status\":%d,\"elapsed_ns\":%llu,\"oid\":\"%s\"}\n",
               rc                       ? "error"
               : r.outcome == UNCHANGED ? "unchanged"
                                        : "fetched",
               shared ? "true" : "false", rc, (unsigned long long)(now() - start), rc ? "" : r.oid);
    return rc;
}
static int coordinate(const char *common) {
    char key[65], id[65];
    if (!configure(key)) return delegate();
    int rc = source_odb_open(&odb, common, alg);
    if (rc == SOURCE_ERR_UNSUPPORTED || odb.has_promisor_pack) return delegate();
    if (rc) return finish((Result){.status = 1}, false);
    digest(id, str("%s:%d:%d:%d:%s:%s", key, tag != NULL, no_tags, no_write, branch ? branch : "",
                   !branch && merge_ref ? merge_ref : ""));
    char *dir = str("%s/source/fetch", common);
    if (source_mkdir_p(dir, 0700))
        return finish((Result){.status = 1}, false);
    result_path = str("%s/%s.result", dir, id);
    lock_fd = open(str("%s/%s.lock", dir, id), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (lock_fd < 0)
        return finish((Result){.status = 1}, false);
    if (flock(lock_fd, LOCK_EX)) return finish((Result){.status = 1}, false);
    Result current = previous();
    if (current.finished >= start && current.finished <= now())
        return finish(current, true);
    Result r = {0};
    if (source_buf_append(&result, &r, sizeof(r))) return finish((Result){.status = 1}, false);
    r.status = update(&r, key);
    r.finished = now();
    memcpy(result.data, &r, sizeof(r));
    if (source_write_file_atomic(result_path, result.data, result.len, 0600))
        return finish((Result){.status = 1}, false);
    return finish(r, false);
}
static int run(int argc, char **argv) {
    start = now();
    if (eq(argv[1], "switch"))
        return source_cmd_switch(argc - 1, argv + 1);
    if (!eq(argv[1], "fetch"))
        return 129;
    fetch_args = argv;
    fetch_args[0] = "git";
    int out = 2, args_count = 0;
    char *ref = NULL;
    bool unsupported = false, options_done = false;
    for (int i = 2; i < argc; i++) {
        char *a = argv[i];
        if (!options_done && eq(a, "--json")) {
            json = true;
            continue;
        }
        if (!options_done && !strncmp(a, "--json=", 7))
            return 129;
        fetch_args[out++] = a;
        if (*a == '-' && !options_done) {
            if (eq(a, "--no-write-fetch-head"))
                no_write = true;
            else if (eq(a, "--no-tags"))
                no_tags = true;
            else if (eq(a, "-q") || eq(a, "--quiet"))
                quiet = true;
            else
                unsupported = true;
            if (eq(a, "--"))
                options_done = true;
        } else if (args_count++ == 0)
            remote = a;
        else
            ref = a;
    }
    fetch_args[out] = NULL;
    if (source_repo_env() || source_repo_discover(NULL, &repo))
        return delegate();
    head = str("%s/FETCH_HEAD", repo.git_dir);
    if (!remote) remote = "origin";
    if (unsupported || args_count > 2 || strpbrk(remote, " \t\r\n") ||
        (!strpbrk(remote, "/:") && !source_refs_is_valid_branch_name(remote))) return delegate();
    if (ref) {
        if (!strncmp(ref, "refs/heads/", 11)) ref += 11;
        else {
            if (!strncmp(ref, "refs/", 5) || eq(ref, "tag") || eq(ref, "HEAD") ||
                !source_oid_from_hex(ref, strlen(ref), SOURCE_HASH_SHA1, NULL) ||
                !source_oid_from_hex(ref, strlen(ref), SOURCE_HASH_SHA256, NULL)) return delegate();
            tag = str("refs/tags/%s", ref);
        }
        if (*ref == '+' || strlen(ref) > 500 || !source_refs_is_valid_branch_name(ref)) return delegate();
        branch = str("refs/heads/%s", ref);
    }
    signal(SIGPIPE, SIG_IGN);
    return coordinate(repo.common_dir);
}

int source_fetch_main(int argc, char **argv) {
    lock_fd = head_fd = peer = -1;
    arena.default_block_size = 4096;
    int status = run(argc, argv);
    if (head_fd >= 0) close(head_fd);
    if (peer >= 0) close(peer);
    source_net_close(conn);
    if (odb.objects_dir[0]) source_odb_close(&odb);
    source_buf_free(&request);
    source_buf_free(&result);
    free(updates);
    source_arena_free(&arena);
    return status;
}
