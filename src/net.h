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
    const char *url, *authority, *path;
    source_net_scheme scheme;
    char host[256];
    char port[16];
    char user[128];
    bool receive_pack;
} source_net_url;

typedef struct source_net_conn source_net_conn;

typedef struct {
    source_net_conn *conn;
    int peer;
    size_t pos, end;
    source_buf body;
    char input[32768];
} source_packet_reader;

int source_read_packet(source_packet_reader *r, char *line);
bool source_receive_request(source_packet_reader *r, const source_buf *request, int timeout_ms);
int source_net_parse_url(const char *url, source_net_url *out);
int source_net_connect(source_net_conn **out, const source_net_url *u, const char *ssh_control_path, int timeout_ms);
void source_net_close(source_net_conn *c);
void source_net_finish(source_net_conn *c);
int source_net_http(source_net_conn *c, const source_buf *request, int (*consume)(void *, const uint8_t *, size_t),
                    void *context, int timeout_ms);
int source_net_stream_write(source_net_conn *c, const void *buf, size_t len, int timeout_ms);
ssize_t source_net_stream_read(source_net_conn *c, void *buf, size_t cap, int timeout_ms);
#endif
