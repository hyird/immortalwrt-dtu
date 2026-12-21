#pragma once

#include "edge_ws_transport.h"
#include <sys/types.h>

#define EDGE_WS_QUEUE_LIMIT (256U * 1024U)
#define EDGE_WS_QUEUE_PACKETS 256U
#define EDGE_WS_IPC_MESSAGE_LIMIT 16384U

typedef struct edge_ws_ipc_buffers edge_ws_ipc_buffers;
typedef struct edge_ws_packet {
    struct edge_ws_packet *next;
    size_t size;
    unsigned char bytes[];
} edge_ws_packet;

struct edge_ws_bridge {
    struct ev_loop *loop;
    struct ev_io io;
    struct ev_timer timer;
    struct ev_timer watchdog;
    pid_t pid;
    int fd;
    int socket_fd;
    size_t limit;
    edge_ws_packet *head;
    edge_ws_packet *tail;
    size_t bytes;
    size_t packets;
    ev_tstamp last_progress;
    edge_ws_ipc_buffers *ipc;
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
