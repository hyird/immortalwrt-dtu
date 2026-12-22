#define _GNU_SOURCE
#include "edge_modbus_gateway.h"
#include "edge_derived.h"
#include "edge_network.h"
#include <libubus.h>
#include <uci.h>
#include <ev.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

/* Keep the real libubus handshake, subscription, request and event parsers.
 * Only the paths point to the test's private socket and UCI directory. */
int __real_ubus_connect_ctx(struct ubus_context *, const char *);
int __wrap_ubus_connect_ctx(struct ubus_context *bus, const char *path) {
    if (path)
        abort();
    return __real_ubus_connect_ctx(bus, "watch.sock");
}

struct uci_context *__real_uci_alloc_context(void);
struct uci_context *__wrap_uci_alloc_context(void) {
    struct uci_context *uci = __real_uci_alloc_context();
    char path[1024];
    if (!uci || !getcwd(path, sizeof(path)) || uci_set_confdir(uci, path) != UCI_OK ||
        uci_set_conf2dir(uci, NULL) != UCI_OK)
        abort();
    return uci;
}

static int injected_accept_error;
static int reserved_fds[64];
static size_t reserved_count;
static unsigned accept_failures;

/* Fixture-only interposition: production still calls the real accept4. */
int accept4(int fd, struct sockaddr *address, socklen_t *length, int flags) {
    int result;
    if (injected_accept_error) {
        errno = injected_accept_error;
        injected_accept_error = 0;
        result = -1;
    } else {
        result = (int)syscall(SYS_accept4, fd, address, length, flags);
    }
    if (result < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        const int error = errno;
        if (!accept_failures++)
            puts("ACCEPT_FAILED");
        fflush(stdout);
        errno = error;
    }
    return result;
}

static void release_fds(void) {
    while (reserved_count)
        close(reserved_fds[--reserved_count]);
}

static bool exhaust_fds(void) {
    const struct rlimit limit = {.rlim_cur = 64, .rlim_max = 64};
    if (setrlimit(RLIMIT_NOFILE, &limit))
        return false;
    while (reserved_count < sizeof(reserved_fds) / sizeof(reserved_fds[0])) {
        const int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (fd < 0)
            return errno == EMFILE;
        reserved_fds[reserved_count++] = fd;
    }
    return false;
}

typedef struct {
    edge_modbus_gateway_server *server;
    ev_timer completion;
    FILE *journal;
    uint8_t command_id[16];
    unsigned sequence;
    ev_tstamp completion_delay;
} write_fixture;

static uint8_t submit_write(void *context, const edge_modbus_gateway_write *write,
                            uint8_t command_id[16], uint64_t deadline_ms);

typedef struct {
    ev_io control;
    write_fixture *writer;
    edge_modbus_gateway *gateway;
    edge_network_watch *watch;
    unsigned inventories;
    uint16_t port;
} recovery_fixture;

static void resolved(void *context, const edge_network_binding *binding) {
    recovery_fixture *fixture = context;
    if (!binding)
        return;
    char device[33], error[257];
    const bool usable = edge_network_gateway_resolve("testlan", binding, device, error, sizeof(error));
    edge_modbus_gateway_close(fixture->writer->server);
    fixture->writer->server = NULL;
    if (usable) {
        fixture->writer->server = edge_modbus_gateway_listen(
            EV_DEFAULT, fixture->gateway, device, fixture->port);
        if (!fixture->writer->server)
            abort();
    }
    printf("%s %u\n", usable ? "BOUND" : "INVALID", fixture->inventories);
    fflush(stdout);
}

static void logical_changed(void *context, bool available) {
    recovery_fixture *fixture = context;
    if (available) {
        if (!edge_network_watch_resolve(fixture->watch, "testlan", resolved, fixture))
            abort();
        return;
    }
    edge_modbus_gateway_close(fixture->writer->server);
    fixture->writer->server = NULL;
    puts("LOST");
    fflush(stdout);
}

static void inventory_changed(void *context) {
    recovery_fixture *fixture = context;
    ++fixture->inventories;
}

static void uplink_recovered(void *context) {
    (void)context;
    puts("UPLINK");
    fflush(stdout);
}

static void recovery_control(struct ev_loop *loop, ev_io *watcher, int events) {
    (void)events;
    recovery_fixture *fixture = watcher->data;
    char command;
    if (read(watcher->fd, &command, 1) != 1) {
        ev_io_stop(loop, watcher);
        return;
    }
    switch (command) {
    case 'H':
        puts("ALIVE");
        break;
    case 'Q':
        puts("STOP");
        ev_break(loop, EVBREAK_ALL);
        break;
    case 'R':
        release_fds();
        printf("RELEASED %u\n", accept_failures);
        break;
    case 'I':
        injected_accept_error = ENOBUFS;
        accept_failures = 0;
        puts("ARMED");
        break;
    case 'P':
        edge_modbus_gateway_replace(fixture->writer->server, fixture->gateway);
        puts("REPLACED");
        break;
    case 'C':
        ev_timer_stop(loop, &fixture->writer->completion);
        edge_modbus_gateway_close(fixture->writer->server);
        fixture->writer->server = NULL;
        puts("CLOSED");
        break;
    case 'B':
        if (fixture->writer->server)
            abort();
        fixture->writer->server = edge_modbus_gateway_listen(
            loop, fixture->gateway, "lo", fixture->port);
        if (!fixture->writer->server)
            abort();
        edge_modbus_gateway_set_writer(fixture->writer->server, submit_write, fixture->writer);
        puts("BOUND");
        break;
    default:
        abort();
    }
    fflush(stdout);
}

static void complete_write(struct ev_loop *loop, ev_timer *watcher, int events) {
    (void)loop;
    (void)events;
    write_fixture *writer = watcher->data;
    edge_modbus_gateway_write_result(writer->server, writer->command_id, true);
}

static uint8_t submit_write(void *context, const edge_modbus_gateway_write *write,
                            uint8_t command_id[16], uint64_t deadline_ms) {
    (void)deadline_ms;
    write_fixture *writer = context;
    memset(command_id, 0, 16);
    command_id[0] = (uint8_t)++writer->sequence;
    memcpy(writer->command_id, command_id, 16);
    if (fprintf(writer->journal, "%s %s\n", write->element_id, write->value) < 0 ||
        fflush(writer->journal))
        return 4;
    ev_timer_set(&writer->completion, writer->completion_delay, 0);
    ev_timer_start(EV_DEFAULT, &writer->completion);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2 || argc > 3)
        return 2;
    const char *mode = argc == 3 ? argv[2] : "normal";
    const bool recovering = !strncmp(mode, "recover-", 8);
    const bool watching = !strcmp(mode, "watch");
    const bool duplicate = !strcmp(mode, "duplicate");
    const bool writable = recovering || duplicate || !strcmp(mode, "writable");
    iot_edge_v1_ConfigItem items[11] = {0};
    iot_edge_v1_DerivedPointInput inputs[2] = {0};
    items[0].which_item = iot_edge_v1_ConfigItem_endpoint_tag;
    items[0].item.endpoint.endpoint_id.size = 16;
    items[0].item.endpoint.endpoint_id.bytes[0] = 1;
    items[0].item.endpoint.enabled = true;
    items[1].which_item = iot_edge_v1_ConfigItem_device_tag;
    items[1].item.device.device_id.size = 16;
    items[1].item.device.device_id.bytes[0] = 2;
    items[1].item.device.endpoint_id.size = 16;
    items[1].item.device.endpoint_id.bytes[0] = 1;
    items[1].item.device.enabled = strcmp(mode, "disabled") != 0;
    const char *elements[] = {"counter", "flag", "short", "wide", "real"};
    const char *types[] = {"UINT64", "BOOL", "UINT16", "UINT32", "DOUBLE"};
    for (unsigned i = 0; i < 5; ++i) {
        items[i+2].which_item = iot_edge_v1_ConfigItem_modbus_register_tag;
        iot_edge_v1_ModbusRegisterConfig *point = &items[i+2].item.modbus_register;
        point->device_id.size = 16; point->device_id.bytes[0] = 2;
        strcpy(point->element_id, elements[i]); strcpy(point->data_type, types[i]);
        point->scale = 1;
        point->writable = writable;
    }
    for (unsigned i = 0; i < 2; ++i) {
        items[7 + i].which_item = iot_edge_v1_ConfigItem_derived_point_tag;
        iot_edge_v1_DerivedPointConfig *rule = &items[7 + i].item.derived_point;
        rule->device_id.size = 16; rule->device_id.bytes[0] = 2;
        strcpy(rule->point_id, i ? "derived-flag" : "derived-number");
        strcpy(rule->name, i ? "派生状态" : "派生数值");
        strcpy(rule->kind, "expression");
        strcpy(rule->expression, i ? "x > 1" : "x * 2");
        rule->boolean_result = i != 0;
        rule->max_age_seconds = 60;
        rule->inputs_count = 1;
        rule->inputs = &inputs[i];
        strcpy(rule->inputs[0].alias, "x");
        strcpy(rule->inputs[0].point_id, "real");
    }
    edge_runtime_config config = {.items = items, .item_count = !strcmp(mode, "deleted") ? 2 : 9};
    if (duplicate) {
        items[9] = items[5]; /* wide */
        items[10] = items[3]; /* flag */
        items[9].item.modbus_register.address = 20;
        items[10].item.modbus_register.address = 20;
        config.item_count = 11;
    }
    uint8_t platform[16] = {3};
    edge_acquisition_source source = {.platform_id = platform, .config = &config};
    edge_modbus_gateway *gateway = edge_modbus_gateway_prepare("network.map",
        !strcmp(mode, "empty") ? NULL : &source, !strcmp(mode, "empty") ? 0 : 1);
    if (!gateway)
        return 3;
    if (!edge_modbus_gateway_set_unit_id(gateway, !strcmp(mode, "unit247") ? 247U : 0U)) {
        edge_modbus_gateway_free(gateway);
        return 8;
    }
    if (!edge_modbus_gateway_commit(gateway, "network.map")) {
        edge_modbus_gateway_free(gateway);
        return 3;
    }
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return 7;
    const uint64_t received_at = (uint64_t)now.tv_sec * 1000 + (uint64_t)now.tv_nsec / 1000000;
    for (unsigned i = 0; i < 5; ++i) {
        edge_acquisition_sample sample = {.valid = true, .observed_at_ms = 1760000000123LL};
        sample.device_id[0] = 2; strcpy(sample.element_id, elements[i]);
        if (i == 1) {
            sample.value.which_value = iot_edge_v1_ScalarValue_bool_value_tag;
            sample.value.value.bool_value = true;
        } else if (i == 4) {
            sample.value.which_value = iot_edge_v1_ScalarValue_double_value_tag;
            sample.value.value.double_value = 1.5;
        } else {
            sample.value.which_value = iot_edge_v1_ScalarValue_unsigned_value_tag;
            sample.value.value.unsigned_value = i == 0 ? UINT64_MAX : i == 2 ? 0x1234 : 0x12345678;
        }
        edge_modbus_gateway_update(gateway, platform, &sample, received_at);
    }
    if (config.item_count > 2) {
        edge_derived *derived = edge_derived_create(&config, items[1].item.device.device_id.bytes);
        if (!derived) return 9;
        iot_edge_v1_TelemetryValue input = iot_edge_v1_TelemetryValue_init_zero;
        strcpy(input.element_id, "real");
        input.has_value = strcmp(mode, "derived-failure") != 0;
        input.value.which_value = iot_edge_v1_ScalarValue_double_value_tag;
        input.value.value.double_value = 1.5;
        (void)edge_derived_update(derived, &input, 1, 1760000000123LL);
        for (size_t i = 0; i < edge_derived_count(derived); ++i) {
            const iot_edge_v1_TelemetryValue *value = edge_derived_value(derived, i);
            edge_acquisition_sample sample = {.valid = value->has_value,
                .observed_at_ms = value->sample_time_ms, .value = value->value};
            sample.device_id[0] = 2;
            strcpy(sample.element_id, value->element_id);
            edge_modbus_gateway_update(gateway, platform, &sample, received_at);
        }
        edge_derived_free(derived);
    }
    if (!strcmp(mode, "sorted") || !strcmp(mode, "save-failure")) {
        iot_edge_v1_ModbusGatewayOrder order = iot_edge_v1_ModbusGatewayOrder_init_zero;
        order.expected_digest.size = 32; order.addresses.size = 4;
        order.addresses.bytes[1] = 40; order.addresses.bytes[3] = 20;
        if (!edge_modbus_gateway_digest(gateway, platform, order.expected_digest.bytes)) return 5;
        const bool sorted = !strcmp(mode, "sorted");
        if (edge_modbus_gateway_reorder(gateway, sorted ? "network.map" : "missing/map", platform, &order) != sorted)
            return 6;
    }
    edge_modbus_gateway_server *server = watching ? NULL :
        edge_modbus_gateway_listen(EV_DEFAULT, gateway, "lo", (uint16_t)strtoul(argv[1], NULL, 10));
    if (!watching && !server) {
        edge_modbus_gateway_free(gateway);
        return 4;
    }
    write_fixture writer = {.server = server, .completion_delay = recovering ? 0.2 : 0.01};
    if (writable) {
        writer.journal = fopen("writes.log", "w");
        if (!writer.journal) {
            edge_modbus_gateway_close(server);
            edge_modbus_gateway_free(gateway);
            return 10;
        }
        ev_timer_init(&writer.completion, complete_write, 0, 0);
        writer.completion.data = &writer;
        edge_modbus_gateway_set_writer(server, submit_write, &writer);
    }
    recovery_fixture recovery = {.writer = &writer, .gateway = gateway,
        .port = (uint16_t)strtoul(argv[1], NULL, 10)};
    if (recovering || watching) {
        ev_io_init(&recovery.control, recovery_control, STDIN_FILENO, EV_READ);
        recovery.control.data = &recovery;
        ev_io_start(EV_DEFAULT, &recovery.control);
        if (watching) {
            bool available;
            recovery.watch = edge_network_watch_open(EV_DEFAULT, logical_changed, inventory_changed,
                                                       uplink_recovered, &recovery, &available);
            if (!recovery.watch || available)
                abort();
        } else if (!strcmp(mode, "recover-emfile")) {
            if (!exhaust_fds())
                return 11;
        } else if (!strcmp(mode, "recover-enfile")) {
            injected_accept_error = ENFILE;
        } else if (!strcmp(mode, "recover-enobufs")) {
            injected_accept_error = ENOBUFS;
        } else if (!strcmp(mode, "recover-einval")) {
            injected_accept_error = EINVAL;
        } else {
            return 12;
        }
    }
    puts("READY");
    fflush(stdout);
    ev_run(EV_DEFAULT, 0);
    if (recovering || watching)
        ev_io_stop(EV_DEFAULT, &recovery.control);
    edge_network_watch_close(recovery.watch);
    release_fds();
    if (writer.journal) {
        ev_timer_stop(EV_DEFAULT, &writer.completion);
        fclose(writer.journal);
    }
    edge_modbus_gateway_close(writer.server);
    edge_modbus_gateway_free(gateway);
    return 0;
}
