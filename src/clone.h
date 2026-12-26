#ifndef SOURCE_CLONE_H
#define SOURCE_CLONE_H
#include "fetch_refs.h"
#include "net.h"

typedef struct {
    source_odb *odb;
    source_fetch_ref_update *refs, *tip;
    size_t count;
    const char *branch, *head, *origin, *tracking;
    char local_head[512];
    bool json, single, bare, skip;
} source_clone;

int source_clone_fetch(source_clone *c);
int source_clone_local(source_clone *c, const char *git, const char *dir, source_hash_alg alg);
int source_cmd_clone(source_clone *c, source_net_url *address, const char *dest, char *dir);
#endif
