#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

/* Exercise the production local-command adapter and result consumer without
 * starting remote platform sessions. Unused application sections are discarded. */
#include "edge_app_internal.h"
#include "edge_ws_handlers.h"
#include "edge_acquisition_wire.h"
#include "edge_modbus_gateway_map.h"
#include "edge_sha256.h"
#include "edge_spool_files.h"
#include "edge_util.h"
#include <pb_encode.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef enum { PLC_ONLY, ONE_OUTPUT, TWO_OUTPUTS, DUPLICATE_WORD } point_set;

typedef struct {
    edge_app *app;
    point_set points;
    struct ev_loop *loop;
    int plc_listener, plc_fd;
    uint16_t plc_port, gateway_port;
    uint16_t registers[64];
    bool coil, hold_writes, fail_write, mismatch_write, derived, raw;
    uint8_t input[260], held[260];
    size_t used, held_size;
    unsigned reads, writes, samples, reports, results, derived_samples, derived_failures;
    char directory[64], map_path[96];
    iot_edge_v1_ConfigItem items[9];
    iot_edge_v1_DerivedPointInput derived_inputs[2];
    edge_runtime_config config;
    uint8_t platform[16];
} fixture;

static fixture *current_fixture;
static uint8_t north_unit = 1U;
static bool damage_gateway_listener, block_gateway_bind;
static uint16_t fault_port;
static pid_t main_pid;
extern unsigned *edge_test_io_writes;
static bool block_commit;

ssize_t __real_send(int fd, const void *buffer, size_t size, int flags);
ssize_t __wrap_send(int fd, const void *buffer, size_t size, int flags) {
    if (block_commit && size == acquisition_message_size(16U) &&
        fd == edge_acquisition_event_fd(current_fixture->app->acquisition)) {
        const edge_acquisition_message *message = buffer;
        if (message->type == EDGE_ACQUISITION_CONTROL_EXTERNAL_IO_COMMAND_COMMIT) {
            block_commit = false;
            errno = EAGAIN;
            return -1;
        }
    }
    return __real_send(fd, buffer, size, flags);
}

int __real_bind(int, const struct sockaddr *, socklen_t);
int __real_accept4(int, struct sockaddr *, socklen_t *, int);

int __wrap_bind(int fd, const struct sockaddr *address, socklen_t size) {
    if (block_gateway_bind && size == sizeof(struct sockaddr_in) &&
        address->sa_family == AF_INET &&
        ntohs(((const struct sockaddr_in *)address)->sin_port) == fault_port) {
        errno = EADDRINUSE;
        return -1;
    }
    return __real_bind(fd, address, size);
}

int __wrap_accept4(int fd, struct sockaddr *address, socklen_t *size, int flags) {
    if (damage_gateway_listener) {
        struct sockaddr_in listening;
        socklen_t length = sizeof(listening);
        if (getsockname(fd, (struct sockaddr *)&listening, &length) == 0 &&
            length == sizeof(listening) && listening.sin_family == AF_INET &&
            ntohs(listening.sin_port) == fault_port) {
            damage_gateway_listener = false;
            errno = EBADF;
            return -1;
        }
    }
    return __real_accept4(fd, address, size, flags);
}

static const edge_network_binding lan = {
    .logical_name = "lan", .device = "lo", .up = true, .ifindex = 1,
};
static edge_network_resolved resolve_callback;
static void *resolve_context;

bool edge_network_watch_resolve(edge_network_watch *watch, const char *name,
                                edge_network_resolved callback, void *context) {
    (void)watch;
    assert(!strcmp(name, "lan") && !resolve_callback);
    resolve_callback = callback;
    resolve_context = context;
    return true;
}

static void finish_refresh(void) {
    edge_network_resolved callback = resolve_callback;
    resolve_callback = NULL;
    assert(callback);
    callback(resolve_context, &lan);
}

static bool stall_validation;
bool edge_network_gateway_resolve(const char *name, const edge_network_binding *runtime, char device[33],
                                  char *error, size_t error_size) {
    (void)error; (void)error_size;
    assert(getpid() != main_pid && !strcmp(name, "lan"));
    assert(!runtime || runtime->ifindex == lan.ifindex);
    if (stall_validation) pause();
    strcpy(device, "lo");
    return true;
}

bool edge_network_gateway_migrate(const char *previous, char logical_name[33],
                                  char *error, size_t error_size) {
    (void)error; (void)error_size;
    assert(getpid() != main_pid && !strcmp(previous, "lo"));
    strcpy(logical_name, "lan");
    return true;
}

static uint16_t word(const uint8_t *bytes) {
    return (uint16_t)((uint16_t)bytes[0] << 8U | bytes[1]);
}

static void put_word(uint8_t *bytes, uint16_t value) {
    bytes[0] = (uint8_t)(value >> 8U);
    bytes[1] = (uint8_t)value;
}

static void send_all(int fd, const uint8_t *bytes, size_t size) {
    while (size) {
        const ssize_t sent = send(fd, bytes, size, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR)
            continue;
        assert(sent > 0);
        bytes += (size_t)sent;
        size -= (size_t)sent;
    }
}

static int listener(uint16_t *port) {
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(fd >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(fd, (struct sockaddr *)&address, sizeof(address)) == 0);
    socklen_t size = sizeof(address);
    assert(getsockname(fd, (struct sockaddr *)&address, &size) == 0);
    *port = ntohs(address.sin_port);
    assert(listen(fd, 8) == 0);
    return fd;
}

static void respond_plc(fixture *test, const uint8_t *request, size_t size) {
    const uint8_t function = request[7];
    const uint16_t address = word(request + 8);
    uint8_t response[260];
    memcpy(response, request, 8);
    size_t response_size = 12U;
    if (function == 3U || function == 1U) {
        ++test->reads;
        const uint16_t quantity = word(request + 10);
        if (function == 1U) {
            assert(address == 5U && quantity == 1U);
            response[8] = 1U;
            response[9] = test->coil ? 1U : 0U;
            response_size = 10U;
        } else {
            assert((size_t)address + quantity <= 64U);
            response[8] = (uint8_t)(quantity * 2U);
            for (uint16_t i = 0U; i < quantity; ++i)
                put_word(response + 9U + i * 2U, test->registers[address + i]);
            response_size = 9U + quantity * 2U;
        }
    } else {
        assert(function == 5U || function == 6U || function == 16U);
        ++test->writes;
        if (test->fail_write) {
            test->fail_write = false;
            response[7] |= 0x80U;
            response[8] = 4U;
            response_size = 9U;
        } else if (function == 5U) {
            assert(address == 5U);
            test->coil = word(request + 10) == 0xff00U;
            memcpy(response + 8, request + 8, 4U);
        } else if (function == 6U) {
            assert(address < 64U);
            test->registers[address] = word(request + 10);
            if (test->mismatch_write) {
                test->mismatch_write = false;
                --test->registers[address];
            }
            memcpy(response + 8, request + 8, 4U);
        } else {
            const uint16_t quantity = word(request + 10);
            assert((size_t)address + quantity <= 64U && size == 13U + quantity * 2U);
            for (uint16_t i = 0U; i < quantity; ++i)
                test->registers[address + i] = word(request + 13U + i * 2U);
            memcpy(response + 8, request + 8, 4U);
        }
    }
    put_word(response + 4, (uint16_t)(response_size - 6U));
    send_all(test->plc_fd, response, response_size);
}

static void service_plc(fixture *test) {
    if (test->plc_fd < 0) {
        struct pollfd ready = {.fd = test->plc_listener, .events = POLLIN};
        if (poll(&ready, 1U, 0) > 0) {
            test->plc_fd = accept4(test->plc_listener, NULL, NULL, SOCK_CLOEXEC);
            assert(test->plc_fd >= 0);
        }
    }
    if (test->plc_fd < 0 || test->held_size)
        return;
    const ssize_t received = recv(test->plc_fd, test->input + test->used,
        sizeof(test->input) - test->used, MSG_DONTWAIT);
    if (received < 0) {
        assert(errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
        return;
    }
    if (received == 0) {
        close(test->plc_fd);
        test->plc_fd = -1;
        test->used = 0U;
        return;
    }
    test->used += (size_t)received;
    if (test->used < 6U)
        return;
    const size_t size = 6U + word(test->input + 4);
    assert(size <= sizeof(test->input) && test->used <= size);
    if (test->used != size)
        return;
    const bool writing = test->input[7] == 5U || test->input[7] == 6U || test->input[7] == 16U;
    if (writing && test->hold_writes) {
        memcpy(test->held, test->input, size);
        test->held_size = size;
    } else {
        respond_plc(test, test->input, size);
    }
    test->used = 0U;
}

static void step(fixture *test) {
    ev_run(test->loop, EVRUN_NOWAIT);
    service_plc(test);
    edge_acquisition_tick(test->app->acquisition, edge_monotonic_ms());
    ev_run(test->loop, EVRUN_NOWAIT);
    usleep(1000U);
}

static void spin(fixture *test, unsigned duration_ms) {
    const uint64_t until = edge_monotonic_ms() + duration_ms;
    while (edge_monotonic_ms() < until)
        step(test);
}

static bool store_record(void *context, const uint8_t platform[16],
                          const iot_edge_v1_TelemetryRecord *record) {
    (void)context;
    assert(!memcmp(platform, current_fixture->platform, 16U));
    assert(record->values_count == (current_fixture->raw ? 0U :
        record->derived_update ? 2U :
        record->protocol == iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO ?
            (current_fixture->points == TWO_OUTPUTS ? 2U : 1U) :
        current_fixture->derived ? 6U : current_fixture->points == DUPLICATE_WORD ? 5U : 4U));
    if (current_fixture->raw)
        assert(!record->derived_update && record->raw_payloads_count > 0);
    ++current_fixture->reports;
    return true;
}

static void store_sample(void *context, const uint8_t platform[16],
                           const edge_acquisition_sample *sample) {
    if (sample != NULL) {
        if (!strncmp(sample->element_id, "derived-", 8U)) {
            if (sample->valid) ++current_fixture->derived_samples;
            else ++current_fixture->derived_failures;
        } else {
            assert(sample->valid);
            ++current_fixture->samples;
        }
    }
    edge_gateway_sample(context, platform, sample);
}

static bool store_result(void *context, const uint8_t platform[16],
                          const iot_edge_v1_CommandResult *result) {
    ++current_fixture->results;
    assert(edge_gateway_consume_result(context, platform, result));
    return true; /* Local IDs never enter any platform outbox. */
}

static void id(void *field, unsigned value) {
    const pb_size_t size = 16U;
    memcpy(field, &size, sizeof(size));
    memset((uint8_t *)field + sizeof(size), 0, 16U);
    *((uint8_t *)field + sizeof(size)) = (uint8_t)value;
}

static unsigned pending_count(const fixture *test) {
    return test->app->gateway.pending.active ? 1U : 0U;
}

static void configure_plc(fixture *test, bool short_period, double word_scale) {
    iot_edge_v1_EndpointConfig *endpoint = &test->items[0].item.endpoint;
    test->items[0].kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_ENDPOINT;
    test->items[0].which_item = iot_edge_v1_ConfigItem_endpoint_tag;
    id(&endpoint->endpoint_id, 1U);
    endpoint->enabled = true;
    endpoint->transport = iot_edge_v1_Transport_TRANSPORT_ETHERNET;
    endpoint->mode = iot_edge_v1_LinkMode_LINK_MODE_TCP_CLIENT;
    endpoint->protocol = iot_edge_v1_Protocol_PROTOCOL_MODBUS;
    strcpy(endpoint->ip, "127.0.0.1");
    endpoint->port = test->plc_port;
    iot_edge_v1_DeviceConfig *device = &test->items[1].item.device;
    test->items[1].kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_DEVICE;
    test->items[1].which_item = iot_edge_v1_ConfigItem_device_tag;
    id(&device->device_id, 2U);
    id(&device->endpoint_id, 1U);
    device->enabled = true;
    strcpy(device->device_code, "GATEWAY-WRITE");
    device->protocol = iot_edge_v1_Protocol_PROTOCOL_MODBUS;
    strcpy(device->modbus_mode, "TCP");
    device->modbus_slave_id = 1U;
    device->io_interval_ms = short_period ? 0U : 300000U;
    device->report_interval_sec = short_period ? 3U : 300U;
    const char *names[] = {"readonly", "wide", "word", "flag"};
    const char *types[] = {"UINT16", "UINT32", "UINT16", "BOOL"};
    const uint16_t addresses[] = {10U, 20U, 30U, 5U};
    for (unsigned i = 0U; i < 4U; ++i) {
        test->items[i + 2U].kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_MODBUS_REGISTER;
        test->items[i + 2U].which_item = iot_edge_v1_ConfigItem_modbus_register_tag;
        iot_edge_v1_ModbusRegisterConfig *point = &test->items[i + 2U].item.modbus_register;
        id(&point->device_id, 2U);
        strcpy(point->element_id, names[i]);
        strcpy(point->data_type, types[i]);
        strcpy(point->register_type, i == 3U ? "COIL" : "HOLDING_REGISTER");
        strcpy(point->byte_order, "BIG_ENDIAN");
        point->address = addresses[i];
        point->quantity = i == 1U ? 2U : 1U;
        point->scale = 1.0;
        if (i == 2U) {
            point->scale = word_scale;
            if (word_scale != 1.0) point->decimals = -1;
        }
        point->writable = i != 0U;
    }
}

static void setup(fixture *test, bool short_period, point_set points, bool derived, bool raw,
                   double word_scale) {
    memset(test, 0, sizeof(*test));
    test->points = points;
    const bool external_io = points == ONE_OUTPUT || points == TWO_OUTPUTS;
    test->derived = derived;
    test->raw = raw;
    test->plc_fd = -1;
    test->platform[0] = 3U;
    test->loop = EV_DEFAULT;
    assert(test->loop != NULL);
    test->app = calloc(1U, sizeof(*test->app));
    assert(test->app != NULL);
    test->app->loop = test->loop;
    strcpy(test->directory, "gateway-write-XXXXXX");
    assert(mkdtemp(test->directory) != NULL);
    snprintf(test->map_path, sizeof(test->map_path), "%s/map", test->directory);
    test->plc_listener = listener(&test->plc_port);
    const int reserve = listener(&test->gateway_port);
    close(reserve);
    configure_plc(test, short_period, word_scale);
    if (external_io) {
        test->items[6].kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_EXTERNAL_IO;
        test->items[6].which_item = iot_edge_v1_ConfigItem_external_io_tag;
        iot_edge_v1_ExternalIoPointConfig *point = &test->items[6].item.external_io;
        id(&point->device_id, 2U);
        id(&point->model_id, 4U);
        strcpy(point->point_id, "00000000-0000-4000-8000-000000000004");
        strcpy(point->name, "external output");
        strcpy(point->channel, "do0");
        point->kind = iot_edge_v1_ExternalIoKind_EXTERNAL_IO_DO;
    }
    test->config = (edge_runtime_config){.items = test->items, .item_count = external_io ? 7U : 6U,
        .endpoint_count = 1U, .device_count = 1U, .revision = 1U};
    if (points == TWO_OUTPUTS) {
        test->items[test->config.item_count++] = test->items[6];
        strcpy(test->items[7].item.external_io.channel, "do1");
        strcpy(test->items[7].item.external_io.point_id, "00000000-0000-4000-8000-000000000005");
    } else if (points == DUPLICATE_WORD) {
        test->items[test->config.item_count++] = test->items[4];
        test->items[6].item.modbus_register.address = 40U;
        test->registers[40] = 81U;
    }
    if (derived) {
        for (unsigned i = 0; i < 2; ++i) {
            iot_edge_v1_ConfigItem *item = &test->items[test->config.item_count++];
            item->kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_DERIVED_POINT;
            item->which_item = iot_edge_v1_ConfigItem_derived_point_tag;
            iot_edge_v1_DerivedPointConfig *rule = &item->item.derived_point;
            id(&rule->device_id, 2U);
            strcpy(rule->point_id, i ? "derived-flag" : "derived-number");
            strcpy(rule->name, i ? "派生状态" : "派生数值");
            strcpy(rule->unit, i ? "" : "V");
            strcpy(rule->kind, "expression");
            strcpy(rule->expression, external_io ? (i ? "x != 0" : "x * 2")
                                                 : (i ? "x > 9" : "x / (x - 10)"));
            rule->boolean_result = i != 0;
            rule->max_age_seconds = 1U;
            rule->inputs_count = 1U;
            rule->inputs = &test->derived_inputs[i];
            strcpy(rule->inputs[0].alias, "x");
            strcpy(rule->inputs[0].point_id, external_io
                ? "00000000-0000-4000-8000-000000000004" : "word");
        }
    }
    edge_acquisition_source source = {.platform_id = test->platform, .config = &test->config,
        .external_io = external_io, .raw_telemetry = raw};
    test->app->gateway.map = edge_modbus_gateway_prepare(test->map_path, &source, 1U);
    assert(test->app->gateway.map && edge_modbus_gateway_commit(test->app->gateway.map, test->map_path));
    test->app->gateway.server = edge_modbus_gateway_listen(test->loop, test->app->gateway.map,
        "lo", test->gateway_port);
    assert(test->app->gateway.server != NULL);
    edge_modbus_gateway_set_writer(test->app->gateway.server, edge_gateway_write, test->app);
    current_fixture = test;
    test->app->acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = store_record, .command = store_result, .sample = store_sample,
                      .is_local_command = edge_gateway_owns_result}, .context = test->app,
    });
    assert(test->app->acquisition != NULL);
    char error[256] = {0};
    assert(edge_acquisition_apply_multi(test->app->acquisition, &source, 1U,
        edge_monotonic_ms(), error, sizeof(error)));
    test->registers[10] = 7U;
    test->registers[20] = 0x1122U;
    test->registers[21] = 0x3344U;
    test->registers[30] = 9U;
    assert(edge_acquisition_start(test->app->acquisition, error, sizeof(error)));
    const uint64_t until = edge_monotonic_ms() + 3000U;
    const unsigned initial_samples = points == TWO_OUTPUTS ? 6U : points == PLC_ONLY ? 4U : 5U;
    const unsigned initial_reports = external_io ? 2U : 1U;
    while ((test->samples < initial_samples || test->reports < initial_reports) &&
           edge_monotonic_ms() < until)
        step(test);
    assert(test->samples == initial_samples && test->reads == (points == DUPLICATE_WORD ? 5U : 4U) &&
           test->reports == initial_reports);
}

static void teardown(fixture *test) {
    edge_modbus_gateway_close(test->app->gateway.server);
    test->app->gateway.server = NULL;
    edge_acquisition_destroy(test->app->acquisition);
    edge_gateway_commands_stopped(test->app);
    edge_modbus_gateway_free(test->app->gateway.map);
    if (test->plc_fd >= 0)
        close(test->plc_fd);
    close(test->plc_listener);
    ev_loop_destroy(test->loop);
    assert(unlink(test->map_path) == 0);
    assert(rmdir(test->directory) == 0);
    free(test->app);
}

static int connect_north(fixture *test) {
    const int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(fd >= 0);
    const struct sockaddr_in address = {.sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK), .sin_port = htons(test->gateway_port)};
    assert(connect(fd, (const struct sockaddr *)&address, sizeof(address)) == 0);
    return fd;
}

static void request(int fd, uint16_t transaction, uint8_t function,
                     uint16_t address, uint16_t quantity_or_value,
                     const uint8_t *values, size_t bytes) {
    uint8_t frame[260] = {0};
    put_word(frame, transaction);
    frame[6] = north_unit;
    frame[7] = function;
    put_word(frame + 8, address);
    put_word(frame + 10, quantity_or_value);
    size_t size = 12U;
    if (values != NULL) {
        frame[12] = (uint8_t)bytes;
        memcpy(frame + 13, values, bytes);
        size = 13U + bytes;
    }
    put_word(frame + 4, (uint16_t)(size - 6U));
    send_all(fd, frame, size);
}

static size_t response(fixture *test, int fd, uint16_t transaction, uint8_t bytes[260]) {
    const uint64_t until = edge_monotonic_ms() + 5000U;
    size_t used = 0U;
    while (edge_monotonic_ms() < until) {
        step(test);
        const ssize_t received = recv(fd, bytes + used, 260U - used, MSG_DONTWAIT);
        if (received < 0) {
            assert(errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
            continue;
        }
        assert(received > 0);
        used += (size_t)received;
        if (used >= 6U && used == 6U + word(bytes + 4)) {
            assert(word(bytes) == transaction && bytes[6] == north_unit);
            return used;
        }
    }
    assert(!"northbound response timed out");
    return 0U;
}

static void expect_echo(fixture *test, int fd, uint16_t transaction, uint8_t function,
                         uint16_t address, uint16_t value) {
    uint8_t bytes[260];
    assert(response(test, fd, transaction, bytes) == 12U);
    assert(bytes[7] == function && word(bytes + 8) == address && word(bytes + 10) == value);
}

static void expect_read(fixture *test, int fd, uint16_t transaction,
                         uint16_t address, uint16_t quantity, const uint16_t *expected) {
    request(fd, transaction, 3U, address, quantity, NULL, 0U);
    uint8_t bytes[260];
    assert(response(test, fd, transaction, bytes) == 9U + quantity * 2U);
    assert(bytes[7] == 3U && bytes[8] == quantity * 2U);
    for (uint16_t i = 0U; i < quantity; ++i)
        assert(word(bytes + 9U + i * 2U) == expected[i]);
}

static void wait_held(fixture *test) {
    const uint64_t until = edge_monotonic_ms() + 3000U;
    while (!test->held_size && edge_monotonic_ms() < until)
        step(test);
    assert(test->held_size && pending_count(test) == 1U);
}

static void release_write(fixture *test) {
    assert(test->held_size);
    test->hold_writes = false;
    respond_plc(test, test->held, test->held_size);
    test->held_size = 0U;
}

static void verify_reads_follow_acquisition(void) {
    fixture test;
    setup(&test, true, PLC_ONLY, false, false, 1.0);
    const int north = connect_north(&test);
    const uint16_t original[] = {7U, 0x1122U, 0x3344U, 9U};
    const uint64_t until = edge_monotonic_ms() + 1300U;
    uint16_t transaction = 1U;
    while (edge_monotonic_ms() < until) {
        expect_read(&test, north, transaction++, 0U, 4U, original);
        assert(test.reads == 4U && test.samples == 4U && test.reports == 1U);
        spin(&test, 20U);
    }
    /* Change the real device, not the gateway cache. Only the second configured
     * ordinary scan makes these values visible despite frequent slave reads. */
    test.registers[10] = 8U;
    const uint64_t next_scan = edge_monotonic_ms() + 4000U;
    while ((test.samples < 8U || test.reports < 2U) && edge_monotonic_ms() < next_scan)
        step(&test);
    assert(test.reads == 8U && test.samples == 8U && test.reports == 2U);
    const uint16_t next[] = {8U, 0x1122U, 0x3344U, 9U};
    expect_read(&test, north, transaction, 0U, 4U, next);
    assert(test.reads == 8U);
    close(north);
    teardown(&test);
}

static void verify_write_chain(void) {
    fixture test;
    setup(&test, false, PLC_ONLY, false, false, 1.0);
    int first = connect_north(&test);
    int second = connect_north(&test);
    int reader = connect_north(&test);
    uint8_t bytes[260];

    request(first, 1U, 6U, 0U, 99U, NULL, 0U);
    expect_echo(&test, first, 1U, 6U, 0U, 99U);
    assert(test.writes == 0U && test.registers[10] == 7U);
    const uint16_t readonly[] = {7U};
    expect_read(&test, reader, 2U, 0U, 1U, readonly);
    const uint8_t ignored[] = {0U, 1U, 0U, 2U};
    request(first, 3U, 16U, 100U, 2U, ignored, sizeof(ignored));
    expect_echo(&test, first, 3U, 16U, 100U, 2U);
    assert(test.writes == 0U && pending_count(&test) == 0U);
    const uint8_t malformed[] = {1U, 2U, 3U};
    request(first, 4U, 16U, 1U, 2U, malformed, sizeof(malformed));
    assert(response(&test, first, 4U, bytes) == 9U && bytes[7] == 0x90U && bytes[8] == 3U);
    assert(test.writes == 0U);

    /* Concurrent partial writes must merge with the first command's REAL
     * readback, while another client's reads stay responsive throughout. */
    test.hold_writes = true;
    request(first, 5U, 6U, 1U, 0xaaaaU, NULL, 0U);
    wait_held(&test);
    request(second, 6U, 6U, 2U, 0xbbbbU, NULL, 0U);
    spin(&test, 50U);
    assert(pending_count(&test) == 1U);
    iot_edge_v1_CommandResult foreign = iot_edge_v1_CommandResult_init_zero;
    foreign.command_id.size = foreign.device_id.size = 16U;
    foreign.device_id.bytes[0] = 2U;
    memcpy(foreign.command_id.bytes, test.app->gateway.pending.command_id, 16U);
    foreign.state = iot_edge_v1_CommandState_COMMAND_STATE_SUCCEEDED;
    assert(!edge_gateway_consume_result(test.app, (const uint8_t[16]){9U}, &foreign));
    assert(pending_count(&test) == 1U);
    const uint16_t before[] = {0x1122U, 0x3344U};
    expect_read(&test, reader, 7U, 1U, 2U, before);
    assert(recv(first, bytes, sizeof(bytes), MSG_DONTWAIT) < 0 && errno == EAGAIN);
    release_write(&test);
    expect_echo(&test, first, 5U, 6U, 1U, 0xaaaaU);
    expect_echo(&test, second, 6U, 6U, 2U, 0xbbbbU);
    assert(test.writes == 2U && test.registers[20] == 0xaaaaU && test.registers[21] == 0xbbbbU);
    const uint16_t after[] = {0xaaaaU, 0xbbbbU};
    expect_read(&test, reader, 8U, 1U, 2U, after);
    assert(pending_count(&test) == 0U && test.results == 2U);

    request(first, 9U, 5U, 0U, 0xff00U, NULL, 0U);
    expect_echo(&test, first, 9U, 5U, 0U, 0xff00U);
    assert(test.coil && test.writes == 3U);
    request(reader, 10U, 1U, 0U, 1U, NULL, 0U);
    assert(response(&test, reader, 10U, bytes) == 10U && bytes[9] == 1U);
    const uint8_t clear[] = {0U};
    request(first, 11U, 15U, 0U, 1U, clear, sizeof(clear));
    expect_echo(&test, first, 11U, 15U, 0U, 1U);
    assert(!test.coil && test.writes == 4U);

    test.fail_write = true;
    request(first, 12U, 6U, 3U, 123U, NULL, 0U);
    assert(response(&test, first, 12U, bytes) == 9U && bytes[7] == 0x86U && bytes[8] == 4U);
    assert(test.registers[30] == 9U && pending_count(&test) == 0U);
    const uint16_t unchanged[] = {9U};
    expect_read(&test, reader, 13U, 3U, 1U, unchanged);

    test.mismatch_write = true;
    request(first, 20U, 6U, 3U, 10U, NULL, 0U);
    assert(response(&test, first, 20U, bytes) == 9U && bytes[7] == 0x86U && bytes[8] == 4U);
    assert(test.registers[30] == 9U);
    expect_read(&test, reader, 21U, 3U, 1U, unchanged);

    const uint8_t successful_batch[] = {0xcaU, 0xfeU, 0xbaU, 0xbeU, 0U, 9U};
    const unsigned before_batch = test.writes;
    request(first, 19U, 16U, 1U, 3U, successful_batch, sizeof(successful_batch));
    expect_echo(&test, first, 19U, 16U, 1U, 3U);
    assert(test.writes == before_batch + 2U && test.registers[20] == 0xcafeU &&
        test.registers[21] == 0xbabeU && test.registers[30] == 9U);

    /* A disconnected batch must stop after the already-submitted first point.
     * The newly accepted connection cannot inherit its late acknowledgement. */
    test.hold_writes = true;
    const uint8_t batch[] = {0x12U, 0x34U, 0x56U, 0x78U, 0x99U, 0x99U};
    const unsigned writes_before = test.writes;
    request(first, 14U, 16U, 1U, 3U, batch, sizeof(batch));
    wait_held(&test);
    const struct linger reset = {.l_onoff = 1, .l_linger = 0};
    assert(setsockopt(first, SOL_SOCKET, SO_LINGER, &reset, sizeof(reset)) == 0);
    close(first);
    spin(&test, 30U);
    first = connect_north(&test);
    expect_read(&test, first, 15U, 3U, 1U, unchanged);
    release_write(&test);
    const uint64_t completed = edge_monotonic_ms() + 3000U;
    while (pending_count(&test) && edge_monotonic_ms() < completed)
        step(&test);
    spin(&test, 100U);
    assert(pending_count(&test) == 0U && test.writes == writes_before + 1U);
    assert(test.registers[30] == 9U);
    assert(recv(first, bytes, sizeof(bytes), MSG_DONTWAIT) < 0 && errno == EAGAIN);
    const uint16_t real[] = {0x1234U, 0x5678U};
    expect_read(&test, first, 16U, 1U, 2U, real);

    test.hold_writes = true;
    request(second, 22U, 16U, 1U, 3U, batch, sizeof(batch));
    wait_held(&test);
    request(reader, 25U, 6U, 3U, 123U, NULL, 0U);
    spin(&test, 50U); /* Old-ID write is queued behind the real in-flight write. */
    edge_acquisition_source replacement_source = {.platform_id = test.platform, .config = &test.config};
    edge_modbus_gateway *replacement = edge_modbus_gateway_prepare(test.map_path, &replacement_source, 1U);
    assert(replacement && edge_modbus_gateway_set_unit_id(replacement, 247U));
    const unsigned map_replace_writes = test.writes;
    edge_modbus_gateway_replace(test.app->gateway.server, replacement);
    edge_modbus_gateway_free(test.app->gateway.map);
    test.app->gateway.map = replacement;
    north_unit = 247U;
    close(first); close(second); close(reader);
    first = connect_north(&test);
    second = connect_north(&test);
    reader = connect_north(&test);
    north_unit = 1U;
    request(first, 26U, 6U, 3U, 123U, NULL, 0U);
    north_unit = 247U;
    spin(&test, 50U);
    assert(recv(first, bytes, sizeof(bytes), MSG_DONTWAIT) == 0);
    close(first);
    first = connect_north(&test);
    release_write(&test);
    const uint64_t map_replaced = edge_monotonic_ms() + 3000U;
    while (pending_count(&test) && edge_monotonic_ms() < map_replaced)
        step(&test);
    spin(&test, 100U);
    assert(pending_count(&test) == 0U && test.writes == map_replace_writes + 1U);
    assert(test.registers[30] == 9U);
    expect_read(&test, reader, 23U, 1U, 2U, real);

    /* Destroy/recreate the listening server while a real command is in flight:
     * only its ID survives in the app, never a dangling server/client pointer. */
    test.hold_writes = true;
    request(second, 17U, 16U, 1U, 3U, batch, sizeof(batch));
    wait_held(&test);
    const unsigned replacing_writes = test.writes;
    edge_modbus_gateway_close(test.app->gateway.server);
    test.app->gateway.server = edge_modbus_gateway_listen(test.loop, test.app->gateway.map,
        "lo", test.gateway_port);
    assert(test.app->gateway.server != NULL && pending_count(&test) == 1U);
    edge_modbus_gateway_set_writer(test.app->gateway.server, edge_gateway_write, test.app);
    close(first); close(second); close(reader);
    first = connect_north(&test);
    request(first, 24U, 6U, 2U, 0xffffU, NULL, 0U);
    assert(response(&test, first, 24U, bytes) == 9U && bytes[7] == 0x86U && bytes[8] == 6U);
    assert(pending_count(&test) == 1U);
    release_write(&test);
    const uint64_t replaced = edge_monotonic_ms() + 3000U;
    while (pending_count(&test) && edge_monotonic_ms() < replaced)
        step(&test);
    spin(&test, 100U);
    assert(pending_count(&test) == 0U && test.writes == replacing_writes + 1U);
    assert(test.registers[30] == 9U);
    expect_read(&test, first, 18U, 1U, 2U, real);
    close(first);
    teardown(&test);
    north_unit = 1U;
}

static void verify_external_output_readback(void) {
    fixture test;
    setup(&test, false, ONE_OUTPUT, false, false, 1.0);
    const int north = connect_north(&test);
    /* The protocol Bool is bit 0; the external output is the next dense bit. */
    request(north, 1U, 5U, 1U, 0xff00U, NULL, 0U);
    expect_echo(&test, north, 1U, 5U, 1U, 0xff00U);
    assert(test.writes == 0U && test.results == 1U && pending_count(&test) == 0U);
    uint8_t bytes[260];
    request(north, 2U, 2U, 1U, 1U, NULL, 0U);
    assert(response(&test, north, 2U, bytes) == 10U && bytes[9] == 1U);
    /* The ordinary stub snapshot still says zero. This one is the actual
     * confirmed write readback, not a fabricated optimistic expected value. */
    close(north);
    teardown(&test);
}

static void verify_two_outputs(void) {
    const size_t size = 2U * sizeof(*edge_test_io_writes);
    edge_test_io_writes = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(edge_test_io_writes != MAP_FAILED);
    fixture test;
    setup(&test, false, TWO_OUTPUTS, false, false, 1.0);
    const int north = connect_north(&test);
    block_commit = true;
    request(north, 3U, 15U, 1U, 2U, (const uint8_t[]){3U}, 1U);
    expect_echo(&test, north, 3U, 15U, 1U, 2U);
    assert(!block_commit && test.results == 2U && !pending_count(&test));
    assert(edge_test_io_writes[0] == 1U && edge_test_io_writes[1] == 1U);
    uint8_t bytes[260];
    request(north, 4U, 2U, 1U, 2U, NULL, 0U);
    assert(response(&test, north, 4U, bytes) == 10U && bytes[9] == 3U);
    close(north);
    teardown(&test);
    assert(munmap(edge_test_io_writes, size) == 0);
    edge_test_io_writes = NULL;
}

static void verify_duplicate_word(void) {
    fixture test;
    setup(&test, false, DUPLICATE_WORD, false, false, 1.0);
    const int north = connect_north(&test);
    expect_read(&test, north, 5U, 3U, 1U, (const uint16_t[]){81U});
    /* A valid UINT32 before the ambiguous UINT16 must not be written either. */
    request(north, 6U, 16U, 1U, 3U, (const uint8_t[]){0, 1, 0, 2, 0, 3}, 6U);
    uint8_t bytes[260];
    assert(response(&test, north, 6U, bytes) == 9U && bytes[7] == 0x90U && bytes[8] == 4U);
    iot_edge_v1_CommandRequest command = iot_edge_v1_CommandRequest_init_zero;
    id(&command.command_id, 7U);
    id(&command.device_id, 2U);
    command.has_start_before_ms = true;
    command.values_count = 1U;
    strcpy(command.values[0].element_id, "word");
    command.values[0].has_expected = true;
    command.values[0].expected.which_value = iot_edge_v1_ScalarValue_string_value_tag;
    strcpy(command.values[0].expected.value.string_value, "13");
    char error[128] = {0};
    const uint64_t deadline = edge_monotonic_ms() + 3000U;
    assert(!edge_acquisition_command_for_platform_until(test.app->acquisition, test.platform,
        &command, deadline, deadline, error, sizeof(error)));
    assert(strstr(error, "ambiguous") && !test.writes && !test.results);
    assert(test.registers[30] == 9U && test.registers[40] == 81U);
    close(north);
    teardown(&test);
}

static void verify_derived_gateway(bool raw) {
    fixture test;
    setup(&test, false, PLC_ONLY, true, raw, 1.0);
    const int north = connect_north(&test);
    const uint16_t initial[] = {0xc022, 0, 0, 0}; /* -9.0 */
    expect_read(&test, north, 100U, 4U, 4U, initial);
    uint8_t bytes[260];
    request(north, 101U, 2U, 1U, 1U, NULL, 0U);
    assert(response(&test, north, 101U, bytes) == 10U && !bytes[9]);
    request(north, 102U, 6U, 3U, 11U, NULL, 0U);
    expect_echo(&test, north, 102U, 6U, 3U, 11U);
    const uint16_t updated[] = {0x4026, 0, 0, 0}; /* 11.0 */
    expect_read(&test, north, 103U, 4U, 4U, updated);
    request(north, 104U, 2U, 1U, 1U, NULL, 0U);
    assert(response(&test, north, 104U, bytes) == 10U && bytes[9] == 1U);
    const unsigned writes = test.writes, results = test.results;
    request(north, 105U, 6U, 4U, 0xffffU, NULL, 0U);
    expect_echo(&test, north, 105U, 6U, 4U, 0xffffU);
    request(north, 106U, 5U, 1U, 0U, NULL, 0U);
    expect_echo(&test, north, 106U, 5U, 1U, 0U);
    assert(test.writes == writes && test.results == results);
    expect_read(&test, north, 107U, 4U, 4U, updated);
    request(north, 108U, 6U, 3U, 10U, NULL, 0U);
    expect_echo(&test, north, 108U, 6U, 3U, 10U);
    const uint16_t invalid[] = {0, 0, 0, 0};
    expect_read(&test, north, 109U, 4U, 4U, invalid);
    iot_edge_v1_ModbusGatewayPoint point = iot_edge_v1_ModbusGatewayPoint_init_zero;
    assert(edge_modbus_gateway_describe(test.app->gateway.map, test.platform,
        test.items[1].item.device.device_id.bytes, "derived-number", &point, edge_monotonic_ms()));
    assert(point.quality == 2U && !point.value[0] && test.derived_samples &&
        test.derived_failures && test.writes > writes);
    request(north, 110U, 6U, 3U, 11U, NULL, 0U);
    expect_echo(&test, north, 110U, 6U, 3U, 11U);
    expect_read(&test, north, 111U, 4U, 4U, updated);
    const unsigned reports = test.reports;
    spin(&test, 1300U);
    expect_read(&test, north, 112U, 4U, 4U, invalid);
    request(north, 113U, 2U, 1U, 1U, NULL, 0U);
    assert(response(&test, north, 113U, bytes) == 10U && !bytes[9]);
    assert(!raw || test.reports == reports); /* Local expiry never changes raw frames. */
    close(north);
    teardown(&test);
}

static void verify_derived_external_io(void) {
    fixture test;
    setup(&test, false, ONE_OUTPUT, true, false, 1.0);
    const int north = connect_north(&test);
    const uint16_t initial[] = {0, 0, 0, 0};
    expect_read(&test, north, 120U, 4U, 4U, initial);
    request(north, 121U, 5U, 1U, 0xff00U, NULL, 0U);
    expect_echo(&test, north, 121U, 5U, 1U, 0xff00U);
    const uint16_t readback[] = {0x4000, 0, 0, 0}; /* 2.0 from actual DO readback. */
    expect_read(&test, north, 122U, 4U, 4U, readback);
    uint8_t bytes[260];
    request(north, 123U, 2U, 2U, 1U, NULL, 0U);
    assert(response(&test, north, 123U, bytes) == 10U && bytes[9] == 1U);
    assert(test.writes == 0U && test.results == 1U && test.derived_samples);
    close(north);
    teardown(&test);
}

static void verify_scaled_write_readback(void) {
    fixture test;
    setup(&test, false, PLC_ONLY, false, false, 0.1);
    const int north = connect_north(&test);
    const uint8_t twenty[] = {0x40,0x34,0,0,0,0,0,0};
    request(north, 40U, 16U, 3U, 4U, twenty, sizeof(twenty));
    expect_echo(&test, north, 40U, 16U, 3U, 4U);
    assert(test.writes == 1U && test.registers[30] == 200U);
    const uint16_t twenty_words[] = {0x4034,0,0,0};
    expect_read(&test, north, 41U, 3U, 4U, twenty_words);
    const uint8_t fractional[] = {0x40,0x29,0,0,0,0,0,0};
    request(north, 42U, 16U, 3U, 4U, fractional, sizeof(fractional));
    expect_echo(&test, north, 42U, 16U, 3U, 4U);
    assert(test.writes == 2U && test.registers[30] == 125U);
    const uint16_t fractional_words[] = {0x4029,0,0,0};
    expect_read(&test, north, 43U, 3U, 4U, fractional_words);

    /* A valid first point cannot execute before a later point's conversion
     * error (12.55 is not representable as UINT16 * 0.1) is discovered. */
    const uint8_t invalid_batch[] = {0,0,0,2,0x40,0x29,0x19,0x99,0x99,0x99,0x99,0x9a};
    request(north, 44U, 16U, 1U, 6U, invalid_batch, sizeof(invalid_batch));
    uint8_t bytes[260];
    assert(response(&test, north, 44U, bytes) == 9U && bytes[7] == 0x90U && bytes[8] == 3U);
    assert(test.writes == 2U && test.registers[20] == 0x1122U &&
        test.registers[21] == 0x3344U && test.registers[30] == 125U);

    /* The local adapter still passes raw CommandRequest input unchanged. */
    edge_modbus_gateway_write raw = {0};
    memcpy(raw.platform_id, test.platform, 16U);
    raw.device_id[0] = 2U;
    strcpy(raw.element_id, "word");
    strcpy(raw.value, "250");
    uint8_t command_id[16];
    assert(edge_gateway_write(test.app, &raw, command_id, edge_monotonic_ms() + 3000U) == 0U);
    const uint64_t until = edge_monotonic_ms() + 3000U;
    while (pending_count(&test) && edge_monotonic_ms() < until)
        step(&test);
    assert(pending_count(&test) == 0U && test.writes == 3U && test.registers[30] == 250U);
    const uint16_t raw_readback[] = {0x4039,0,0,0}; /* Engineering 25. */
    expect_read(&test, north, 45U, 3U, 4U, raw_readback);
    close(north);
    teardown(&test);
}

/* Fail the settings commit after map publication and listener preparation. */
static bool save_allowed, interrupt_save, pause_disable;
static unsigned *saves, replies;
static bool *interrupt_order;

_Noreturn void __real__exit(int status);
_Noreturn void __wrap__exit(int status) {
    if (interrupt_order && !status) {
        /* The order writer has finished all cleanup, but hasn't reported
         * successful exit to its parent. Only that fork inherits the hook. */
        assert(getpid() != main_pid && access("map.previous", F_OK) && errno == ENOENT);
        *interrupt_order = true;
        raise(SIGKILL);
    }
    __real__exit(status);
}

bool edge_config_save_modbus_gateway(const edge_gateway_config *config) {
    assert(getpid() != main_pid && !strcmp(config->interface_name, "lan"));
    ++*saves;
    if (pause_disable) {
        assert(!config->enabled);
        sigset_t release;
        sigemptyset(&release);
        sigaddset(&release, SIGUSR2);
        assert(!sigprocmask(SIG_BLOCK, &release, NULL));
        assert(!kill(main_pid, SIGUSR1));
        int signal_number;
        assert(!sigwait(&release, &signal_number) && signal_number == SIGUSR2);
    }
    if (interrupt_save) {
        if (config->port == fault_port)
            _exit(9); /* Killed after map rename but before UCI acknowledgement. */
        return config->port == current_fixture->gateway_port;
    }
    assert(config->port == fault_port);
    return save_allowed;
}

static void finish_gateway_jobs(fixture *test) {
    const edge_gateway *gateway = &test->app->gateway;
    const uint64_t until = edge_monotonic_ms() + 3000U;
    while (edge_gateway_busy(test->app) || edge_task_active(&gateway->csv) ||
           edge_task_active(&gateway->resolution) || edge_task_active(&gateway->page)) {
        assert(edge_monotonic_ms() < until);
        step(test);
    }
}

edge_gateway *edge_app_gateway(edge_app *app) {
    return &app->gateway;
}

struct ev_loop *edge_app_loop(const edge_app *app) {
    return app->loop;
}

edge_ws_buffers *edge_ws_workspace(edge_session *session) {
    return &session->app->messages;
}

iot_edge_v1_Envelope *edge_ws_begin_message(edge_session *session, pb_size_t tag) {
    iot_edge_v1_Envelope *output = &session->app->messages.outbound;
    const uint8_t random[10] = {0};
    assert(edge_protocol_init_envelope(output, session->platform.config->id,
                                       session->identity.enrolled ? session->identity.node_id : NULL,
                                       session->identity.epoch,
                                       ++session->sequence, 0, random));
    output->which_payload = tag;
    return output;
}

void edge_ws_send_result(edge_session *session, const iot_edge_v1_Envelope *output) {
    edge_ws_buffers *workspace = edge_ws_workspace(session);
    size_t size;
    assert(output->which_payload == iot_edge_v1_Envelope_modbus_gateway_result_tag);
    assert(edge_protocol_encode(output, workspace->wire, sizeof(workspace->wire), &size, NULL));
    ++replies;
}

static void disable_paused(struct ev_loop *loop, ev_signal *signal, int events) {
    (void)events;
    ev_signal_stop(loop, signal);
}

static void verify_writes_during_disable(bool succeeds) {
    fixture test;
    setup(&test, false, PLC_ONLY, false, false, 1.0);
    const int original = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(original >= 0 && !chdir(test.directory));
    edge_app *app = test.app;
    edge_session *session = &app->sessions[0];
    session->app = app;
    session->platform.config = &app->config.platforms[0];
    memcpy(app->config.platforms[0].id, test.platform, 16);
    session->identity.epoch = 71;
    session->websocket_open = session->identity.enrolled = true;
    fault_port = test.gateway_port;
    app->config.gateway = (edge_gateway_config){
        .enabled = true, .unit_id = 1, .port = fault_port, .interface_name = "lan",
    };
    iot_edge_v1_ModbusGatewayRequest *input = &app->messages.inbound.payload.modbus_gateway_request;
    input->has_settings = true;
    input->settings.port = fault_port;
    strcpy(input->settings.interface_name, "lan");
    id(&input->request_id, 19);
    const unsigned before = replies;
    save_allowed = succeeds;
    pause_disable = true;
    ev_signal ready;
    ev_signal_init(&ready, disable_paused, SIGUSR1);
    ev_signal_start(test.loop, &ready);
    edge_ws_handle_gateway_request(session, &app->messages.inbound);
    while (ev_is_active(&ready)) {
        assert(edge_task_active(&app->gateway.persistence));
        ev_run(test.loop, EVRUN_ONCE);
    }
    pause_disable = false;

    const int first = connect_north(&test), second = connect_north(&test), reader = connect_north(&test);
    test.hold_writes = true;
    request(first, 1, 6, 1, 0xaaaa, NULL, 0);
    wait_held(&test);
    request(second, 2, 6, 2, 0xbbbb, NULL, 0);
    expect_read(&test, reader, 3, 1, 2, (const uint16_t[]){0x1122, 0x3344});
    release_write(&test);
    expect_echo(&test, first, 1, 6, 1, 0xaaaa);
    expect_echo(&test, second, 2, 6, 2, 0xbbbb);
    assert(test.writes == 2 && test.registers[20] == 0xaaaa && test.registers[21] == 0xbbbb);
    expect_read(&test, reader, 4, 1, 2, (const uint16_t[]){0xaaaa, 0xbbbb});
    assert(replies == before && edge_gateway_busy(app));
    assert(!kill(app->gateway.persistence.child.pid, SIGUSR2));
    finish_gateway_jobs(&test);
    const iot_edge_v1_ModbusGatewayResult *result = &app->messages.outbound.payload.modbus_gateway_result;
    assert(replies == before + 1 && result->success == succeeds && result->request_id.bytes[0] == 19);
    assert(result->settings.enabled == !succeeds && !!app->gateway.server == !succeeds);
    if (!succeeds)
        expect_read(&test, reader, 5, 1, 2, (const uint16_t[]){0xaaaa, 0xbbbb});
    close(first);
    close(second);
    close(reader);
    assert(!fchdir(original));
    close(original);
    teardown(&test);
    save_allowed = false;
}

static void verify_interrupted_order(fixture *test, uint16_t first, uint16_t last) {
    edge_app *app = test->app;
    edge_session *session = &app->sessions[0];
    const uint8_t *platform = session->platform.config->id;
    const unsigned before = replies;
    iot_edge_v1_ModbusGatewayRequest *request = &app->messages.inbound.payload.modbus_gateway_request;
    memset(request, 0, sizeof(*request));
    id(&request->request_id, 9);
    request->has_order = true;
    uint8_t previous[32], live_digest[32], boot_digest[32];
    assert(edge_modbus_gateway_digest(app->gateway.map, platform, previous));
    request->order.expected_digest.size = sizeof(previous);
    memcpy(request->order.expected_digest.bytes, previous, sizeof(previous));
    request->order.addresses.size = 4;
    put_word(request->order.addresses.bytes, last);
    put_word(request->order.addresses.bytes + 2, first);

    /* A FIFO without a reader fences the worker before rename, even when it
     * runs before the parent expires its deadline. No new order was saved. */
    assert(!mkfifo("map.tmp", 0600));
    edge_ws_handle_gateway_request(session, &app->messages.inbound);
    assert(edge_task_active(&app->gateway.persistence));
    ev_invoke(test->loop, &app->gateway.persistence.deadline, EV_TIMER);
    finish_gateway_jobs(test);
    const iot_edge_v1_ModbusGatewayResult *result = &app->messages.outbound.payload.modbus_gateway_result;
    assert(replies == before + 1 && !result->success && !result->order_applied);
    assert(edge_modbus_gateway_digest(app->gateway.map, platform, live_digest));
    assert(!memcmp(previous, live_digest, sizeof(previous)));
    assert(access("map.tmp", F_OK) && errno == ENOENT);

    id(&request->request_id, 12);
    bool *killed = mmap(NULL, sizeof(*killed), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(killed != MAP_FAILED);
    interrupt_order = killed;
    edge_ws_handle_gateway_request(session, &app->messages.inbound);
    interrupt_order = NULL;
    finish_gateway_jobs(test);
    assert(*killed && !munmap(killed, sizeof(*killed)));
    assert(replies == before + 2 && result->success && result->order_applied && result->request_id.bytes[0] == 12);
    edge_acquisition_source source = {.platform_id = platform, .config = &test->config};
    edge_modbus_gateway *boot = edge_gateway_prepare(&source, 1, &app->config.gateway);
    assert(boot && edge_modbus_gateway_digest(boot, platform, boot_digest));
    assert(edge_modbus_gateway_digest(app->gateway.map, platform, live_digest));
    assert(!memcmp(boot_digest, live_digest, 32) && memcmp(live_digest, previous, 32));
    iot_edge_v1_ModbusGatewayPoint point = {0};
    assert(edge_modbus_gateway_describe(boot, platform, (const uint8_t[16]){2},
                                        "word", &point, edge_monotonic_ms()));
    assert(point.address == last);
    edge_modbus_gateway_free(boot);
}

static void verify_pending_pages(fixture *test) {
    edge_app *app = test->app;
    edge_session *session = &app->sessions[0];
    const unsigned before = replies;
    session->identity.enrolled = false;
    session->identity.epoch = 0;
    ++session->connection_generation;
    iot_edge_v1_ModbusGatewayRequest *input = &app->messages.inbound.payload.modbus_gateway_request;
    memset(input, 0, sizeof(*input));
    id(&input->request_id, 10);
    input->include_points = true;
    input->limit = 2;
    edge_ws_handle_gateway_request(session, &app->messages.inbound);
    memset(input, 0, sizeof(*input));
    finish_gateway_jobs(test);
    const iot_edge_v1_ModbusGatewayResult *output = &app->messages.outbound.payload.modbus_gateway_result;
    assert(replies == before + 1 && output->success && output->request_id.bytes[0] == 10);
    assert(output->points_count == 2 && !strcmp(output->points[0].state, "gateway_disabled"));

    id(&input->request_id, 11);
    input->include_points = true;
    edge_ws_handle_gateway_request(session, &app->messages.inbound);
    assert(edge_task_active(&app->gateway.page));
    ++session->connection_generation; /* Reconnected but still pending, same epoch zero. */
    finish_gateway_jobs(test);
    assert(replies == before + 1);
    session->identity.enrolled = true;
    session->identity.epoch = 44;
}

static void verify_deferred_settings(fixture *test, const iot_edge_v1_ModbusGatewaySettings *settings) {
    edge_app *app = test->app;
    edge_session *session = &app->sessions[0];
    session->app = app;
    session->identity.epoch = 42;
    session->websocket_open = session->identity.enrolled = true;
    edge_modbus_gateway_close(app->gateway.server);
    app->gateway.server = NULL;
    app->config.gateway.enabled = false;
    save_allowed = true;
    *saves = replies = 0;
    iot_edge_v1_ModbusGatewayRequest *input =
        &app->messages.inbound.payload.modbus_gateway_request;
    const iot_edge_v1_ModbusGatewayResult *output =
        &app->messages.outbound.payload.modbus_gateway_result;
    input->settings = *settings;
    input->has_settings = true;
    input->include_points = true;
    input->offset = 1;
    input->limit = 2;
    id(&input->request_id, 1);
    edge_ws_handle_gateway_request(session, &app->messages.inbound);
    assert(!*saves && !replies && edge_gateway_busy(app));
    edge_gateway_network_changed(app, true);
    finish_refresh();
    assert(!*saves && !app->gateway.server && replies == 1 && !output->success);
    assert(!edge_gateway_busy(app));

    /* A reconnect cannot authorize a delayed change from an old epoch. */
    input->settings = *settings;
    id(&input->request_id, 2);
    edge_ws_handle_gateway_request(session, &app->messages.inbound);
    finish_refresh();
    ++session->identity.epoch; /* Already in the UCI validation worker. */
    finish_gateway_jobs(test);
    assert(!*saves && !app->gateway.server && replies == 1 && !edge_gateway_busy(app));

    /* Expire validation deterministically, without sleeping for a real UCI
     * timeout. A late exit cannot authorize a save on the next request. */
    id(&input->request_id, 7);
    edge_ws_handle_gateway_request(session, &app->messages.inbound);
    stall_validation = true;
    finish_refresh();
    stall_validation = false;
    ev_invoke(test->loop, &app->gateway.persistence.deadline, EV_TIMER);
    finish_gateway_jobs(test);
    assert(!edge_gateway_busy(app) && !*saves && !app->gateway.server);
    assert(replies == 2 && !output->success && output->request_id.bytes[0] == 7);
    assert(strstr(output->message, "超时"));

    id(&input->request_id, 3);
    edge_ws_handle_gateway_request(session, &app->messages.inbound);
    /* The inbound decoder workspace is reused while lookup is pending. */
    memset(input, 0, sizeof(*input));
    finish_refresh();
    assert(edge_gateway_busy(app) && !app->gateway.server && replies == 2);
    finish_gateway_jobs(test);
    assert(replies == 3 && output->success && output->request_id.bytes[0] == 3);
    assert(output->settings.port == settings->port && output->offset == 1 && output->points_count == 2);
    assert(*saves == 1 && !edge_gateway_busy(app) && edge_modbus_gateway_listening(app->gateway.server));
    assert(!edge_modbus_gateway_dirty(app->gateway.map));
    test->gateway_port = (uint16_t)settings->port;
    const int north = connect_north(test);
    request(north, 1, 3, 0, 1, NULL, 0);
    uint8_t bytes[260];
    assert(response(test, north, 1, bytes) == 11 && bytes[7] == 3);
    close(north);
    assert(!access("map.csv", F_OK));

    /* Reuse the decoder and deliver a new sample while the child owns the
     * sorting transaction. The live order must switch only after its exit. */
    memset(input, 0, sizeof(*input));
    id(&input->request_id, 4);
    input->has_order = true;
    input->order.expected_digest.size = 32;
    const uint8_t *platform = session->platform.config->id;
    assert(edge_modbus_gateway_digest(app->gateway.map, platform, input->order.expected_digest.bytes));
    edge_acquisition_sample sample = {.valid = true};
    sample.device_id[0] = 2;
    strcpy(sample.element_id, "word");
    sample.value.which_value = iot_edge_v1_ScalarValue_unsigned_value_tag;
    sample.value.value.unsigned_value = 93;
    iot_edge_v1_ModbusGatewayPoint first = {0}, last = {0};
    assert(edge_modbus_gateway_describe(app->gateway.map, platform, sample.device_id,
                                        "readonly", &first, edge_monotonic_ms()));
    assert(edge_modbus_gateway_describe(app->gateway.map, platform, sample.device_id,
                                        "word", &last, edge_monotonic_ms()));
    const uint16_t old_last = (uint16_t)last.address;
    input->order.addresses.size = 4;
    put_word(input->order.addresses.bytes, old_last);
    put_word(input->order.addresses.bytes + 2, (uint16_t)first.address);
    edge_ws_handle_gateway_request(session, &app->messages.inbound);
    assert(edge_gateway_busy(app) && replies == 3);
    edge_gateway_sample(app, platform, &sample);
    memset(input, 0, sizeof(*input));
    id(&input->request_id, 5);
    input->has_settings = true;
    input->settings = *settings;
    input->settings.enabled = false;
    edge_ws_handle_gateway_request(session, &app->messages.inbound);
    assert(!output->success && output->request_id.bytes[0] == 5 && edge_gateway_busy(app));
    finish_gateway_jobs(test);
    assert(replies == 5 && output->success && output->order_applied && output->request_id.bytes[0] == 4);
    assert(edge_modbus_gateway_describe(app->gateway.map, platform, sample.device_id,
                                        "word", &last, edge_monotonic_ms()));
    assert(last.address == first.address && !strcmp(last.value, "93") && *saves == 1);
    verify_interrupted_order(test, (uint16_t)first.address, old_last);
    const unsigned before_disable = replies;

    memset(input, 0, sizeof(*input));
    id(&input->request_id, 6);
    input->has_settings = true;
    input->settings = *settings;
    input->settings.enabled = false;
    input->include_points = true;
    input->limit = 2;
    edge_ws_handle_gateway_request(session, &app->messages.inbound);
    assert(edge_gateway_busy(app) && app->gateway.server && replies == before_disable);
    memset(input, 0, sizeof(*input));
    finish_gateway_jobs(test);
    assert(*saves == 2 && replies == before_disable + 1 && output->success && output->request_id.bytes[0] == 6);
    assert(!app->gateway.server && !app->gateway.map && !output->settings.enabled);
    assert(output->points_count == 2 && !strcmp(output->points[0].state, "gateway_disabled"));
    assert(access("map.csv", F_OK) != 0 && errno == ENOENT);
    verify_pending_pages(test);
    const unsigned before_shutdown = replies;

    /* Shutdown can race validation, but must not turn it into a new write. */
    memset(input, 0, sizeof(*input));
    id(&input->request_id, 8);
    input->has_settings = true;
    input->settings = *settings;
    edge_ws_handle_gateway_request(session, &app->messages.inbound);
    finish_refresh();
    app->stopping = true;
    finish_gateway_jobs(test);
    assert(*saves == 2 && replies == before_shutdown && !app->config.gateway.enabled);
    edge_gateway_migrate(app);
    assert(!app->gateway.migrating);
    save_allowed = false;
}

static const char *reject_settings(fixture *test, const iot_edge_v1_ModbusGatewaySettings *settings) {
    edge_app *app = test->app;
    iot_edge_v1_ModbusGatewayRequest *input = &app->messages.inbound.payload.modbus_gateway_request;
    input->settings = *settings;
    input->has_settings = true;
    id(&input->request_id, 17);
    unsigned before = replies;
    edge_ws_handle_gateway_request(&app->sessions[0], &app->messages.inbound);
    finish_refresh();
    assert(edge_gateway_busy(app) && before == replies);
    finish_gateway_jobs(test);
    const iot_edge_v1_ModbusGatewayResult *result = &app->messages.outbound.payload.modbus_gateway_result;
    assert(replies == before + 1 && !result->success && result->request_id.bytes[0] == 17);
    return result->message;
}

static void verify_settings_rollback(void) {
    fixture test;
    setup(&test, false, PLC_ONLY, false, false, 1.0);
    edge_app *app = test.app;
    app->config.gateway.enabled = true;
    app->config.gateway.port = test.gateway_port;
    app->config.gateway.unit_id = 1;
    strcpy(app->config.gateway.interface_name, "lan");
    app->config.platform_count = 1;
    app->sessions[0].app = app;
    app->sessions[0].identity.epoch = 41;
    app->sessions[0].identity.enrolled = app->sessions[0].websocket_open = true;
    app->gateway.network_available = true;
    app->gateway.ifindex = lan.ifindex;
    strcpy(app->gateway.device, "lo");
    /* New identity needs a sorting token, but must not keep it on rejection. */
    app->config.platforms[0].id[0] = 8;
    app->sessions[0].platform.config = &app->config.platforms[0];
    app->sessions[0].platform.runtime_config = test.config;
    int original = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(original >= 0 && chdir(test.directory) == 0);
    struct stat before, after;
    assert(stat("map", &before) == 0);
    int north = connect_north(&test);
    const uint16_t expected[] = {7U};
    expect_read(&test, north, 1U, 0U, 1U, expected);

    int reserve = listener(&fault_port);
    close(reserve);
    iot_edge_v1_ModbusGatewaySettings settings = {.enabled = true, .port = fault_port};
    strcpy(settings.interface_name, "lan");
    block_gateway_bind = true;
    assert(strstr(reject_settings(&test, &settings), "绑定"));
    assert(stat("map", &after) == 0 && after.st_ino == before.st_ino);
    block_gateway_bind = false;
    assert(strstr(reject_settings(&test, &settings), "保存网关配置"));
    assert(stat("map", &after) == 0 && after.st_ino == before.st_ino);
    interrupt_save = true;
    assert(strstr(reject_settings(&test, &settings), "进程异常"));
    interrupt_save = false;
    assert(stat("map", &after) == 0 && after.st_ino == before.st_ino);
    assert(access("map.previous", F_OK) != 0 && errno == ENOENT);
    assert(rename("map", "saved") == 0);
    assert(strstr(reject_settings(&test, &settings), "保存网关配置"));
    assert(access("map", F_OK) != 0 && errno == ENOENT);
    interrupt_save = true;
    assert(strstr(reject_settings(&test, &settings), "进程异常"));
    interrupt_save = false;
    assert(access("map", F_OK) != 0 && errno == ENOENT);
    assert(rename("saved", "map") == 0);
    assert(app->config.gateway.port == test.gateway_port);
    expect_read(&test, north, 2U, 0U, 1U, expected);
    close(north);
    verify_deferred_settings(&test, &settings);
    assert(fchdir(original) == 0);
    close(original);
    teardown(&test);
}

static void verify_same_interface_event_preserves_recovery(void) {
    fixture test;
    setup(&test, false, PLC_ONLY, false, false, 1.0);
    test.app->config.gateway.enabled = true;
    test.app->config.gateway.port = test.gateway_port;
    strcpy(test.app->config.lan_interface, "lo");
    strcpy(test.app->gateway.device, "lo");
    test.app->gateway.ifindex = lan.ifindex;
    save_allowed = true;
    fault_port = test.gateway_port;
    edge_gateway_migrate(test.app);
    edge_gateway_network_changed(test.app, true);
    assert(!resolve_callback && !test.app->config.gateway.interface_name[0]);
    finish_gateway_jobs(&test);
    assert(!strcmp(test.app->config.gateway.interface_name, "lan"));
    finish_refresh();
    finish_gateway_jobs(&test);
    save_allowed = false;
    const int existing = connect_north(&test);
    const uint16_t expected[] = {7U};
    expect_read(&test, existing, 1U, 0U, 1U, expected);

    fault_port = test.gateway_port;
    damage_gateway_listener = true;
    const int trigger = connect_north(&test);
    const uint64_t until = edge_monotonic_ms() + 2000U;
    while (damage_gateway_listener && edge_monotonic_ms() < until)
        step(&test);
    assert(!damage_gateway_listener && !edge_modbus_gateway_listening(test.app->gateway.server));
    close(trigger);

    block_gateway_bind = true;
    edge_gateway_network_changed(test.app, true);
    edge_gateway_network_changed(test.app, true);
    finish_refresh(); /* A change in flight requires one more fresh answer. */
    finish_refresh();
    finish_gateway_jobs(&test);
    expect_read(&test, existing, 2U, 0U, 1U, expected);
    block_gateway_bind = false;
    const uint64_t retry_until = edge_monotonic_ms() + 2000U;
    while (!edge_modbus_gateway_listening(test.app->gateway.server) && edge_monotonic_ms() < retry_until)
        step(&test);
    assert(edge_modbus_gateway_listening(test.app->gateway.server));
    const int reopened = connect_north(&test);
    expect_read(&test, reopened, 3U, 0U, 1U, expected);
    close(reopened);
    close(existing);
    teardown(&test);
}

enum crash_point { NO_CRASH, MAP_RENAMED, ACTIVE_PROMOTED, CHECKPOINT_PUBLISHED };
static enum crash_point crash;

int __real_rename(const char *from, const char *to);
int __wrap_rename(const char *from, const char *to) {
    const int result = __real_rename(from, to);
    if (!result && ((crash == MAP_RENAMED && !strcmp(to, EDGE_GATEWAY_MAP_PATH)) ||
                    (crash == ACTIVE_PROMOTED && strstr(from, "/staging") && strstr(to, "/active")) ||
                    (crash == CHECKPOINT_PUBLISHED && !strncmp(to, EDGE_DTU_CONFIG_ROOT "/",
                                                               sizeof(EDGE_DTU_CONFIG_ROOT)))))
        _exit(74);
    return result;
}

static edge_modbus_gateway *prepare_snapshot_map(fixture *test) {
    const edge_acquisition_source source = {.platform_id = test->platform, .config = &test->config};
    edge_modbus_gateway *map = edge_modbus_gateway_prepare(EDGE_GATEWAY_MAP_PATH, &source, 1);
    assert(map);
    return map;
}

static void publish_snapshot(fixture *test, uint64_t revision, bool dirty, enum crash_point when) {
    const pid_t writer = fork();
    assert(writer >= 0);
    if (!writer) {
        edge_spool spool;
        assert(edge_spool_open(&spool, test->platform, 4096));
        uint8_t wire[EDGENODE_MAX_WS_MESSAGE], hashes[sizeof(test->items) / sizeof(test->items[0]) * 32U];
        const uint32_t count = (uint32_t)test->config.item_count;
        for (uint32_t i = 0; i < count; ++i) {
            iot_edge_v1_ConfigItem *item = &test->items[i];
            item->index = i;
            item->revision = revision;
            pb_ostream_t output = pb_ostream_from_buffer(wire, sizeof(wire));
            assert(pb_encode(&output, iot_edge_v1_ConfigItem_fields, item));
            assert(!edge_sha256(wire, output.bytes_written, item->sha256.bytes, 0));
            item->sha256.size = 32;
            memcpy(hashes + i * 32U, item->sha256.bytes, 32);
        }
        uint8_t digest[32];
        assert(!edge_sha256(hashes, count * 32U, digest, 0));
        assert(edge_spool_config_begin(&spool, revision, count, digest));
        for (uint32_t i = 0; i < count; ++i)
            assert(edge_spool_config_put(&spool, &test->items[i], wire, sizeof(wire)));

        edge_modbus_gateway *map = prepare_snapshot_map(test);
        assert(edge_modbus_gateway_dirty(map) == dirty);
        edge_map_change change;
        crash = when;
        assert(edge_gateway_publish(map, &change, &spool));
        assert(edge_spool_config_persist(&spool, revision, digest));
        edge_gateway_finish(change, true);
        _exit(0);
    }
    int status;
    assert(waitpid(writer, &status, 0) == writer && WIFEXITED(status));
    assert(WEXITSTATUS(status) == (when == NO_CRASH ? 0 : 74));
}

static void restart_snapshot(fixture *test, uint64_t revision) {
    edge_checkpoint *checkpoint = malloc(sizeof(*checkpoint));
    assert(checkpoint);
    assert(edge_spool_read_checkpoint(test->platform, checkpoint, edge_gateway_resolve_checkpoint));
    edge_gateway_discard_backup();
    edge_spool spool;
    assert(edge_spool_open(&spool, test->platform, 4096));
    assert(edge_spool_restore_checkpoint(&spool, checkpoint));
    assert(spool.active_config.revision == revision);
    edge_spool_free(&spool);
    free(checkpoint);
    assert(access("map.previous", F_OK) && errno == ENOENT);
}

static void verify_checkpoint_map_owner(void) {
    fixture test = {.platform = {3}, .plc_port = 502};
    const int original = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    strcpy(test.directory, "gateway-restart-XXXXXX");
    assert(original >= 0 && mkdtemp(test.directory) && !chdir(test.directory));
    configure_plc(&test, false, 1.0);
    test.items[6] = test.items[2]; /* Add "readonly" in the second publication. */
    test.items[2] = (iot_edge_v1_ConfigItem){
        .kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_DTU,
        .which_item = iot_edge_v1_ConfigItem_dtu_tag,
    };
    id(&test.items[2].item.dtu.channel_id, 4);
    test.items[2].item.dtu.north_port = 9000;
    test.config = (edge_runtime_config){.items = test.items, .item_count = 6,
                                        .endpoint_count = 1, .device_count = 1};
    publish_snapshot(&test, 1, true, NO_CRASH);
    test.config.item_count = 7;
    publish_snapshot(&test, 2, true, CHECKPOINT_PUBLISHED);
    /* Retain the exact pair to also exercise a failed cleanup, not just
     * a startup that can unlink the committed transaction's backup. */
    assert(!link("map.previous", "old-map"));
    assert(!link(EDGE_SPOOL_ROOT "/gateway.pending", "old-owner"));
    restart_snapshot(&test, 2);
    edge_modbus_gateway *map = prepare_snapshot_map(&test);
    const uint8_t *device = test.items[1].item.device.device_id.bytes;
    iot_edge_v1_ModbusGatewayPoint reserved = {0};
    assert(!edge_modbus_gateway_dirty(map));
    assert(edge_modbus_gateway_describe(map, test.platform, device, "readonly", &reserved, 1));
    edge_modbus_gateway_free(map);

    test.config.item_count = 6; /* Removal retains the persistent sorting token. */
    publish_snapshot(&test, 3, false, NO_CRASH);
    ++test.items[2].item.dtu.north_port;
    assert(!rename("old-map", "map.previous"));
    assert(!rename("old-owner", EDGE_SPOOL_ROOT "/gateway.pending"));
    publish_snapshot(&test, 4, false, ACTIVE_PROMOTED);
    restart_snapshot(&test, 3);
    test.config.item_count = 7;
    map = prepare_snapshot_map(&test);
    iot_edge_v1_ModbusGatewayPoint restored = {0};
    assert(!edge_modbus_gateway_dirty(map));
    assert(edge_modbus_gateway_describe(map, test.platform, device, "readonly", &restored, 1));
    assert(restored.address == reserved.address);
    edge_modbus_gateway_free(map);

    /* A real uncommitted addition must still be undone on either side of
     * the staging rename, not simply left in the map to mask lost tokens. */
    strcpy(test.items[6].item.modbus_register.element_id, "uncommitted");
    for (enum crash_point when = MAP_RENAMED; when <= ACTIVE_PROMOTED; ++when) {
        publish_snapshot(&test, 4, true, when);
        restart_snapshot(&test, 3);
        map = edge_modbus_gateway_load(EDGE_GATEWAY_MAP_PATH);
        assert(map && edge_gateway_find(map, test.platform, device, "uncommitted") == map->count);
        assert(edge_gateway_find(map, test.platform, device, "readonly") < map->count);
        edge_modbus_gateway_free(map);
    }
    assert(!fchdir(original));
    close(original);
    assert(spool_remove_tree(test.directory));
}

int main(void) {
    main_pid = getpid();
    verify_checkpoint_map_owner();
    saves = mmap(NULL, sizeof(*saves), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(saves != MAP_FAILED);
    verify_settings_rollback();
    verify_writes_during_disable(false);
    verify_writes_during_disable(true);
    verify_same_interface_event_preserves_recovery();
    assert(!munmap(saves, sizeof(*saves)));
    verify_derived_gateway(false);
    verify_derived_gateway(true);
    verify_derived_external_io();
    verify_reads_follow_acquisition();
    verify_scaled_write_readback();
    verify_write_chain();
    verify_external_output_readback();
    verify_two_outputs();
    verify_duplicate_word();
    puts("Modbus gateway acquisition/write integration tests passed");
    return 0;
}
