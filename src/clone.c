#if defined(__linux__)
#define _GNU_SOURCE
#elif defined(__APPLE__)
#define _DARWIN_C_SOURCE
#endif

#include "clone.h"
#include "cow.h"
#include <stdio.h>
#include <string.h>

#define HEADS "refs/heads/"
#define ORIGIN "refs/remotes/origin/"

static int compare_refs(const void *a, const void *b) {
    const source_fetch_ref_update *x = a, *y = b;
    return strcmp(x->remote_ref, y->remote_ref);
}

static int checkout(source_odb *odb, const source_oid *tip, const char *root, const char *dir) {
    source_oid tree;
    if (source_refs_commit_tree(odb, tip, &tree, NULL, NULL)) return -1;
    source_diff diff = {0};
    int rc = source_tree_diff(odb, NULL, &tree, &(source_index){0}, &diff);
    char path[SOURCE_PATH_MAX];
    source_index_entry *entries = calloc(diff.count + 1, sizeof *entries);
    if (!entries) rc = -1;
    for (size_t i = 0; !rc && i < diff.count; i++) {
        entries[i] = diff.items[i].after;
        const char *name = entries[i].path, *slash = strrchr(name, '/');
        if (slash && (!i || strncmp(entries[i - 1].path, name, (size_t)(slash - name) + 1)))
            rc = source_path_join(path, sizeof path, root, name) || source_mkdir_parent(path);
    }
    for (size_t i = 0; !rc && i < diff.count; i++) {
        source_index_entry *e = &entries[i];
        source_target_entry t = {.mode = e->mode, .oid = e->oid};
        if (source_path_join(path, sizeof path, root, e->path)) rc = -1;
        else if (e->mode == 0160000) rc = mkdir(path, 0777);
        else if (write_odb_entry_at(odb, AT_FDCWD, path, &t, S_ISLNK(e->mode))) rc = -1;
        else if (t.has_stat) source_index_entry_set_stat(e, &t.out_stat);
    }
    if (!rc) rc = source_path_join(path, sizeof path, dir, "index") ||
                  source_index_write(path, 2, odb->hash_alg, entries, diff.count, true);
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

static int setup(source_clone *c, source_buf *b, const char *dir, const char *url) {
    bool sha256 = c->odb->hash_alg == SOURCE_HASH_SHA256;
    const char *pattern = c->single ? c->branch : "*";
    if (source_buf_appendf(b, "[core]\n\trepositoryformatversion = %d\n\tfilemode = true\n\tbare = %s\n%s"
                           "[remote \"origin\"]\n\turl = %s\n", sha256, c->bare ? "true" : "false",
                           sha256 ? "[extensions]\n\tobjectformat = sha256\n" : "", url)) return -1;
    if (!c->bare && source_buf_appendf(b, "\tfetch = +" HEADS "%s:" ORIGIN "%s\n[branch \"%s\"]\n"
                                       "\tremote = origin\n\tmerge = " HEADS "%s\n", pattern, pattern, c->branch, c->branch)) return -1;
    if (save(b, dir, "config") || source_buf_appendf(b, "ref: " HEADS "%s\n", c->branch) || save(b, dir, "HEAD")) return -1;
    if (!c->tip) return 0;
    bool symref = !c->bare && c->head && (!c->single || !strcmp(c->head, c->branch));
    if (symref && (source_buf_appendf(b, "ref: " ORIGIN "%s\n", c->head) || save(b, dir, ORIGIN "HEAD"))) return -1;
    if (source_buf_append_str(b, "# pack-refs with: sorted \n")) return -1;
    for (size_t i = 0; i < c->count; i++) {
        source_fetch_ref_update *u = &c->refs[i];
        const char *ref = u->remote_ref;
        bool track = !c->bare && !u->is_tag;
        if (track) {
            ref += sizeof HEADS - 1;
            if (symref && !strncmp(ref, "HEAD", 4) && (!ref[4] || ref[4] == '/')) return -1;
        }
        char hex[SOURCE_OID_MAX_HEXSZ + 1];
        source_oid_to_hex(&u->new_oid, hex);
        if (source_buf_appendf(b, "%s %s%s\n", hex, track ? ORIGIN : "", ref)) return -1;
    }
    if (save(b, dir, "packed-refs")) return -1;
    if (c->bare) return 0;
    char hex[SOURCE_OID_MAX_HEXSZ + 1];
    source_oid_to_hex(&c->tip->new_oid, hex);
    return source_buf_appendf(b, "%s\n", hex) || save(b, dir, c->tip->remote_ref);
}

static int populate(source_clone *c, const char *root, const char *url, char *dir) {
    char path[SOURCE_PATH_MAX];
    if (source_path_join(dir, SOURCE_PATH_MAX, root, c->bare ? "." : ".git")) return -1;
    for (const char *p = HEADS "\0refs/tags\0objects\0"; *p; p += strlen(p) + 1)
        if (source_path_join(path, sizeof path, dir, p) || source_mkdir_p(path, 0777)) return -1;
    int rc = source_clone_fetch(c);
    if (rc) return rc;
    if (c->count) qsort(c->refs, c->count, sizeof *c->refs, compare_refs);
    for (size_t i = 0; i < c->count; i++) {
        source_fetch_ref_update *u = &c->refs[i];
        if (i && !compare_refs(u, u - 1)) return -1;
        char *name = u->remote_ref + (u->is_tag ? 10 : 11);
        for (char *p = strchr(name, '/'); p; p = strchr(p + 1, '/')) {
            *p = 0;
            if (bsearch(u, c->refs, i, sizeof *u, compare_refs)) return -1;
            *p = '/';
        }
        if (!u->is_tag && !strcmp(name, c->branch)) c->tip = u;
    }
    if (c->count && !c->tip) return -1;
    if (c->tip && !c->bare && !c->skip && checkout(c->odb, &c->tip->new_oid, root, dir)) return -1;
    source_buf b = {0};
    rc = setup(c, &b, dir, url);
    source_buf_free(&b);
    return rc;
}

int source_cmd_clone(source_clone *c, source_net_url *u, const char *dest, char *dir) {
    char absolute[SOURCE_PATH_MAX], name[SOURCE_PATH_MAX];
    if (u->scheme == SOURCE_NET_LOCAL && *u->path != '/') {
        if (source_path_make_abs(u->path, absolute, sizeof absolute)) return -1;
        u->url = u->path = absolute;
    }
    struct stat st;
    if (u->scheme == SOURCE_NET_LOCAL && (!stat(u->path, &st) && !S_ISDIR(st.st_mode))) return SOURCE_ERR_FALLBACK;
    if (strpbrk(u->url, "\"\\\r\n#;")) return SOURCE_ERR_FALLBACK;
    char stage[SOURCE_PATH_MAX];
    if (!dest) {
        size_t n = source_path_trim_len(u->path);
        if (n >= 4 && !memcmp(u->path + n - 4, ".git", 4)) n -= 4;
        memcpy(name, u->path, n);
        name[n] = 0;
        dest = strrchr(name, '/');
        dest = dest ? dest + 1 : name;
    }
    if (!*dest || source_path_dirname(dest, stage, sizeof stage) ||
        source_path_join(stage, sizeof stage, stage, ".src-clone-XXXXXX")) return SOURCE_ERR_FALLBACK;
    DIR *d = source_opendir_at(AT_FDCWD, dest);
    if (d) {
        struct dirent *e;
        do e = readdir(d); while (e && source_is_dot_dir(e->d_name));
        closedir(d);
        if (e) return source_error(c->json, "Destination is not empty", 128);
    }
    if (!mkdtemp(stage)) return SOURCE_ERR_FALLBACK;
    int rc = populate(c, stage, u->url, dir);
    if (!rc) rc = rename(stage, dest);
    if (rc) source_rm_rf(stage);
    if (rc && rc != SOURCE_ERR_FALLBACK) return source_error(c->json, "Clone failed", 128);
    if (!rc && c->json) puts("{\"ok\":true}");
    return rc;
}
