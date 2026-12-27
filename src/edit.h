#ifndef SOURCE_EDIT_H
#define SOURCE_EDIT_H

#ifdef __linux__
#define _GNU_SOURCE
#else
#define _DARWIN_C_SOURCE
#endif
#include "tree.h"
#include "worktree.h"
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static inline const char *source_edit_leaf(const char *path) {
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static inline unsigned source_edit_attr_blob(const uint8_t *data, size_t len) {
    return memchr(data, 0, len) ? SOURCE_ATTR_RULE_CHECKOUT : source_attr_blob_rules(data, len, false);
}

static inline unsigned source_edit_attr_file(int parent, const char *path) {
    int fd = openat(parent, path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? 0u : SOURCE_ATTR_RULE_CHECKOUT;
    struct stat st;
    unsigned rules = SOURCE_ATTR_RULE_CHECKOUT;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size >= 0) {
        size_t len = (size_t)st.st_size;
        uint8_t *data = malloc(len + 1);
        if (data && read(fd, data, len + 1) == st.st_size) rules = source_edit_attr_blob(data, len);
        free(data);
    }
    close(fd);
    return rules;
}

static inline unsigned source_edit_attr_rules(const source_repo *repo, const source_config *cfg) {
    char path[SOURCE_PATH_MAX];
    if (cfg->autocrlf || cfg->autocrlf_input || cfg->eol_crlf || cfg->has_content_filter ||
        source_path_join(path, sizeof(path), repo->common_dir, "info/attributes")) return SOURCE_ATTR_RULE_CHECKOUT;
    unsigned rules = source_edit_attr_file(AT_FDCWD, path);
    const char *skip = source_getenv_nonempty("GIT_ATTR_NOSYSTEM");
    if (!skip || source_parse_git_bool(skip, true) != 1)
        rules |= source_edit_attr_file(AT_FDCWD, "/etc/gitattributes");
    if (*cfg->attributes_file) {
        if (*cfg->attributes_file == '~' || !strncmp(cfg->attributes_file, "%(prefix)/", 10) ||
            !source_path_join_rel(repo->top_level, cfg->attributes_file, path, sizeof(path))) return SOURCE_ATTR_RULE_CHECKOUT;
    } else if (!source_xdg_git_path("attributes", path, sizeof(path))) return rules;
    return rules | source_edit_attr_file(AT_FDCWD, path);
}

enum { SOURCE_SCAN_CHUNK = 128 };

typedef struct {
    char path[2 * SOURCE_PATH_MAX];
    size_t base, prefix;
    int error;
} source_edit_dirs;

static inline void source_edit_dirs_init(source_edit_dirs *d, const char *top) {
    d->base = d->prefix = 0;
    d->error = 0;
    if (top && (!getcwd(d->path, sizeof(d->path)) || strcmp(d->path, top))) {
        d->base = strlen(top);
        memcpy(d->path, top, d->base);
        d->path[d->base++] = '/';
    }
}

static inline int source_edit_lstat(source_edit_dirs *d, const source_index_entry *e, struct stat *st) {
    char *path = d->path + d->base;
    size_t keep = 0;
    while (keep < d->prefix && path[keep] == e->path[keep]) keep++;
    if (keep == d->prefix && d->error) return d->error;
    while (keep && path[keep - 1] != '/') keep--;
    memcpy(path + keep, e->path + keep, e->path_len + 1 - keep);
    d->prefix = keep;
    d->error = 0;
    for (char *p = path + keep; (p = strchr(p, '/')); p++) {
        *p = 0;
        if (lstat(d->path, st)) d->error = -errno;
        else if (!S_ISDIR(st->st_mode)) d->error = S_ISLNK(st->st_mode) ? -ELOOP : -ENOTDIR;
        *p = '/';
        d->prefix = (size_t)(p + 1 - path);
        if (d->error) return d->error;
    }
    return lstat(d->path, st) ? -errno : 0;
}

typedef int source_scan_entry(void *ctx, const source_index_entry *entry, source_edit_dirs *dirs);
int *source_scan_index(const source_index *idx, const char *top, source_scan_entry *visit, void *ctx);
int source_update_ref(int argc, char **argv);
int source_edit_stage(int argc, char **argv);
int source_edit_commit(int argc, char **argv);
int source_edit_reset(int argc, char **argv);
int source_edit_plumbing(char **args);
int source_edit_worktree_ops(int argc, char **argv);
int source_edit_batch(void);

#endif
