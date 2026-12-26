#ifndef SOURCE_PUSH_H
#define SOURCE_PUSH_H
#include "net.h"
#include "worktree.h"

typedef struct {
    source_arena storage;
    source_hash_alg alg;
    const char *name;
    source_net_url url;
    char control[128];
    source_repo repo;
} source_push_remote;

bool source_push_prepare(source_push_remote *target);
bool source_push_track(source_push_remote *target, const char *tracking, const source_oid *tip,
                       const char *branch, const char *merge);
int source_cmd_push(int argc, char **argv, bool json);
#endif
