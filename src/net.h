#ifndef SOURCE_NET_H
#define SOURCE_NET_H
#include "source.h"

typedef enum {
    SOURCE_NET_HTTP = 1,
    SOURCE_NET_HTTPS = 2,
    SOURCE_NET_SSH = 3,
    SOURCE_NET_LOCAL = 4
} source_net_scheme;

typedef struct {
    source_net_scheme scheme;
    char host[256];
    char port[16];
    char path[SOURCE_PATH_MAX];
    char user[128];
    char base_url[SOURCE_PATH_MAX];
} source_net_url;

typedef struct source_net_conn source_net_conn;

int source_net_parse_url(const char *url, source_net_url *out);
int source_net_connect(source_net_conn **out, const source_net_url *u, const char *ssh_control_path, int timeout_ms);
void source_net_close(source_net_conn *c);
int source_net_set_auth(source_net_conn *c, const char *auth_header);
int source_net_set_extra_headers(source_net_conn *c, const char *const *headers, size_t count);
int source_net_http_get(source_net_conn *c, const char *path_suffix, const char *git_protocol,
                        int *status_out, source_buf *body_out, int timeout_ms);
int source_net_http_post_stream(source_net_conn *c, const char *path_suffix, const char *content_type,
                                const char *git_protocol, const uint8_t *req_body, size_t req_len,
                                int *status_out, int (*on_data)(void *ctx, const uint8_t *buf, size_t len),
                                void *ctx, int timeout_ms);
int source_net_stream_fd(const source_net_conn *c);
int source_net_stream_write(source_net_conn *c, const void *buf, size_t len, int timeout_ms);
ssize_t source_net_stream_read(source_net_conn *c, void *buf, size_t cap, int timeout_ms);
#endif
