#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <signal.h>
#include <arpa/inet.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include "edge_sl651.h"
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/syscall.h>

#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/wait.h>

#include "edge_acquisition_internal.h"
#include "edge_acquisition_events.h"
#include "edge_log_store.h"
#include <sys/file.h>
#include "edge_acquisition_driver.h"
#include "edge_acquisition_ipc.h"
#include "edge_acquisition_wire.h"
#include "edge_process.h"
#include "edge_protocol.h"
#include "edge_util.h"

static bool entropy_unavailable;

ssize_t getrandom(void *buffer, size_t size, unsigned int flags) {
    if (entropy_unavailable) {
        errno = EAGAIN;
        return -1;
    }
    return (ssize_t)syscall(SYS_getrandom, buffer, size, flags);
}

static uint64_t monotonic_ms(void) {
    struct timespec value;
    assert(clock_gettime(CLOCK_MONOTONIC, &value) == 0);
    return (uint64_t)value.tv_sec * 1000U + (uint64_t)value.tv_nsec / 1000000U;
}

static void set_id(void *field, const uint8_t id[16]) {
    const pb_size_t size = 16U;
    memcpy(field, &size, sizeof(size));
    memcpy((uint8_t *)field + sizeof(size), id, 16U);
}


static void receive_modbus_request(int fd, uint8_t request[12]);

static unsigned gateway_samples;
static void gateway_sample(void *context, const uint8_t platform[16], const edge_acquisition_sample *sample) {
    (void)context; (void)platform;
    if (sample && sample->valid) {
        assert(sample->element_id[0] && sample->observed_at_ms > 0);
        ++gateway_samples;
    }
}

static bool raw_fixture;
extern int64_t edge_test_io_ai_microamps;
extern bool edge_test_io_change, edge_test_io_legacy;

static bool telemetry(void *context, const uint8_t platform_id[16],
                      const iot_edge_v1_TelemetryRecord *record) {
    (void)context;
    (void)platform_id;
    (void)record;
    return true;
}

static bool command(void *context, const uint8_t platform_id[16],
                    const iot_edge_v1_CommandResult *result) {
    (void)context;
    (void)platform_id;
    (void)result;
    return true;
}

static edge_runtime_config make_config(iot_edge_v1_ConfigItem values[3]) {
    const uint8_t endpoint_id[16] = {1U};
    const uint8_t device_id[16] = {2U};
    values[0] = (iot_edge_v1_ConfigItem)iot_edge_v1_ConfigItem_init_zero;
    values[0].kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_ENDPOINT;
    values[0].which_item = iot_edge_v1_ConfigItem_endpoint_tag;
    set_id(&values[0].item.endpoint.endpoint_id, endpoint_id);
    edge_copy_text(values[0].item.endpoint.name, sizeof(values[0].item.endpoint.name), "offline endpoint");
    values[0].item.endpoint.transport = iot_edge_v1_Transport_TRANSPORT_ETHERNET;
    values[0].item.endpoint.mode = iot_edge_v1_LinkMode_LINK_MODE_TCP_CLIENT;
    values[0].item.endpoint.protocol = iot_edge_v1_Protocol_PROTOCOL_MODBUS;
    edge_copy_text(values[0].item.endpoint.ip, sizeof(values[0].item.endpoint.ip), "127.0.0.1");
    values[0].item.endpoint.port = 1U;
    values[0].item.endpoint.enabled = true;

    values[1] = (iot_edge_v1_ConfigItem)iot_edge_v1_ConfigItem_init_zero;
    values[1].kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_DEVICE;
    values[1].which_item = iot_edge_v1_ConfigItem_device_tag;
    set_id(&values[1].item.device.device_id, device_id);
    set_id(&values[1].item.device.endpoint_id, endpoint_id);
    edge_copy_text(values[1].item.device.device_code, sizeof(values[1].item.device.device_code), "OFFLINE01");
    values[1].item.device.protocol = iot_edge_v1_Protocol_PROTOCOL_MODBUS;
    values[1].item.device.io_interval_ms = 1000U;
    values[1].item.device.report_interval_sec = 5U;
    values[1].item.device.modbus_slave_id = 1U;
    edge_copy_text(values[1].item.device.modbus_mode, sizeof(values[1].item.device.modbus_mode), "TCP");
    values[1].item.device.enabled = true;

    values[2] = (iot_edge_v1_ConfigItem)iot_edge_v1_ConfigItem_init_zero;
    values[2].kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_MODBUS_REGISTER;
    values[2].which_item = iot_edge_v1_ConfigItem_modbus_register_tag;
    set_id(&values[2].item.modbus_register.device_id, device_id);
    edge_copy_text(values[2].item.modbus_register.element_id, sizeof(values[2].item.modbus_register.element_id), "holding-1");
    edge_copy_text(values[2].item.modbus_register.register_type, sizeof(values[2].item.modbus_register.register_type), "HOLDING_REGISTER");
    edge_copy_text(values[2].item.modbus_register.data_type, sizeof(values[2].item.modbus_register.data_type), "UINT16");
    edge_copy_text(values[2].item.modbus_register.byte_order, sizeof(values[2].item.modbus_register.byte_order), "BIG_ENDIAN");
    values[2].item.modbus_register.quantity = 1U;
    values[2].item.modbus_register.scale = 1.0;

    return (edge_runtime_config){
        .revision = 1U,
        .items = values,
        .item_count = 3U,
        .endpoint_count = 1U,
        .device_count = 1U,
    };
}

/* This fixture has no default libev loop to reap children after teardown. */
static void destroy_fixture(edge_acquisition *runtime) {
    pid_t child = edge_acquisition_child(runtime);
    const int fd = child > 0 ? edge_process_pidfd_open(child) : -1;
    edge_acquisition_destroy(runtime);
    if (child > 0) {
        assert(fd >= 0 && edge_process_wait_readable(fd, monotonic_ms() + 3000U) == 1);
        close(fd);
        assert(edge_process_reap_nonblock(&child));
    }
}

static void stop_worker(edge_acquisition *acquisition) {
    const int child = edge_acquisition_child(acquisition);
    const int fd = child > 0 ? edge_process_pidfd_open(child) : -1;
    edge_acquisition_retire(acquisition, monotonic_ms());
    if (child > 0) {
        assert(fd >= 0 && edge_process_wait_readable(fd, monotonic_ms() + 3000U) == 1);
        close(fd);
    }
    edge_acquisition_tick(acquisition, monotonic_ms());
    assert(!edge_acquisition_child(acquisition));
}

static void wait_for_status(edge_acquisition *acquisition) {
    const int fd = edge_acquisition_event_fd(acquisition);
    assert(fd >= 0);
    struct pollfd descriptor = {.fd = fd, .events = POLLIN};
    assert(poll(&descriptor, 1U, 3000) == 1);
    edge_acquisition_tick(acquisition, monotonic_ms());
    iot_edge_v1_DeviceStatusReport report =
        iot_edge_v1_DeviceStatusReport_init_zero;
    edge_acquisition_status(acquisition, &report);
    assert(report.devices_count == 1U);
    assert(report.devices[0].device_id.size == 16U);
    assert(report.devices[0].device_id.bytes[0] == 2U);
    assert(strcmp(report.devices[0].state, "reconnecting") == 0);
}

static void make_serial_config(iot_edge_v1_ConfigItem values[3], uint32_t baud_rate) {
    (void)make_config(values);
    iot_edge_v1_EndpointConfig *endpoint = &values[0].item.endpoint;
    endpoint->transport = iot_edge_v1_Transport_TRANSPORT_SERIAL;
    endpoint->mode = iot_edge_v1_LinkMode_LINK_MODE_SERIAL;
    endpoint->has_serial = true;
    edge_copy_text(endpoint->serial.channel, sizeof(endpoint->serial.channel), "/dev/ttyS1");
    endpoint->serial.baud_rate = baud_rate;
    endpoint->serial.data_bits = 8U;
    endpoint->serial.stop_bits = 1U;
    edge_copy_text(endpoint->serial.parity, sizeof(endpoint->serial.parity), "none");
    edge_copy_text(values[1].item.device.modbus_mode, sizeof(values[1].item.device.modbus_mode), "RTU");
}

static void verify_shared_resources(void) {
    iot_edge_v1_ConfigItem items[4][3];
    edge_runtime_config configs[4];
    configs[0] = make_config(items[0]);
    configs[1] = make_config(items[1]);
    items[0][0].item.endpoint.mode = iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER;
    items[1][0].item.endpoint.mode = iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER;
    items[0][0].item.endpoint.port = 35000U;
    items[1][0].item.endpoint.port = 35000U;
    edge_copy_text(items[0][0].item.endpoint.ip, sizeof(items[0][0].item.endpoint.ip), "0.0.0.0");
    edge_copy_text(items[1][0].item.endpoint.ip, sizeof(items[1][0].item.endpoint.ip), "127.0.0.1");
    make_serial_config(items[2], 9600U);
    make_serial_config(items[3], 115200U);
    configs[2] = (edge_runtime_config){
        .revision = 1U, .items = items[2], .item_count = 3U,
        .endpoint_count = 1U, .device_count = 1U};
    configs[3] = (edge_runtime_config){
        .revision = 1U, .items = items[3], .item_count = 3U,
        .endpoint_count = 1U, .device_count = 1U};
    uint8_t platform_ids[4][16] = {{1U}, {2U}, {3U}, {4U}};
    edge_acquisition_source sources[4];
    for (size_t index = 0U; index < 4U; ++index) {
        sources[index] = (edge_acquisition_source){
            .platform_id = platform_ids[index],
            .priority = (uint16_t)(100U - index),
            .bootstrap = index == 0U,
            .config = &configs[index],
        };
    }
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = command},
    });
    assert(acquisition != NULL);
    char error[256] = {0};
    assert(edge_acquisition_apply_multi(acquisition, sources, 4U, monotonic_ms(),
                                        error, sizeof(error)));
    assert(edge_acquisition_device_count(acquisition) == 4U);
    assert(edge_acquisition_resource_count(acquisition) == 2U);
    destroy_fixture(acquisition);
}

static bool sl651_allow_report, sl651_allow_command, sl651_expect_failure;
static bool sl651_last_ack_missing;
static unsigned sl651_reports, sl651_results, sl651_images;
static unsigned sl651_raw_frames;
static bool sl651_store_report(void *context, const uint8_t platform[16], const iot_edge_v1_TelemetryRecord *record) {
    (void)context; (void)platform;
    assert(record->configuration_sha256.size == (raw_fixture ? 32U : 0U));
    assert(record->protocol == iot_edge_v1_Protocol_PROTOCOL_SL651);
    assert(record->report_id.size == 16 && record->part_count >= (raw_fixture ? 1U : 2U) && record->part_index < record->part_count);
    if (record->raw_payloads_count) {
        assert(record->values_count == 0);
        if (raw_fixture) {
            assert(record->raw_requests_count == record->raw_payloads_count);
            for (pb_size_t i = 0; i < record->raw_requests_count; ++i) {
                const pb_bytes_array_t *request = record->raw_requests[i];
                if (!strcmp(record->function_code, "4C") && i == 0) {
                    assert(request->size == 27 && request->bytes[10] == 0x4C && request->bytes[24] == 5);
                } else assert(request->size == 0);
            }
            if (!strcmp(record->function_code, "36")) ++sl651_images;
            else ++sl651_reports;
        }
        for (pb_size_t index = 0; index < record->raw_payloads_count; ++index) {
            edge_sl651_frame frame;
            assert(edge_sl651_parse(record->raw_payloads[index]->bytes,
                                     record->raw_payloads[index]->size, &frame));
            if (frame.total)
                assert(frame.sequence == index + 1);
            ++sl651_raw_frames;
        }
        return sl651_allow_report;
    }
    assert(record->values_count == 1);
    if (!strcmp(record->function_code, "36")) {
        assert(!record->values[0].has_value && record->values[0].encoded_value);
        assert(!strcmp(record->values[0].encoding, "JPEG"));
        assert(record->values[0].encoded_value->size == 8192 &&
               record->values[0].encoded_value->bytes[0] == 0xFF &&
               record->values[0].encoded_value->bytes[8191] == 0xD9);
        ++sl651_images;
    } else assert(record->values[0].has_value && record->values[0].value.which_value == iot_edge_v1_ScalarValue_double_value_tag);
    ++sl651_reports; return sl651_allow_report;
}
static bool sl651_store_command(void *context, const uint8_t platform[16], const iot_edge_v1_CommandResult *result) {
    (void)context; (void)platform;
    assert(result->state == (sl651_expect_failure
        ? iot_edge_v1_CommandState_COMMAND_STATE_FAILED
        : iot_edge_v1_CommandState_COMMAND_STATE_SUCCEEDED));
    sl651_last_ack_missing = result->write_ack_missing;
    ++sl651_results; return sl651_allow_command;
}
static void sl651_pump(edge_acquisition *acquisition, unsigned milliseconds) {
    uint64_t until = monotonic_ms() + milliseconds;
    while (monotonic_ms() < until) { edge_acquisition_tick(acquisition, monotonic_ms()); usleep(10000); }
}
static ssize_t sl651_read(edge_acquisition *acquisition, int fd, uint8_t *bytes, size_t capacity) {
    uint64_t until = monotonic_ms() + 6000;
    while (monotonic_ms() < until) {
        edge_acquisition_tick(acquisition, monotonic_ms());
        struct pollfd ready = {.fd = fd, .events = POLLIN};
        if (poll(&ready, 1, 10) > 0) return read(fd, bytes, capacity);
    }
    return -1;
}
static void sl651_send_report(int fd, uint8_t function, uint8_t serial, uint8_t ending) {
    uint8_t bytes[] = {0x7E,0x7E,1,0,0,0,0,1,0,0,0,0,10,2,0,0,0x24,1,2,3,4,5,0x12,0x34,3,0,0};
    bytes[10] = function; bytes[15] = serial; bytes[sizeof(bytes) - 3U] = ending;
    uint16_t crc = edge_sl651_crc(bytes, sizeof(bytes) - 2);
    bytes[sizeof(bytes)-2] = (uint8_t)(crc >> 8U); bytes[sizeof(bytes)-1] = (uint8_t)crc;
    assert(write(fd, bytes, sizeof(bytes)) == (ssize_t)sizeof(bytes));
}
static edge_runtime_config make_sl651_config(iot_edge_v1_ConfigItem values[5], uint16_t port, unsigned mode) {
    edge_runtime_config config = make_config(values);
    values[0].item.endpoint.protocol = iot_edge_v1_Protocol_PROTOCOL_SL651;
    values[0].item.endpoint.mode = iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER;
    values[0].item.endpoint.port = port;
    values[1].item.device.protocol = iot_edge_v1_Protocol_PROTOCOL_SL651;
    values[1].item.device.sl651_response_mode = mode;
    strcpy(values[1].item.device.device_code, "0000000001"); strcpy(values[1].item.device.timezone, "+08:00");
    values[2] = (iot_edge_v1_ConfigItem)iot_edge_v1_ConfigItem_init_zero;
    values[2].kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_SL651_ELEMENT;
    values[2].which_item = iot_edge_v1_ConfigItem_sl651_element_tag;
    iot_edge_v1_Sl651ElementConfig *element = &values[2].item.sl651_element;
    const uint8_t device_id[16] = {2}; set_id(&element->device_id, device_id);
    strcpy(element->element_id, "water"); strcpy(element->function_code, "32"); strcpy(element->encoding, "BCD");
    element->fixed_position = true; element->byte_offset = 8; element->length = 2; element->digits = 2;
    values[3] = values[2]; strcpy(values[3].item.sl651_element.element_id, "write");
    strcpy(values[3].item.sl651_element.function_code, "4C"); values[3].item.sl651_element.writable = true;
    values[4] = values[2];
    strcpy(values[4].item.sl651_element.element_id, "image");
    strcpy(values[4].item.sl651_element.function_code, "36");
    strcpy(values[4].item.sl651_element.encoding, "JPEG");
    values[4].item.sl651_element.fixed_position = false;
    values[4].item.sl651_element.length = 0;
    values[4].item.sl651_element.guide.size = 2;
    memset(values[4].item.sl651_element.guide.bytes, 0xF3, 2);
    config.item_count = 5;
    return config;
}

typedef struct {
    uint8_t report_id[16], raw_record_id[16], packet_id[16];
    unsigned values, raw, rejected;
    bool accept_raw;
} sl651_link_fixture;

static bool sl651_link_record(void *context, const uint8_t platform[16],
                              const iot_edge_v1_TelemetryRecord *record) {
    (void)platform;
    sl651_link_fixture *fixture = context;
    assert(record->part_count == 2 && record->report_id.size == 16 && record->record_id.size == 16);
    if (!record->part_index) {
        assert(record->values_count == 1 && ++fixture->values == 1);
        memcpy(fixture->report_id, record->report_id.bytes, 16);
        return true;
    }
    assert(record->part_index == 1 && record->raw_packet_ids_count == 1);
    assert(record->raw_packet_ids[0]->size == 16 && !memcmp(fixture->report_id, record->report_id.bytes, 16));
    if (!fixture->raw++) {
        memcpy(fixture->raw_record_id, record->record_id.bytes, 16);
        memcpy(fixture->packet_id, record->raw_packet_ids[0]->bytes, 16);
    } else {
        assert(!memcmp(fixture->raw_record_id, record->record_id.bytes, 16));
        assert(!memcmp(fixture->packet_id, record->raw_packet_ids[0]->bytes, 16));
    }
    return fixture->accept_raw;
}

static bool sl651_link_command(void *context, const uint8_t platform[16],
                               const iot_edge_v1_CommandResult *result) {
    (void)platform;
    sl651_link_fixture *fixture = context;
    assert(result->state == iot_edge_v1_CommandState_COMMAND_STATE_REJECTED);
    assert(!result->write_ack_missing && strstr(result->message, "SL651"));
    ++fixture->rejected;
    return true;
}

static void sl651_link_event(edge_acquisition_device *device, bool up) {
    struct {
        struct nlmsghdr header;
        struct ifinfomsg info;
        struct rtattr name;
        char interface[4];
    } event = {
        .header = {.nlmsg_type = RTM_NEWLINK, .nlmsg_len = sizeof(event)},
        .info = {.ifi_flags = up ? IFF_RUNNING : 0U},
        .name = {.rta_type = IFLA_IFNAME, .rta_len = RTA_LENGTH(sizeof(event.interface))},
        .interface = "lo",
    };
    int fds[2];
    assert(socketpair(AF_UNIX, SOCK_DGRAM, 0, fds) == 0);
    assert(send(fds[0], &event, sizeof(event), 0) == (ssize_t)sizeof(event));
    edge_acq_drain_link_events(device, 1, fds[1]);
    assert(device->link_state_known && device->link_up == up);
    close(fds[0]);
    close(fds[1]);
}

static void verify_sl651_link_loss(unsigned mode) {
    sl651_link_fixture fixture = {0};
    edge_acquisition *parent = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = sl651_link_record, .command = sl651_link_command}, .context = &fixture,
    });
    edge_acquisition *worker = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = command},
    });
    assert(parent && worker);
    iot_edge_v1_ConfigItem items[5];
    edge_runtime_config config = make_sl651_config(items, 12345, mode);
    strcpy(items[0].item.endpoint.interface_name, "lo");
    char error[256] = {0};
    const uint64_t now = monotonic_ms();
    assert(edge_acquisition_apply(worker, &config, now, error, sizeof(error)));
    int ipc[2], station[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, ipc) == 0);
    parent->worker_fd = ipc[0];
    worker->worker_fd = ipc[1];
    edge_acq_ipc_bind_worker(worker);
    edge_acquisition_device *device = &worker->devices[0];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, station) == 0);
    device->link->fd = station[0];
    sl651_send_report(station[1], 0x32, 1, 3);
    edge_acq_sl651_ready(device, POLLIN, now);
    bool stop = false;
    assert(edge_acq_ipc_drain_events(parent) && fixture.values == 1 && fixture.raw == 1);
    assert(edge_acq_ipc_control(worker, &stop)); /* Only the values reached the outbox. */
    sl651_link_event(device, false);
    assert(device->link->fd == -1);
    close(station[1]);
    sl651_link_event(device, true);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, station) == 0);
    device->link->fd = station[0];
    fixture.accept_raw = true;
    device->driver->tick(device, now + 3000);
    assert(edge_acq_ipc_drain_events(parent) && fixture.values == 1 && fixture.raw == 2);
    assert(edge_acq_ipc_control(worker, &stop));
    uint8_t bytes[64];
    assert(recv(station[1], bytes, sizeof(bytes), MSG_DONTWAIT) < 0 && errno == EAGAIN);

    fixture = (sl651_link_fixture){.accept_raw = true};
    sl651_send_report(station[1], 0x32, 2, 3);
    edge_acq_sl651_ready(device, POLLIN, now + 6000);
    assert(edge_acq_ipc_drain_events(parent) && fixture.values == 1 && fixture.raw == 1);
    assert(edge_acq_ipc_control(worker, &stop) && edge_acq_ipc_control(worker, &stop));
    if (mode == 2) {
        assert(recv(station[1], bytes, sizeof(bytes), MSG_DONTWAIT) == 25 && bytes[15] == 2);
        iot_edge_v1_CommandRequest request = iot_edge_v1_CommandRequest_init_zero;
        set_id(&request.device_id, device->config->device_id.bytes);
        request.has_start_before_ms = true;
        request.values_count = 1;
        strcpy(request.values[0].element_id, "write");
        const edge_acq_command input = {
            .request = &request, .platform_id = device->platform_id,
            .start_before_monotonic_ms = now + 30000U, .mapping_valid_until_monotonic_ms = UINT64_MAX,
            .command_clock_generation = command_clock_current_generation(worker, device->platform_id),
        };
        for (uint8_t i = 1; i <= 2; ++i) {
            set_id(&request.command_id, (uint8_t[16]){i});
            if (i == 1) {
                /* A populated scalar is not present without has_expected. */
                request.values[0].expected.kind = iot_edge_v1_ValueKind_VALUE_STRING;
                request.values[0].expected.which_value = iot_edge_v1_ScalarValue_string_value_tag;
                strcpy(request.values[0].expected.value.string_value, "12.34");
            } else {
                request.values[0].has_expected = true;
                scalar_double(&request.values[0].expected, 1.0);
            }
            assert(edge_acq_ipc_command(parent, &input, error, sizeof(error)));
            assert(edge_acq_ipc_control(worker, &stop));
            assert(edge_acq_ipc_drain_events(parent) && fixture.rejected == i);
        }
    }
    assert(recv(station[1], bytes, sizeof(bytes), MSG_DONTWAIT) < 0 && errno == EAGAIN);
    close(station[1]);
    close_fd(&parent->worker_fd);
    close_fd(&worker->worker_fd);
    edge_acquisition_destroy(worker);
    edge_acquisition_destroy(parent);
}

#include "edge_acquisition_sl651_test.inc"

static void verify_sl651_commit(void) {
    gateway_samples = 0;
    sl651_allow_report = sl651_allow_command = false;
    sl651_reports = sl651_results = sl651_images = sl651_raw_frames = 0;
    int reservation = socket(AF_INET, SOCK_STREAM, 0); assert(reservation >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(reservation, (struct sockaddr *)&address, sizeof(address)) == 0);
    socklen_t address_size = sizeof(address); assert(getsockname(reservation, (struct sockaddr *)&address, &address_size) == 0);
    iot_edge_v1_ConfigItem values[5];
    edge_runtime_config config = make_sl651_config(values, ntohs(address.sin_port), 2);
    const uint8_t *device_id = values[1].item.device.device_id.bytes;
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = sl651_store_report, .command = sl651_store_command, .sample = gateway_sample},
    }); assert(acquisition);
    char error[256] = {0}; assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(), error, sizeof(error)));
    const uint8_t platform[16] = {0};
    assert(edge_acquisition_set_raw_telemetry(acquisition, platform, raw_fixture));
    close(reservation); assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    int fd = -1;
    for (unsigned attempt = 0; attempt < 60; ++attempt) {
        fd = socket(AF_INET, SOCK_STREAM, 0); assert(fd >= 0);
        if (connect(fd, (struct sockaddr *)&address, sizeof(address)) == 0) break;
        close(fd); fd = -1; sl651_pump(acquisition, 100);
    }
    assert(fd >= 0); sl651_send_report(fd, 0x32, 1, 3);
    uint64_t until = monotonic_ms() + 5000;
    while (!sl651_reports && monotonic_ms() < until) sl651_pump(acquisition, 20);
    assert(sl651_reports && gateway_samples); struct pollfd ready = {.fd = fd, .events = POLLIN};
    assert(poll(&ready, 1, 100) == 0); // IPC delivery alone must never confirm M2.
    sl651_allow_report = true; uint8_t bytes[128]; ssize_t n = sl651_read(acquisition, fd, bytes, sizeof(bytes));
    assert(n >= 25 && bytes[n-3] == 4 && bytes[15] == 1);
    iot_edge_v1_CommandRequest request = iot_edge_v1_CommandRequest_init_zero;
    const uint8_t command_id[16] = {9}; set_id(&request.command_id, command_id); set_id(&request.device_id, device_id);
    request.values_count = 1; strcpy(request.values[0].element_id, "write"); request.values[0].has_expected = true;
    request.values[0].expected.kind = iot_edge_v1_ValueKind_VALUE_STRING;
    request.values[0].expected.which_value = iot_edge_v1_ScalarValue_string_value_tag;
    strcpy(request.values[0].expected.value.string_value, "12.34"); request.timeout_ms = 10000;
    request.has_start_before_ms = true; request.start_before_ms = 1;
    const uint8_t platform_id[16] = {0};
    assert(edge_acquisition_command_for_platform_until(acquisition, platform_id,
        &request, monotonic_ms() + 30000U, UINT64_MAX, error, sizeof(error)));
    n = sl651_read(acquisition, fd, bytes, sizeof(bytes)); assert(n == 27 && bytes[n-3] == 5 && bytes[14] == 0 && bytes[15] == 0 && bytes[22] == 0x12);
    sl651_send_report(fd, 0x4C, 2, 3); until = monotonic_ms() + 5000;
    while (!sl651_results && monotonic_ms() < until) sl651_pump(acquisition, 20);
    assert(sl651_results && poll(&ready, 1, 100) == 0);
    sl651_allow_command = true; n = sl651_read(acquisition, fd, bytes, sizeof(bytes)); assert(n >= 25 && bytes[n-3] == 4 && bytes[15] == 2);

    const unsigned prior_results = sl651_results;
    const uint8_t continuous_command_id[16] = {10};
    set_id(&request.command_id, continuous_command_id);
    request.timeout_ms = 100U;
    const uint64_t continuous_start = monotonic_ms();
    assert(edge_acquisition_command_for_platform_until(
        acquisition, platform_id, &request, continuous_start + 30000U,
        continuous_start + 30000U, error, sizeof(error)));
    n = sl651_read(acquisition, fd, bytes, sizeof(bytes));
    assert(n == 27 && bytes[n - 3] == 5 && bytes[10] == 0x4C);
    sl651_send_report(fd, 0x4C, 3, 0x17);
    n = sl651_read(acquisition, fd, bytes, sizeof(bytes));
    assert(n == 25 && bytes[n - 3] == 6 && bytes[10] == 0x4C);
    /* The station repeats the continuation after its first ACK is lost. It gets
     * another ACK, never a resend of the already-started control request. */
    sl651_send_report(fd, 0x4C, 3, 0x17);
    n = sl651_read(acquisition, fd, bytes, sizeof(bytes));
    assert(n == 25 && bytes[n - 3] == 6 && bytes[10] == 0x4C);
    sl651_send_report(fd, 0x4C, 4, 3);
    until = monotonic_ms() + 5000U;
    while (sl651_results == prior_results && monotonic_ms() < until)
        sl651_pump(acquisition, 20U);
    assert(sl651_results == prior_results + 1U);
    n = sl651_read(acquisition, fd, bytes, sizeof(bytes));
    /* TCP may split the queued continuation ACKs and the final commit ACK. */
    size_t received = n > 0 ? (size_t)n : 0U, consumed = 0U;
    bool committed = false;
    until = monotonic_ms() + 6000U;
    while (!committed && monotonic_ms() < until) {
        while (received - consumed >= 25U) {
            const uint8_t *ack = bytes + consumed;
            assert(ack[0] == 0x7EU && ack[1] == 0x7EU && ack[10] == 0x4CU && ack[11] == 0x80U && ack[12] == 8U);
            assert(edge_sl651_crc(ack,23U) == (uint16_t)((uint16_t)ack[23] << 8U | ack[24]));
            assert(ack[22] == 6U || ack[22] == 4U);
            consumed += 25U;
            if (ack[22] == 4U) { committed = true; break; }
        }
        if (committed) break;
        if (consumed) {memmove(bytes,bytes + consumed,received - consumed);received -= consumed;consumed = 0U;}
        assert(received < sizeof(bytes));
        const ssize_t more = sl651_read(acquisition, fd, bytes + received, sizeof(bytes) - received);
        assert(more > 0);
        received += (size_t)more;
    }
    assert(committed);


    const unsigned before_timeout = sl651_results;
    const uint8_t timeout_command_id[16] = {11};
    set_id(&request.command_id, timeout_command_id);
    sl651_expect_failure = true;
    assert(edge_acquisition_command_for_platform_until(
        acquisition, platform_id, &request, monotonic_ms() + 30000U,
        monotonic_ms() + 30000U, error, sizeof(error)));
    n = sl651_read(acquisition, fd, bytes, sizeof(bytes));
    assert(n == 27 && bytes[n - 3] == 5 && bytes[10] == 0x4C);
    until = monotonic_ms() + 11000U;
    while (sl651_results == before_timeout && monotonic_ms() < until) {
        edge_acquisition_tick(acquisition, monotonic_ms());
        struct pollfd no_resend = {.fd = fd, .events = POLLIN};
        assert(poll(&no_resend, 1, 0) == 0);
        usleep(10000U);
    }
    assert(sl651_results > before_timeout && sl651_last_ack_missing);
    sl651_expect_failure = false;

    uint8_t image_body[8202] = {0,3,0x24,1,2,3,4,5,0xF3,0xF3,0xFF,0xD8};
    image_body[8200] = 0xFF; image_body[8201] = 0xD9;
    size_t offset = 0;
    for (unsigned sequence = 1; sequence <= 3; ++sequence) {
        size_t length = sizeof(image_body) - offset;
        if (length > 3000) length = 3000;
        uint8_t packet[3020] = {0x7E,0x7E,1,0,0,0,0,1,0,0,0x36};
        packet[11] = (uint8_t)((length + 3) >> 8); packet[12] = (uint8_t)(length + 3);
        packet[13] = 0x16; packet[14] = 0; packet[15] = 0x30; packet[16] = (uint8_t)sequence;
        memcpy(packet + 17, image_body + offset, length);
        packet[17 + length] = sequence == 3 ? 3 : 0x17;
        uint16_t crc = edge_sl651_crc(packet, 18 + length);
        packet[18 + length] = (uint8_t)(crc >> 8); packet[19 + length] = (uint8_t)crc;
        assert(write(fd, packet, length + 20) == (ssize_t)(length + 20));
        offset += length;
    }
    n = sl651_read(acquisition, fd, bytes, sizeof(bytes));
    assert(sl651_images && sl651_raw_frames >= 3 && n == 28 && bytes[n-3] == 4 && bytes[16] == 3);
    close(fd); destroy_fixture(acquisition);
}

static unsigned response_records, debug_values;
static uint8_t debug_response_ids[16][16];
static unsigned debug_response_count;
static uint8_t expected_responses[2][27];
static size_t expected_response_size;
static bool s7_responses;

static bool store_response_record(void *context, const uint8_t platform_id[16],
                                  const iot_edge_v1_TelemetryRecord *record) {
    (void)context;
    (void)platform_id;
    assert(record->configuration_sha256.size == (raw_fixture ? 32U : 0U));
    if (raw_fixture) assert(record->configuration_sha256.bytes[0] == 0x6bU);
    assert(response_records++ == 0U);
    assert(record->protocol == (s7_responses ? iot_edge_v1_Protocol_PROTOCOL_S7
                                            : iot_edge_v1_Protocol_PROTOCOL_MODBUS));
    assert(record->values_count == (raw_fixture ? 0U : s7_responses ? 2U : 3U));
    if (!raw_fixture) {
    assert(strcmp(record->values[0].element_id, "holding-1") == 0);
    assert(record->values[0].value.value.double_value == 100.0);
    assert(strcmp(record->values[1].element_id, "holding-2") == 0);
    assert(record->values[1].value.value.double_value == 101.0);
    if (!s7_responses) {
        assert(strcmp(record->values[2].element_id, "holding-copy") == 0);
        assert(record->values[2].value.value.double_value == 100.0);
    }
    }
    assert(record->raw_payloads_count == 2 && record->raw_packet_ids_count == 2);
    assert(record->raw_requests_count == (raw_fixture ? 2U : 0U));
    for (unsigned index = 0; index < 2; ++index) {
        assert(record->raw_payloads[index]->size == expected_response_size);
        for (size_t byte = 0U; byte < expected_response_size; ++byte) {
            /* These request-correlated IDs legitimately differ between scans. */
            if ((s7_responses && (byte == 11U || byte == 12U)) ||
                (!s7_responses && (byte == 0U || byte == 1U)))
                continue;
            assert(record->raw_payloads[index]->bytes[byte] ==
                   expected_responses[index][byte]);
        }
        assert(record->raw_packet_ids[index]->size == 16);
        if (raw_fixture) {
            const pb_bytes_array_t *request = record->raw_requests[index];
            assert(request->size == (s7_responses ? 31U : 12U));
            assert(request->bytes[s7_responses ? 17 : 7] == (s7_responses ? 4U : 3U));
            assert(request->bytes[s7_responses ? 30 : 9] == (index ? s7_responses ? 80U : 100U : 0U));
        }
    }
    assert(memcmp(record->raw_packet_ids[0]->bytes, record->raw_packet_ids[1]->bytes, 16) != 0);
    assert(record->observed_at_ms > 0);
    return true;
}

static void receive_s7_request(int fd, uint8_t request[1024]) {
    assert(recv(fd, request, 4, MSG_WAITALL) == 4);
    const size_t size = (size_t)request[2] * 256U + request[3];
    assert(size >= 4 && size <= 1024);
    assert(recv(fd, request + 4, size - 4, MSG_WAITALL) == (ssize_t)(size - 4));
}

static unsigned debug_rx, debug_tx, debug_success;
static void record_debug(void *context, const uint8_t platform_id[16], const iot_edge_v1_RawPacket *packet) {
    (void)context; (void)platform_id;
    if (!strcmp(packet->status, "success")) ++debug_success;
    assert(packet->debug && packet->packet_id.size == 16 && packet->device_id.size == 16);
    assert(packet->device_id.bytes[0] == 2 && packet->endpoint_id.bytes[0] == 1);
    assert(packet->acquisition_id.size == 16);
    if (packet->has_parsed_value) {
        assert(!strcmp(packet->direction, "RX"));
        assert(response_records == 0);
        assert(packet->parsed_value.has_value);
        assert(packet->parsed_value.value.value.double_value ==
            (!strcmp(packet->parsed_value.element_id, "holding-2") ? 101.0 : 100.0));
        bool matched = false;
        for (unsigned i = 0; i < debug_response_count; ++i)
            if (!memcmp(packet->packet_id.bytes, debug_response_ids[i], 16)) matched = true;
        assert(matched);
        ++debug_values;
        return;
    }
    if (!packet->payload.size) {
        assert(!strcmp(packet->acquisition_state, "running") || !strcmp(packet->acquisition_state, "success") ||
               !strcmp(packet->acquisition_state, "partial") || !strcmp(packet->acquisition_state, "failed"));
        return;
    }
    assert(packet->payload.size <= 4096);
    if (!strcmp(packet->direction, "RX")) {
        debug_rx += packet->payload.size;
        assert(debug_response_count < 16);
        memcpy(debug_response_ids[debug_response_count++], packet->packet_id.bytes, 16);
    }
    else { assert(!strcmp(packet->direction, "TX")); debug_tx += packet->payload.size; }
}
static void verify_complete_acquisition_record(bool s7, bool link_debug, bool device_debug) {
    debug_rx = debug_tx = debug_success = debug_values = debug_response_count = 0;
    response_records = 0;
    s7_responses = s7;
    expected_response_size = s7 ? 27 : 11;
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET,
                                  .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0);
    socklen_t length = sizeof(address);
    assert(getsockname(listener, (struct sockaddr *)&address, &length) == 0);
    assert(listen(listener, 1) == 0);
    iot_edge_v1_ConfigItem values[5];
    edge_runtime_config config = make_config(values);
    memset(config.digest, 0x6b, sizeof(config.digest));
    values[0].item.endpoint.port = ntohs(address.sin_port);
    values[1].item.device.report_interval_sec = 300U;
    values[0].item.endpoint.debug_enabled = link_debug;
    values[1].item.device.debug_enabled = device_debug;
    values[3] = values[2];
    values[3].item.modbus_register.address = 100;
    edge_copy_text(values[3].item.modbus_register.element_id, sizeof(values[3].item.modbus_register.element_id), "holding-2");
    config.item_count = 4;
    if (!s7) {
        values[4] = values[2];
        edge_copy_text(values[4].item.modbus_register.element_id, sizeof(values[4].item.modbus_register.element_id), "holding-copy");
        config.item_count = 5;
    }
    if (s7) {
        values[0].item.endpoint.protocol = iot_edge_v1_Protocol_PROTOCOL_S7;
        values[1].item.device.protocol = iot_edge_v1_Protocol_PROTOCOL_S7;
        values[1].item.device.io_interval_ms = 1000U;
        for (unsigned index = 2; index < 4; ++index) {
            values[index] = (iot_edge_v1_ConfigItem)iot_edge_v1_ConfigItem_init_zero;
            values[index].kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_S7_AREA;
            values[index].which_item = iot_edge_v1_ConfigItem_s7_area_tag;
            iot_edge_v1_S7AreaConfig *point = &values[index].item.s7_area;
            set_id(&point->device_id, values[1].item.device.device_id.bytes);
            edge_copy_text(point->element_id, sizeof(point->element_id), index == 2 ? "holding-1" : "holding-2");
            edge_copy_text(point->area, sizeof(point->area), "DB");
            edge_copy_text(point->data_type, sizeof(point->data_type), "UINT16");
            point->db_number = 1;
            point->start = (index - 2) * 10;
            point->size = 2;
            point->scale = 1.0;
        }
    }
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = store_response_record, .command = command, .debug = record_debug},
    });
    assert(acquisition != NULL);
    char error[256] = {0};
    assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(), error, sizeof(error)));
    const uint8_t platform[16] = {0};
    assert(edge_acquisition_set_raw_telemetry(acquisition, platform, raw_fixture));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    struct pollfd connection = {.fd = listener, .events = POLLIN};
    assert(poll(&connection, 1, 3000) == 1);
    int fd = accept(listener, NULL, NULL);
    assert(fd >= 0);
    struct timeval timeout = {.tv_sec = 3};
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    if (s7) {
        uint8_t request[1024];
        receive_s7_request(fd, request);
        const uint8_t cotp[] = {3,0,0,11,6,0xd0,0,1,0,6,0};
        assert(send(fd, cotp, sizeof(cotp), 0) == (ssize_t)sizeof(cotp));
        receive_s7_request(fd, request);
        uint8_t setup[] = {3,0,0,27,2,0xf0,0x80,0x32,3,0,0,0,0,0,8,0,0,0,0,
                           0xf0,0,0,1,0,1,1,0xe0};
        setup[11] = request[11]; setup[12] = request[12];
        assert(send(fd, setup, sizeof(setup), 0) == (ssize_t)sizeof(setup));
    }
    for (unsigned index = 0; index < 4; ++index) {
        if (s7) {
            uint8_t request[1024];
            receive_s7_request(fd, request);
            assert(request[17] == 4);
            uint8_t response[] = {3,0,0,27,2,0xf0,0x80,0x32,3,0,0,0,0,0,2,0,6,0,0,
                                  4,1,0xff,4,0,16,0,0};
            response[11] = request[11]; response[12] = request[12];
            response[26] = (uint8_t)(100 + index % 2U);
            memcpy(expected_responses[index % 2U], response, sizeof(response));
            assert(send(fd, response, sizeof(response), 0) == (ssize_t)sizeof(response));
            continue;
        }
        uint8_t request[12];
        assert(recv(fd, request, sizeof(request), MSG_WAITALL) == (ssize_t)sizeof(request));
        assert(request[7] == 3);
        assert(request[9] == (index % 2U == 0U ? 0 : 100));
        uint8_t *response = expected_responses[index % 2U];
        memcpy(response, request, 7);
        response[5] = 5;
        response[7] = 3;
        response[8] = 2;
        response[9] = 0;
        response[10] = (uint8_t)(100 + index % 2U);
        assert(send(fd, response, 11, 0) == 11);
    }
    const uint64_t deadline = monotonic_ms() + 3000;
    while (response_records < 1 && monotonic_ms() < deadline) {
        struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition), .events = POLLIN};
        (void)poll(&event, 1, 100);
        edge_acquisition_tick(acquisition, monotonic_ms());
    }
    assert(response_records == 1);
    if (link_debug || device_debug) { assert(debug_rx >= expected_response_size * 2 && debug_tx > 0); assert(debug_success >= 2); assert(debug_values == (raw_fixture ? 0U : s7 ? 2U : 3U)); }
    else { assert(debug_rx == 0 && debug_tx == 0 && debug_values == 0); }
    if (s7) {
        iot_edge_v1_DeviceStatusReport status = iot_edge_v1_DeviceStatusReport_init_zero;
        edge_acquisition_status(acquisition, &status);
        assert(status.devices_count == 1U &&
               strcmp(status.devices[0].state, "connected") == 0 &&
               status.devices[0].client_count == 1U);
    } else {
        uint8_t byte = 0U;
        assert(recv(fd, &byte, 1U, MSG_PEEK | MSG_DONTWAIT) == -1 &&
               (errno == EAGAIN || errno == EWOULDBLOCK));
    }
    destroy_fixture(acquisition);
    close(fd);
    close(listener);
}

#define TEST_S7_POINT_COUNT 11U

typedef enum {
    TEST_S7_RESPONSE_VALID,
    TEST_S7_RESPONSE_SHORT,
    TEST_S7_RESPONSE_WRONG_TRANSPORT,
    TEST_S7_RESPONSE_UNDECODABLE,
} test_s7_response_case;

static unsigned s7_test_records;
static unsigned s7_invalid_responses;

static int open_s7_listener(struct sockaddr_in *address) {
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    memset(address, 0, sizeof(*address));
    address->sin_family = AF_INET;
    address->sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(bind(listener, (struct sockaddr *)address, sizeof(*address)) == 0);
    socklen_t length = sizeof(*address);
    assert(getsockname(listener, (struct sockaddr *)address, &length) == 0);
    assert(listen(listener, 4) == 0);
    return listener;
}

static edge_runtime_config make_s7_config(iot_edge_v1_ConfigItem *items,
                                           uint16_t port, size_t point_count,
                                           bool undecodable_last_point,
                                           uint32_t report_interval_sec) {
    edge_runtime_config config = make_config(items);
    items[0].item.endpoint.protocol = iot_edge_v1_Protocol_PROTOCOL_S7;
    items[0].item.endpoint.port = port;
    items[1].item.device.protocol = iot_edge_v1_Protocol_PROTOCOL_S7;
    /* Recovery fixtures intentionally request a short ordinary read period. */
    items[1].item.device.io_interval_ms = 1000U;
    items[1].item.device.report_interval_sec = report_interval_sec;
    for (size_t index = 0U; index < point_count; ++index) {
        iot_edge_v1_ConfigItem *item = &items[index + 2U];
        *item = (iot_edge_v1_ConfigItem)iot_edge_v1_ConfigItem_init_zero;
        item->kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_S7_AREA;
        item->which_item = iot_edge_v1_ConfigItem_s7_area_tag;
        iot_edge_v1_S7AreaConfig *point = &item->item.s7_area;
        set_id(&point->device_id, items[1].item.device.device_id.bytes);
        snprintf(point->element_id, sizeof(point->element_id), "s7-%02zu", index);
        edge_copy_text(point->area, sizeof(point->area), "DB");
        edge_copy_text(point->data_type, sizeof(point->data_type), undecodable_last_point && index + 1U == point_count
            ? "FLOAT32" : "UINT16");
        point->db_number = 1U;
        point->start = (uint32_t)(index * 4U);
        point->size = 2U;
        point->scale = 1.0;
        point->decimals = -1;
    }
    config.item_count = (uint32_t)(point_count + 2U);
    return config;
}

static bool count_s7_telemetry(void *context, const uint8_t platform_id[16],
                               const iot_edge_v1_TelemetryRecord *record) {
    (void)context;
    (void)platform_id;
    assert(record->protocol == iot_edge_v1_Protocol_PROTOCOL_S7);
    ++s7_test_records;
    return true;
}

static bool verify_s7_full_telemetry(void *context, const uint8_t platform_id[16],
                                     const iot_edge_v1_TelemetryRecord *record) {
    (void)context;
    (void)platform_id;
    assert(record->protocol == iot_edge_v1_Protocol_PROTOCOL_S7);
    assert(record->values_count == TEST_S7_POINT_COUNT);
    assert(record->raw_payloads_count == TEST_S7_POINT_COUNT);
    assert(record->raw_packet_ids_count == TEST_S7_POINT_COUNT);
    for (size_t index = 0U; index < TEST_S7_POINT_COUNT; ++index) {
        char element_id[32];
        snprintf(element_id, sizeof(element_id), "s7-%02zu", index);
        const iot_edge_v1_TelemetryValue *value = NULL;
        for (pb_size_t candidate = 0U; candidate < record->values_count; ++candidate)
            if (strcmp(record->values[candidate].element_id, element_id) == 0)
                value = &record->values[candidate];
        assert(value != NULL && value->has_value);
        assert(value->value.which_value == iot_edge_v1_ScalarValue_unsigned_value_tag);
        assert(value->value.value.unsigned_value == 100U + index);
        assert(record->raw_payloads[index]->size == 27U);
        assert(record->raw_packet_ids[index]->size == 16U);
        for (size_t previous = 0U; previous < index; ++previous)
            assert(memcmp(record->raw_packet_ids[index]->bytes,
                          record->raw_packet_ids[previous]->bytes, 16U) != 0);
    }
    ++s7_test_records;
    return true;
}

static void s7_set_timeout(int fd) {
    const struct timeval timeout = {.tv_sec = 3};
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
}

static void s7_send_bytes(int fd, const uint8_t *bytes, size_t size) {
    size_t offset = 0U;
    while (offset < size) {
        const ssize_t sent = send(fd, bytes + offset, size - offset, 0);
        assert(sent > 0);
        offset += (size_t)sent;
    }
}

static void s7_server_handshake(int fd) {
    uint8_t request[1024];
    receive_s7_request(fd, request);
    assert(request[4] == 0x11U && request[5] == 0xe0U);
    const uint8_t cotp[] = {3,0,0,11,6,0xd0,0,1,0,6,0};
    s7_send_bytes(fd, cotp, sizeof(cotp));
    receive_s7_request(fd, request);
    assert(request[17] == 0xf0U);
    uint8_t setup[] = {3,0,0,27,2,0xf0,0x80,0x32,3,0,0,0,0,0,8,0,0,0,0,
                       0xf0,0,0,1,0,1,1,0xe0};
    setup[11] = request[11];
    setup[12] = request[12];
    s7_send_bytes(fd, setup, sizeof(setup));
}

static void s7_send_read_response(int fd, const uint8_t request[1024],
                                  size_t point_index,
                                  test_s7_response_case response_case) {
    uint8_t response[] = {3,0,0,27,2,0xf0,0x80,0x32,3,0,0,0,0,0,2,0,6,0,0,
                          4,1,0xff,4,0,16,0,0};
    response[11] = request[11];
    response[12] = request[12];
    response[26] = (uint8_t)(100U + point_index);
    if (response_case == TEST_S7_RESPONSE_SHORT) {
        response[3] = 26U;
        response[16] = 5U;
        s7_send_bytes(fd, response, sizeof(response) - 1U);
        ++s7_invalid_responses;
        return;
    }
    if (response_case == TEST_S7_RESPONSE_WRONG_TRANSPORT)
        response[22] = 0x03U;
    s7_send_bytes(fd, response, sizeof(response));
    if (response_case != TEST_S7_RESPONSE_VALID)
        ++s7_invalid_responses;
}

static int accept_s7_with_ticks(int listener, edge_acquisition *acquisition,
                                uint64_t timeout_ms) {
    const uint64_t deadline = monotonic_ms() + timeout_ms;
    while (monotonic_ms() < deadline) {
        edge_acquisition_tick(acquisition, monotonic_ms());
        struct pollfd ready = {.fd = listener, .events = POLLIN};
        const int result = poll(&ready, 1U, 10);
        if (result < 0 && errno == EINTR)
            continue;
        if (result > 0 && (ready.revents & POLLIN) != 0) {
            const int fd = accept(listener, NULL, NULL);
            assert(fd >= 0);
            s7_set_timeout(fd);
            return fd;
        }
    }
    return -1;
}

static void wait_s7_peer_close(edge_acquisition *acquisition, int fd,
                               uint64_t timeout_ms) {
    const uint64_t deadline = monotonic_ms() + timeout_ms;
    while (monotonic_ms() < deadline) {
        edge_acquisition_tick(acquisition, monotonic_ms());
        struct pollfd ready = {.fd = fd, .events = POLLIN};
        const int result = poll(&ready, 1U, 10);
        if (result < 0 && errno == EINTR)
            continue;
        if (result > 0 && (ready.revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            uint8_t byte;
            const ssize_t received = recv(fd, &byte, sizeof(byte), MSG_PEEK | MSG_DONTWAIT);
            if (received == 0)
                return;
            assert(received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
        }
    }
    assert(!"S7 client did not close its timed-out TCP session");
}

static bool s7_status_is(edge_acquisition *acquisition, const char *state) {
    iot_edge_v1_DeviceStatusReport report =
        iot_edge_v1_DeviceStatusReport_init_zero;
    edge_acquisition_status(acquisition, &report);
    return report.devices_count == 1U &&
           strcmp(report.devices[0].state, state) == 0;
}

static int accept_s7_retry_session(int listener, edge_acquisition *acquisition,
                                   uint64_t timeout_ms) {
    const uint64_t deadline = monotonic_ms() + timeout_ms;
    while (monotonic_ms() < deadline) {
        edge_acquisition_tick(acquisition, monotonic_ms());
        if (s7_status_is(acquisition, "reconnecting"))
            return -1;
        struct pollfd descriptors[2] = {
            {.fd = listener, .events = POLLIN},
            {.fd = edge_acquisition_event_fd(acquisition), .events = POLLIN},
        };
        const int result = poll(descriptors, 2U, 10);
        if (result < 0 && errno == EINTR)
            continue;
        assert(result >= 0);
        edge_acquisition_tick(acquisition, monotonic_ms());
        if (s7_status_is(acquisition, "reconnecting"))
            return -1;
        if (result > 0 && (descriptors[0].revents & POLLIN) != 0) {
            const int fd = accept(listener, NULL, NULL);
            assert(fd >= 0);
            s7_set_timeout(fd);
            return fd;
        }
    }
    return -1;
}

static bool wait_s7_status(edge_acquisition *acquisition, const char *state,
                           uint64_t timeout_ms) {
    const uint64_t deadline = monotonic_ms() + timeout_ms;
    while (monotonic_ms() < deadline) {
        edge_acquisition_tick(acquisition, monotonic_ms());
        if (s7_status_is(acquisition, state))
            return true;
        struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition),
                               .events = POLLIN};
        (void)poll(&event, 1U, 10);
    }
    return false;
}

static bool wait_s7_activity_after(edge_acquisition *acquisition,
                                  int64_t previous_activity_ms,
                                  uint64_t timeout_ms) {
    const uint64_t deadline = monotonic_ms() + timeout_ms;
    while (monotonic_ms() < deadline) {
        edge_acquisition_tick(acquisition, monotonic_ms());
        iot_edge_v1_DeviceStatusReport report =
            iot_edge_v1_DeviceStatusReport_init_zero;
        edge_acquisition_status(acquisition, &report);
        if (report.devices_count == 1U &&
            strcmp(report.devices[0].state, "connected") == 0 &&
            report.devices[0].last_activity_at_ms > previous_activity_ms)
            return true;
        struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition),
                               .events = POLLIN};
        (void)poll(&event, 1U, 10);
    }
    return false;
}

static void verify_s7_timeout_retry_over_loopback(void) {
    struct sockaddr_in address;
    const int listener = open_s7_listener(&address);
    iot_edge_v1_ConfigItem values[3];
    edge_runtime_config config = make_s7_config(values, ntohs(address.sin_port), 1U,
                                                false, 300U);
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = count_s7_telemetry, .command = command},
    });
    assert(acquisition != NULL);
    s7_test_records = 0U;
    char error[256] = {0};
    assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(),
                                  error, sizeof(error)));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));

    int fd = accept_s7_with_ticks(listener, acquisition, 3000U);
    assert(fd >= 0);
    s7_server_handshake(fd);
    uint8_t request[1024];
    receive_s7_request(fd, request);
    assert(request[17] == 4U);
    s7_send_read_response(fd, request, 0U, TEST_S7_RESPONSE_VALID);
    assert(wait_s7_status(acquisition, "connected", 3000U));
    iot_edge_v1_DeviceStatusReport status =
        iot_edge_v1_DeviceStatusReport_init_zero;
    edge_acquisition_status(acquisition, &status);
    const int64_t first_activity_ms = status.devices[0].last_activity_at_ms;

    receive_s7_request(fd, request);
    assert(request[17] == 4U);
    wait_s7_peer_close(acquisition, fd, 3000U);
    close(fd);

    fd = accept_s7_retry_session(listener, acquisition, 3000U);
    assert(fd >= 0);
    s7_server_handshake(fd);
    receive_s7_request(fd, request);
    assert(request[17] == 4U);
    s7_send_read_response(fd, request, 0U, TEST_S7_RESPONSE_VALID);
    assert(wait_s7_activity_after(acquisition, first_activity_ms, 3000U));
    assert(s7_test_records == 1U); /* The initial complete scan was already enqueued. */
    stop_worker(acquisition);
    close(fd);
    close(listener);
    destroy_fixture(acquisition);
}

static void verify_s7_invalid_response_retry_over_loopback(void) {
    struct sockaddr_in address;
    const int listener = open_s7_listener(&address);
    iot_edge_v1_ConfigItem values[3];
    edge_runtime_config config = make_s7_config(values, ntohs(address.sin_port), 1U,
                                                false, 1U);
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = count_s7_telemetry, .command = command},
    });
    assert(acquisition != NULL);
    s7_test_records = 0U;
    s7_invalid_responses = 0U;
    char error[256] = {0};
    assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(),
                                  error, sizeof(error)));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));

    int fd = accept_s7_with_ticks(listener, acquisition, 3000U);
    assert(fd >= 0);
    s7_server_handshake(fd);
    uint8_t request[1024];
    receive_s7_request(fd, request);
    assert(request[17] == 4U);
    s7_send_read_response(fd, request, 0U, TEST_S7_RESPONSE_VALID);
    assert(wait_s7_status(acquisition, "connected", 3000U));
    iot_edge_v1_DeviceStatusReport status =
        iot_edge_v1_DeviceStatusReport_init_zero;
    edge_acquisition_status(acquisition, &status);
    int64_t last_activity_ms = status.devices[0].last_activity_at_ms;
    s7_test_records = 0U;

    receive_s7_request(fd, request);
    assert(request[17] == 4U);
    s7_send_read_response(fd, request, 0U, TEST_S7_RESPONSE_VALID);
    assert(wait_s7_activity_after(acquisition, last_activity_ms, 3000U));
    s7_test_records = 0U;

    /* The 1-second ordinary report is due on this scan; fail the read and its retry. */
    receive_s7_request(fd, request);
    assert(request[17] == 4U);
    s7_send_read_response(fd, request, 0U, TEST_S7_RESPONSE_WRONG_TRANSPORT);
    wait_s7_peer_close(acquisition, fd, 3000U);
    close(fd);

    fd = accept_s7_retry_session(listener, acquisition, 3000U);
    assert(fd >= 0);
    s7_server_handshake(fd);
    receive_s7_request(fd, request);
    assert(request[17] == 4U);
    s7_send_read_response(fd, request, 0U, TEST_S7_RESPONSE_SHORT);
    wait_s7_peer_close(acquisition, fd, 3000U);
    assert(wait_s7_status(acquisition, "reconnecting", 3000U));
    assert(s7_test_records == 0U);
    assert(s7_invalid_responses == 2U);
    close(fd);

    fd = accept_s7_with_ticks(listener, acquisition, 3000U);
    assert(fd >= 0);
    s7_server_handshake(fd);
    receive_s7_request(fd, request);
    assert(request[17] == 4U);
    s7_send_read_response(fd, request, 0U, TEST_S7_RESPONSE_VALID);
    const uint64_t report_deadline = monotonic_ms() + 3000U;
    while (s7_test_records == 0U && monotonic_ms() < report_deadline) {
        edge_acquisition_tick(acquisition, monotonic_ms());
        struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition),
                               .events = POLLIN};
        (void)poll(&event, 1U, 10);
    }
    assert(s7_test_records == 1U);
    stop_worker(acquisition);
    close(fd);
    close(listener);
    destroy_fixture(acquisition);
}

static void verify_s7_full_and_invalid_scans(void) {
    for (unsigned scenario = TEST_S7_RESPONSE_VALID;
         scenario <= TEST_S7_RESPONSE_UNDECODABLE; ++scenario) {
        struct sockaddr_in address;
        const int listener = open_s7_listener(&address);
        iot_edge_v1_ConfigItem values[TEST_S7_POINT_COUNT + 2U];
        const bool undecodable = scenario == TEST_S7_RESPONSE_UNDECODABLE;
        edge_runtime_config config = make_s7_config(
            values, ntohs(address.sin_port), TEST_S7_POINT_COUNT, undecodable, 1U);
        s7_test_records = 0U;
        s7_invalid_responses = 0U;
        edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = scenario == TEST_S7_RESPONSE_VALID ? verify_s7_full_telemetry : count_s7_telemetry, .command = command},
    });
        assert(acquisition != NULL);
        char error[256] = {0};
        assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(),
                                      error, sizeof(error)));
        assert(edge_acquisition_start(acquisition, error, sizeof(error)));

        int fd = -1;
        size_t reads_on_connection = 0U;
        bool failed_scan_closed = false;
        const uint64_t deadline = monotonic_ms() + 5000U;
        while (monotonic_ms() < deadline && s7_test_records == 0U &&
               !failed_scan_closed) {
            edge_acquisition_tick(acquisition, monotonic_ms());
            struct pollfd descriptors[2] = {
                {.fd = listener, .events = POLLIN},
                {.fd = fd, .events = POLLIN | POLLHUP},
            };
            const nfds_t count = fd >= 0 ? 2U : 1U;
            const int ready_count = poll(descriptors, count, 5);
            if (ready_count < 0 && errno == EINTR)
                continue;
            assert(ready_count >= 0);
            if (fd >= 0 && (descriptors[1].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
                uint8_t byte;
                const ssize_t peeked = recv(fd, &byte, sizeof(byte), MSG_PEEK | MSG_DONTWAIT);
                if (peeked == 0) {
                    if (scenario != TEST_S7_RESPONSE_VALID &&
                        reads_on_connection == TEST_S7_POINT_COUNT)
                        failed_scan_closed = true;
                    close(fd);
                    fd = -1;
                    reads_on_connection = 0U;
                } else if (peeked > 0) {
                    uint8_t request[1024];
                    receive_s7_request(fd, request);
                    assert(request[17] == 4U);
                    const size_t point_index = reads_on_connection % TEST_S7_POINT_COUNT;
                    ++reads_on_connection;
                    test_s7_response_case response_case = TEST_S7_RESPONSE_VALID;
                    if (point_index + 1U == TEST_S7_POINT_COUNT) {
                        response_case = (test_s7_response_case)scenario;
                        if (scenario == TEST_S7_RESPONSE_UNDECODABLE)
                            response_case = TEST_S7_RESPONSE_VALID;
                    }
                    s7_send_read_response(fd, request, point_index, response_case);
                } else {
                    assert(errno == EAGAIN || errno == EWOULDBLOCK);
                }
            }
            if (fd < 0 && (descriptors[0].revents & POLLIN) != 0) {
                fd = accept(listener, NULL, NULL);
                assert(fd >= 0);
                s7_set_timeout(fd);
                s7_server_handshake(fd);
                reads_on_connection = 0U;
            }
        }
        if (scenario == TEST_S7_RESPONSE_VALID) {
            assert(s7_test_records == 1U);
        } else {
            assert(s7_test_records == 0U);
            assert(failed_scan_closed);
            assert(s7_invalid_responses ==
                   (scenario == TEST_S7_RESPONSE_UNDECODABLE ? 0U : 1U));
        }
        destroy_fixture(acquisition);
        if (fd >= 0)
            close(fd);
        close(listener);
    }
}

static unsigned industrial_records, industrial_commands;
static unsigned industrial_expected_points = 1U;
static bool industrial_fail_second_read;
static bool industrial_invalid_second_value;
static bool industrial_telemetry(void *context, const uint8_t platform[16], const iot_edge_v1_TelemetryRecord *record) {
    (void)context; (void)platform;
    assert(record->values_count == (raw_fixture ? 0U : industrial_expected_points) &&
           record->raw_payloads_count == industrial_expected_points);
    if (raw_fixture) {
        assert(record->raw_requests_count == industrial_expected_points);
        for (pb_size_t index = 0U; index < record->raw_requests_count; ++index)
            assert(record->raw_requests[index]->size > 0);
        ++industrial_records; return true;
    }
    for (pb_size_t index = 0U; index < record->values_count; ++index) {
        const iot_edge_v1_ScalarValue *value = &record->values[index].value;
        if (record->protocol == iot_edge_v1_Protocol_PROTOCOL_DLT645) {
            assert(value->which_value == iot_edge_v1_ScalarValue_decimal_value_tag);
            assert(!strcmp(value->value.decimal_value, "42.00") || !strcmp(value->value.decimal_value, "13.25"));
        } else {
            assert(value->which_value == iot_edge_v1_ScalarValue_unsigned_value_tag);
            assert(value->value.unsigned_value == 42 || value->value.unsigned_value == 13);
        }
    }
    ++industrial_records; return true;
}
static bool industrial_command(void *context, const uint8_t platform[16], const iot_edge_v1_CommandResult *result) {
    (void)context; (void)platform;
    assert(result->state == iot_edge_v1_CommandState_COMMAND_STATE_SUCCEEDED);
    ++industrial_commands; return true;
}
static void receive_bytes(int fd, uint8_t *data, size_t size) {
    while (size) { ssize_t n = recv(fd, data, size, 0); assert(n > 0); data += n; size -= (size_t)n; }
}
static void verify_industrial_acquisition(iot_edge_v1_Protocol protocol, bool variant) {
    int listener = socket(AF_INET, SOCK_STREAM, 0); assert(listener >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0);
    socklen_t length = sizeof(address); assert(getsockname(listener, (struct sockaddr *)&address, &length) == 0);
    assert(listen(listener, 1) == 0);
    iot_edge_v1_ConfigItem items[4]; edge_runtime_config config = make_config(items);
    items[0].item.endpoint.protocol = protocol; items[0].item.endpoint.port = ntohs(address.sin_port);
    iot_edge_v1_DeviceConfig *device = &items[1].item.device;
    device->protocol = protocol; device->has_industrial = true; strcpy(device->device_code, "000000123456");
    device->industrial.mc_four_e = variant; device->industrial.mc_station = 255;
    if (industrial_fail_second_read || industrial_invalid_second_value)
        device->report_interval_sec = 1U;
    device->industrial.mc_module_io = 1023; device->industrial.mc_monitoring_timer = 16;
    device->industrial.dlt645_version = variant ? 1997 : 2007; device->industrial.dlt645_wakeup_bytes = 4;
    device->industrial.dlt645_write_password.size = device->industrial.dlt645_operator_code.size = 4;
    items[2] = (iot_edge_v1_ConfigItem)iot_edge_v1_ConfigItem_init_zero;
    items[2].kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_INDUSTRIAL_POINT;
    items[2].which_item = iot_edge_v1_ConfigItem_industrial_point_tag;
    iot_edge_v1_IndustrialPointConfig *point = &items[2].item.industrial_point;
    set_id(&point->device_id, device->device_id.bytes); strcpy(point->element_id, "value");
    strcpy(point->area, "D"); strcpy(point->data_type, protocol == iot_edge_v1_Protocol_PROTOCOL_DLT645 ? "BCD" : "UINT16");
    strcpy(point->byte_order, protocol == iot_edge_v1_Protocol_PROTOCOL_MC ? "LITTLE_ENDIAN" : "BIG_ENDIAN");
    strcpy(point->identifier, variant ? "9010" : "00000000"); point->length = 4; point->digits = 2;
    point->scale = 1; point->decimals = -1; point->writable = true;
    items[3] = items[2];
    iot_edge_v1_IndustrialPointConfig *second_point = &items[3].item.industrial_point;
    edge_copy_text(second_point->element_id, sizeof(second_point->element_id), "value-2");
    snprintf(second_point->identifier, sizeof(second_point->identifier), "%0*u",
             (int)strlen(point->identifier), (unsigned)(strtoul(point->identifier, NULL, 10) + 1U));
    config.item_count = 4U;
    industrial_expected_points = 2U;
    industrial_records = industrial_commands = 0;
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = industrial_telemetry, .command = industrial_command},
    });
    char error[256] = {0}; assert(acquisition);
    assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(), error, sizeof(error)));
    const uint8_t platform[16] = {0};
    assert(edge_acquisition_set_raw_telemetry(acquisition, platform, raw_fixture));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    struct pollfd ready = {.fd = listener, .events = POLLIN}; assert(poll(&ready, 1, 3000) == 1);
    int fd = accept(listener, NULL, NULL); assert(fd >= 0);
    struct timeval timeout = {.tv_sec = 3}; assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    uint8_t stored[4] = {0, 0x42, 0, 0};
    if (protocol != iot_edge_v1_Protocol_PROTOCOL_DLT645) { stored[0] = protocol == iot_edge_v1_Protocol_PROTOCOL_MC ? 42 : 0; stored[1] = protocol == iot_edge_v1_Protocol_PROTOCOL_MC ? 0 : 42; }
    const uint8_t platform_id[16] = {0};
    unsigned writes = 0; bool queued = false;
    unsigned reads_seen = 0U;
    bool failed_second_read = false;
    uint64_t deadline = monotonic_ms() + 10000;
    while (!industrial_commands && monotonic_ms() < deadline) {
        if (fd < 0) {
            struct pollfd incoming = {.fd = listener, .events = POLLIN};
            if (poll(&incoming, 1U, 30) > 0) {
                fd = accept(listener, NULL, NULL);
                assert(fd >= 0);
                assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout,
                                  sizeof(timeout)) == 0);
            }
            edge_acquisition_tick(acquisition, monotonic_ms());
            continue;
        }
        struct pollfd event = {.fd = fd, .events = POLLIN};
        const int ready_count = poll(&event, 1U, 30);
        uint8_t pending_byte;
        const ssize_t pending = ready_count > 0
            ? recv(fd, &pending_byte, sizeof(pending_byte), MSG_PEEK | MSG_DONTWAIT)
            : -1;
        if (ready_count > 0 &&
            (pending == 0 || (event.revents & (POLLHUP | POLLERR)) != 0)) {
            close(fd);
            fd = -1;
            continue;
        }
        if (ready_count == 1) {
            uint8_t q[256], r[256] = {0}; receive_bytes(fd, q, 1);
            while (q[0] == 0xfe) receive_bytes(fd, q, 1);
            size_t h = protocol == iot_edge_v1_Protocol_PROTOCOL_MC ? variant ? 13 : 9 : protocol == iot_edge_v1_Protocol_PROTOCOL_FINS ? 8 : 10;
            receive_bytes(fd, q + 1, h - 1);
            size_t n = protocol == iot_edge_v1_Protocol_PROTOCOL_MC ? h + q[h-2] + (size_t)q[h-1]*256 :
                protocol == iot_edge_v1_Protocol_PROTOCOL_FINS ? 8U + q[7] : 12U + q[9];
            assert(n <= sizeof(q)); receive_bytes(fd, q + h, n - h);
            size_t response_size;
            bool inject_failure = false;
            if (protocol == iot_edge_v1_Protocol_PROTOCOL_MC) {
                bool write = q[h+3] == 0x14;
                if (!write && industrial_fail_second_read && reads_seen++ == 1U && !failed_second_read)
                    inject_failure = true;
                if (write) { memcpy(stored, q+h+12, 2); ++writes; }
                memcpy(r,q,h);r[0]=variant?0xd4:0xd0;r[h-2]=write?2:4;r[h-1]=inject_failure?1:0;
                response_size=h+2+(write?0:2);if (!write)memcpy(r+h+2,stored,2);
            } else if (protocol == iot_edge_v1_Protocol_PROTOCOL_FINS) {
                memcpy(r,q,16);
                if (q[11] == 0) {response_size=24;r[7]=16;r[11]=1;r[19]=10;r[23]=20;}
                else {
                    assert(q[20]==20 && q[23]==10);bool write=q[27]==2;
                    if (!write && industrial_fail_second_read && reads_seen++ == 1U && !failed_second_read)
                        inject_failure = true;
                    if(write){memcpy(stored,q+34,2);++writes;}
                    memcpy(r+16,q+16,12);r[16]=0xc0;memcpy(r+19,q+22,3);memcpy(r+22,q+19,3);
                    response_size=write?30:32;r[7]=(uint8_t)(response_size-8);if(!write)memcpy(r+30,stored,2);
                    if (inject_failure) { r[26] = 0U; r[27] = 1U; }
                }
            } else {
                size_t id=variant?2:4;bool write=q[8]==(variant?4:0x14);
                if (!write && (industrial_fail_second_read || industrial_invalid_second_value) &&
                    reads_seen++ == 1U && !failed_second_read)
                    inject_failure = true;
                if(write){for(size_t i=0;i<4;++i)stored[i]=(uint8_t)(q[10+id+(variant?4:8)+i]-0x33);++writes;}
                memcpy(r,q,8);r[8]=(uint8_t)(q[8]|0x80);r[9]=(uint8_t)(write?0:id+4);
                if(!write){memcpy(r+10,q+10,id);for(size_t i=0;i<4;++i)r[10+id+i]=(uint8_t)(stored[i]+0x33);}
                if (inject_failure && industrial_invalid_second_value)
                    r[10+id] = (uint8_t)(0xFAU + 0x33U); /* Valid frame, invalid BCD point. */
                response_size=12+r[9];for(size_t i=0;i<response_size-2;++i)r[response_size-2]=(uint8_t)(r[response_size-2]+r[i]);r[response_size-1]=0x16;
                if (inject_failure && !industrial_invalid_second_value)
                    r[response_size-2] ^= 0xFFU;
            }
            assert(send(fd,r,3,0)==3);assert(send(fd,r+3,response_size-3,0)==(ssize_t)response_size-3);
            if (inject_failure) {
                failed_second_read = true;
                const uint64_t incomplete_deadline = monotonic_ms() + 1100U;
                while (monotonic_ms() < incomplete_deadline) {
                    edge_acquisition_tick(acquisition, monotonic_ms());
                    usleep(10000U);
                }
                assert(industrial_records == 0U);
            }
        }
        edge_acquisition_tick(acquisition,monotonic_ms());
        if (industrial_records && !queued) {
            iot_edge_v1_CommandRequest request=iot_edge_v1_CommandRequest_init_zero;uint8_t command_id[16]={4};
            set_id(&request.command_id,command_id);set_id(&request.device_id,device->device_id.bytes);
            request.values_count=1;strcpy(request.values[0].element_id,"value");request.values[0].has_expected=true;
            request.values[0].expected.kind=iot_edge_v1_ValueKind_VALUE_STRING;
            request.values[0].expected.which_value=iot_edge_v1_ScalarValue_string_value_tag;
            request.has_start_before_ms = true; request.start_before_ms = 1;
            strcpy(request.values[0].expected.value.string_value,protocol==iot_edge_v1_Protocol_PROTOCOL_DLT645?"1000000.00":"65536");
            assert(!edge_acquisition_command_for_platform_until(acquisition, platform_id, &request, monotonic_ms()+60000U, UINT64_MAX, error, sizeof(error)));
            strcpy(request.values[0].expected.value.string_value,"-18446744073709551615");
            assert(!edge_acquisition_command_for_platform_until(acquisition, platform_id, &request, monotonic_ms()+60000U, UINT64_MAX, error, sizeof(error)));
            strcpy(request.values[0].expected.value.string_value,protocol==iot_edge_v1_Protocol_PROTOCOL_DLT645?"13.25":"13");
            assert(edge_acquisition_command_for_platform_until(acquisition, platform_id, &request, monotonic_ms()+60000U, UINT64_MAX, error, sizeof(error)));queued=true;
        }
    }
    assert(industrial_records && industrial_commands==1 && writes==1);
    industrial_expected_points = 1U;
    industrial_fail_second_read = false;
    industrial_invalid_second_value = false;
    if (fd >= 0)
        close(fd);
    destroy_fixture(acquisition);
    close(listener);
}

static unsigned deadline_ipc_results;
static iot_edge_v1_CommandState deadline_ipc_state;
static bool deadline_ipc_ack_missing;
static bool deadline_ipc_command(void *context, const uint8_t platform[16],
                                const iot_edge_v1_CommandResult *result) {
    (void)context;
    (void)platform;
    ++deadline_ipc_results;
    deadline_ipc_state = result->state;
    deadline_ipc_ack_missing = result->write_ack_missing;
    return true;
}

static void verify_stale_deadline_over_ipc(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET,
                                  .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0);
    socklen_t address_size = sizeof(address);
    assert(getsockname(listener, (struct sockaddr *)&address, &address_size) == 0);
    assert(listen(listener, 1) == 0);

    iot_edge_v1_ConfigItem items[3];
    edge_runtime_config config = make_config(items);
    items[0].item.endpoint.port = ntohs(address.sin_port);
    items[2].item.modbus_register.writable = true;
    deadline_ipc_results = 0U;
    char error[256] = {0};
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = deadline_ipc_command},
    });
    assert(acquisition != NULL);
    assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(),
                                  error, sizeof(error)));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    struct pollfd ready = {.fd = listener, .events = POLLIN};
    assert(poll(&ready, 1, 3000) == 1);
    int peer = accept(listener, NULL, NULL);
    assert(peer >= 0);
    struct timeval timeout = {.tv_sec = 3};
    assert(setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    uint8_t request_frame[12];
    receive_modbus_request(peer, request_frame);
    assert(request_frame[7] == 3U);

    iot_edge_v1_CommandRequest request = iot_edge_v1_CommandRequest_init_zero;
    const uint8_t command_id[16] = {0x71U}, device_id[16] = {2U};
    set_id(&request.command_id, command_id);
    set_id(&request.device_id, device_id);
    request.values_count = 1U;
    edge_copy_text(request.values[0].element_id, sizeof(request.values[0].element_id), "holding-1");
    request.values[0].has_expected = true;
    request.values[0].expected.kind = iot_edge_v1_ValueKind_VALUE_STRING;
    request.values[0].expected.which_value =
        iot_edge_v1_ScalarValue_string_value_tag;
    edge_copy_text(request.values[0].expected.value.string_value, sizeof(request.values[0].expected.value.string_value), "43");
    request.timeout_ms = 5000U;
    char missing_error[128] = {0};
    assert(!edge_acquisition_command_for_platform_until(
        acquisition, (const uint8_t[16]){0}, &request,
        monotonic_ms() + 100U, UINT64_MAX, missing_error, sizeof(missing_error)));
    request.has_start_before_ms = true;
    request.start_before_ms = 1700000005000LL;
    assert(edge_acquisition_command_for_platform_until(
        acquisition, (const uint8_t[16]){0}, &request,
        monotonic_ms() + 100U, UINT64_MAX, error, sizeof(error)));
    usleep(200000);

    const uint64_t result_deadline = monotonic_ms() + 3000U;
    while (deadline_ipc_results == 0U && monotonic_ms() < result_deadline) {
        struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition),
                               .events = POLLIN};
        (void)poll(&event, 1U, 20);
        edge_acquisition_tick(acquisition, monotonic_ms());
    }
    assert(deadline_ipc_results == 1U &&
           deadline_ipc_state == iot_edge_v1_CommandState_COMMAND_STATE_REJECTED &&
           !deadline_ipc_ack_missing);
    ready = (struct pollfd){.fd = peer, .events = POLLIN};
    if (poll(&ready, 1, 200) == 1) {
        receive_modbus_request(peer, request_frame);
        assert(request_frame[7] == 3U);
    }
    close(peer);
    destroy_fixture(acquisition);
    close(listener);
}

static void verify_pty_partial_write_is_not_replayed(void) {
    const int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    assert(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0);
    char path[97];
    edge_copy_text(path, sizeof(path), ptsname(master));
    iot_edge_v1_ConfigItem items[3];
    edge_runtime_config config = make_config(items);
    make_serial_config(items, 9600U);
    edge_copy_text(items[0].item.endpoint.serial.channel, sizeof(items[0].item.endpoint.serial.channel), path);
    items[2].item.modbus_register.writable = true;
    deadline_ipc_results = 0U;
    char error[256] = {0};
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = deadline_ipc_command},
    });
    assert(acquisition != NULL);
    assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(),
                                  error, sizeof(error)));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));

    struct pollfd ready = {.fd = master, .events = POLLIN};
    assert(poll(&ready, 1, 3000) == 1);
    uint8_t frame[4096];
    const ssize_t initial_size = read(master, frame, sizeof(frame));
    assert(initial_size > 0 && frame[1] == 3U);
    int fill_fd = open(path, O_WRONLY | O_NOCTTY | O_NONBLOCK);
    assert(fill_fd >= 0);
    const uint8_t filler[4096] = {0x55U};
    size_t queued = 0U;
    bool full = false;
    while (queued < 1024U * 1024U) {
        const ssize_t count = write(fill_fd, filler, sizeof(filler));
        if (count > 0) {
            queued += (size_t)count;
            continue;
        }
        assert(count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
        full = true;
        break;
    }
    assert(full && queued > sizeof(filler));
    const uint8_t byte = 0x55U;
    while (queued < 1024U * 1024U) {
        const ssize_t count = write(fill_fd, &byte, sizeof(byte));
        if (count == 1) {
            ++queued;
            continue;
        }
        assert(count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
        break;
    }

    iot_edge_v1_CommandRequest request = iot_edge_v1_CommandRequest_init_zero;
    const uint8_t command_id[16] = {0x72U}, device_id[16] = {2U};
    set_id(&request.command_id, command_id);
    set_id(&request.device_id, device_id);
    request.values_count = 1U;
    edge_copy_text(request.values[0].element_id, sizeof(request.values[0].element_id), "holding-1");
    request.values[0].has_expected = true;
    request.values[0].expected.kind = iot_edge_v1_ValueKind_VALUE_STRING;
    request.values[0].expected.which_value =
        iot_edge_v1_ScalarValue_string_value_tag;
    edge_copy_text(request.values[0].expected.value.string_value, sizeof(request.values[0].expected.value.string_value), "44");
    request.timeout_ms = 5000U;
    request.has_start_before_ms = true;
    request.start_before_ms = 1700000006000LL;
    const uint64_t start_before_monotonic_ms = monotonic_ms() + 1200U;
    assert(edge_acquisition_command_for_platform_until(
        acquisition, (const uint8_t[16]){0}, &request,
        start_before_monotonic_ms, UINT64_MAX, error, sizeof(error)));

    const uint64_t result_deadline = monotonic_ms() + 5000U;
    while (deadline_ipc_results == 0U && monotonic_ms() < result_deadline) {
        struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition),
                               .events = POLLIN};
        (void)poll(&event, 1U, 20);
        edge_acquisition_tick(acquisition, monotonic_ms());
    }
    assert(deadline_ipc_results == 1U &&
           monotonic_ms() >= start_before_monotonic_ms);
    size_t transmitted = 0U;
    for (;;) {
        const ssize_t count = read(master, frame, sizeof(frame));
        if (count > 0) {
            transmitted += (size_t)count;
            continue;
        }
        assert(count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
        break;
    }
    assert(transmitted >= queued);
    const size_t command_bytes = transmitted - queued;
    if (deadline_ipc_state == iot_edge_v1_CommandState_COMMAND_STATE_REJECTED) {
        assert(!deadline_ipc_ack_missing && command_bytes == 0U);
    } else {
        assert(deadline_ipc_state == iot_edge_v1_CommandState_COMMAND_STATE_TIMED_OUT &&
               deadline_ipc_ack_missing && command_bytes > 0U && command_bytes <= 8U);
    }
    close(fill_fd);
    destroy_fixture(acquisition);
    close(master);
}

static unsigned priority_telemetry_records, priority_command_results;
static bool priority_telemetry(void *context, const uint8_t platform[16],
                               const iot_edge_v1_TelemetryRecord *record) {
    (void)context; (void)platform;
    assert(record->protocol == iot_edge_v1_Protocol_PROTOCOL_MODBUS);
    assert(record->values_count == 1U);
    assert(record->values[0].has_value);
    assert(record->values[0].value.which_value == iot_edge_v1_ScalarValue_double_value_tag);
    ++priority_telemetry_records;
    return true;
}
static bool priority_command(void *context, const uint8_t platform[16],
                             const iot_edge_v1_CommandResult *result) {
    (void)context; (void)platform;
    assert(result->state >= iot_edge_v1_CommandState_COMMAND_STATE_SUCCEEDED);
    ++priority_command_results;
    return true;
}
static void receive_modbus_request(int fd, uint8_t request[12]) {
    assert(recv(fd, request, 7, MSG_WAITALL) == 7);
    const size_t length = (size_t)request[4] * 256U + request[5];
    assert(length == 6U);
    assert(recv(fd, request + 7, 5, MSG_WAITALL) == 5);
}
static void send_modbus_read_response(int fd, const uint8_t request[12], uint8_t value) {
    uint8_t response[11];
    memcpy(response, request, 7);
    response[4] = 0; response[5] = 5;
    response[7] = 3; response[8] = 2;
    response[9] = 0; response[10] = value;
    assert(send(fd, response, sizeof(response), 0) == (ssize_t)sizeof(response));
}

typedef struct {
    unsigned samples;
    unsigned reports;
    int64_t last_sample_ms;
    bool s7;
} cadence_fixture;

static void cadence_sample(void *context, const uint8_t platform[16],
                            const edge_acquisition_sample *sample) {
    (void)platform;
    cadence_fixture *fixture = context;
    if (sample == NULL)
        return;
    assert(sample->valid && sample->device_id[0] == 2U);
    assert(strcmp(sample->element_id, fixture->s7 ? "s7-00" : "holding-1") == 0);
    assert(sample->observed_at_ms > fixture->last_sample_ms);
    const unsigned expected = 100U + fixture->samples;
    if (fixture->s7) {
        assert(sample->value.which_value == iot_edge_v1_ScalarValue_unsigned_value_tag);
        assert(sample->value.value.unsigned_value == expected);
    } else {
        assert(sample->value.which_value == iot_edge_v1_ScalarValue_double_value_tag);
        assert(sample->value.value.double_value == (double)expected);
    }
    fixture->last_sample_ms = sample->observed_at_ms;
    ++fixture->samples;
}

static bool cadence_telemetry(void *context, const uint8_t platform[16],
                               const iot_edge_v1_TelemetryRecord *record) {
    (void)platform;
    cadence_fixture *fixture = context;
    assert(record->values_count == 1U);
    assert(record->protocol == (fixture->s7 ? iot_edge_v1_Protocol_PROTOCOL_S7
                                           : iot_edge_v1_Protocol_PROTOCOL_MODBUS));
    ++fixture->reports;
    return true;
}

static void wait_cadence_callbacks(edge_acquisition *acquisition,
                                   cadence_fixture *fixture,
                                   unsigned samples, unsigned reports) {
    const uint64_t deadline = monotonic_ms() + 2000U;
    while ((fixture->samples < samples || fixture->reports < reports) &&
           monotonic_ms() < deadline) {
        struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition),
                               .events = POLLIN};
        (void)poll(&event, 1U, 20);
        edge_acquisition_tick(acquisition, monotonic_ms());
    }
    /* A sample event precedes the optional report event in the worker. Drain
     * that tail too, so an unwanted report cannot escape the count assertion. */
    const uint64_t settled_at = monotonic_ms() + 100U;
    while (monotonic_ms() < settled_at) {
        struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition),
                               .events = POLLIN};
        (void)poll(&event, 1U, 10);
        edge_acquisition_tick(acquisition, monotonic_ms());
    }
    assert(fixture->samples == samples && fixture->reports == reports);
}

static void verify_configured_cadence_over_loopback(bool s7, bool explicit_interval) {
    struct sockaddr_in address;
    const int listener = open_s7_listener(&address);
    iot_edge_v1_ConfigItem items[3];
    edge_runtime_config config = s7
        ? make_s7_config(items, ntohs(address.sin_port), 1U, false, 300U)
        : make_config(items);
    items[0].item.endpoint.port = ntohs(address.sin_port);
    items[1].item.device.io_interval_ms = explicit_interval ? 3000U : 0U;
    items[1].item.device.report_interval_sec = explicit_interval ? 300U : 3U;
    cadence_fixture fixture = {.s7 = s7};
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = cadence_telemetry, .command = command, .sample = cadence_sample}, .context = &fixture,
    });
    assert(acquisition != NULL);
    char error[256] = {0};
    assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(),
                                  error, sizeof(error)));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    const int fd = accept_s7_with_ticks(listener, acquisition, 3000U);
    assert(fd >= 0);
    if (s7)
        s7_server_handshake(fd);
    uint8_t request[1024];
    if (s7)
        receive_s7_request(fd, request);
    else
        receive_modbus_request(fd, request);
    const uint64_t first_read_ms = monotonic_ms();
    if (s7)
        s7_send_read_response(fd, request, 0U, TEST_S7_RESPONSE_VALID);
    else
        send_modbus_read_response(fd, request, 100U);
    /* The initial real sample reaches IPC consumers without waiting for the
     * three-second read period or the independent 300-second report period. */
    wait_cadence_callbacks(acquisition, &fixture, 1U, 1U);

    const uint64_t quiet_until = first_read_ms + 1500U;
    while (monotonic_ms() < quiet_until) {
        struct pollfd next = {.fd = fd, .events = POLLIN};
        assert(poll(&next, 1U, 20) == 0);
        edge_acquisition_tick(acquisition, monotonic_ms());
        assert(fixture.samples == 1U && fixture.reports == 1U);
    }
    struct pollfd next = {.fd = fd, .events = POLLIN};
    assert(poll(&next, 1U, 5000) == 1);
    assert(monotonic_ms() - first_read_ms >= 2500U);
    if (s7) {
        receive_s7_request(fd, request);
        assert(request[17] == 4U);
        s7_send_read_response(fd, request, 1U, TEST_S7_RESPONSE_VALID);
    } else {
        receive_modbus_request(fd, request);
        assert(request[7] == 3U);
        send_modbus_read_response(fd, request, 101U);
    }
    wait_cadence_callbacks(acquisition, &fixture, 2U, explicit_interval ? 1U : 2U);
    assert(fixture.last_sample_ms > 0);
    struct pollfd reconnect = {.fd = listener, .events = POLLIN};
    assert(poll(&reconnect, 1U, 0) == 0); /* Both reads reused the same session. */
    destroy_fixture(acquisition);
    close(fd);
    close(listener);
}

static unsigned complete_modbus_records;
static bool complete_modbus_telemetry(void *context, const uint8_t platform[16],
                                      const iot_edge_v1_TelemetryRecord *record) {
    (void)context;
    (void)platform;
    assert(record->protocol == iot_edge_v1_Protocol_PROTOCOL_MODBUS);
    assert(record->raw_payloads_count == 2U);
    if (raw_fixture) {
        assert(record->values_count == 0U);
    } else {
        assert(record->values_count == 2U);
        assert(strcmp(record->values[0].element_id, "holding-1") == 0);
        assert(strcmp(record->values[1].element_id, "holding-2") == 0);
        assert(record->values[0].value.value.double_value == 100.0);
        assert(record->values[1].value.value.double_value == 200.0);
    }
    ++complete_modbus_records;
    return true;
}

static void modbus_answer_scan(int fd, bool fail_second) {
    for (unsigned index = 0U; index < 2U; ++index) {
        uint8_t request[12];
        receive_modbus_request(fd, request);
        assert(request[7] == 3U);
        const bool second = request[9] == 100U;
        assert(second || request[9] == 0U);
        if (second && fail_second && raw_fixture) {
            /* Raw telemetry accepts opaque values; fail the frame itself. */
            uint8_t malformed[10];
            memcpy(malformed, request, 7U);
            malformed[4] = 0U;
            malformed[5] = 4U;
            malformed[7] = 3U;
            malformed[8] = 1U;
            malformed[9] = 0U;
            assert(send(fd, malformed, sizeof(malformed), 0) ==
                   (ssize_t)sizeof(malformed));
        } else if (second) {
            /* A valid Modbus frame containing a non-finite FLOAT32 value must
             * not publish the otherwise-valid first register. */
            uint8_t response[13];
            memcpy(response, request, 7U);
            response[4] = 0U;
            response[5] = 7U;
            response[7] = 3U;
            response[8] = 4U;
            response[9] = fail_second ? 0x7fU : 0x43U;
            response[10] = fail_second ? 0xc0U : 0x48U;
            response[11] = response[12] = 0U;
            assert(send(fd, response, sizeof(response), 0) ==
                   (ssize_t)sizeof(response));
        } else {
            send_modbus_read_response(fd, request, 100U);
        }
    }
}

static void verify_modbus_incomplete_scan_not_reported(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET,
                                  .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0);
    socklen_t address_size = sizeof(address);
    assert(getsockname(listener, (struct sockaddr *)&address, &address_size) == 0);
    assert(listen(listener, 1) == 0);

    iot_edge_v1_ConfigItem items[4];
    edge_runtime_config config = make_config(items);
    items[0].item.endpoint.port = ntohs(address.sin_port);
    items[1].item.device.io_interval_ms = 1000U;
    items[1].item.device.report_interval_sec = 1U;
    items[3] = items[2];
    edge_copy_text(items[3].item.modbus_register.element_id, sizeof(items[3].item.modbus_register.element_id), "holding-2");
    items[3].item.modbus_register.address = 100U;
    items[3].item.modbus_register.quantity = 2U;
    edge_copy_text(items[3].item.modbus_register.data_type, sizeof(items[3].item.modbus_register.data_type), "FLOAT32");
    config.item_count = 4U;
    complete_modbus_records = 0U;
    gateway_samples = 0;
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = complete_modbus_telemetry, .command = command, .sample = gateway_sample},
    });
    assert(acquisition != NULL);
    char error[256] = {0};
    if (!edge_acquisition_apply(acquisition, &config, monotonic_ms(),
                                error, sizeof(error))) {
        fprintf(stderr, "Modbus full-scan fixture configuration failed: %s\\n", error);
        abort();
    }
    const uint8_t platform_id[16] = {0};
    assert(edge_acquisition_set_raw_telemetry(acquisition, platform_id, raw_fixture));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    struct pollfd ready = {.fd = listener, .events = POLLIN};
    assert(poll(&ready, 1U, 3000) == 1);
    const int fd = accept(listener, NULL, NULL);
    assert(fd >= 0);
    const struct timeval timeout = {.tv_sec = 3};
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);

    modbus_answer_scan(fd, false);
    modbus_answer_scan(fd, false);
    const uint64_t baseline_deadline = monotonic_ms() + 5000U;
    while (complete_modbus_records == 0U && monotonic_ms() < baseline_deadline) {
        edge_acquisition_tick(acquisition, monotonic_ms());
        usleep(10000U);
    }
    assert(complete_modbus_records >= 1U && gateway_samples);
    /* Both full scans may already have queued their records before the parent
     * drains worker events. Establish the settled baseline before injecting. */
    const uint64_t settled_at = monotonic_ms() + 150U;
    while (monotonic_ms() < settled_at) {
        edge_acquisition_tick(acquisition, monotonic_ms());
        usleep(10000U);
    }
    const unsigned baseline_records = complete_modbus_records;

    modbus_answer_scan(fd, true);
    const uint64_t invalid_deadline = monotonic_ms() + 1200U;
    while (monotonic_ms() < invalid_deadline) {
        edge_acquisition_tick(acquisition, monotonic_ms());
        usleep(10000U);
    }
    assert(complete_modbus_records == baseline_records);

    modbus_answer_scan(fd, false);
    const uint64_t recovery_deadline = monotonic_ms() + 3000U;
    while (complete_modbus_records == baseline_records && monotonic_ms() < recovery_deadline) {
        edge_acquisition_tick(acquisition, monotonic_ms());
        usleep(10000U);
    }
    assert(complete_modbus_records > baseline_records);
    destroy_fixture(acquisition);
    close(fd);
    close(listener);
}
static unsigned acknowledged_readback_results;
static bool acknowledged_readback_ack_missing;
static iot_edge_v1_CommandState acknowledged_readback_state;
static char acknowledged_readback_message[257];
static bool acknowledged_readback_command(void *context, const uint8_t platform[16],
                                           const iot_edge_v1_CommandResult *result) {
    (void)context;
    (void)platform;
    ++acknowledged_readback_results;
    acknowledged_readback_ack_missing = result->write_ack_missing;
    acknowledged_readback_state = result->state;
    edge_copy_text(acknowledged_readback_message, sizeof(acknowledged_readback_message), result->message);
    return true;
}

static iot_edge_v1_CommandRequest holding_write_request(uint8_t id) {
    iot_edge_v1_CommandRequest request = iot_edge_v1_CommandRequest_init_zero;
    const uint8_t command_id[16] = {id}, device_id[16] = {2U};
    set_id(&request.command_id, command_id);
    set_id(&request.device_id, device_id);
    request.values_count = 1U;
    edge_copy_text(request.values[0].element_id, sizeof(request.values[0].element_id), "holding-1");
    request.values[0].has_expected = true;
    request.values[0].expected.kind = iot_edge_v1_ValueKind_VALUE_STRING;
    request.values[0].expected.which_value = iot_edge_v1_ScalarValue_string_value_tag;
    edge_copy_text(request.values[0].expected.value.string_value, sizeof(request.values[0].expected.value.string_value), "43");
    request.timeout_ms = 5000U;
    request.has_start_before_ms = true;
    request.start_before_ms = 1700000005000LL;
    return request;
}

static void verify_acknowledged_write_with_offline_readback(void) {
    const int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET,
                                  .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0);
    socklen_t address_size = sizeof(address);
    assert(getsockname(listener, (struct sockaddr *)&address, &address_size) == 0);
    assert(listen(listener, 1) == 0);

    iot_edge_v1_ConfigItem items[3];
    edge_runtime_config config = make_config(items);
    items[0].item.endpoint.port = ntohs(address.sin_port);
    items[1].item.device.io_interval_ms = 300000U;
    items[1].item.device.report_interval_sec = 300U;
    items[2].item.modbus_register.writable = true;
    acknowledged_readback_results = 0U;
    acknowledged_readback_message[0] = '\0';
    char error[256] = {0};
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = acknowledged_readback_command},
    });
    assert(acquisition != NULL);
    assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(),
                                  error, sizeof(error)));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    struct pollfd ready = {.fd = listener, .events = POLLIN};
    assert(poll(&ready, 1, 3000) == 1);
    const int peer = accept(listener, NULL, NULL);
    assert(peer >= 0);
    struct timeval timeout = {.tv_sec = 3};
    assert(setsockopt(peer, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    uint8_t request_frame[12];
    receive_modbus_request(peer, request_frame);
    assert(request_frame[7] == 3U);
    send_modbus_read_response(peer, request_frame, 42U);

    const iot_edge_v1_CommandRequest request = holding_write_request(0x73U);
    assert(edge_acquisition_command_for_platform_until(
        acquisition, (const uint8_t[16]){0}, &request,
        monotonic_ms() + 60000U, UINT64_MAX, error, sizeof(error)));
    receive_modbus_request(peer, request_frame);
    assert(request_frame[7] == 6U);
    assert(send(peer, request_frame, sizeof(request_frame), 0) ==
           (ssize_t)sizeof(request_frame));
    receive_modbus_request(peer, request_frame);
    assert(request_frame[7] == 3U);
    close(peer);

    const uint64_t result_deadline = monotonic_ms() + 3000U;
    while (acknowledged_readback_results == 0U && monotonic_ms() < result_deadline) {
        struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition),
                               .events = POLLIN};
        (void)poll(&event, 1U, 20);
        edge_acquisition_tick(acquisition, monotonic_ms());
    }
    assert(acknowledged_readback_results == 1U);
    assert(!acknowledged_readback_ack_missing);
    assert(acknowledged_readback_state ==
           iot_edge_v1_CommandState_COMMAND_STATE_DEVICE_OFFLINE ||
           acknowledged_readback_state ==
               iot_edge_v1_CommandState_COMMAND_STATE_TIMED_OUT);
    assert(strstr(acknowledged_readback_message,
                  "write acknowledged; readback failed or unavailable") != NULL);
    destroy_fixture(acquisition);
    close(listener);
}

static void verify_write_priority_across_devices(void) {
    int listener = socket(AF_INET, SOCK_STREAM, 0); assert(listener >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(listener, (struct sockaddr *)&address, sizeof(address)) == 0);
    socklen_t address_size = sizeof(address);
    assert(getsockname(listener, (struct sockaddr *)&address, &address_size) == 0);
    assert(listen(listener, 1) == 0);
    int listener_b = socket(AF_INET, SOCK_STREAM, 0); assert(listener_b >= 0);
    struct sockaddr_in address_b = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    assert(bind(listener_b, (struct sockaddr *)&address_b, sizeof(address_b)) == 0);
    socklen_t address_b_size = sizeof(address_b);
    assert(getsockname(listener_b, (struct sockaddr *)&address_b, &address_b_size) == 0);
    assert(listen(listener_b, 1) == 0);

    iot_edge_v1_ConfigItem items[6];
    edge_runtime_config config = make_config(items);
    items[0].item.endpoint.port = ntohs(address.sin_port);
    items[1].item.device.io_interval_ms = 1000U;
    items[1].item.device.report_interval_sec = 1U;
    items[2].item.modbus_register.address = 10U;
    items[2].item.modbus_register.writable = true;
    items[3] = items[0];
    const uint8_t endpoint_b_id[16] = {4U}, device_b_id[16] = {3U};
    set_id(&items[3].item.endpoint.endpoint_id, endpoint_b_id);
    items[3].item.endpoint.port = ntohs(address_b.sin_port);
    items[4] = items[1];
    set_id(&items[4].item.device.device_id, device_b_id);
    set_id(&items[4].item.device.endpoint_id, endpoint_b_id);
    edge_copy_text(items[4].item.device.device_code, sizeof(items[4].item.device.device_code), "OFFLINE02");
    items[4].item.device.modbus_slave_id = 2U;
    items[5] = items[2];
    set_id(&items[5].item.modbus_register.device_id, device_b_id);
    edge_copy_text(items[5].item.modbus_register.element_id, sizeof(items[5].item.modbus_register.element_id), "holding-b");
    items[5].item.modbus_register.address = 20U;
    config.item_count = 6U;
    config.endpoint_count = 2U;
    config.device_count = 2U;

    priority_telemetry_records = priority_command_results = 0U;
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = priority_telemetry, .command = priority_command},
    });
    assert(acquisition != NULL);
    char error[256] = {0};
    assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(), error, sizeof(error)));
    assert(edge_acquisition_device_count(acquisition) == 2U);
    iot_edge_v1_CommandRequest command_request = iot_edge_v1_CommandRequest_init_zero;
    const uint8_t command_id[16] = {7U}, device_a_id[16] = {2U};
    set_id(&command_request.command_id, command_id);
    set_id(&command_request.device_id, device_a_id);
    command_request.values_count = 1U;
    edge_copy_text(command_request.values[0].element_id, sizeof(command_request.values[0].element_id), "holding-1");
    command_request.values[0].has_expected = true;
    command_request.values[0].expected.kind = iot_edge_v1_ValueKind_VALUE_STRING;
    command_request.values[0].expected.which_value = iot_edge_v1_ScalarValue_string_value_tag;
    edge_copy_text(command_request.values[0].expected.value.string_value, sizeof(command_request.values[0].expected.value.string_value), "42");
    command_request.timeout_ms = 10000U;
    command_request.has_start_before_ms = true;
    command_request.start_before_ms = 1;
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    assert(edge_acquisition_command_for_platform_until(
        acquisition, (const uint8_t[16]){0}, &command_request,
        monotonic_ms() + 60000U, UINT64_MAX, error, sizeof(error)));

    struct pollfd ready = {.fd = listener, .events = POLLIN};
    assert(poll(&ready, 1, 3000) == 1);
    int fd = accept(listener, NULL, NULL); assert(fd >= 0);
    ready.fd = listener_b;
    assert(poll(&ready, 1, 3000) == 1);
    int fd_b = accept(listener_b, NULL, NULL); assert(fd_b >= 0);
    struct timeval timeout = {.tv_sec = 5};
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    assert(setsockopt(fd_b, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    uint8_t request[12];
    receive_modbus_request(fd, request);
    assert(request[6] == 1U && request[7] == 6U && request[8] == 0U && request[9] == 10U);
    assert(request[10] == 0U && request[11] == 42U);
    assert(send(fd, request, sizeof(request), 0) == (ssize_t)sizeof(request));

    /* The queued write must precede both devices' reads in this worker pass. */
    receive_modbus_request(fd, request);
    assert(request[6] == 1U && request[7] == 3U && request[9] == 10U);
    send_modbus_read_response(fd, request, 10U);
    receive_modbus_request(fd_b, request);
    assert(request[6] == 2U && request[7] == 3U && request[9] == 20U);
    send_modbus_read_response(fd_b, request, 20U);

    /* A later pass still polls A then B, and never replays the completed write. */
    bool saw_next_a = false, saw_next_b = false;
    const uint64_t deadline = monotonic_ms() + 5000U;
    while ((!saw_next_a || !saw_next_b) && monotonic_ms() < deadline) {
        if (!saw_next_a) {
            receive_modbus_request(fd, request);
            assert(request[6] == 1U && request[7] == 3U && request[9] == 10U);
            saw_next_a = true;
            send_modbus_read_response(fd, request, 11U);
        } else {
            receive_modbus_request(fd_b, request);
            assert(request[6] == 2U && request[7] == 3U && request[9] == 20U);
            saw_next_b = true;
            send_modbus_read_response(fd_b, request, 21U);
        }
    }
    assert(saw_next_a && saw_next_b);
    const uint64_t result_deadline = monotonic_ms() + 3000U;
    while (priority_command_results == 0U && monotonic_ms() < result_deadline) {
        struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition), .events = POLLIN};
        (void)poll(&event, 1U, 20);
        edge_acquisition_tick(acquisition, monotonic_ms());
    }
    assert(priority_command_results == 1U);
    edge_acquisition_tick(acquisition, monotonic_ms());
    assert(priority_command_results == 1U);
    assert(priority_telemetry_records >= 1U);
    close(fd); close(fd_b); close(listener); close(listener_b); destroy_fixture(acquisition);
}

static iot_edge_v1_SerialDebugEvent serial_events[512];
static size_t serial_event_count;
static void serial_event(void *context, const uint8_t platform[16], const iot_edge_v1_SerialDebugEvent *event) {
    (void)context; (void)platform;
    assert(serial_event_count < 512);
    serial_events[serial_event_count++] = *event;
}
static const iot_edge_v1_SerialDebugEvent *await_serial_event(edge_acquisition *acquisition,
    uint8_t session, uint64_t request, const char *kind, size_t start) {
    const uint64_t deadline = monotonic_ms() + 5000;
    while (monotonic_ms() < deadline) {
        edge_acquisition_tick(acquisition, monotonic_ms());
        for (size_t i = start; i < serial_event_count; ++i)
            if (serial_events[i].session_id.bytes[0] == session &&
                serial_events[i].request_sequence == request && !strcmp(serial_events[i].kind, kind))
                return &serial_events[i];
        usleep(10000);
    }
    fprintf(stderr, "missing serial event: session=%u request=%llu kind=%s\n", session,
            (unsigned long long)request, kind);
    abort();
}
static iot_edge_v1_SerialDebugRequest serial_request(uint8_t id, uint64_t sequence,
    const char *action, const char *path) {
    iot_edge_v1_SerialDebugRequest request = iot_edge_v1_SerialDebugRequest_init_zero;
    const uint8_t session[16] = {id};
    set_id(&request.session_id, session);
    request.request_sequence = sequence;
    edge_copy_text(request.action, sizeof(request.action), action);
    request.has_settings = true;
    edge_copy_text(request.settings.channel, sizeof(request.settings.channel), path);
    request.settings.baud_rate = 9600; request.settings.data_bits = 8; request.settings.stop_bits = 1;
    strcpy(request.settings.parity, "none");
    return request;
}

static pid_t wait_for_restarted_worker(edge_acquisition *acquisition,
                                       pid_t previous_pid, uint64_t timeout_ms) {
    const uint64_t deadline = monotonic_ms() + timeout_ms;
    while (monotonic_ms() < deadline) {
        edge_acquisition_tick(acquisition, monotonic_ms());
        const pid_t current_pid = edge_acquisition_child(acquisition);
        if (current_pid > 0 && current_pid != previous_pid)
            return current_pid;
        usleep(10000U);
    }
    return -1;
}

static void verify_restarted_worker_does_not_replay_command(int master,
                                                             edge_acquisition *acquisition) {
    uint8_t bytes[256];
    size_t size = 0U;
    const uint64_t deadline = monotonic_ms() + 1400U;
    while (monotonic_ms() < deadline) {
        edge_acquisition_tick(acquisition, monotonic_ms());
        struct pollfd ready = {.fd = master, .events = POLLIN};
        const int result = poll(&ready, 1U, 20);
        if (result < 0 && errno == EINTR)
            continue;
        assert(result >= 0);
        if (result == 0 || (ready.revents & POLLIN) == 0)
            continue;
        assert(size < sizeof(bytes));
        const ssize_t count = read(master, bytes + size, sizeof(bytes) - size);
        if (count > 0) {
            size += (size_t)count;
        } else {
            assert(count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EIO));
        }
    }
    assert(size >= 8U && size % 8U == 0U);
    for (size_t offset = 0U; offset < size; offset += 8U)
        assert(bytes[offset] == 1U && bytes[offset + 1U] == 3U);
}

static void verify_worker_kill_and_old_command_not_replayed(void) {
    serial_event_count = 0U;
    const int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    assert(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0);
    char path[97];
    edge_copy_text(path, sizeof(path), ptsname(master));
    iot_edge_v1_ConfigItem items[3];
    edge_runtime_config config = make_config(items);
    make_serial_config(items, 9600U);
    edge_copy_text(items[0].item.endpoint.serial.channel, sizeof(items[0].item.endpoint.serial.channel), path);
    items[2].item.modbus_register.writable = true;
    const uint8_t platform[16] = {0U};
    char error[256] = {0};
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = command, .serial = serial_event}, .serial_path = path, .serial_rs485 = false,
    });
    assert(acquisition != NULL);
    assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(),
                                  error, sizeof(error)));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));

    iot_edge_v1_CommandRequest request = iot_edge_v1_CommandRequest_init_zero;
    const uint8_t command_id[16] = {0x76U}, device_id[16] = {2U};
    set_id(&request.command_id, command_id);
    set_id(&request.device_id, device_id);
    request.values_count = 1U;
    edge_copy_text(request.values[0].element_id, sizeof(request.values[0].element_id), "holding-1");
    request.values[0].has_expected = true;
    request.values[0].expected.kind = iot_edge_v1_ValueKind_VALUE_STRING;
    request.values[0].expected.which_value =
        iot_edge_v1_ScalarValue_string_value_tag;
    edge_copy_text(request.values[0].expected.value.string_value, sizeof(request.values[0].expected.value.string_value), "46");
    request.timeout_ms = 10000U;
    request.has_start_before_ms = true;
    request.start_before_ms = 1700000008000LL;
    const uint64_t accepted_at = monotonic_ms();
    assert(edge_acquisition_command_for_platform_until(
        acquisition, platform, &request, accepted_at + 30000U,
        accepted_at + 30000U, error, sizeof(error)));

    iot_edge_v1_SerialDebugRequest serial = serial_request(0x76U, 1U, "open", path);
    assert(edge_acquisition_serial_request(acquisition, platform, &serial));
    (void)await_serial_event(acquisition, 0x76U, 1U, "state", 0U);
    serial = serial_request(0x76U, 2U, "manual", path);
    assert(edge_acquisition_serial_request(acquisition, platform, &serial));
    assert(await_serial_event(acquisition, 0x76U, 2U, "state", 0U)->manual);
    usleep(50000U);
    uint8_t discarded[256];
    while (read(master, discarded, sizeof(discarded)) > 0) {
    }
    assert(errno == EAGAIN || errno == EWOULDBLOCK);

    pid_t child = edge_acquisition_child(acquisition);
    assert(child > 0);
    const uint64_t invalidation_started = monotonic_ms();
    edge_acquisition_invalidate_command_clock(acquisition, platform);
    assert(monotonic_ms() - invalidation_started < 250U);

    for (unsigned restart = 0U; restart < 2U; ++restart) {
        assert(kill(child, SIGKILL) == 0);
        const pid_t replacement = wait_for_restarted_worker(acquisition, child, 8000U);
        assert(replacement > 0);
        verify_restarted_worker_does_not_replay_command(master, acquisition);
        child = replacement;
    }
    destroy_fixture(acquisition);
    close(master);
}

static void verify_serial_debug(void) {
    serial_event_count = 0;
    const int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    assert(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0);
    char path[97];
    edge_copy_text(path, sizeof(path), ptsname(master));
    const uint8_t platform[16] = {0}, other_platform[16] = {9};
    iot_edge_v1_ConfigItem values[3];
    edge_runtime_config config = make_config(values);
    make_serial_config(values, 9600);
    edge_copy_text(values[0].item.endpoint.serial.channel, sizeof(values[0].item.endpoint.serial.channel), path);
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = command, .serial = serial_event}, .serial_path = path, .serial_rs485 = false,
    });
    char error[256] = {0};
    assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(), error, sizeof(error)));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    iot_edge_v1_SerialDebugRequest request = serial_request(1, 1, "open", path);
    assert(edge_acquisition_serial_request(acquisition, platform, &request));
    assert(!await_serial_event(acquisition, 1, 1, "state", 0)->manual);
    const iot_edge_v1_SerialDebugEvent *automatic = await_serial_event(acquisition, 1, 0, "data", 0);
    assert(!strcmp(automatic->direction, "TX") && automatic->data.size > 0);
    request = serial_request(1, 2, "write", path);
    request.data.size = 1; request.data.bytes[0] = 0xff;
    assert(edge_acquisition_serial_request(acquisition, platform, &request));
    (void)await_serial_event(acquisition, 1, 2, "error", 0);
    request = serial_request(1, 3, "manual", path);
    assert(edge_acquisition_serial_request(acquisition, platform, &request));
    assert(await_serial_event(acquisition, 1, 3, "state", 0)->manual);
    uint8_t bytes[128];
    while (read(master, bytes, sizeof(bytes)) > 0) {}
    const uint8_t raw[] = {0x00, 0xff, 0x0a, 0x80};
    request = serial_request(1, 4, "write", path);
    request.data.size = sizeof(raw); memcpy(request.data.bytes, raw, sizeof(raw));
    assert(edge_acquisition_serial_request(acquisition, platform, &request));
    (void)await_serial_event(acquisition, 1, 4, "sent", 0);
    assert(read(master, bytes, sizeof(bytes)) == (ssize_t)sizeof(raw) && !memcmp(bytes, raw, sizeof(raw)));
    // Duplicate delivery must never send the manual bytes twice.
    assert(edge_acquisition_serial_request(acquisition, platform, &request));
    usleep(200000);
    edge_acquisition_tick(acquisition, monotonic_ms());
    assert(read(master, bytes, sizeof(bytes)) < 0 && errno == EAGAIN);
    size_t start = serial_event_count;
    assert(write(master, raw, sizeof(raw)) == (ssize_t)sizeof(raw));
    const iot_edge_v1_SerialDebugEvent *received = await_serial_event(acquisition, 1, 0, "data", start);
    assert(!strcmp(received->direction, "RX") && received->data.size == sizeof(raw) &&
           !memcmp(received->data.bytes, raw, sizeof(raw)));
    request = serial_request(2, 1, "open", path);
    assert(edge_acquisition_serial_request(acquisition, other_platform, &request));
    (void)await_serial_event(acquisition, 2, 1, "state", 0);
    request = serial_request(2, 2, "manual", path);
    assert(edge_acquisition_serial_request(acquisition, other_platform, &request));
    (void)await_serial_event(acquisition, 2, 2, "error", 0);
    request = serial_request(1, 5, "close", path);
    assert(edge_acquisition_serial_request(acquisition, platform, &request));
    (void)await_serial_event(acquisition, 1, 5, "closed", 0);
    request = serial_request(2, 3, "manual", path);
    assert(edge_acquisition_serial_request(acquisition, other_platform, &request));
    assert(await_serial_event(acquisition, 2, 3, "state", 0)->manual);
    request = serial_request(3, 1, "open", path);
    assert(edge_acquisition_serial_request(acquisition, platform, &request));
    (void)await_serial_event(acquisition, 3, 1, "state", 0);
    request = serial_request(1, UINT64_MAX, "close", path);
    assert(edge_acquisition_serial_request(acquisition, platform, &request));
    request = serial_request(3, 2, "keepalive", path);
    assert(edge_acquisition_serial_request(acquisition, platform, &request));
    (void)await_serial_event(acquisition, 3, 2, "state", 0);
    start = serial_event_count;
    request = serial_request(2, 4, "monitor", path);
    assert(edge_acquisition_serial_request(acquisition, other_platform, &request));
    assert(!await_serial_event(acquisition, 2, 4, "state", start)->manual);
    automatic = await_serial_event(acquisition, 3, 0, "data", start);
    assert(!strcmp(automatic->direction, "TX"));
    // A worker restart releases manual ownership and invalidates the old identity.
    request = serial_request(2, 5, "manual", path);
    assert(edge_acquisition_serial_request(acquisition, other_platform, &request));
    (void)await_serial_event(acquisition, 2, 5, "state", 0);
    stop_worker(acquisition);
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    request = serial_request(2, 6, "keepalive", path);
    assert(edge_acquisition_serial_request(acquisition, other_platform, &request));
    (void)await_serial_event(acquisition, 2, 6, "closed", 0);
    // Losing both browser and platform cleanup still releases the physical port after its lease.
    request = serial_request(4, 1, "open", path);
    assert(edge_acquisition_serial_request(acquisition, platform, &request));
    (void)await_serial_event(acquisition, 4, 1, "state", 0);
    request = serial_request(4, 2, "manual", path);
    assert(edge_acquisition_serial_request(acquisition, platform, &request));
    (void)await_serial_event(acquisition, 4, 2, "state", 0);
    const uint64_t lease_deadline = monotonic_ms() + 65000;
    bool expired = false;
    start = serial_event_count;
    while (!expired && monotonic_ms() < lease_deadline) {
        edge_acquisition_tick(acquisition, monotonic_ms());
        for (size_t i = start; i < serial_event_count; ++i)
            if (serial_events[i].session_id.bytes[0] == 4 && !strcmp(serial_events[i].kind, "closed"))
                expired = !strcmp(serial_events[i].message, "serial debug lease expired");
        usleep(20000);
    }
    assert(expired);
    request = serial_request(5, 1, "open", path);
    assert(edge_acquisition_serial_request(acquisition, platform, &request));
    (void)await_serial_event(acquisition, 5, 1, "state", start);
    automatic = await_serial_event(acquisition, 5, 0, "data", start);
    assert(!strcmp(automatic->direction, "TX"));
    destroy_fixture(acquisition);
    close(master);
}

static void verify_command_expiry_while_serial_is_paused(void) {
    serial_event_count = 0U;
    const int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
    assert(master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0);
    char path[97];
    edge_copy_text(path, sizeof(path), ptsname(master));
    iot_edge_v1_ConfigItem items[3];
    edge_runtime_config config = make_config(items);
    make_serial_config(items, 9600U);
    edge_copy_text(items[0].item.endpoint.serial.channel, sizeof(items[0].item.endpoint.serial.channel), path);
    items[2].item.modbus_register.writable = true;
    deadline_ipc_results = 0U;
    const uint8_t platform[16] = {0U};
    char error[256] = {0};
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = deadline_ipc_command, .serial = serial_event}, .serial_path = path, .serial_rs485 = false,
    });
    assert(acquisition != NULL);
    assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(),
                                  error, sizeof(error)));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    iot_edge_v1_SerialDebugRequest serial = serial_request(0x73U, 1U, "open", path);
    assert(edge_acquisition_serial_request(acquisition, platform, &serial));
    assert(!await_serial_event(acquisition, 0x73U, 1U, "state", 0U)->manual);
    serial = serial_request(0x73U, 2U, "manual", path);
    assert(edge_acquisition_serial_request(acquisition, platform, &serial));
    assert(await_serial_event(acquisition, 0x73U, 2U, "state", 0U)->manual);
    uint8_t received[256];
    while (read(master, received, sizeof(received)) > 0) {
    }
    assert(errno == EAGAIN || errno == EWOULDBLOCK);

    iot_edge_v1_CommandRequest request = iot_edge_v1_CommandRequest_init_zero;
    const uint8_t command_id[16] = {0x73U}, device_id[16] = {2U};
    set_id(&request.command_id, command_id);
    set_id(&request.device_id, device_id);
    request.values_count = 1U;
    edge_copy_text(request.values[0].element_id, sizeof(request.values[0].element_id), "holding-1");
    request.values[0].has_expected = true;
    request.values[0].expected.kind = iot_edge_v1_ValueKind_VALUE_STRING;
    request.values[0].expected.which_value =
        iot_edge_v1_ScalarValue_string_value_tag;
    edge_copy_text(request.values[0].expected.value.string_value, sizeof(request.values[0].expected.value.string_value), "45");
    request.timeout_ms = 5000U;
    request.has_start_before_ms = true;
    request.start_before_ms = 1700000007000LL;
    const uint64_t start_before_monotonic_ms = monotonic_ms() + 650U;
    assert(edge_acquisition_command_for_platform_until(
        acquisition, platform, &request, start_before_monotonic_ms,
        UINT64_MAX, error, sizeof(error)));

    const uint64_t result_deadline = monotonic_ms() + 3000U;
    while (deadline_ipc_results == 0U && monotonic_ms() < result_deadline) {
        struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition),
                               .events = POLLIN};
        (void)poll(&event, 1U, 20);
        edge_acquisition_tick(acquisition, monotonic_ms());
    }
    assert(deadline_ipc_results == 1U &&
           deadline_ipc_state == iot_edge_v1_CommandState_COMMAND_STATE_REJECTED &&
           !deadline_ipc_ack_missing);
    assert(read(master, received, sizeof(received)) < 0 &&
           (errno == EAGAIN || errno == EWOULDBLOCK));

    deadline_ipc_results = 0U;
    const uint8_t age_limited_id[16] = {0x74U};
    set_id(&request.command_id, age_limited_id);
    const uint64_t age_test_now = monotonic_ms();
    assert(edge_acquisition_command_for_platform_until(
        acquisition, platform, &request, age_test_now + 10000U,
        age_test_now + 350U, error, sizeof(error)));
    const uint64_t age_result_deadline = monotonic_ms() + 3000U;
    while (deadline_ipc_results == 0U && monotonic_ms() < age_result_deadline) {
        struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition),
                               .events = POLLIN};
        (void)poll(&event, 1U, 20);
        edge_acquisition_tick(acquisition, monotonic_ms());
    }
    assert(deadline_ipc_results == 1U &&
           deadline_ipc_state == iot_edge_v1_CommandState_COMMAND_STATE_REJECTED &&
           !deadline_ipc_ack_missing);
    assert(read(master, received, sizeof(received)) < 0 &&
           (errno == EAGAIN || errno == EWOULDBLOCK));

    deadline_ipc_results = 0U;
    const uint8_t revoked_id[16] = {0x75U};
    set_id(&request.command_id, revoked_id);
    const uint64_t revoke_test_now = monotonic_ms();
    assert(edge_acquisition_command_for_platform_until(
        acquisition, platform, &request, revoke_test_now + 10000U,
        revoke_test_now + 10000U, error, sizeof(error)));
    edge_acquisition_invalidate_command_clock(acquisition, platform);
    const uint64_t revoked_result_deadline = monotonic_ms() + 3000U;
    while (deadline_ipc_results == 0U && monotonic_ms() < revoked_result_deadline) {
        struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition),
                               .events = POLLIN};
        (void)poll(&event, 1U, 20);
        edge_acquisition_tick(acquisition, monotonic_ms());
    }
    assert(deadline_ipc_results == 1U &&
           deadline_ipc_state == iot_edge_v1_CommandState_COMMAND_STATE_REJECTED &&
           !deadline_ipc_ack_missing);
    assert(read(master, received, sizeof(received)) < 0 &&
           (errno == EAGAIN || errno == EWOULDBLOCK));
    destroy_fixture(acquisition);
    close(master);
}

static bool drain_for_swap(edge_acquisition *acquisition) {
    assert(edge_acquisition_begin_swap(acquisition, monotonic_ms()));
    while (edge_acquisition_draining(acquisition) || acquisition->swap_state == EDGE_ACQ_RESUMING) {
        struct pollfd fd = {.fd = edge_acquisition_event_fd(acquisition), .events = POLLIN};
        const uint64_t now = monotonic_ms(), deadline = edge_acquisition_deadline(acquisition);
        assert(deadline);
        const int ready = poll(&fd, 1, deadline > now ? (int)(deadline - now) : 0);
        assert(ready >= 0 || errno == EINTR);
        edge_acquisition_tick(acquisition, monotonic_ms());
    }
    return edge_acquisition_drained(acquisition);
}

static unsigned external_io_reports;
static uint8_t first_external_io_id[16];
static bool allow_external_io_commit;
static bool external_io_telemetry(void *context, const uint8_t platform_id[16], const iot_edge_v1_TelemetryRecord *record) {
    (void)context; (void)platform_id;
    if (record->protocol != iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO) return true;
    assert(record->configuration_sha256.size == 32U && record->configuration_sha256.bytes[0] == 0xa5U);
    assert(record->values_count == 1U && record->values[0].has_value &&
           record->values[0].value.which_value == iot_edge_v1_ScalarValue_bool_value_tag &&
           record->values[0].value.value.bool_value);
    if (!external_io_reports) memcpy(first_external_io_id, record->record_id.bytes, 16U);
    else assert(!memcmp(first_external_io_id, record->record_id.bytes, 16U));
    ++external_io_reports;
    return allow_external_io_commit;
}

static void expiry_sample(void *context, const uint8_t platform[16],
                          const edge_acquisition_sample *sample) {
    (void)platform;
    unsigned *samples = context;
    assert(!strcmp(sample->element_id, "00000000-0000-4000-8000-000000000001"));
    assert(sample->valid == (*samples == 0));
    ++*samples;
}

static void verify_disconnected_point(const edge_acquisition_source *source) {
    unsigned samples = 0;
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = command, .sample = expiry_sample},
        .context = &samples,
    });
    char error[128];
    const uint64_t now = monotonic_ms();
    assert(acquisition && edge_acquisition_apply_multi(acquisition, source, 1, now, error, sizeof(error)));
    struct edge_acq_local_job jobs = {0};
    acquisition->local_job = &jobs;
    edge_local_driver.tick_shared(acquisition, now);
    struct pollfd input;
    edge_acq_local_interest(acquisition, &input, now);
    assert(poll(&input, 1, 2000) == 1);
    edge_acq_local_ready(acquisition, now);
    assert(samples == 1);
    /* Leave the record unacknowledged. Its retry and the point's expiry
     * both fall before the subscription may reconnect. */
    edge_local_driver.tick_shared(acquisition, now);
    const pid_t pid = jobs.watch.pid;
    assert(pid > 0 && kill(pid, SIGKILL) == 0);
    assert(waitpid(pid, NULL, 0) == pid);
    edge_acq_local_ready(acquisition, now + 1);
    edge_acq_local_exited(acquisition);
    assert(!acquisition->io_connected && acquisition->io_reconnect_ms > now + 1000);
    assert(edge_acq_local_deadline(acquisition) == now + 1000);
    edge_local_driver.tick_shared(acquisition, now + 999);
    assert(samples == 1);
    edge_local_driver.tick_shared(acquisition, now + 1000);
    assert(samples == 2 && edge_acq_local_deadline(acquisition) > now + 1000);
    edge_local_driver.tick_shared(acquisition, now + 2000);
    assert(samples == 2 && !jobs.watch.pid);
    acquisition->local_job = NULL;
    destroy_fixture(acquisition);
}

static void verify_external_io_independent_of_protocol(bool standalone) {
    external_io_reports = 0;
    allow_external_io_commit = false;
    iot_edge_v1_ConfigItem values[4];
    edge_runtime_config config = make_config(values);
    memset(config.digest, 0xa5, sizeof(config.digest));
    config.item_count = 4;
    values[3] = (iot_edge_v1_ConfigItem)iot_edge_v1_ConfigItem_init_zero;
    values[3].kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_EXTERNAL_IO;
    values[3].which_item = iot_edge_v1_ConfigItem_external_io_tag;
    iot_edge_v1_ExternalIoPointConfig *point = &values[3].item.external_io;
    const uint8_t device_id[16] = {2U}, model_id[16] = {4U}, platform_id[16] = {6U};
    set_id(&point->device_id, device_id); set_id(&point->model_id, model_id);
    strcpy(point->point_id, "00000000-0000-4000-8000-000000000001");
    strcpy(point->name, "input"); strcpy(point->channel, "di0");
    point->kind = iot_edge_v1_ExternalIoKind_EXTERNAL_IO_DI;
    if (standalone) {
        values[0].item.endpoint.transport = iot_edge_v1_Transport_TRANSPORT_EXTERNAL_IO;
        values[0].item.endpoint.protocol = values[1].item.device.protocol = iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO;
        values[0].item.endpoint.mode = iot_edge_v1_LinkMode_LINK_MODE_UNSPECIFIED;
        values[0].item.endpoint.ip[0] = '\0'; values[0].item.endpoint.port = 0;
        values[2] = values[3]; config.item_count = 3;
    }
    edge_acquisition_source source = {.platform_id = platform_id, .config = &config, .raw_telemetry = true, .external_io = true};
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = external_io_telemetry, .command = command},
    });
    assert(acquisition);
    char error[256] = {0};
    if (standalone) {
        verify_disconnected_point(&source);
        source.external_io = false;
    }
    assert(edge_acquisition_apply_multi(acquisition, &source, 1U, monotonic_ms(), error, sizeof(error)));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    if (standalone) {
        const uint64_t quiet_until = monotonic_ms() + 300U;
        while (monotonic_ms() < quiet_until) {
            struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition), .events = POLLIN};
            (void)poll(&event, 1U, 20);
            edge_acquisition_tick(acquisition, monotonic_ms());
        }
        assert(external_io_reports == 0U);
        assert(edge_acquisition_set_external_io(acquisition, platform_id, true));
    }
    const uint64_t deadline = monotonic_ms() + 5000U;
    while (external_io_reports < 1U && monotonic_ms() < deadline) {
        struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition), .events = POLLIN};
        (void)poll(&event, 1U, 20);
        edge_acquisition_tick(acquisition, monotonic_ms());
    }
    assert(external_io_reports == 1U);
    const pid_t original = acquisition->worker_pid;
    assert(edge_acquisition_set_external_io(acquisition, platform_id, false));
    assert(!drain_for_swap(acquisition));
    assert(acquisition->swap_state == EDGE_ACQ_RUNNING && acquisition->worker_pid == original);
    const unsigned pending = external_io_reports;
    allow_external_io_commit = true;
    while (external_io_reports == pending && monotonic_ms() < deadline) {
        struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition), .events = POLLIN};
        (void)poll(&event, 1U, 20);
        edge_acquisition_tick(acquisition, monotonic_ms());
    }
    assert(external_io_reports == pending + 1);
    assert(drain_for_swap(acquisition));
    assert(external_io_reports == pending + 1 && acquisition->worker_pid == original);
    destroy_fixture(acquisition);
}

static unsigned external_io_current_reports;
static double expected_current_milliamps;

static bool external_io_current_telemetry(void *context, const uint8_t platform_id[16],
                                          const iot_edge_v1_TelemetryRecord *record) {
    (void)context; (void)platform_id;
    if (record->protocol != iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO) return true;
    assert(record->values_count == 1U && record->values[0].has_value);
    assert(!strcmp(record->values[0].unit, "mA"));
    assert(record->values[0].value.kind == iot_edge_v1_ValueKind_VALUE_DOUBLE);
    assert(record->values[0].value.which_value == iot_edge_v1_ScalarValue_double_value_tag);
    assert(fabs(record->values[0].value.value.double_value - expected_current_milliamps) < 0.0000001);
    ++external_io_current_reports;
    return true;
}

static void verify_external_io_current(void) {
    const int64_t microamps[] = {4000, 12345, 20000};
    for (size_t i = 0; i < sizeof(microamps) / sizeof(microamps[0]); ++i) {
        edge_test_io_ai_microamps = microamps[i];
        expected_current_milliamps = (double)microamps[i] / 1000.0;
        external_io_current_reports = 0;
        iot_edge_v1_ConfigItem values[4];
        edge_runtime_config config = make_config(values);
        memset(config.digest, 0xa5, sizeof(config.digest));
        values[0].item.endpoint.transport = iot_edge_v1_Transport_TRANSPORT_EXTERNAL_IO;
        values[0].item.endpoint.protocol = values[1].item.device.protocol = iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO;
        values[0].item.endpoint.mode = iot_edge_v1_LinkMode_LINK_MODE_UNSPECIFIED;
        values[0].item.endpoint.ip[0] = '\0'; values[0].item.endpoint.port = 0;
        values[2] = (iot_edge_v1_ConfigItem)iot_edge_v1_ConfigItem_init_zero;
        values[2].kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_EXTERNAL_IO;
        values[2].which_item = iot_edge_v1_ConfigItem_external_io_tag;
        iot_edge_v1_ExternalIoPointConfig *point = &values[2].item.external_io;
        const uint8_t device_id[16] = {2U}, model_id[16] = {4U}, platform_id[16] = {6U};
        set_id(&point->device_id, device_id); set_id(&point->model_id, model_id);
        strcpy(point->point_id, "00000000-0000-4000-8000-000000000001");
        strcpy(point->name, "current"); strcpy(point->channel, "AI0"); strcpy(point->unit, "mA");
        point->kind = iot_edge_v1_ExternalIoKind_EXTERNAL_IO_AI;
        config.item_count = 3;
        edge_acquisition_source source = {.platform_id = platform_id, .config = &config, .raw_telemetry = true, .external_io = true};
        edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
            .callbacks = {.telemetry = external_io_current_telemetry, .command = command},
        });
        assert(acquisition);
        char error[256] = {0};
        if (!i) {
            values[1].item.device.io_interval_ms = 0;
            values[1].item.device.report_interval_sec = 0;
            assert(!edge_acquisition_apply_multi(acquisition, &source, 1U, monotonic_ms(), error, sizeof(error)));
            values[1].item.device.report_interval_sec = 5;
        }
        assert(edge_acquisition_apply_multi(acquisition, &source, 1U, monotonic_ms(), error, sizeof(error)));
        assert(edge_acquisition_start(acquisition, error, sizeof(error)));
        const uint64_t deadline = monotonic_ms() + 5000U;
        while (!external_io_current_reports && monotonic_ms() < deadline) {
            struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition), .events = POLLIN};
            (void)poll(&event, 1U, 20);
            edge_acquisition_tick(acquisition, monotonic_ms());
        }
        assert(external_io_current_reports);
        destroy_fixture(acquisition);
    }
}

static unsigned external_io_command_results;
static bool external_io_command_callback(void *context, const uint8_t platform_id[16], const iot_edge_v1_CommandResult *result) {
    (void)context; (void)platform_id;
    assert(result->state == iot_edge_v1_CommandState_COMMAND_STATE_SUCCEEDED && !result->write_ack_missing);
    assert(result->actual_values_count == 1U && result->actual_values[0].value.value.bool_value);
    ++external_io_command_results;
    return external_io_command_results > 1U;
}

static void verify_external_io_command_readback(bool standalone) {
    external_io_command_results = 0;
    iot_edge_v1_ConfigItem values[4];
    edge_runtime_config config = make_config(values);
    config.item_count = 4;
    values[3] = (iot_edge_v1_ConfigItem)iot_edge_v1_ConfigItem_init_zero;
    values[3].kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_EXTERNAL_IO;
    values[3].which_item = iot_edge_v1_ConfigItem_external_io_tag;
    iot_edge_v1_ExternalIoPointConfig *point = &values[3].item.external_io;
    const uint8_t device_id[16] = {2U}, model_id[16] = {4U}, platform_id[16] = {6U}, command_id[16] = {8U};
    set_id(&point->device_id, device_id); set_id(&point->model_id, model_id);
    strcpy(point->point_id, "00000000-0000-4000-8000-000000000002");
    strcpy(point->name, "output"); strcpy(point->channel, "do0");
    point->kind = iot_edge_v1_ExternalIoKind_EXTERNAL_IO_DO;
    if (standalone) {
        values[0].item.endpoint.transport = iot_edge_v1_Transport_TRANSPORT_EXTERNAL_IO;
        values[0].item.endpoint.protocol = values[1].item.device.protocol = iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO;
        values[0].item.endpoint.mode = iot_edge_v1_LinkMode_LINK_MODE_UNSPECIFIED;
        values[0].item.endpoint.ip[0] = '\0'; values[0].item.endpoint.port = 0;
        values[2] = values[3]; config.item_count = 3;
    }
    edge_acquisition_source source = {.platform_id = platform_id, .config = &config, .raw_telemetry = true, .external_io = true};
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = external_io_command_callback},
    });
    assert(acquisition);
    char error[256] = {0};
    const uint8_t other_platform[16] = {7U};
    edge_acquisition_source conflict[2] = {source, source};
    conflict[1].platform_id = other_platform;
    assert(!edge_acquisition_apply_multi(acquisition, conflict, 2U, monotonic_ms(), error, sizeof(error)));
    assert(edge_acquisition_apply_multi(acquisition, &source, 1U, monotonic_ms(), error, sizeof(error)));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    iot_edge_v1_CommandRequest request = iot_edge_v1_CommandRequest_init_zero;
    set_id(&request.command_id, command_id); set_id(&request.device_id, device_id);
    request.external_io = true; request.has_start_before_ms = true; request.values_count = 1;
    strcpy(request.values[0].element_id, point->point_id);
    request.values[0].has_expected = true;
    request.values[0].expected.which_value = iot_edge_v1_ScalarValue_string_value_tag;
    strcpy(request.values[0].expected.value.string_value, "1");
    const uint64_t deadline = monotonic_ms() + 10000U;
    assert(edge_acquisition_command_for_platform_until(acquisition, platform_id, &request, deadline, deadline, error, sizeof(error)));
    while (external_io_command_results < 2U && monotonic_ms() < deadline) {
        struct pollfd event = {.fd = edge_acquisition_event_fd(acquisition), .events = POLLIN};
        (void)poll(&event, 1U, 20);
        edge_acquisition_tick(acquisition, monotonic_ms());
    }
    assert(external_io_command_results == 2U);
    destroy_fixture(acquisition);
}

static unsigned node_io_results;
static bool node_io_result(void *context, const uint8_t platform[16], const iot_edge_v1_CommandResult *result) {
    (void)context; (void)platform;
    assert(result->device_id.size==0 && !strcmp(result->node_io_channel,"do0"));
    assert(result->state==iot_edge_v1_CommandState_COMMAND_STATE_SUCCEEDED && result->actual_values_count==1);
    ++node_io_results;
    return true;
}

static void verify_io_subscription_deadlines(bool legacy) {
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = command},
    });
    assert(acquisition);
    struct edge_acq_local_job jobs = {0};
    acquisition->local_job = &jobs;
    acquisition->io_enabled = true;
    edge_test_io_legacy = legacy;
    edge_local_driver.tick_shared(acquisition, monotonic_ms());
    edge_test_io_legacy = false;
    struct pollfd input;
    assert(jobs.sampling && jobs.watch.pid > 0);
    assert(edge_acq_local_interest(acquisition, &input, monotonic_ms()) == jobs.watch.deadline_ms);
    assert(poll(&input, 1, 2000) == 1);
    const uint64_t now = monotonic_ms();
    edge_acq_local_ready(acquisition, now);
    assert(acquisition->io_connected && acquisition->io_capability.channels[1].controllable);
    /* Neither generation needs an idle sample timer. Only a legacy service
     * needs a status request when a platform asks for fresh counters. */
    assert(edge_acq_local_deadline(acquisition) == UINT64_MAX);
    int pair[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, pair) == 0);
    acquisition->worker_fd = pair[0];
    edge_acquisition_refresh_external_io(acquisition);
    acquisition->worker_fd = pair[1];
    bool stop = false;
    assert(edge_acq_ipc_control(acquisition, &stop) && !stop);
    acquisition->worker_fd = -1;
    close(pair[0]);
    close(pair[1]);
    if (legacy) {
        assert(edge_acq_local_deadline(acquisition) <= now);
        edge_local_driver.tick_shared(acquisition, now);
        assert(jobs.sampling);
        assert(poll(&input, 1, 2000) == 1);
        edge_acq_local_ready(acquisition, now);
        assert(!jobs.sampling && edge_acq_local_deadline(acquisition) == UINT64_MAX);
        acquisition->io_enabled = false;
    } else {
        /* A quiet node has only a subscription lease, never a sample timer. */
        assert(edge_acq_local_deadline(acquisition) == UINT64_MAX);
    }
    const int pidfd = edge_process_pidfd_open(jobs.watch.pid);
    const uint64_t loss = legacy ? now : jobs.watch.deadline_ms;
    assert(edge_acq_local_interest(acquisition, &input, loss) == UINT64_MAX && input.fd == -1);
    assert(edge_acq_local_deadline(acquisition) == UINT64_MAX);
    assert(pidfd >= 0 && edge_process_wait_readable(pidfd, monotonic_ms() + 2000U) == 1);
    close(pidfd);
    edge_acq_local_exited(acquisition);
    assert(!jobs.watch.pid);
    if (legacy) {
        assert(edge_acq_local_deadline(acquisition) == UINT64_MAX);
        acquisition->io_enabled = true;
        assert(edge_acq_local_deadline(acquisition) <= loss);
    } else {
        assert(!acquisition->io_connected && !acquisition->io_capability.channels[1].available &&
               !acquisition->io_capability.channels[1].controllable);
        const uint64_t reconnect = edge_acq_local_deadline(acquisition);
        assert(reconnect > loss && reconnect != UINT64_MAX);
        edge_local_driver.tick_shared(acquisition, reconnect);
        assert(jobs.sampling && jobs.watch.pid > 0);
        assert(edge_acq_local_interest(acquisition, &input, monotonic_ms()) == jobs.watch.deadline_ms);
        assert(poll(&input, 1, 2000) == 1);
        edge_acq_local_ready(acquisition, monotonic_ms());
        assert(acquisition->io_connected && acquisition->io_capability.channels[1].available);
        const pid_t pid = jobs.watch.pid;
        edge_acq_local_stop(acquisition);
        assert(waitpid(pid, NULL, 0) == pid);
    }
    acquisition->local_job = NULL;
    destroy_fixture(acquisition);
}

static void verify_node_io_without_device(void) {
    verify_io_subscription_deadlines(false);
    verify_io_subscription_deadlines(true);
    edge_test_io_change = true;
    const uint8_t platform[16]={0x61}, command_id[16]={0x62};
    edge_runtime_config config={0};
    edge_acquisition_source source={.platform_id=platform,.config=&config,.raw_telemetry=true};
    edge_acquisition *acquisition=edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = node_io_result},
    });
    char error[256]={0};
    assert(acquisition && edge_acquisition_apply_multi(acquisition,&source,1U,monotonic_ms(),error,sizeof(error)));
    assert(edge_acquisition_start(acquisition,error,sizeof(error)));
    assert(!edge_acquisition_child(acquisition));
    assert(edge_acquisition_set_external_io(acquisition, platform, true));
    const uint64_t start = edge_acquisition_deadline(acquisition);
    assert(start && start <= monotonic_ms());
    edge_acquisition_tick(acquisition, start);
    assert(edge_acquisition_child(acquisition) > 0);
    source.external_io = true;
    const uint64_t deadline=monotonic_ms()+5000U;
    while (!edge_acquisition_io_capability(acquisition)->channels[1].value && monotonic_ms()<deadline) {
        struct pollfd event={.fd=edge_acquisition_event_fd(acquisition),.events=POLLIN};
        (void)poll(&event,1,20);edge_acquisition_tick(acquisition,monotonic_ms());
    }
    edge_test_io_change = false;
    const edge_external_io_snapshot *snapshot = edge_acquisition_io_capability(acquisition);
    assert(snapshot->supported && snapshot->count == 3 && snapshot->channels[0].value == 0 &&
           snapshot->channels[1].value == 1 && snapshot->channels[2].value == edge_test_io_ai_microamps + 1);
    iot_edge_v1_CommandRequest request=iot_edge_v1_CommandRequest_init_zero;
    set_id(&request.command_id,command_id);
    request.external_io=true;request.has_start_before_ms=true;request.values_count=1;
    strcpy(request.node_io_channel,"do0");strcpy(request.values[0].element_id,"do0");
    request.values[0].has_expected=true;request.values[0].expected.which_value=iot_edge_v1_ScalarValue_string_value_tag;
    strcpy(request.values[0].expected.value.string_value,"1");
    assert(edge_acquisition_command_for_platform_until(acquisition,platform,&request,deadline,deadline,error,sizeof(error)));
    while (!node_io_results && monotonic_ms()<deadline) {
        struct pollfd event={.fd=edge_acquisition_event_fd(acquisition),.events=POLLIN};
        (void)poll(&event,1,20);edge_acquisition_tick(acquisition,monotonic_ms());
    }
    assert(node_io_results==1);
    assert(edge_acquisition_set_external_io(acquisition, platform, false));
    request.command_id.bytes[0]++;
    assert(!edge_acquisition_command_for_platform_until(acquisition,platform,&request,deadline,deadline,error,sizeof(error)));
    assert(edge_acquisition_set_external_io(acquisition, platform, true));
    strcpy(request.node_io_channel,"di0");strcpy(request.values[0].element_id,"di0");
    assert(!edge_acquisition_command_for_platform_until(acquisition,platform,&request,deadline,deadline,error,sizeof(error)));
    stop_worker(acquisition);
    iot_edge_v1_ConfigItem items[4];
    edge_runtime_config bound=make_config(items);bound.item_count=4;
    items[3]=(iot_edge_v1_ConfigItem)iot_edge_v1_ConfigItem_init_zero;
    items[3].kind=iot_edge_v1_ConfigItemKind_CONFIG_ITEM_EXTERNAL_IO;
    items[3].which_item=iot_edge_v1_ConfigItem_external_io_tag;
    const uint8_t device_id[16]={2}, model_id[16]={4}, other[16]={0x63};
    iot_edge_v1_ExternalIoPointConfig *point=&items[3].item.external_io;
    set_id(&point->device_id,device_id);set_id(&point->model_id,model_id);
    strcpy(point->point_id,"00000000-0000-4000-8000-000000000002");strcpy(point->name,"owned output");strcpy(point->channel,"do0");point->kind=iot_edge_v1_ExternalIoKind_EXTERNAL_IO_DO;
    edge_acquisition_source sources[2]={source,source};sources[0].config=&bound;sources[1].platform_id=other;
    assert(edge_acquisition_apply_multi(acquisition,sources,2U,monotonic_ms(),error,sizeof(error)));
    assert(edge_acquisition_start(acquisition,error,sizeof(error)));
    strcpy(request.node_io_channel,"do0");strcpy(request.values[0].element_id,"do0");
    const uint64_t bound_deadline=monotonic_ms()+5000U;
    assert(!edge_acquisition_command_for_platform_until(acquisition,other,&request,bound_deadline,bound_deadline,error,sizeof(error)));
    destroy_fixture(acquisition);
}

typedef struct {
    edge_acquisition *active;
    uint8_t writer[16];
    unsigned results;
} swap_fixture;

static bool swap_write_result(void *context, const uint8_t platform[16],
                              const iot_edge_v1_CommandResult *result) {
    swap_fixture *fixture = context;
    assert(!memcmp(platform, fixture->writer, 16U));
    assert(fixture->results < 2U);
    const uint8_t expected[16] = {(uint8_t)(0x74U + fixture->results)};
    assert(edge_protocol_same_id(&result->command_id, expected));
    assert(result->state == iot_edge_v1_CommandState_COMMAND_STATE_SUCCEEDED);
    assert(!result->write_ack_missing);
    ++fixture->results;
    /* Gateway completions can synchronously submit the next point. It must
     * not be accepted behind the old worker's swap barrier. */
    const iot_edge_v1_CommandRequest next = holding_write_request(0x76U);
    char error[128];
    assert(!edge_acquisition_command_for_platform_until(
        fixture->active, platform, &next, monotonic_ms() + 5000U,
        UINT64_MAX, error, sizeof(error)));
    return true;
}

static void acknowledge_modbus_write(int fd, uint8_t frame[12]) {
    receive_modbus_request(fd, frame);
    assert(frame[7] == 6U && frame[10] == 0U && frame[11] == 43U);
    assert(send(fd, frame, 12U, 0) == 12);
    receive_modbus_request(fd, frame);
    assert(frame[7] == 3U);
}

static void verify_swap_drains_other_platform_writes(void) {
    struct sockaddr_in address;
    const int listener = open_s7_listener(&address);
    iot_edge_v1_ConfigItem items[3];
    edge_runtime_config config = make_config(items);
    items[0].item.endpoint.port = ntohs(address.sin_port);
    items[1].item.device.io_interval_ms = 300000U;
    items[1].item.device.report_interval_sec = 300U;
    items[2].item.modbus_register.writable = true;
    const edge_runtime_config empty = {0};
    const uint8_t committer[16] = {0x31U};
    swap_fixture fixture = {.writer = {0x32U}};
    edge_acquisition_source sources[] = {
        {.platform_id = committer, .config = &empty},
        {.platform_id = fixture.writer, .config = &config},
    };
    char error[256] = {0};
    edge_acquisition *active = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = swap_write_result}, .context = &fixture,
    });
    fixture.active = active;
    assert(active && edge_acquisition_apply_multi(active, sources, 2U, monotonic_ms(),
                                                   error, sizeof(error)));
    assert(edge_acquisition_start(active, error, sizeof(error)));
    const int fd = accept_s7_with_ticks(listener, active, 3000U);
    assert(fd >= 0);
    uint8_t frame[12];
    receive_modbus_request(fd, frame);
    assert(frame[7] == 3U);
    send_modbus_read_response(fd, frame, 42U);

    /* Leave a completed write unread and another queued behind it. */
    iot_edge_v1_CommandRequest request = holding_write_request(0x74U);
    assert(edge_acquisition_command_for_platform_until(
        active, fixture.writer, &request, monotonic_ms() + 5000U,
        UINT64_MAX, error, sizeof(error)));
    acknowledge_modbus_write(fd, frame);
    /* Drain the initial scan while the worker is blocked on readback, then
     * wait for its result without running the parent callback. */
    edge_acquisition_tick(active, monotonic_ms());
    send_modbus_read_response(fd, frame, 43U);
    struct pollfd completed = {.fd = edge_acquisition_event_fd(active), .events = POLLIN};
    assert(poll(&completed, 1U, 3000) == 1 && (completed.revents & POLLIN));

    sources[0].config = &config;
    edge_acquisition *replacement = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = swap_write_result}, .context = &fixture,
    });
    assert(replacement && edge_acquisition_apply_multi(replacement, sources, 2U, monotonic_ms(),
                                                       error, sizeof(error)));
    const pid_t responder = fork();
    assert(responder >= 0);
    if (responder == 0) {
        close(edge_acquisition_event_fd(active));
        acknowledge_modbus_write(fd, frame);
        send_modbus_read_response(fd, frame, 43U);
        _exit(0);
    }
    request.command_id.bytes[0] = 0x75U;
    assert(edge_acquisition_command_for_platform_until(
        active, fixture.writer, &request, monotonic_ms() + 5000U,
        UINT64_MAX, error, sizeof(error)));
    assert(fixture.results == 0U);
    assert(drain_for_swap(active));
    assert(fixture.results == 2U);
    stop_worker(active);
    assert(edge_acquisition_start(replacement, error, sizeof(error)));
    fixture.active = replacement;
    edge_acquisition_destroy(active);
    destroy_fixture(replacement);
    int status;
    assert(waitpid(responder, &status, 0) == responder && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(fixture.results == 2U);
    close(fd);
    close(listener);
}

extern unsigned edge_test_io_read_delay_ms;
extern const char *edge_test_io_read_signal_path;
static void verify_io_swap_waits_for_current_read(void) {
    const uint8_t platform_id[16] = {0x71};
    edge_runtime_config config = {0};
    edge_acquisition_source source = {.platform_id = platform_id, .config = &config, .external_io = true};
    char signal_path[128];
    snprintf(signal_path, sizeof(signal_path), "/tmp/edgenode-test-io-swap-%ld", (long)getpid());
    (void)unlink(signal_path);
    edge_test_io_read_delay_ms = 600;
    edge_test_io_read_signal_path = signal_path;
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = command},
    });
    char error[256] = {0};
    assert(acquisition && edge_acquisition_apply_multi(acquisition, &source, 1, monotonic_ms(), error, sizeof(error)));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    const uint64_t deadline = monotonic_ms() + 2000;
    while (access(signal_path, F_OK) != 0 && monotonic_ms() < deadline) usleep(1000);
    assert(access(signal_path, F_OK) == 0);
    const uint64_t start = monotonic_ms();
    assert(drain_for_swap(acquisition));
    assert(monotonic_ms() - start >= 400);
    destroy_fixture(acquisition);
    edge_test_io_read_delay_ms = 0;
    edge_test_io_read_signal_path = NULL;
    assert(unlink(signal_path) == 0);
}

static uint8_t fallback_debug_packet_id[16];

static void fallback_debug_packet(void *context, const uint8_t platform[16],
                                   const iot_edge_v1_RawPacket *packet) {
    (void)context;
    (void)platform;
    assert(packet->packet_id.size == 16U);
    memcpy(fallback_debug_packet_id, packet->packet_id.bytes, 16U);
}

static uint64_t fallback_id_sequence(const uint8_t id[16]) {
    uint64_t sequence = id[10] & 0x03U;
    for (size_t index = 11U; index < 16U; ++index)
        sequence = (sequence << 8U) | id[index];
    return sequence;
}

static void verify_record_ids_without_entropy(void) {
    entropy_unavailable = true;
    const uint64_t timestamp = 1700000000000ULL;
    uint8_t ids[64][16];
    for (size_t index = 0U; index < 64U; ++index) {
        record_id(timestamp, ids[index]);
        assert((ids[index][6] & 0xf0U) == 0x70U);
        assert((ids[index][8] & 0xc0U) == 0x80U);
        for (size_t previous = 0U; previous < index; ++previous)
            assert(memcmp(ids[index], ids[previous], 16U) != 0);
    }
    /* Packet IDs emitted by the actual transport consumer must share the
     * generator, not restart a header-local counter in each source file. */
    iot_edge_v1_ConfigItem items[3];
    edge_runtime_config config = make_config(items);
    items[1].item.device.debug_enabled = true;
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = command, .debug = fallback_debug_packet},
    });
    assert(acquisition != NULL);
    char error[256] = {0};
    assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(), error, sizeof(error)));
    const uint8_t payload = 0x42U;
    edge_acq_debug_packet(&acquisition->devices[0], NULL, "RX", &payload, 1U, true, false);
    assert(fallback_id_sequence(fallback_debug_packet_id) ==
           fallback_id_sequence(ids[63]) + 1U);
    destroy_fixture(acquisition);

    int channel[2];
    assert(pipe(channel) == 0);
    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        close(channel[0]);
        uint8_t id[16];
        record_id(timestamp, id);
        const ssize_t sent = write(channel[1], id, sizeof(id));
        close(channel[1]);
        _exit(sent == (ssize_t)sizeof(id) ? 0 : 1);
    }
    close(channel[1]);
    uint8_t parent_id[16], child_id[16];
    record_id(timestamp, parent_id);
    assert(read(channel[0], child_id, sizeof(child_id)) == (ssize_t)sizeof(child_id));
    close(channel[0]);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(memcmp(parent_id, child_id, sizeof(parent_id)) != 0);
    /* Both processes inherited the same counter; only their PIDs differ. */
    assert(fallback_id_sequence(parent_id) == fallback_id_sequence(child_id));
    entropy_unavailable = false;
}

typedef struct {
    int fd;
    unsigned events;
    edge_acquisition_message message;
} dtu_flood_fixture;

static void flood_dtu_event(void *context, const uint8_t platform[16],
                            const iot_edge_v1_DtuStatus *status) {
    dtu_flood_fixture *fixture = context;
    (void)platform;
    assert(status->channel_id.size == 16U);
    ++fixture->events;
    const size_t size = acquisition_message_size(fixture->message.payload_size);
    assert(send(fixture->fd, &fixture->message, size, MSG_DONTWAIT | MSG_NOSIGNAL) ==
           (ssize_t)size);
}

static void verify_stopped_worker_not_renewed_by_dtu(void) {
    iot_edge_v1_ConfigItem items[3];
    edge_runtime_config config = make_config(items);
    dtu_flood_fixture fixture = {.fd = -1};
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = command, .dtu = flood_dtu_event}, .context = &fixture,
    });
    assert(acquisition != NULL);
    char error[256] = {0};
    assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(), error, sizeof(error)));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    wait_for_status(acquisition);
    const pid_t stopped = acquisition->worker_pid;
    assert(kill(stopped, SIGSTOP) == 0);
    int status;
    assert(waitpid(stopped, &status, WUNTRACED) == stopped && WIFSTOPPED(status));

    /* Replace only the IPC reader with an injected DTU producer. The actual
     * worker remains stopped; every delivered event synchronously queues the
     * next, making an unbounded drain deterministic rather than timing-based. */
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC,
                      0, sockets) == 0);
    close(acquisition->worker_fd);
    acquisition->worker_fd = sockets[0];
    fixture.fd = sockets[1];
    acquisition_init_message(&fixture.message, EDGE_ACQUISITION_EVENT_DTU,
                              sizeof(fixture.message.payload.dtu_status));
    fixture.message.payload.dtu_status.channel_id.size = 16U;
    const size_t size = acquisition_message_size(fixture.message.payload_size);
    assert(send(fixture.fd, &fixture.message, size, 0) == (ssize_t)size);
    edge_acquisition_tick(acquisition, monotonic_ms());
    assert(fixture.events == EDGE_ACQUISITION_DRAIN_EVENTS);
    const uint64_t progress = acquisition->worker_last_progress_ms;
    edge_acquisition_tick(acquisition, progress + EDGE_ACQUISITION_WATCHDOG_MS - 1U);
    assert(fixture.events == 2U * EDGE_ACQUISITION_DRAIN_EVENTS);
    assert(acquisition->worker_pid == stopped);
    assert(acquisition->worker_last_progress_ms == progress);
    const int local = edge_log_store_lock(&edge_log_acquisition, LOCK_EX);
    const int platform = edge_log_store_lock(&edge_log_current, LOCK_EX);
    assert(local >= 0 && platform >= 0);
    edge_acquisition_tick(acquisition, progress + EDGE_ACQUISITION_WATCHDOG_MS);
    close(local);
    close(platform);
    assert(fixture.events == 3U * EDGE_ACQUISITION_DRAIN_EVENTS);
    assert(acquisition->worker_fd == -1);
    close(fixture.fd);
    /* Reaping and restart use injected scheduler time, not a 120-second sleep. */
    const uint64_t deadline = monotonic_ms() + 3000U;
    while (acquisition->worker_pid > 0 && monotonic_ms() < deadline) {
        edge_acquisition_tick(acquisition, progress + EDGE_ACQUISITION_WATCHDOG_MS + 1U);
        usleep(1000U);
    }
    assert(acquisition->worker_pid == 0);
    edge_acquisition_tick(acquisition, acquisition->worker_restart_at_ms);
    assert(acquisition->worker_pid > 0 && acquisition->worker_pid != stopped);
    wait_for_status(acquisition);
    destroy_fixture(acquisition);
}

typedef struct {
    int data_fd;
    unsigned events;
    edge_acquisition_message message;
    int publish_request;
    int publish_done;
    uint64_t publish_after;
    bool publish_while_draining;
} progress_fixture;

static void publish_test_progress(progress_fixture *fixture) {
    while (monotonic_ms() <= fixture->publish_after)
        usleep(1000U);
    assert(write(fixture->publish_request, "1", 1U) == 1);
    char byte;
    assert(read(fixture->publish_done, &byte, 1U) == 1);
}

static void flood_sample_with_progress(void *context, const uint8_t platform[16],
                                       const edge_acquisition_sample *sample) {
    progress_fixture *fixture = context;
    (void)platform;
    assert(sample != NULL && sample->valid);
    ++fixture->events;
    const size_t size = acquisition_message_size(fixture->message.payload_size);
    assert(send(fixture->data_fd, &fixture->message, size, MSG_DONTWAIT | MSG_NOSIGNAL) ==
           (ssize_t)size);
    if (fixture->publish_while_draining) {
        fixture->publish_while_draining = false;
        publish_test_progress(fixture);
    }
}

static void verify_worker_progress_with_saturated_ipc(void) {
    progress_fixture fixture = {0};
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = command, .sample = flood_sample_with_progress}, .context = &fixture,
    });
    assert(acquisition != NULL);
    int ipc[2], request[2], done[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, ipc) == 0);
    assert(pipe(request) == 0);
    assert(pipe(done) == 0);
    fixture.data_fd = ipc[1];
    fixture.publish_request = request[1];
    fixture.publish_done = done[0];
    acquisition_init_message(&fixture.message, EDGE_ACQUISITION_EVENT_SAMPLE,
                             sizeof(fixture.message.payload.sample));
    fixture.message.payload.sample.valid = true;
    const size_t size = acquisition_message_size(fixture.message.payload_size);
    size_t queued = 0U;
    while (send(ipc[1], &fixture.message, size, MSG_DONTWAIT | MSG_NOSIGNAL) ==
           (ssize_t)size)
        ++queued;
    assert(errno == EAGAIN || errno == EWOULDBLOCK);
    assert(queued > EDGE_ACQUISITION_DRAIN_EVENTS);
    const uint64_t baseline = monotonic_ms();
    acquisition->worker_last_progress_ms = baseline;
    atomic_store(&acquisition->shared->worker_progress_ms, (uint32_t)baseline);

    const pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        close(ipc[0]);
        close(request[1]);
        close(done[0]);
        acquisition->worker_child = true;
        acquisition->worker_fd = ipc[1];
        char byte;
        while (read(request[0], &byte, 1U) == 1) {
            /* Advance past the publisher's rate limit without sleeping. */
            acquisition->worker_progress_sent_ms = monotonic_ms() - EDGE_ACQUISITION_PROGRESS_MS;
            edge_acq_worker_progress(acquisition);
            assert(write(done[1], "1", 1U) == 1);
        }
        _exit(0);
    }
    close(request[0]);
    close(done[1]);
    acquisition->worker_pid = child;
    acquisition->worker_fd = ipc[0];

    /* The child publishes through the real progress path while the data
     * FIFO is full and the previous timestamp reaches the watchdog cutoff. */
    fixture.publish_after = baseline;
    publish_test_progress(&fixture);
    edge_acquisition_tick(acquisition, baseline + EDGE_ACQUISITION_WATCHDOG_MS);
    assert(fixture.events == EDGE_ACQUISITION_DRAIN_EVENTS);
    assert(acquisition->worker_pid == child && acquisition->worker_fd == ipc[0]);
    assert(acquisition->worker_last_progress_ms > baseline);

    /* The first drain callback waits for progress newer than the tick's time.
     * It must already be recorded when that same tick returns. */
    fixture.publish_while_draining = true;
    fixture.publish_after = monotonic_ms();
    edge_acquisition_tick(acquisition, fixture.publish_after);
    assert(acquisition->worker_last_progress_ms > fixture.publish_after);

    close(request[1]);
    close(done[0]);
    close(ipc[1]);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    acquisition->worker_pid = 0;
    close_fd(&acquisition->worker_fd);
    destroy_fixture(acquisition);
}

static void verify_dtu_only_worker_progress_and_forwarding(void) {
    struct sockaddr_in north_address, south_address;
    const int north_listener = open_s7_listener(&north_address);
    const int south_listener = open_s7_listener(&south_address);
    iot_edge_v1_ConfigItem item = iot_edge_v1_ConfigItem_init_zero;
    item.kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_DTU;
    item.which_item = iot_edge_v1_ConfigItem_dtu_tag;
    iot_edge_v1_DtuConfig *dtu = &item.item.dtu;
    dtu->channel_id.size = 16U;
    dtu->enabled = true;
    dtu->max_clients = 1U;
    dtu->queue_bytes = 4096U;
    strcpy(dtu->north_host, "127.0.0.1");
    strcpy(dtu->south_host, "127.0.0.1");
    dtu->north_port = ntohs(north_address.sin_port);
    dtu->south_port = ntohs(south_address.sin_port);
    dtu->south_mode = iot_edge_v1_LinkMode_LINK_MODE_TCP_CLIENT;
    edge_runtime_config config = {.revision = 1U, .items = &item, .item_count = 1U};
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = command},
    });
    assert(acquisition != NULL);
    char error[256] = {0};
    assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(), error, sizeof(error)));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    const uint64_t initial_progress = acquisition->worker_last_progress_ms;
    int north = accept_s7_with_ticks(north_listener, acquisition, 3000U);
    int south = accept_s7_with_ticks(south_listener, acquisition, 3000U);
    assert(north >= 0 && south >= 0);
    s7_set_timeout(north);
    s7_set_timeout(south);
    const uint8_t payload[] = {0U, 0xffU, 'D', 'T', 'U'};
    uint8_t received[sizeof(payload)];
    assert(send(south, payload, sizeof(payload), 0) == (ssize_t)sizeof(payload));
    receive_bytes(north, received, sizeof(received));
    assert(memcmp(received, payload, sizeof(payload)) == 0);
    assert(send(north, payload, sizeof(payload), 0) == (ssize_t)sizeof(payload));
    receive_bytes(south, received, sizeof(received));
    assert(memcmp(received, payload, sizeof(payload)) == 0);
    const uint64_t deadline = monotonic_ms() + 3000U;
    while (acquisition->worker_last_progress_ms <= initial_progress &&
           monotonic_ms() < deadline) {
        edge_acquisition_tick(acquisition, monotonic_ms());
        usleep(1000U);
    }
    assert(acquisition->worker_last_progress_ms > initial_progress);
    close(north);
    close(south);
    close(north_listener);
    close(south_listener);
    destroy_fixture(acquisition);
}

static void verify_heartbeat_budget_preserves_shared_io(void) {
    iot_edge_v1_ConfigItem items[6];
    edge_runtime_config config = make_config(items);
    items[0].item.endpoint.mode = iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER;
    items[1].item.device.heartbeat_payload.size = 8U;
    memset(items[1].item.device.heartbeat_payload.bytes, 0x55, 8U);
    items[2].item.modbus_register.writable = true;
    memcpy(items + 3, items, 3U * sizeof(*items));
    const uint8_t endpoint_b[16] = {3U}, device_b[16] = {4U};
    set_id(&items[3].item.endpoint.endpoint_id, endpoint_b);
    items[3].item.endpoint.mode = iot_edge_v1_LinkMode_LINK_MODE_TCP_CLIENT;
    set_id(&items[4].item.device.endpoint_id, endpoint_b);
    set_id(&items[4].item.device.device_id, device_b);
    items[4].item.device.heartbeat_payload.size = 0U;
    set_id(&items[5].item.modbus_register.device_id, device_b);
    config.item_count = 6U;
    config.endpoint_count = config.device_count = 2U;
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = command},
    });
    assert(acquisition != NULL);
    char error[256] = {0};
    assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(), error, sizeof(error)));
    int a[2], b[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, a) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, b) == 0);
    acquisition->devices[0].link->fd = a[0];
    acquisition->devices[1].link->fd = b[0];
    uint8_t heartbeats[(EDGE_TCP_HEARTBEAT_DRAIN_FRAMES + 1U) * 8U];
    memset(heartbeats, 0x55, sizeof(heartbeats));
    assert(send(a[1], heartbeats, sizeof(heartbeats), 0) == (ssize_t)sizeof(heartbeats));
    const uint8_t request[12] = {0, 1, 0, 0, 0, 6, 1, 3, 0, 0, 0, 1};
    uint8_t response[256], wire_request[12];
    size_t response_size = 0U;
    /* A business response behind the excessive heartbeat burst is retained.
     * The old unbounded cleanup would send the request and report success. */
    send_modbus_read_response(a[1], request, 42U);
    const uint64_t started = monotonic_ms();
    assert(edge_acq_exchange(&acquisition->devices[0], request, sizeof(request),
                             response, sizeof(response), &response_size) == EDGE_IO_DEFERRED);
    assert(monotonic_ms() - started < 200U);
    assert(recv(a[1], wire_request, sizeof(wire_request), MSG_DONTWAIT) < 0 &&
           (errno == EAGAIN || errno == EWOULDBLOCK));

    /* Another physical link can collect and execute a real guarded command
     * immediately, with no heartbeat traffic interpreted as its response. */
    send_modbus_read_response(b[1], request, 43U);
    assert(edge_acq_exchange(&acquisition->devices[1], request, sizeof(request),
                             response, sizeof(response), &response_size) == EDGE_IO_OK);
    receive_modbus_request(b[1], wire_request);
    assert(response_size == 11U && response[10] == 43U);
    uint8_t write_request[12];
    memcpy(write_request, request, sizeof(write_request));
    write_request[7] = 6U;
    write_request[11] = 44U;
    edge_acquisition_device *device = &acquisition->devices[1];
    device->command_start_before_monotonic_ms = monotonic_ms() + 3000U;
    device->mapping_valid_until_monotonic_ms = monotonic_ms() + 3000U;
    device->command_clock_generation =
        command_clock_current_generation(acquisition, device->platform_id);
    assert(send(b[1], write_request, sizeof(write_request), 0) == (ssize_t)sizeof(write_request));
    assert(edge_acq_write_command_exchange(device, write_request, sizeof(write_request),
                                          response, sizeof(response), &response_size) == EDGE_IO_OK);
    receive_modbus_request(b[1], wire_request);
    assert(memcmp(wire_request, write_request, sizeof(write_request)) == 0);

    /* The next turn drains the remaining complete heartbeat and still parses
     * the original business frame without losing protocol synchronization. */
    assert(edge_acq_exchange(&acquisition->devices[0], request, sizeof(request),
                             response, sizeof(response), &response_size) == EDGE_IO_OK);
    receive_modbus_request(a[1], wire_request);
    assert(response_size == 11U && response[10] == 42U);
    /* Keep a real peer producing heartbeats while the same consumer thread
     * services reads and guarded writes on the other shared-scheduler link. */
    int primed[2];
    assert(pipe(primed) == 0);
    const pid_t parent = getpid();
    const pid_t producer = fork();
    assert(producer >= 0);
    if (producer == 0) {
        (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parent)
            _exit(1);
        close(primed[0]);
        if (send(a[1], heartbeats, sizeof(heartbeats), MSG_NOSIGNAL) !=
            (ssize_t)sizeof(heartbeats) || write(primed[1], "1", 1U) != 1)
            _exit(1);
        edge_process_close_inherited_fds(a[1]);
        for (;;) {
            const ssize_t sent = send(a[1], heartbeats, sizeof(heartbeats), MSG_NOSIGNAL);
            if (sent <= 0 && errno != EINTR)
                _exit(0);
        }
    }
    close(primed[1]);
    uint8_t ready;
    assert(read(primed[0], &ready, 1U) == 1);
    close(primed[0]);
    for (unsigned turn = 0U; turn < 3U; ++turn) {
        int available = 0;
        const uint64_t fill_deadline = monotonic_ms() + 3000U;
        do {
            assert(ioctl(a[0], FIONREAD, &available) == 0);
            if (available >= (int)sizeof(heartbeats))
                break;
            usleep(1000U);
        } while (monotonic_ms() < fill_deadline);
        assert(available >= (int)sizeof(heartbeats));
        assert(edge_acq_exchange(&acquisition->devices[0], request, sizeof(request),
                                 response, sizeof(response), &response_size) == EDGE_IO_DEFERRED);
        send_modbus_read_response(b[1], request, 45U);
        assert(edge_acq_exchange(&acquisition->devices[1], request, sizeof(request),
                                 response, sizeof(response), &response_size) == EDGE_IO_OK);
        receive_modbus_request(b[1], wire_request);
        device = &acquisition->devices[1];
        device->runtime.southbound_write_started = false;
        device->command_start_before_monotonic_ms = monotonic_ms() + 3000U;
        device->mapping_valid_until_monotonic_ms = monotonic_ms() + 3000U;
        assert(send(b[1], write_request, sizeof(write_request), 0) == (ssize_t)sizeof(write_request));
        assert(edge_acq_write_command_exchange(device, write_request, sizeof(write_request),
                                              response, sizeof(response), &response_size) == EDGE_IO_OK);
        receive_modbus_request(b[1], wire_request);
        assert(memcmp(wire_request, write_request, sizeof(write_request)) == 0);
    }
    assert(kill(producer, SIGKILL) == 0);
    int producer_status;
    assert(waitpid(producer, &producer_status, 0) == producer && WIFSIGNALED(producer_status));
    /* An already expired command must not drain heartbeats or write bytes. */
    device = &acquisition->devices[0];
    device->command_start_before_monotonic_ms = monotonic_ms();
    device->mapping_valid_until_monotonic_ms = monotonic_ms() + 3000U;
    assert(edge_acq_write_command_exchange(device, write_request, sizeof(write_request),
                                          response, sizeof(response), &response_size) ==
           EDGE_IO_COMMAND_START_EXPIRED);
    assert(device->command_start_expired && !device->runtime.southbound_write_started);
    close(a[1]);
    close(b[1]);
    destroy_fixture(acquisition);
}

static void verify_scheduled_modbus_heartbeat_deferrals(void) {
    iot_edge_v1_ConfigItem items[3];
    edge_runtime_config config = make_config(items);
    items[0].item.endpoint.mode = iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER;
    items[1].item.device.io_interval_ms = 300000U;
    items[1].item.device.heartbeat_payload.size = 8U;
    memset(items[1].item.device.heartbeat_payload.bytes, 0x55, 8U);
    items[2].item.modbus_register.writable = true;
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = priority_telemetry, .command = acknowledged_readback_command},
    });
    assert(acquisition != NULL);
    uint64_t schedule = monotonic_ms();
    char error[256] = {0};
    assert(edge_acquisition_apply(acquisition, &config, schedule, error, sizeof(error)));
    edge_device_runtime *runtime = &acquisition->devices[0].runtime;
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    acquisition->devices[0].link->fd = sockets[0];
    uint8_t heartbeats[(EDGE_TCP_HEARTBEAT_DRAIN_FRAMES + 1U) * 8U];
    memset(heartbeats, 0x55, sizeof(heartbeats));
    s7_send_bytes(sockets[1], heartbeats, sizeof(heartbeats));
    priority_telemetry_records = acknowledged_readback_results = 0U;
    assert(edge_device_runtime_tick(runtime, schedule, edge_realtime_ms()) == EDGE_IO_DEFERRED);
    uint8_t byte;
    assert(recv(sockets[1], &byte, 1U, MSG_DONTWAIT) < 0 &&
           (errno == EAGAIN || errno == EWOULDBLOCK));
    assert(priority_telemetry_records == 0U);

    const pid_t peer = fork();
    assert(peer >= 0);
    if (peer == 0) {
        close(sockets[0]);
        s7_set_timeout(sockets[1]);
        uint8_t request[12];
        receive_modbus_request(sockets[1], request);
        assert(request[7] == 3U);
        send_modbus_read_response(sockets[1], request, 42U);
        uint8_t ack_and_heartbeats[sizeof(request) + sizeof(heartbeats)];
        receive_modbus_request(sockets[1], ack_and_heartbeats);
        assert(ack_and_heartbeats[7] == 6U && ack_and_heartbeats[11] == 43U);
        memcpy(ack_and_heartbeats + sizeof(request), heartbeats, sizeof(heartbeats));
        s7_send_bytes(sockets[1], ack_and_heartbeats, sizeof(ack_and_heartbeats));
        receive_modbus_request(sockets[1], request);
        assert(request[7] == 3U); /* The acknowledged write is not replayed. */
        send_modbus_read_response(sockets[1], request, 43U);
        _exit(0);
    }
    schedule += EDGE_ACQUISITION_TICK_MS;
    assert(edge_device_runtime_tick(runtime, schedule, edge_realtime_ms()) == EDGE_IO_OK);
    assert(priority_telemetry_records == 1U);
    assert(acquisition->devices[0].link->fd == sockets[0]);

    edge_write_command write = {
        .command_id = {73U}, .element_id = "holding-1", .value = {0U, 43U}, .value_size = 2U,
        .start_before_monotonic_ms = monotonic_ms() + 5000U,
        .mapping_valid_until_monotonic_ms = UINT64_MAX,
        .command_clock_generation = command_clock_current_generation(acquisition, runtime->platform_id),
    };
    assert(edge_device_runtime_enqueue_write(runtime, &write));
    s7_send_bytes(sockets[1], heartbeats, sizeof(heartbeats));
    schedule += EDGE_ACQUISITION_TICK_MS;
    assert(edge_device_runtime_tick(runtime, schedule, edge_realtime_ms()) == EDGE_IO_DEFERRED);
    assert(runtime->write_count == 1U && !runtime->southbound_write_started &&
           acknowledged_readback_results == 0U);
    schedule += EDGE_ACQUISITION_TICK_MS;
    assert(edge_device_runtime_tick(runtime, schedule, edge_realtime_ms()) == EDGE_IO_DEFERRED);
    assert(runtime->write_count == 1U && runtime->write_ack_received &&
           acknowledged_readback_results == 0U);
    edge_acquisition_invalidate_command_clock(acquisition, runtime->platform_id);
    schedule += EDGE_ACQUISITION_TICK_MS;
    assert(edge_device_runtime_tick(runtime, schedule, edge_realtime_ms()) == EDGE_IO_OK);
    assert(acknowledged_readback_results == 1U && !acknowledged_readback_ack_missing);
    assert(acknowledged_readback_state == iot_edge_v1_CommandState_COMMAND_STATE_SUCCEEDED);
    assert(runtime->write_count == 0U && acquisition->devices[0].link->fd == sockets[0]);
    int status;
    assert(waitpid(peer, &status, 0) == peer && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(sockets[1]);
    destroy_fixture(acquisition);
}

static void verify_scheduled_fins_heartbeat_handshake(void) {
    iot_edge_v1_ConfigItem items[3];
    edge_runtime_config config = make_config(items);
    items[0].item.endpoint.mode = iot_edge_v1_LinkMode_LINK_MODE_TCP_SERVER;
    items[0].item.endpoint.protocol = iot_edge_v1_Protocol_PROTOCOL_FINS;
    items[1].item.device.protocol = iot_edge_v1_Protocol_PROTOCOL_FINS;
    items[1].item.device.has_industrial = true;
    items[1].item.device.io_interval_ms = 300000U;
    items[1].item.device.heartbeat_payload.size = 8U;
    memset(items[1].item.device.heartbeat_payload.bytes, 0x55, 8U);
    items[2] = (iot_edge_v1_ConfigItem)iot_edge_v1_ConfigItem_init_zero;
    items[2].kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_INDUSTRIAL_POINT;
    items[2].which_item = iot_edge_v1_ConfigItem_industrial_point_tag;
    iot_edge_v1_IndustrialPointConfig *point = &items[2].item.industrial_point;
    set_id(&point->device_id, items[1].item.device.device_id.bytes);
    strcpy(point->element_id, "value");
    strcpy(point->area, "D");
    strcpy(point->data_type, "UINT16");
    strcpy(point->byte_order, "BIG_ENDIAN");
    point->length = 4U;
    point->scale = 1.0;
    point->decimals = -1;
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = industrial_telemetry, .command = command},
    });
    assert(acquisition != NULL);
    const uint64_t schedule = monotonic_ms();
    char error[256] = {0};
    assert(edge_acquisition_apply(acquisition, &config, schedule, error, sizeof(error)));
    edge_acquisition_device *device = &acquisition->devices[0];
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    device->link->fd = sockets[0];
    device->link->generation = 1U;
    uint8_t heartbeats[(EDGE_TCP_HEARTBEAT_DRAIN_FRAMES + 1U) * 8U];
    memset(heartbeats, 0x55, sizeof(heartbeats));
    s7_send_bytes(sockets[1], heartbeats, sizeof(heartbeats));
    industrial_records = 0U;
    industrial_expected_points = 1U;
    assert(edge_device_runtime_tick(&device->runtime, schedule, edge_realtime_ms()) == EDGE_IO_DEFERRED);
    assert(device->link->fd == sockets[0] && !device->runtime.handshaken && industrial_records == 0U);
    uint8_t byte;
    assert(recv(sockets[1], &byte, 1U, MSG_DONTWAIT) < 0 &&
           (errno == EAGAIN || errno == EWOULDBLOCK));

    const pid_t peer = fork();
    assert(peer >= 0);
    if (peer == 0) {
        close(sockets[0]);
        s7_set_timeout(sockets[1]);
        uint8_t request[34], response[32] = {0};
        receive_bytes(sockets[1], request, 20U);
        assert(memcmp(request, "FINS", 4U) == 0 && request[11] == 0U);
        memcpy(response, request, 16U);
        response[7] = 16U; response[11] = 1U; response[19] = 10U; response[23] = 20U;
        s7_send_bytes(sockets[1], response, 24U);
        receive_bytes(sockets[1], request, sizeof(request));
        assert(request[20] == 20U && request[23] == 10U && request[27] == 1U);
        memcpy(response, request, 28U);
        response[7] = 24U; response[16] = 0xc0U;
        memcpy(response + 19, request + 22, 3U);
        memcpy(response + 22, request + 19, 3U);
        response[31] = 42U;
        s7_send_bytes(sockets[1], response, sizeof(response));
        _exit(0);
    }
    assert(edge_device_runtime_tick(&device->runtime, schedule + EDGE_ACQUISITION_TICK_MS,
                                    edge_realtime_ms()) == EDGE_IO_OK);
    assert(device->link->fd == sockets[0] && industrial_records == 1U);
    int status;
    assert(waitpid(peer, &status, 0) == peer && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    close(sockets[1]);
    destroy_fixture(acquisition);
}

static void count_ipc_sample(void *context, const uint8_t platform[16],
                             const edge_acquisition_sample *sample) {
    assert(platform[0] == 0x42U && sample && sample->valid);
    ++*(unsigned *)context;
}

static void verify_ipc_frame_boundaries(void) {
    unsigned delivered = 0;
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = command, .sample = count_ipc_sample}, .context = &delivered,
    });
    assert(acquisition);
    int channel[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, channel) == 0);
    acquisition->worker_fd = channel[0];
    edge_acquisition_message frame = {0};
    const size_t header = acquisition_message_size(0U);
    acquisition_init_message(&frame, EDGE_ACQUISITION_EVENT_SAMPLE, sizeof(frame.payload.sample));
    frame.platform_id[0] = 0x42U;
    frame.payload.sample.valid = true;
    const size_t size = acquisition_message_size(frame.payload_size);
    /* Bad envelopes and wrong-direction traffic must not block the next event. */
    assert(send(channel[1], &frame, header - 1U, 0) == (ssize_t)header - 1);
    assert(send(channel[1], &frame, size - 1U, 0) == (ssize_t)size - 1);
    frame.magic = 0U;
    assert(send(channel[1], &frame, size, 0) == (ssize_t)size);
    acquisition_init_message(&frame, EDGE_ACQUISITION_CONTROL_GATEWAY, 1U);
    frame.payload.telemetry[0] = 0U;
    assert(send(channel[1], &frame, header + 1U, 0) == (ssize_t)header + 1);
    acquisition_init_message(&frame, EDGE_ACQUISITION_EVENT_SAMPLE, sizeof(frame.payload.sample));
    frame.platform_id[0] = 0x42U;
    frame.payload.sample.valid = true;
    assert(send(channel[1], &frame, size, 0) == (ssize_t)size);
    assert(edge_acq_ipc_drain_events(acquisition));
    assert(delivered == 1U && acquisition->gateway_enabled);

    /* The worker rejects invalid controls instead of acting on a prefix. */
    bool stop = false;
    assert(send(channel[1], &frame, size, 0) == (ssize_t)size);
    assert(!edge_acq_ipc_control(acquisition, &stop));
    acquisition_init_message(&frame, EDGE_ACQUISITION_CONTROL_STOP, 1U);
    assert(send(channel[1], &frame, header + 1U, 0) == (ssize_t)header + 1);
    assert(!edge_acq_ipc_control(acquisition, &stop) && !stop);
    acquisition_init_message(&frame, EDGE_ACQUISITION_CONTROL_STOP, 0U);
    assert(send(channel[1], &frame, header, 0) == (ssize_t)header);
    assert(edge_acq_ipc_control(acquisition, &stop) && stop);
    close_fd(&acquisition->worker_fd);
    close(channel[1]);
    destroy_fixture(acquisition);
}

static edge_acquisition *start_signal_worker(void) {
    static iot_edge_v1_ConfigItem items[3];
    edge_runtime_config config = make_config(items);
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = command},
    });
    char error[256] = {0};
    assert(acquisition && edge_acquisition_apply(acquisition, &config, monotonic_ms(), error, sizeof(error)));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    wait_for_status(acquisition);
    return acquisition;
}

static void verify_saturated_resume(void) {
    edge_acquisition *acquisition = start_signal_worker();
    const pid_t worker = acquisition->worker_pid;
    int status;
    assert(kill(worker, SIGSTOP) == 0);
    assert(waitpid(worker, &status, WUNTRACED) == worker && WIFSTOPPED(status));
    assert(edge_acquisition_begin_swap(acquisition, monotonic_ms()));
    while (edge_acquisition_set_gateway_enabled(acquisition, false)) {}
    assert(errno == EAGAIN || errno == EWOULDBLOCK);
    edge_acquisition_tick(acquisition, acquisition->swap_deadline_ms);
    assert(acquisition->swap_state == EDGE_ACQ_RESUMING);
    assert(kill(worker, SIGPIPE) == 0 && kill(worker, SIGCONT) == 0);
    while (acquisition->swap_state == EDGE_ACQ_RESUMING) {
        struct pollfd fd = {.fd = acquisition->worker_fd, .events = POLLIN};
        assert(poll(&fd, 1, 3000) == 1);
        edge_acquisition_tick(acquisition, monotonic_ms());
    }
    assert(acquisition->worker_pid == worker && acquisition->swap_state == EDGE_ACQ_RUNNING);
    assert(drain_for_swap(acquisition));
    destroy_fixture(acquisition);
}

static void verify_orphan_cleanup(void) {
    int pair[2], status, previous;
    assert(prctl(PR_GET_CHILD_SUBREAPER, &previous) == 0);
    assert(prctl(PR_SET_CHILD_SUBREAPER, 1) == 0);
    assert(pipe(pair) == 0);
    const pid_t owner = fork();
    assert(owner >= 0);
    if (!owner) {
        close(pair[0]);
        edge_acquisition *acquisition = start_signal_worker();
        const pid_t worker = acquisition->worker_pid;
        assert(kill(worker, SIGSTOP) == 0);
        assert(waitpid(worker, &status, WUNTRACED) == worker && WIFSTOPPED(status));
        assert(write(pair[1], &worker, sizeof(worker)) == sizeof(worker));
        _exit(0);
    }
    close(pair[1]);
    pid_t worker;
    assert(read(pair[0], &worker, sizeof(worker)) == sizeof(worker));
    close(pair[0]);
    assert(waitpid(owner, &status, 0) == owner && WIFEXITED(status) && !WEXITSTATUS(status));
    const int fd = edge_process_pidfd_open(worker);
    assert(fd >= 0 && edge_process_wait_readable(fd, monotonic_ms() + 2000) == 1);
    close(fd);
    assert(waitpid(worker, &status, 0) == worker && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    assert(prctl(PR_SET_CHILD_SUBREAPER, previous) == 0);
}

static void verify_acquisition_audit_regressions(void) {
    verify_ipc_frame_boundaries();
    verify_saturated_resume();
    verify_orphan_cleanup();
    verify_sl651_link_loss(1);
    verify_sl651_link_loss(2);
    verify_sl651_rejection();
    verify_swap_drains_other_platform_writes();
    verify_record_ids_without_entropy();
    verify_stopped_worker_not_renewed_by_dtu();
    verify_worker_progress_with_saturated_ipc();
    verify_dtu_only_worker_progress_and_forwarding();
    verify_heartbeat_budget_preserves_shared_io();
    verify_scheduled_modbus_heartbeat_deferrals();
    verify_scheduled_fins_heartbeat_handshake();
}

int main(void) {
    if (getenv("EDGE_TEST_ACQUISITION_AUDIT_ONLY")) {
        verify_acquisition_audit_regressions();
        return 0;
    }
    if (getenv("EDGE_TEST_EXTERNAL_IO_ONLY")) {
        verify_external_io_current();
        verify_external_io_independent_of_protocol(false);
        verify_external_io_independent_of_protocol(true);
        verify_external_io_command_readback(false);
        verify_external_io_command_readback(true);
        verify_node_io_without_device();
        verify_io_swap_waits_for_current_read();
        return 0;
    }
    const char *local_log = "/tmp/edgenode-test-acquisition/logs/acquisition.log";
    (void)unlink(local_log);
    for (unsigned index = 1U; index < 4U; ++index) {
        char older[128];
        snprintf(older, sizeof(older), "%s.%u", local_log, index);
        (void)unlink(older);
    }
    verify_s7_timeout_retry_over_loopback();
    verify_s7_invalid_response_retry_over_loopback();
    verify_s7_full_and_invalid_scans();
    FILE *local = fopen(local_log, "r");
    assert(local != NULL);
    bool saw_config = false, saw_read_failure = false, saw_report = false;
    char diagnostic[240];
    while (fgets(diagnostic, sizeof(diagnostic), local) != NULL) {
        saw_config |= strstr(diagnostic, "\tconfig-applied\t") != NULL;
        saw_read_failure |= strstr(diagnostic, "\tio-read\t3\t") != NULL;
        saw_report |= strstr(diagnostic, "\treport-queued\t0\t") != NULL;
    }
    assert(fclose(local) == 0);
    assert(saw_config && saw_read_failure && saw_report);
    verify_serial_debug();
    verify_worker_kill_and_old_command_not_replayed();
    verify_acquisition_audit_regressions();
    iot_edge_v1_ConfigItem values[3];
    edge_runtime_config config = make_config(values);
    edge_acquisition *acquisition = edge_acquisition_create(&(edge_acquisition_options){
        .callbacks = {.telemetry = telemetry, .command = command},
    });
    assert(acquisition != NULL);
    char error[256] = {0};
    assert(edge_acquisition_apply(acquisition, &config, monotonic_ms(),
                                  error, sizeof(error)));
    assert(edge_acquisition_start(acquisition, error, sizeof(error)));
    wait_for_status(acquisition);
    stop_worker(acquisition);
    assert(edge_acquisition_event_fd(acquisition) == -1);
    assert(edge_acquisition_stage(acquisition, error, sizeof(error)));
    struct pollfd staged = {.fd = edge_acquisition_event_fd(acquisition), .events = POLLIN};
    assert(poll(&staged, 1, 100) == 0);
    edge_acquisition_activate(acquisition, &(edge_acquisition_source){.raw_telemetry = true});
    wait_for_status(acquisition);
    assert(acquisition->devices[0].raw_telemetry);
    stop_worker(acquisition);
    assert(edge_acquisition_stage(acquisition, error, sizeof(error)));
    const pid_t staged_pid = edge_acquisition_child(acquisition);
    assert(staged_pid > 0 && kill(staged_pid, SIGKILL) == 0);
    int status;
    assert(waitpid(staged_pid, &status, 0) == staged_pid && WIFSIGNALED(status));
    edge_acquisition_activate(acquisition, &(edge_acquisition_source){.external_io = true});
    assert(!edge_acquisition_child(acquisition) && edge_acquisition_deadline(acquisition));
    edge_acquisition_tick(acquisition, edge_acquisition_deadline(acquisition));
    assert(edge_acquisition_child(acquisition) > 0 && acquisition->platform_io[0]);
    wait_for_status(acquisition);
    destroy_fixture(acquisition);
    verify_shared_resources();
    verify_external_io_current();
    verify_external_io_independent_of_protocol(false);
    verify_external_io_independent_of_protocol(true);
    verify_external_io_command_readback(false);
    verify_external_io_command_readback(true);
    verify_stale_deadline_over_ipc();
    verify_acknowledged_write_with_offline_readback();
    verify_pty_partial_write_is_not_replayed();
    verify_command_expiry_while_serial_is_paused();
    verify_write_priority_across_devices();
    verify_modbus_incomplete_scan_not_reported();
    for (unsigned s7 = 0U; s7 < 2U; ++s7)
        for (unsigned explicit_interval = 0U; explicit_interval < 2U; ++explicit_interval)
            verify_configured_cadence_over_loopback(s7 != 0U, explicit_interval != 0U);
    verify_sl651_commit();
    industrial_fail_second_read = true;
    verify_industrial_acquisition(iot_edge_v1_Protocol_PROTOCOL_MC, false);
    industrial_fail_second_read = true;
    verify_industrial_acquisition(iot_edge_v1_Protocol_PROTOCOL_FINS, false);
    industrial_fail_second_read = true;
    verify_industrial_acquisition(iot_edge_v1_Protocol_PROTOCOL_DLT645, false);
    industrial_invalid_second_value = true;
    verify_industrial_acquisition(iot_edge_v1_Protocol_PROTOCOL_DLT645, false);
    verify_industrial_acquisition(iot_edge_v1_Protocol_PROTOCOL_MC, false);
    verify_industrial_acquisition(iot_edge_v1_Protocol_PROTOCOL_MC, true);
    verify_industrial_acquisition(iot_edge_v1_Protocol_PROTOCOL_FINS, false);
    verify_industrial_acquisition(iot_edge_v1_Protocol_PROTOCOL_DLT645, false);
    verify_industrial_acquisition(iot_edge_v1_Protocol_PROTOCOL_DLT645, true);
    for (unsigned flags = 0; flags < 4; ++flags) {
        verify_complete_acquisition_record(false, (flags & 1) != 0, (flags & 2) != 0);
        verify_complete_acquisition_record(true, (flags & 1) != 0, (flags & 2) != 0);
    }
    raw_fixture = true;
    verify_modbus_incomplete_scan_not_reported();
    verify_industrial_acquisition(iot_edge_v1_Protocol_PROTOCOL_MC, false);
    raw_fixture = false;
    bool configured[7] = {false};
    for (unsigned file = 0U; file < 4U; ++file) {
        char path[128];
        if (file == 0U)
            snprintf(path, sizeof(path), "%s", local_log);
        else
            snprintf(path, sizeof(path), "%s.%u", local_log, file);
        FILE *input = fopen(path, "r");
        if (input == NULL) continue;
        while (fgets(diagnostic, sizeof(diagnostic), input) != NULL)
            for (unsigned protocol = 1U; protocol <= 6U; ++protocol) {
                char event[32];
                snprintf(event, sizeof(event), "\t%u\tconfig-applied\t", protocol);
                configured[protocol] |= strstr(diagnostic, event) != NULL;
            }
        assert(fclose(input) == 0);
    }
    for (unsigned protocol = 1U; protocol <= 6U; ++protocol)
        assert(configured[protocol]);
    return 0;
}
