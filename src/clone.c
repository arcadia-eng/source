#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "clone.h"
#include "cow.h"
#include "fetch_refs.h"
#include "net.h"
#include "pack_index.h"

#include <stdio.h>
#include <string.h>

#define TIMEOUT 120000
#define HEADS "refs/heads/"
#define ORIGIN "refs/remotes/origin/"

struct clone {
    source_net_conn *conn;
    source_pack_writer *pack;
    source_buf request, input, lines;
    source_fetch_ref_update *refs;
    size_t count, pending;
    source_hash_alg alg;
    const char *branch, *head;
    source_fetch_ref_update *tip;
    bool http, flush, sideband, quiet, json, single, bare, skip;
};

static int receive(void *ctx, const uint8_t *data, size_t len) {
    struct clone *c = ctx;
    source_buf *b = &c->input;
    if (source_buf_append(b, data, len)) return -1;
    size_t pos = c->pending;
    while (b->len - pos >= 4) {
        char *p = b->data + pos;
        unsigned n = 0;
        for (int i = 0; i < 4; i++) {
            unsigned digit = (unsigned char)p[i] - (unsigned)'0';
            if (digit > 9) {
                digit = ((unsigned char)p[i] | 32u) - 'a';
                if (digit > 5) return -1;
                digit += 10;
            }
            n = n * 16 + digit;
        }
        if (n > 65520 || c->flush) return -1;
        if (!n) {
            c->flush = true;
            pos += 4;
            continue;
        }
        if (n < 5) return -1;
        if (n > b->len - pos) break;
        pos += n;
        p += 4;
        n -= 4;
        if (c->sideband) {
            if (*p == 1) {
                memmove(b->data + c->pending, p + 1, n - 1);
                c->pending += n - 1;
            } else if (*p != 2) return -1;
            else if (!c->quiet) fwrite(p + 1, 1, n - 1, stderr);
        } else {
            if (p[n - 1] == '\n') n--;
            if (c->pack) {
                if (n != 8 || memcmp(p, "packfile", 8)) return -1;
                c->sideband = true;
            } else if (memchr(p, 0, n) || memchr(p, '\n', n) ||
                       source_buf_append(&c->lines, p, n) || source_buf_append_ch(&c->lines, '\n')) return -1;
        }
    }
    if (c->pending && (c->pending >= 65536 || c->flush)) {
        if (source_pack_writer_feed(c->pack, (uint8_t *)b->data, c->pending)) return -1;
        c->pending = 0;
    }
    if (pos != c->pending) {
        memmove(b->data + c->pending, b->data + pos, b->len - pos + 1);
        b->len -= pos - c->pending;
    }
    return 0;
}

static int exchange(struct clone *c) {
    source_buf *q = &c->request;
    c->flush = false;
    int status = 0;
    if (c->http) {
        if (!q->len) {
            if (source_net_http_get(c->conn, "info/refs?service=git-upload-pack", "version=2", &status, q, TIMEOUT) || status != 200)
                return -1;
            size_t off = q->len >= 34 && !memcmp(q->data, "001e# service=git-upload-pack\n0000", 34) ? 34 : 0;
            if (receive(c, (uint8_t *)q->data + off, q->len - off)) return -1;
        } else if (source_net_http_post_stream(c->conn, "git-upload-pack", "application/x-git-upload-pack-request",
                                               "version=2", (uint8_t *)q->data, q->len, &status, receive, c, TIMEOUT) || status != 200)
            return -1;
    } else {
        if (source_net_stream_write(c->conn, q->data, q->len, TIMEOUT)) return -1;
        while (!c->flush) {
            uint8_t block[32768];
            ssize_t n = source_net_stream_read(c->conn, block, sizeof block, TIMEOUT);
            if (n <= 0 || receive(c, block, (size_t)n)) return -1;
        }
    }
    source_buf_reset(q);
    return !c->flush || c->input.len;
}

static int compare_refs(const void *a, const void *b) {
    const source_fetch_ref_update *x = a, *y = b;
    return strcmp(x->remote_ref, y->remote_ref);
}

static int discover(struct clone *c) {
    if (exchange(c)) return SOURCE_ERR_FALLBACK;
    char *caps = c->lines.data;
    if (!caps || strncmp(caps, "version 2\n", 10) || !strstr(caps, "\nls-refs") || !strstr(caps, "\nfetch"))
        return SOURCE_ERR_FALLBACK;
    bool sha256 = strstr(caps, "\nobject-format=sha256\n") != NULL;
    if (!sha256 && !strstr(caps, "\nobject-format=sha1\n")) return SOURCE_ERR_FALLBACK;
    c->alg = sha256 ? SOURCE_HASH_SHA256 : SOURCE_HASH_SHA1;
    const char *format = sha256 ? "0019object-format=sha256\n" : "0017object-format=sha1\n";
    if (source_buf_appendf(&c->request, "0014command=ls-refs\n%s0001000csymrefs\n0009peel\n%s"
                           "001bref-prefix refs/heads/\n0014ref-prefix HEAD\n001aref-prefix refs/tags/\n0000", format,
                           strstr(caps, "ls-refs=unborn") ? "000bunborn\n" : "")) return -1;
    source_buf_reset(&c->lines);
    if (exchange(c) || source_buf_appendf(&c->request, "0012command=fetch\n%s0001000eofs-delta\n%s%s",
                                          format, c->single ? "0010include-tag\n" : "", c->quiet ? "0010no-progress\n" : "")) return -1;
    c->refs = calloc(1 + c->lines.len / 50, sizeof *c->refs);
    if (!c->refs) return -1;
    char *lines = c->lines.data;
    while (lines && *lines) {
        char *line = strsep(&lines, "\n");
        char *hex = strsep(&line, " ");
        char *name = strsep(&line, " ");
        if (!name) return -1;
        if (!strcmp(name, "HEAD")) {
            const char *prefix = "symref-target:" HEADS;
            if (line && !strncmp(line, prefix, strlen(prefix))) c->head = strsep(&line, " ") + strlen(prefix);
            continue;
        }
        bool branch = !strncmp(name, HEADS, 11);
        if (!branch && strncmp(name, "refs/tags/", 10)) continue;
        if (!source_refs_is_valid_branch_name(name) || strlen(name) >= sizeof c->refs->remote_ref) return -1;
        source_fetch_ref_update *u = &c->refs[c->count++];
        u->is_tag = !branch;
        if (source_oid_from_hex(hex, strlen(hex), c->alg, &u->new_oid)) return -1;
        strcpy(u->remote_ref, name);
    }
    qsort(c->refs, c->count, sizeof *c->refs, compare_refs);
    if (!c->branch) c->branch = c->head;
    if (!source_refs_is_valid_branch_name(c->branch) || strchr(c->branch, '"')) return SOURCE_ERR_FALLBACK;
    for (size_t i = 0; i < c->count; i++) {
        source_fetch_ref_update *u = &c->refs[i];
        if (i && !compare_refs(u, u - 1)) return -1;
        char *name = u->remote_ref + (u->is_tag ? 10 : 11);
        for (char *p = strchr(name, '/'); p; p = strchr(p + 1, '/')) {
            *p = 0;
            if (bsearch(u, c->refs, i, sizeof *u, compare_refs)) return -1;
            *p = '/';
        }
        bool selected = !u->is_tag && !strcmp(name, c->branch);
        if (selected) c->tip = u;
        else if (c->single) continue;
        char hex[SOURCE_OID_MAX_HEXSZ + 1];
        source_oid_to_hex(&u->new_oid, hex);
        if (source_buf_appendf(&c->request, "%04xwant %s\n", 10u + 2u * u->new_oid.len, hex)) return -1;
    }
    if (c->count && !c->tip) return -1;
    return source_buf_append_str(&c->request, "0009done\n0000");
}

static int checkout(source_odb *odb, const source_oid *tip, const char *root, const char *dir) {
    source_oid tree;
    if (source_refs_commit_tree(odb, tip, &tree, NULL, NULL)) return -1;
    source_diff diff = {0};
    int rc = source_tree_diff(odb, NULL, &tree, &(source_index){0}, &diff);
    char path[SOURCE_PATH_MAX];
    source_index_entry *entries = calloc(diff.count + 1, sizeof *entries);
    source_plan plan = {.count = diff.count, .entries = calloc(diff.count + 1, sizeof *plan.entries)};
    if (rc || !plan.entries || !entries) {
        rc = -1;
        goto done;
    }
    for (size_t i = 0; i < diff.count; i++) {
        const source_index_entry *e = &diff.items[i].after;
        const char *slash = strrchr(e->path, '/');
        source_target_entry *t = &plan.entries[i];
        t->path = e->path;
        t->path_len = e->path_len;
        t->dir_len = slash ? (uint32_t)(slash - e->path) : 0;
        t->mode = e->mode;
        t->oid = e->oid;
        t->action = e->mode == 0160000 ? SOURCE_ACT_GITLINK : S_ISLNK(e->mode) ? SOURCE_ACT_SYMLINK : SOURCE_ACT_MATERIALIZE;
    }
    rc = source_cow_materialize(&(source_config){.symlinks = true}, &(source_add_opts){0}, odb,
                                NULL, 0, root, &plan, &(source_stats){0}, NULL);
    if (rc) goto done;
    for (size_t i = 0; i < diff.count; i++) {
        entries[i] = diff.items[i].after;
        if (plan.entries[i].has_stat) source_index_entry_set_stat(&entries[i], &plan.entries[i].out_stat);
    }
    rc = source_path_join(path, sizeof path, dir, "index") ||
         source_index_write(path, 2, odb->hash_alg, entries, diff.count, true);
done:
    free(plan.entries);
    free(entries);
    source_diff_free(&diff);
    return rc;
}

static int save(source_buf *b, const char *dir, const char *name) {
    source_ref_lock lock = {0};
    int rc = source_refs_stage(&lock, dir, name, b->data, b->len) || source_refs_finish(&lock, true);
    source_buf_reset(b);
    return rc;
}

static int setup(struct clone *c, source_odb *odb, const char *dir, const char *url) {
    bool sha256 = c->alg == SOURCE_HASH_SHA256;
    const char *pattern = c->single ? c->branch : "*";
    source_buf *b = &c->request;
    source_buf_reset(b);
    if (source_buf_appendf(b, "[core]\n\trepositoryformatversion = %d\n\tfilemode = true\n\tbare = %s\n%s"
                           "[remote \"origin\"]\n\turl = \"%s\"\n", sha256, c->bare ? "true" : "false",
                           sha256 ? "[extensions]\n\tobjectformat = sha256\n" : "", url)) return -1;
    if (!c->bare && source_buf_appendf(b, "\tfetch = \"+" HEADS "%s:" ORIGIN "%s\"\n[branch \"%s\"]\n"
                                       "\tremote = origin\n\tmerge = \"" HEADS "%s\"\n", pattern, pattern, c->branch, c->branch)) return -1;
    if (save(b, dir, "config") || source_buf_appendf(b, "ref: " HEADS "%s\n", c->branch) || save(b, dir, "HEAD")) return -1;
    bool symref = !c->bare && c->tip && c->head && (!c->single || !strcmp(c->head, c->branch));
    if (symref && (source_buf_appendf(b, "ref: " ORIGIN "%s\n", c->head) || save(b, dir, ORIGIN "HEAD"))) return -1;
    if (c->count && source_buf_append_str(b, "# pack-refs with: sorted \n")) return -1;
    for (size_t i = 0; i < c->count; i++) {
        source_fetch_ref_update *u = &c->refs[i];
        if (c->single && u != c->tip && (!u->is_tag || source_odb_read_header(odb, &u->new_oid, &(source_obj_type){0}))) continue;
        const char *ref = u->remote_ref;
        if (!c->bare && !u->is_tag) {
            if (symref && (!strcmp(ref, HEADS "HEAD") || !strncmp(ref, HEADS "HEAD/", sizeof(HEADS "HEAD/") - 1))) return -1;
            if (source_path_join(u->local_ref, sizeof u->local_ref, ORIGIN, ref + 11)) return -1;
            ref = u->local_ref;
        }
        char hex[SOURCE_OID_MAX_HEXSZ + 1];
        source_oid_to_hex(&u->new_oid, hex);
        if (source_buf_appendf(b, "%s %s\n", hex, ref)) return -1;
    }
    if (b->len && save(b, dir, "packed-refs")) return -1;
    return !c->bare && c->tip && source_refs_write_branch(dir, c->tip->remote_ref, &c->tip->new_oid, false);
}

static int populate(struct clone *c, const char *root, const char *url) {
    char dir[SOURCE_PATH_MAX], path[SOURCE_PATH_MAX];
    if (source_path_join(dir, sizeof dir, root, c->bare ? "." : ".git")) return -1;
    for (const char *p = HEADS "\0refs/tags\0" ORIGIN "\0objects/pack\0"; *p; p += strlen(p) + 1)
        if (source_path_join(path, sizeof path, dir, p) || source_mkdir_p(path, 0777)) return -1;
    if (c->tip) {
        if (source_path_join(path, sizeof path, dir, "objects") || source_pack_writer_begin(&c->pack, path, c->alg)) return -1;
        if (exchange(c)) {
            source_pack_writer_abort(c->pack);
            return -1;
        }
        if (source_pack_writer_finish(c->pack, NULL, NULL, NULL)) return -1;
    }
    source_odb odb;
    if (source_odb_open(&odb, dir, c->alg)) return -1;
    int rc = source_fetch_verify_connectivity(&odb, c->single ? c->tip : c->refs, c->single ? !!c->tip : c->count);
    if (!rc && c->tip && !c->bare && !c->skip) rc = checkout(&odb, &c->tip->new_oid, root, dir);
    if (!rc) rc = setup(c, &odb, dir, url);
    source_odb_close(&odb);
    return rc;
}

int source_cmd_clone(int argc, char **argv) {
    struct clone c = {0};
    const char *url = NULL, *dest = NULL;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        switch (source_word_index(a, "-q\0--quiet\0--json\0--bare\0-n\0--no-checkout\0--single-branch\0-b\0--branch\0")) {
        case 0: case 1: c.quiet = true; break;
        case 2: c.json = c.quiet = true; break;
        case 3: c.bare = true; break;
        case 4: case 5: c.skip = true; break;
        case 6: c.single = true; break;
        case 7: case 8:
            if (++i == argc) return SOURCE_ERR_FALLBACK;
            c.branch = argv[i];
            break;
        default:
            if (*a == '-' || dest) return SOURCE_ERR_FALLBACK;
            if (!url) url = a;
            else dest = a;
        }
    }
    source_net_url u;
    if (!url || source_net_parse_url(url, &u)) return SOURCE_ERR_FALLBACK;
    if (u.scheme == SOURCE_NET_LOCAL && *u.path != '/') {
        if (source_path_make_abs(u.path, u.path, sizeof u.path)) return -1;
        url = u.path;
    }
    if (strpbrk(url, "\"\\\r\n")) return SOURCE_ERR_FALLBACK;
    char stage[SOURCE_PATH_MAX];
    if (!dest) {
        char *name = u.base_url;
        strcpy(name, u.path);
        size_t n = source_path_trim_len(name);
        name[n] = 0;
        if (n >= 4 && !strcmp(name + n - 4, ".git")) name[n - 4] = 0;
        dest = strrchr(name, '/');
        dest = dest ? dest + 1 : name;
    }
    if (!*dest || source_path_dirname(dest, stage, sizeof stage) ||
        source_path_join(stage, sizeof stage, stage, ".src-clone-XXXXXX")) return SOURCE_ERR_FALLBACK;
    DIR *d = opendir(dest);
    if (d) {
        struct dirent *e;
        do e = readdir(d); while (e && source_is_dot_dir(e->d_name));
        closedir(d);
        if (e) return source_error(c.json, "Destination is not empty", 128);
    }
    c.http = u.scheme <= SOURCE_NET_HTTPS;
    int rc = source_net_connect(&c.conn, &u, NULL, TIMEOUT);
    if (!rc) rc = discover(&c);
    if (!rc && !mkdtemp(stage)) rc = -1;
    if (!rc && (populate(&c, stage, url) || rename(stage, dest))) {
        source_rm_rf(stage);
        rc = -1;
    }
    source_net_close(c.conn);
    source_buf_free(&c.input);
    source_buf_free(&c.lines);
    source_buf_free(&c.request);
    free(c.refs);
    if (rc && rc != SOURCE_ERR_FALLBACK) return source_error(c.json, "Clone failed", 128);
    if (!rc && c.json) puts("{\"ok\":true}");
    return rc;
}
