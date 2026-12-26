#ifndef SOURCE_SYNC_H
#define SOURCE_SYNC_H

#include "index.h"

typedef int source_wait(int listener, const char *path, const struct stat *bound,
                        const char *watch_dir, int idle_ms, int extra_fd);
typedef void source_service(int listener, const char *dir, const char *path,
                            const struct stat *bound, source_wait *wait_ready);

bool source_private_dir(const char *dir, uid_t owner);
int source_service_connect(const char *dir, const char *name, source_service *serve);
bool source_peer_ok(int fd);
int source_cmd_switch(int argc, char **argv);
bool source_safe_config_keys(bool history);
typedef bool source_query(char, source_buf *);
int source_diff_main(char **args, source_query *query);
int source_history_main(char **args);
int source_fetch_main(int argc, char **argv);
bool source_diff_patch(source_buf *out, const char *common_dir, source_hash_alg alg,
                       const source_index_entry *const *entries, size_t count);
int monitor_start(const char *root, const char *runtime);
int monitor_flush(void);
void monitor_stop(void);
void status_event(const char *path, int directory);

#endif
