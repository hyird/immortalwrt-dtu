/* Included by edge_acquisition_test.c after its passive station fixtures. */
static size_t sl651_fail_allocation;
void *__real_malloc(size_t size);
void *__wrap_malloc(size_t size) {
    if (sl651_fail_allocation && size == sl651_fail_allocation) {
        sl651_fail_allocation = 0;
        errno = ENOMEM;
        return NULL;
    }
    return __real_malloc(size);
}

typedef struct {
    unsigned records[4], results;
    uint8_t image_report_id[16], image_packet_id[16];
} sl651_rejection_fixture;

static bool sl651_rejection_record(void *context, const uint8_t platform[16],
                                   const iot_edge_v1_TelemetryRecord *record) {
    sl651_rejection_fixture *fixture = context;
    unsigned index = platform[0];
    assert(index >= 1 && index <= 3);
    assert(record->configuration_sha256.size == (index == 2 ? 32 : 0));
    if (!strcmp(record->function_code, "36")) {
        assert(index == 3 && edge_protocol_same_id(&record->report_id, fixture->image_report_id));
        if (!record->part_index) {
            assert(record->values_count == 1 && record->values[0].encoded_value);
            assert(record->values[0].encoded_value->size == 97);
        } else {
            assert(record->raw_packet_ids_count == 1 &&
                   edge_protocol_same_id(record->raw_packet_ids[0], fixture->image_packet_id));
        }
    } else if (record->raw_payloads_count == 3) {
        assert(record->raw_packet_ids_count == 3 && record->raw_payloads[0]->bytes[18] == 16);
    } else if (index == 2) {
        /* Raw platform still gets the rejected value, without authorizing a wire ACK. */
        assert(record->raw_payloads_count == 1 && record->raw_requests_count == 1);
        if (!strcmp(record->function_code, "4C"))
            assert(record->raw_requests[0]->size == 27);
        else
            assert(record->raw_payloads[0]->bytes[22] == (fixture->records[2] ? 0x12 : 0xFA));
    } else if (record->values_count) {
        assert(record->values_count == 1 && record->values[0].has_value);
        assert(record->values[0].value.value.double_value == 12.34);
    }
    ++fixture->records[index];
    return true;
}

static bool sl651_rejection_result(void *context, const uint8_t platform[16],
                                   const iot_edge_v1_CommandResult *result) {
    sl651_rejection_fixture *fixture = context;
    assert(platform[0] == 2 && result->command_id.bytes[0] == 9);
    assert(result->state == iot_edge_v1_CommandState_COMMAND_STATE_FAILED);
    assert(result->write_ack_missing && strstr(result->message, "invalid"));
    ++fixture->results;
    return true;
}

static size_t sl651_fixture_frame(uint8_t *out, uint8_t station, uint8_t function,
                                   unsigned sequence, const uint8_t *body, size_t length) {
    const size_t payload = length + (sequence ? 3 : 0);
    const size_t size = 17 + payload;
    memset(out, 0, 14);
    out[0] = out[1] = 0x7e;
    out[2] = 1;
    out[7] = station;
    out[10] = function;
    out[11] = (uint8_t)(payload >> 8);
    out[12] = (uint8_t)payload;
    out[13] = sequence ? 0x16 : 2;
    if (sequence) {
        out[14] = 0;
        out[15] = 0x30;
        out[16] = (uint8_t)sequence;
    }
    memcpy(out + (sequence ? 17 : 14), body, length);
    out[size - 3] = sequence && sequence < 3 ? 0x17 : 3;
    const uint16_t crc = edge_sl651_crc(out, size - 2);
    out[size - 2] = (uint8_t)(crc >> 8U);
    out[size - 1] = (uint8_t)crc;
    return size;
}

static void verify_sl651_rejection(void) {
    sl651_rejection_fixture fixture = {0};
    const edge_acquisition_options options = {
        .callbacks = {.telemetry = sl651_rejection_record, .command = sl651_rejection_result},
        .context = &fixture,
    };
    edge_acquisition *parent = edge_acquisition_create(&options);
    edge_acquisition *worker = edge_acquisition_create(&options);
    assert(parent && worker);
    iot_edge_v1_ConfigItem items[2][5];
    edge_runtime_config one = make_sl651_config(items[0], 12345, 2);
    edge_runtime_config two = make_sl651_config(items[1], 12345, 2);
    strcpy(items[1][1].item.device.device_code, "0000000002");
    uint8_t platforms[3][16] = {{1}, {2}, {3}};
    const edge_acquisition_source sources[] = {
        /* The first assembly allocation belongs to the decoded station owner. */
        {.platform_id = platforms[0], .config = &one, .priority = 1, .bootstrap = true},
        {.platform_id = platforms[1], .config = &one, .priority = 2, .raw_telemetry = true},
        {.platform_id = platforms[2], .config = &two, .priority = 3},
    };
    char error[256] = {0};
    const uint64_t now = monotonic_ms();
    assert(edge_acquisition_apply_multi(worker, sources, 3, now, error, sizeof(error)));
    assert(edge_acquisition_apply_multi(parent, sources, 3, now, error, sizeof(error)));
    int ipc[2], station[2];
    assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_NONBLOCK, 0, ipc) == 0);
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, station) == 0);
    parent->worker_fd = ipc[0];
    worker->worker_fd = ipc[1];
    edge_acq_ipc_bind_worker(worker);
    edge_acquisition_device *owner = &worker->devices[0];
    edge_acquisition_device *image = edge_acq_find_device(worker, platforms[2], items[1][1].item.device.device_id.bytes);
    assert(image && image->link == owner->link);
    owner->link->fd = station[0];
    uint8_t frame[4096], reply[128];
    uint8_t body[10] = {0, 11, 0x24, 1, 2, 3, 4, 5, 0xFA, 0x34};
    size_t n = sl651_fixture_frame(frame, 1, 0x32, 0, body, sizeof(body));
    body[8] = 0x12;
    n += sl651_fixture_frame(frame + n, 1, 0x32, 0, body, sizeof(body));
    body[1] = 13;
    n += sl651_fixture_frame(frame + n, 2, 0x32, 0, body, sizeof(body));
    assert(write(station[1], frame, n) == (ssize_t)n);
    edge_acq_sl651_ready(owner, POLLIN, now);
    bool stop = false;
    assert(edge_acq_ipc_drain_events(parent));
    assert(!fixture.records[1] && fixture.records[2] == 1 && fixture.records[3] == 2);
    for (unsigned i = 0; i < 3; ++i)
        assert(edge_acq_ipc_control(worker, &stop));
    assert(read(station[1], reply, sizeof(reply)) == 25 && reply[15] == 13);
    assert(edge_acq_ipc_drain_events(parent));
    assert(fixture.records[1] == 2 && fixture.records[2] == 2);
    for (unsigned i = 0; i < 3; ++i)
        assert(edge_acq_ipc_control(worker, &stop));
    assert(read(station[1], reply, sizeof(reply)) == 25 && reply[15] == 11);
    assert(edge_acq_sl651_events(owner) == POLLIN);

    /* The querying platform accepts raw bytes. A peer rejects the response's
     * BCD, so the command fails and neither session sends an EOT. */
    iot_edge_v1_CommandRequest request = iot_edge_v1_CommandRequest_init_zero;
    set_id(&request.command_id, (uint8_t[16]){9});
    set_id(&request.device_id, items[0][1].item.device.device_id.bytes);
    request.values_count = 1;
    strcpy(request.values[0].element_id, "write");
    request.values[0].has_expected = true;
    request.values[0].expected.kind = iot_edge_v1_ValueKind_VALUE_STRING;
    request.values[0].expected.which_value = iot_edge_v1_ScalarValue_string_value_tag;
    strcpy(request.values[0].expected.value.string_value, "12.34");
    request.has_start_before_ms = true;
    const edge_acq_command input = {
        .request = &request, .platform_id = platforms[1], .start_before_monotonic_ms = now + 30000,
        .mapping_valid_until_monotonic_ms = UINT64_MAX,
        .command_clock_generation = command_clock_current_generation(worker, platforms[1]),
    };
    assert(edge_acq_ipc_command(parent, &input, error, sizeof(error)));
    assert(edge_acq_ipc_control(worker, &stop));
    assert(read(station[1], reply, sizeof(reply)) == 27 && reply[24] == 5);
    worker->swap_state = EDGE_ACQ_DRAINING;
    assert(edge_acq_sl651_events(owner) == POLLIN);
    worker->swap_state = EDGE_ACQ_RUNNING;
    body[8] = 0xFA;
    n = sl651_fixture_frame(frame, 1, 0x4C, 0, body, sizeof(body));
    assert(write(station[1], frame, n) == (ssize_t)n);
    edge_acq_sl651_ready(owner, POLLIN, now + 1);
    assert(edge_acq_ipc_drain_events(parent) && fixture.records[2] == 3);
    assert(edge_acq_ipc_control(worker, &stop));
    assert(edge_acq_ipc_drain_events(parent) && fixture.results == 1);
    assert(edge_acq_ipc_control(worker, &stop));
    assert(read(station[1], reply, sizeof(reply)) < 0 && errno == EAGAIN);

    /* Well-formed SYN report with a complete but unencodable 8193-byte JPEG. */
    uint8_t jpeg[8203] = {0, 15, 0x24, 1, 2, 3, 4, 5, 0xF3, 0xF3, 0xFF, 0xD8};
    jpeg[8201] = 0xFF;
    jpeg[8202] = 0xD9;
    for (unsigned i = 0; i < 3; ++i) {
        n = sl651_fixture_frame(frame, 2, 0x36, i + 1, jpeg + 3000 * i, i < 2 ? 3000 : 2203);
        assert(write(station[1], frame, n) == (ssize_t)n);
        edge_acq_sl651_ready(owner, POLLIN, now + 2 + i);
    }
    assert(edge_acq_sl651_events(owner) == POLLIN && edge_acq_sl651_deadline(image) == UINT64_MAX);
    assert(read(station[1], reply, sizeof(reply)) < 0 && errno == EAGAIN);

    /* Same serial, now encodable. Fail just the binary field allocation. */
    jpeg[105] = 0xFF;
    jpeg[106] = 0xD9;
    n = sl651_fixture_frame(frame, 2, 0x36, 0, jpeg, 107);
    assert(write(station[1], frame, n) == (ssize_t)n);
    sl651_fail_allocation = PB_BYTES_ARRAY_T_ALLOCSIZE(97);
    edge_acq_sl651_ready(owner, POLLIN, now + 5);
    assert(!sl651_fail_allocation && !edge_acq_sl651_events(owner));
    assert(image->driver->pending(image, false));
    memcpy(fixture.image_report_id, image->acquisition_id, 16);
    memcpy(fixture.image_packet_id, image->received_packet_id, 16);
    const uint64_t retry = edge_acq_sl651_deadline(image);
    assert(retry > now + 5 && retry < UINT64_MAX);
    image->driver->tick(image, retry);
    assert(edge_acq_ipc_drain_events(parent) && fixture.records[3] == 4);
    const int send_buffer = 1024;
    assert(!setsockopt(station[0], SOL_SOCKET, SO_SNDBUF, &send_buffer, sizeof(send_buffer)));
    const ssize_t filled = write(station[0], jpeg, sizeof(jpeg));
    assert(filled > 0 && (size_t)filled < sizeof(jpeg));
    assert(edge_acq_ipc_control(worker, &stop) && edge_acq_ipc_control(worker, &stop));
    assert(edge_acq_sl651_events(owner) == POLLOUT && owner->driver->pending(owner, false));
    assert(read(station[1], jpeg, sizeof(jpeg)) == filled);
    edge_acq_sl651_ready(owner, POLLOUT, edge_monotonic_ms());
    assert(read(station[1], reply, sizeof(reply)) == 25 && reply[15] == 15);
    worker->swap_state = EDGE_ACQ_DRAINING;
    assert(!edge_acq_sl651_events(owner) && !image->driver->pending(image, false));
    worker->swap_state = EDGE_ACQ_RUNNING;
    assert(edge_acq_sl651_events(owner) == POLLIN);

    /* The first session cannot allocate the assembled body. Its peer has
     * already reached the outbox when the old socket disappears. */
    uint8_t split[111] = {0, 16, 0x24, 1, 2, 3, 4, 5, 0x12, 0x34};
    for (unsigned i = 0; i < 3; ++i) {
        n = sl651_fixture_frame(frame, 1, 0x32, i + 1, split + 37 * i, 37);
        assert(write(station[1], frame, n) == (ssize_t)n);
        if (i == 2)
            sl651_fail_allocation = sizeof(split);
        edge_acq_sl651_ready(owner, POLLIN, retry + i);
    }
    assert(!sl651_fail_allocation && !edge_acq_sl651_events(owner));
    assert(edge_acq_ipc_drain_events(parent));
    assert(fixture.records[1] == 2 && fixture.records[2] == 4);
    assert(edge_acq_ipc_control(worker, &stop));
    close_fd(&owner->link->fd);
    close(station[1]);
    for (size_t i = 0; i < worker->device_count; ++i)
        worker->devices[i].driver->reset(&worker->devices[i]);
    assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, station) == 0);
    owner->link->fd = station[0];
    const uint64_t assemble = edge_acq_sl651_deadline(owner);
    assert(assemble > retry && assemble < UINT64_MAX);
    owner->driver->tick(owner, assemble);
    assert(edge_acq_ipc_drain_events(parent));
    assert(fixture.records[1] == 4 && fixture.records[2] == 4);
    assert(edge_acq_ipc_control(worker, &stop) && edge_acq_ipc_control(worker, &stop));
    assert(read(station[1], reply, sizeof(reply)) < 0 && errno == EAGAIN);
    assert(edge_acq_sl651_events(owner) == POLLIN);
    close(station[1]);
    close_fd(&parent->worker_fd);
    close_fd(&worker->worker_fd);
    edge_acquisition_destroy(worker);
    edge_acquisition_destroy(parent);
}
