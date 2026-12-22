#pragma once

#include "edge_ws_transport.h"
#include <sys/types.h>

#define EDGE_WS_QUEUE_LIMIT (256U * 1024U)
#define EDGE_WS_QUEUE_PACKETS 256U
#define EDGE_WS_IPC_MESSAGE_LIMIT 16384U

typedef struct {
    uint32_t type, size, code;
} edge_ws_ipc_header;

typedef struct {
    edge_ws_ipc_header header;
    unsigned char bytes[EDGE_WS_IPC_MESSAGE_LIMIT];
} edge_ws_ipc;

typedef struct edge_ws_packet {
    struct edge_ws_packet *next;
    size_t size;
    unsigned char bytes[];
} edge_ws_packet;

typedef struct {
    edge_ws_packet *head, *tail;
    /* Credit includes packets forwarded over IPC but not yet written. */
    size_t bytes, packets;
} edge_ws_queue;

struct edge_ws_bridge {
    struct ev_loop *loop;
    struct ev_io io;
    struct ev_timer timer;
    struct ev_timer watchdog;
    pid_t pid;
    int fd;
    int socket_fd;
    size_t limit;
    edge_ws_queue queue, results;
    ev_tstamp last_progress;
    edge_ws_ipc rx;
    bool connected;
    bool closing;
    bool close_sent;
    bool notified;
    bool polling;
    bool retired;
    bool cooldown;
    uint16_t close_code;
    char close_reason[124];
    void *user;
    void (*opened)(void *);
    void (*writable)(void *);
    void (*received)(void *, void *, size_t, bool);
    void (*closed)(void *, int, const char *);
};
