#ifndef SOURCE_EDIT_H
#define SOURCE_EDIT_H

#include "index.h"

typedef int source_scan_entry(void *ctx, const source_index_entry *entry, int parent, const char *leaf);
int *source_scan_index(const source_index *idx, int root, source_scan_entry *visit, void *ctx);
int source_update_ref(int argc, char **argv);
int source_edit_stage(int argc, char **argv);
int source_edit_commit(int argc, char **argv);
int source_edit_reset(int argc, char **argv);
int source_edit_plumbing(char **args);
int source_edit_worktree_ops(int argc, char **argv);
int source_edit_batch(void);

#endif
