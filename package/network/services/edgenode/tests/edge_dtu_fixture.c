#define _GNU_SOURCE
#include "edge_dtu.h"
#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static uint16_t refused_port, north_port;
static bool stalled;

int __real_getaddrinfo(const char *, const char *, const struct addrinfo *, struct addrinfo **);
int __real_connect(int, const struct sockaddr *, socklen_t);

int __wrap_getaddrinfo(const char *host, const char *service, const struct addrinfo *hints,
                       struct addrinfo **result) {
    if (!refused_port) return __real_getaddrinfo(host, service, hints, result);
    if (stalled && !strcmp(host, "north.test")) {
        char action;
        if (read(STDIN_FILENO, &action, 1) != 1) _exit(3);
        if (action == '!') {
            if (dprintf(STDOUT_FILENO, "%ld\n", (long)getpid()) < 0) _exit(3);
            raise(SIGSTOP);
        }
    }
    int error = __real_getaddrinfo("127.0.0.2", service, hints, result);
    if (error) return error;
    error = __real_getaddrinfo("127.0.0.1", service, hints, &(*result)->ai_next);
    if (error) freeaddrinfo(*result);
    return error;
}

int __wrap_connect(int fd, const struct sockaddr *address, socklen_t length) {
    if (!refused_port || address->sa_family != AF_INET) return __real_connect(fd, address, length);
    const struct sockaddr_in *remote = (const struct sockaddr_in *)address;
    static bool attempted[2];
    const unsigned side = ntohs(remote->sin_port) == north_port ? 0U : 1U;
    if (remote->sin_addr.s_addr == htonl(0x7f000002U)) {
        /* A bound, non-listening port makes Linux complete the dial with ECONNREFUSED. */
        struct sockaddr_in refused = *remote;
        refused.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        refused.sin_port = htons(refused_port);
        int rc = __real_connect(fd, (const struct sockaddr *)&refused, sizeof(refused));
        if (rc != -1 || errno != EINPROGRESS || attempted[side]) _exit(4);
        attempted[side] = true;
        return rc;
    }
    if (!attempted[side]) _exit(5);
    attempted[side] = false;
    return __real_connect(fd, address, length);
}

static bool congested_status(void *context, const iot_edge_v1_DtuStatus *status) {
    (void)context;
    (void)status;
    return false;
}

int main(int argc, char **argv) {
    if (argc != 5 && argc != 6) return 2;
    iot_edge_v1_DtuConfig config = iot_edge_v1_DtuConfig_init_zero;
    config.channel_id.size = 16;
    config.enabled = true;
    config.max_clients = 3;
    config.queue_bytes = 4096;
    config.north_port = (uint32_t)atoi(argv[1]);
    if (argc == 6) {
        north_port = (uint16_t)config.north_port;
        refused_port = (uint16_t)atoi(argv[5]);
        stalled = !strcmp(argv[4], "stalled");
    }
    snprintf(config.north_host, sizeof(config.north_host), "%s", refused_port ? "north.test" : "127.0.0.1");
    snprintf(config.south_host, sizeof(config.south_host), "%s", refused_port ? "south.test" : "127.0.0.1");
    config.south_port = (uint32_t)atoi(argv[2]);
    config.south_mode = !strcmp(argv[3], "serial") ? iot_edge_v1_LinkMode_LINK_MODE_SERIAL :
        !strcmp(argv[3], "client") ? iot_edge_v1_LinkMode_LINK_MODE_TCP_CLIENT :
        iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER;
    config.uplink_only = !strcmp(argv[4], "uplink");
    config.debug_enabled = !strcmp(argv[4], "blocked-debug");
    config.registration.size = 4;
    memcpy(config.registration.bytes, "\0REG", 4);
    if (!strncmp(argv[4], "heartbeat", 9)) {
        config.heartbeat.size = 4;
        memcpy(config.heartbeat.bytes, "\0HB\xff", 4);
        config.heartbeat_interval_sec = !strcmp(argv[4], "heartbeat") ? 1 : 0;
    }
    if (config.south_mode == iot_edge_v1_LinkMode_LINK_MODE_SERIAL) {
        config.has_serial = true;
        snprintf(config.serial.channel, sizeof(config.serial.channel), "%s", argv[2]);
        config.serial.baud_rate = 9600;
        config.serial.data_bits = 8;
        config.serial.stop_bits = 1;
        snprintf(config.serial.parity, sizeof(config.serial.parity), "none");
        config.serial_frame_ms = 20;
    }
    edge_dtu_run(&config, config.debug_enabled ? congested_status : NULL, NULL);
    return 1;
}
