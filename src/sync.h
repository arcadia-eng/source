#ifndef SOURCE_SYNC_H
#define SOURCE_SYNC_H

#include "index.h"

bool source_check_ignore(const source_buf *paths, source_buf *ignored);
int source_cmd_switch(int argc, char **argv);
bool source_safe_config_keys(bool history);
typedef bool source_query(char, source_buf *);
int source_diff_main(char **args, source_query *query);
int source_history_main(char **args);
int source_fetch_main(int argc, char **argv);
bool source_diff_patch(source_buf *out, const char *common_dir, source_hash_alg alg,
                       const source_index_entry *const *entries, size_t count);
bool monitor_start(const char *root, const char *runtime, const char **cleanup);
int monitor_flush(void);
void status_event(const char *path, int directory);

#endif
