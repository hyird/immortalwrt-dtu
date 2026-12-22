#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pb_encode.h>

#include "edge_protocol.h"

static void require(bool condition, const char *message) {
    if (!condition) {
        fprintf(stderr, "edge protocol test failed: %s\n", message);
        exit(1);
    }
}

static void test_imei(void) {
    require(edge_protocol_validate_imei("490154203237518"), "valid IMEI rejected");
    require(!edge_protocol_validate_imei("490154203237519"), "bad check digit accepted");
    require(!edge_protocol_validate_imei("49015420323751"), "short IMEI accepted");
    require(!edge_protocol_validate_imei("49015420323751A"), "non-digit IMEI accepted");
}

static void test_hello_round_trip(void) {
    const uint8_t platform_id[16] = {0x01, 0x02, 0x03, 0x04};
    const uint8_t random_bytes[10] = {0x10, 0x11, 0x12, 0x13, 0x14,
                                      0x15, 0x16, 0x17, 0x18, 0x19};
    iot_edge_v1_Envelope envelope;
    require(edge_protocol_init_envelope(&envelope, platform_id, NULL, 0U, 1U,
                                        1784688000123LL, random_bytes),
            "envelope initialization failed");
    envelope.which_payload = iot_edge_v1_Envelope_hello_tag;
    strcpy(envelope.payload.hello.imei, "490154203237518");
    strcpy(envelope.payload.hello.model, "openwrt-test");
    strcpy(envelope.payload.hello.software_version, "0.1.0");
    envelope.payload.hello.supported_protocol_versions_count = 1U;
    envelope.payload.hello.supported_protocol_versions[0] =
        EDGENODE_PROTOCOL_VERSION;
    envelope.payload.hello.supports_firmware_update = true;
    envelope.payload.hello.supports_firmware_stream = true;
    envelope.payload.hello.supports_command_start_before = true;
    strcpy(envelope.payload.hello.iccid, "89860012345678901234");
    envelope.payload.hello.signal_csq = 23U;
    envelope.payload.hello.signal_rssi_dbm = -67;
    envelope.payload.hello.signal_percent = 74U;
    envelope.payload.hello.mobile_registered = true;
    envelope.payload.hello.mobile_registration_status = 1;

    uint8_t encoded[EDGENODE_MAX_WS_MESSAGE];
    size_t encoded_size = 0U;
    const char *error = NULL;
    require(edge_protocol_encode(&envelope, encoded, sizeof(encoded), &encoded_size, &error),
            error != NULL ? error : "encode failed");
    require(encoded_size > 0U, "empty encoded envelope");

    iot_edge_v1_Envelope decoded;
    require(edge_protocol_decode(encoded, encoded_size, &decoded, &error),
            error != NULL ? error : "decode failed");
    require(decoded.which_payload == iot_edge_v1_Envelope_hello_tag, "wrong payload tag");
    require(strcmp(decoded.payload.hello.imei, "490154203237518") == 0,
            "IMEI changed during round trip");
    require(strcmp(decoded.payload.hello.iccid, "89860012345678901234") == 0,
            "ICCID changed during round trip");
    require(decoded.payload.hello.signal_csq == 23U &&
                decoded.payload.hello.signal_rssi_dbm == -67 &&
                decoded.payload.hello.signal_percent == 74U,
            "signal state changed during round trip");
    require(decoded.payload.hello.mobile_registered &&
                decoded.payload.hello.mobile_registration_status == 1,
            "mobile registration changed during round trip");
    require(decoded.payload.hello.supported_protocol_versions_count == 1U &&
                decoded.payload.hello.supported_protocol_versions[0] ==
                    EDGENODE_PROTOCOL_VERSION,
            "supported protocol advertisement changed during round trip");
    require(decoded.payload.hello.supports_firmware_update &&
                decoded.payload.hello.supports_firmware_stream,
            "firmware WS capability changed during round trip");
    require(decoded.payload.hello.supports_command_start_before,
            "command start deadline capability changed during round trip");
    require(!decoded.payload.hello.supports_external_io,
            "legacy hello must not imply external IO support");
    require(!decoded.payload.hello.supports_derived_output_types,
            "legacy hello must not imply typed derived output");
    require(decoded.message_id.size == 16U && (decoded.message_id.bytes[6] >> 4U) == 7U,
            "message id is not UUIDv7");
    require((decoded.message_id.bytes[8] & 0xc0U) == 0x80U, "bad UUID variant");

    envelope.payload.hello.supports_external_io = true;
    envelope.payload.hello.supports_derived_output_types = true;
    require(edge_protocol_encode(&envelope, encoded, sizeof(encoded), &encoded_size, &error) &&
                edge_protocol_decode(encoded, encoded_size, &decoded, &error) &&
                decoded.payload.hello.supports_external_io &&
                decoded.payload.hello.supports_derived_output_types,
            error != NULL ? error : "external IO capability changed during round trip");
}

static void test_heartbeat_mobile_state_round_trip(void) {
    const uint8_t platform_id[16] = {0x01};
    const uint8_t random_bytes[10] = {0x20};
    iot_edge_v1_Envelope envelope;
    require(edge_protocol_init_envelope(&envelope, platform_id, NULL, 0U, 2U,
                                        1784688030123LL, random_bytes),
            "heartbeat envelope initialization failed");
    envelope.which_payload = iot_edge_v1_Envelope_heartbeat_tag;
    iot_edge_v1_Heartbeat *heartbeat = &envelope.payload.heartbeat;
    heartbeat->uptime_sec = 300U;
    strcpy(heartbeat->iccid, "89860012345678901234");
    heartbeat->signal_csq = 23U;
    heartbeat->signal_rssi_dbm = -67;
    heartbeat->signal_percent = 74U;
    heartbeat->mobile_registered = true;
    heartbeat->mobile_registration_status = 1;
    heartbeat->has_nonce = true;
    heartbeat->nonce = UINT64_C(0x1020304050607080);

    uint8_t encoded[EDGENODE_MAX_WS_MESSAGE];
    size_t encoded_size = 0U;
    const char *error = NULL;
    require(edge_protocol_encode(&envelope, encoded, sizeof(encoded), &encoded_size, &error),
            error != NULL ? error : "heartbeat encode failed");

    iot_edge_v1_Envelope decoded;
    require(edge_protocol_decode(encoded, encoded_size, &decoded, &error),
            error != NULL ? error : "heartbeat decode failed");
    require(decoded.which_payload == iot_edge_v1_Envelope_heartbeat_tag,
            "wrong heartbeat payload tag");
    const iot_edge_v1_Heartbeat *round_trip = &decoded.payload.heartbeat;
    require(strcmp(round_trip->iccid, "89860012345678901234") == 0,
            "heartbeat ICCID changed during round trip");
    require(round_trip->signal_csq == 23U && round_trip->signal_rssi_dbm == -67 &&
                round_trip->signal_percent == 74U && round_trip->mobile_registered &&
                round_trip->mobile_registration_status == 1,
            "heartbeat mobile state changed during round trip");
    require(round_trip->has_nonce && round_trip->nonce == UINT64_C(0x1020304050607080),
            "heartbeat clock nonce changed during round trip");
    require(!round_trip->has_tcp_traffic, "old firmware must not imply measured zero traffic");
    heartbeat->has_tcp_traffic = true;
    heartbeat->tcp_traffic.upload_bytes = UINT64_C(9007199254740993);
    heartbeat->tcp_traffic.download_bytes = UINT64_C(9007199254741001);
    heartbeat->tcp_traffic.interval_ms = 300000;
    heartbeat->tcp_traffic.sample_id = 2;
    require(edge_protocol_encode(&envelope, encoded, sizeof(encoded), &encoded_size, &error),
            "TCP traffic encode failed");
    require(edge_protocol_decode(encoded, encoded_size, &decoded, &error),
            "TCP traffic decode failed");
    require(round_trip->has_tcp_traffic &&
            round_trip->tcp_traffic.upload_bytes == UINT64_C(9007199254740993) &&
            round_trip->tcp_traffic.download_bytes == UINT64_C(9007199254741001) &&
            round_trip->tcp_traffic.interval_ms == 300000 && round_trip->tcp_traffic.sample_id == 2,
            "TCP traffic presence, interval or uint64 precision lost");
    heartbeat->has_vpn_traffic = true;
    heartbeat->vpn_traffic.upload_bytes = 11;
    heartbeat->vpn_traffic.download_bytes = 22;
    heartbeat->vpn_traffic.interval_ms = 300000;
    heartbeat->vpn_traffic.sample_id = 3;
    require(edge_protocol_encode(&envelope, encoded, sizeof(encoded), &encoded_size, &error),
            "VPN traffic encode failed");
    require(edge_protocol_decode(encoded, encoded_size, &decoded, &error),
            "VPN traffic decode failed");
    require(round_trip->has_vpn_traffic && round_trip->vpn_traffic.upload_bytes == 11 &&
            round_trip->vpn_traffic.download_bytes == 22 &&
            round_trip->vpn_traffic.sample_id == 3,
            "VPN traffic presence or interval lost");
}

static void test_command_deadline_proto_compatibility(void) {
    const uint8_t platform_id[16] = {0x31U};
    const uint8_t random[10] = {0x32U};
    const uint8_t id[16] = {0x33U};
    uint8_t encoded[EDGENODE_MAX_WS_MESSAGE];
    size_t encoded_size = 0U;
    const char *error = NULL;
    iot_edge_v1_Envelope envelope;
    require(edge_protocol_init_envelope(&envelope, platform_id, NULL, 0U, 1U,
                                        1700000000000LL, random),
            "legacy command envelope init failed");
    envelope.which_payload = iot_edge_v1_Envelope_command_request_tag;
    require(edge_protocol_set_bytes(&envelope.payload.command_request.command_id,
                                    sizeof(envelope.payload.command_request.command_id.bytes),
                                    id, 16U) &&
                edge_protocol_set_bytes(&envelope.payload.command_request.device_id,
                                        sizeof(envelope.payload.command_request.device_id.bytes),
                                        id, 16U),
            "legacy command identifiers setup failed");
    envelope.payload.command_request.values_count = 1U;
    require(edge_protocol_encode(&envelope, encoded, sizeof(encoded), &encoded_size, &error),
            error != NULL ? error : "legacy command vector encode failed");
    iot_edge_v1_Envelope decoded;
    require(edge_protocol_decode(encoded, encoded_size, &decoded, &error) &&
                decoded.which_payload == iot_edge_v1_Envelope_command_request_tag &&
                !decoded.payload.command_request.has_start_before_ms,
            error != NULL ? error : "0.3.44 command without deadline did not decode as absent");

    envelope.payload.command_request.has_start_before_ms = true;
    envelope.payload.command_request.start_before_ms = 1700000005000LL;
    require(edge_protocol_encode(&envelope, encoded, sizeof(encoded), &encoded_size, &error) &&
                edge_protocol_decode(encoded, encoded_size, &decoded, &error) &&
                decoded.payload.command_request.has_start_before_ms &&
                decoded.payload.command_request.start_before_ms == 1700000005000LL,
            error != NULL ? error : "command start deadline field did not round-trip");

    envelope.which_payload = iot_edge_v1_Envelope_hello_ack_tag;
    envelope.payload.hello_ack = (iot_edge_v1_HelloAck)iot_edge_v1_HelloAck_init_zero;
    edge_protocol_set_bytes(&envelope.payload.hello_ack.assigned_node_id,
                            sizeof(envelope.payload.hello_ack.assigned_node_id.bytes), id, 16U);
    envelope.payload.hello_ack.negotiated_protocol_version = EDGENODE_PROTOCOL_VERSION;
    envelope.payload.hello_ack.session_epoch = 1U;
    envelope.payload.hello_ack.has_database_time_ms = true;
    envelope.payload.hello_ack.database_time_ms = 1700000000123LL;
    require(edge_protocol_encode(&envelope, encoded, sizeof(encoded), &encoded_size, &error) &&
                edge_protocol_decode(encoded, encoded_size, &decoded, &error) &&
                decoded.payload.hello_ack.has_database_time_ms &&
                decoded.payload.hello_ack.database_time_ms == 1700000000123LL,
            error != NULL ? error : "HelloAck DB sample did not round-trip");

    envelope.which_payload = iot_edge_v1_Envelope_heartbeat_ack_tag;
    envelope.payload.heartbeat_ack = (iot_edge_v1_HeartbeatAck)iot_edge_v1_HeartbeatAck_init_zero;
    envelope.payload.heartbeat_ack.has_nonce = true;
    envelope.payload.heartbeat_ack.nonce = 99U;
    envelope.payload.heartbeat_ack.has_database_time_ms = true;
    envelope.payload.heartbeat_ack.database_time_ms = 1700000000456LL;
    require(edge_protocol_encode(&envelope, encoded, sizeof(encoded), &encoded_size, &error) &&
                edge_protocol_decode(encoded, encoded_size, &decoded, &error) &&
                decoded.payload.heartbeat_ack.has_nonce &&
                decoded.payload.heartbeat_ack.nonce == 99U &&
                decoded.payload.heartbeat_ack.has_database_time_ms &&
                decoded.payload.heartbeat_ack.database_time_ms == 1700000000456LL,
            error != NULL ? error : "HeartbeatAck nonce/sample did not round-trip");
}

static void test_terminal_opened_round_trip(void) {
    const uint8_t platform_id[16] = {0x01};
    const uint8_t random_bytes[10] = {0x21};
    const uint8_t terminal_id[16] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    };
    iot_edge_v1_Envelope envelope;
    require(edge_protocol_init_envelope(&envelope, platform_id, NULL, 0U, 3U,
                                        1784688040123LL, random_bytes),
            "terminal opened envelope initialization failed");
    envelope.which_payload = iot_edge_v1_Envelope_terminal_opened_tag;
    require(edge_protocol_set_bytes(&envelope.payload.terminal_opened.terminal_id,
                                    sizeof(envelope.payload.terminal_opened.terminal_id.bytes),
                                    terminal_id, sizeof(terminal_id)),
            "terminal opened id setup failed");

    uint8_t encoded[EDGENODE_MAX_WS_MESSAGE];
    size_t encoded_size = 0U;
    const char *error = NULL;
    require(edge_protocol_encode(&envelope, encoded, sizeof(encoded), &encoded_size, &error),
            error != NULL ? error : "terminal opened encode failed");
    iot_edge_v1_Envelope decoded;
    require(edge_protocol_decode(encoded, encoded_size, &decoded, &error),
            error != NULL ? error : "terminal opened decode failed");
    require(decoded.which_payload == iot_edge_v1_Envelope_terminal_opened_tag &&
                decoded.payload.terminal_opened.terminal_id.size == 16U &&
                memcmp(decoded.payload.terminal_opened.terminal_id.bytes, terminal_id, 16U) == 0,
            "terminal opened acknowledgement changed identity");
}

static void test_terminal_flow_control_round_trip(void) {
    const uint8_t platform_id[16] = {0x01};
    const uint8_t random_bytes[10] = {0x22};
    const uint8_t terminal_id[16] = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15,
                                     0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b,
                                     0x1c, 0x1d, 0x1e, 0x1f};
    iot_edge_v1_Envelope envelope;
    require(edge_protocol_init_envelope(&envelope, platform_id, NULL, 0U, 4U,
                                        1784688050123LL, random_bytes),
            "terminal data envelope initialization failed");
    envelope.which_payload = iot_edge_v1_Envelope_terminal_data_tag;
    require(edge_protocol_set_bytes(&envelope.payload.terminal_data.terminal_id,
                                    sizeof(envelope.payload.terminal_data.terminal_id.bytes),
                                    terminal_id, sizeof(terminal_id)) &&
                edge_protocol_set_bytes(&envelope.payload.terminal_data.data,
                                        sizeof(envelope.payload.terminal_data.data.bytes),
                                        (const uint8_t *)"input", 5U),
            "terminal data setup failed");
    envelope.payload.terminal_data.sequence = 7U;

    uint8_t encoded[EDGENODE_MAX_WS_MESSAGE];
    size_t encoded_size = 0U;
    const char *error = NULL;
    require(edge_protocol_encode(&envelope, encoded, sizeof(encoded), &encoded_size, &error),
            error != NULL ? error : "terminal data encode failed");
    iot_edge_v1_Envelope decoded;
    require(edge_protocol_decode(encoded, encoded_size, &decoded, &error) &&
                decoded.which_payload == iot_edge_v1_Envelope_terminal_data_tag &&
                decoded.payload.terminal_data.sequence == 7U,
            error != NULL ? error : "terminal data sequence changed");

    envelope.which_payload = iot_edge_v1_Envelope_terminal_data_ack_tag;
    memset(&envelope.payload.terminal_data_ack, 0,
           sizeof(envelope.payload.terminal_data_ack));
    require(edge_protocol_set_bytes(
                &envelope.payload.terminal_data_ack.terminal_id,
                sizeof(envelope.payload.terminal_data_ack.terminal_id.bytes),
                terminal_id, sizeof(terminal_id)),
            "terminal acknowledgement id setup failed");
    envelope.payload.terminal_data_ack.sequence = 7U;
    require(edge_protocol_encode(&envelope, encoded, sizeof(encoded), &encoded_size, &error) &&
                edge_protocol_decode(encoded, encoded_size, &decoded, &error) &&
                decoded.which_payload ==
                    iot_edge_v1_Envelope_terminal_data_ack_tag &&
                decoded.payload.terminal_data_ack.sequence == 7U,
            error != NULL ? error : "terminal acknowledgement changed");
}

static void test_modem_profile_round_trip(void) {
    const uint8_t platform_id[16] = {0x02};
    const uint8_t random_bytes[10] = {0x30};
    iot_edge_v1_Envelope envelope;
    require(edge_protocol_init_envelope(&envelope, platform_id, NULL, 0U, 3U,
                                        1784688060123LL, random_bytes),
            "modem envelope initialization failed");
    envelope.which_payload = iot_edge_v1_Envelope_modem_control_request_tag;
    iot_edge_v1_ModemControlRequest *request =
        &envelope.payload.modem_control_request;
    memset(request->request_id.bytes, 0x01, sizeof(request->request_id.bytes));
    request->request_id.size = 16U;
    request->action =
        iot_edge_v1_ModemControlAction_MODEM_CONTROL_APPLY_PROFILE;
    strcpy(request->apn, "private.mnc001.mcc460.gprs");
    strcpy(request->username, "edge-user");
    strcpy(request->password, "secret");
    request->pdp_type = iot_edge_v1_ModemPdpType_MODEM_PDP_IPV4V6;
    request->auth_type = iot_edge_v1_ModemAuthType_MODEM_AUTH_PAP_OR_CHAP;
    strcpy(request->pin_code, "1234");
    request->redial_after_apply = true;

    uint8_t encoded[EDGENODE_MAX_WS_MESSAGE];
    size_t encoded_size = 0U;
    const char *error = NULL;
    require(edge_protocol_encode(&envelope, encoded, sizeof(encoded), &encoded_size, &error),
            error != NULL ? error : "modem profile encode failed");
    iot_edge_v1_Envelope decoded;
    require(edge_protocol_decode(encoded, encoded_size, &decoded, &error),
            error != NULL ? error : "modem profile decode failed");
    const iot_edge_v1_ModemControlRequest *profile =
        &decoded.payload.modem_control_request;
    require(profile->action ==
                iot_edge_v1_ModemControlAction_MODEM_CONTROL_APPLY_PROFILE &&
                strcmp(profile->apn, "private.mnc001.mcc460.gprs") == 0 &&
                strcmp(profile->username, "edge-user") == 0 &&
                strcmp(profile->password, "secret") == 0 &&
                profile->pdp_type == iot_edge_v1_ModemPdpType_MODEM_PDP_IPV4V6 &&
                profile->auth_type ==
                    iot_edge_v1_ModemAuthType_MODEM_AUTH_PAP_OR_CHAP &&
                strcmp(profile->pin_code, "1234") == 0 &&
                profile->redial_after_apply,
            "modem profile changed during round trip");
}

static void test_cpp_protobuf_wire_contract(void) {
    iot_edge_v1_NetworkConfigRequest request =
        iot_edge_v1_NetworkConfigRequest_init_zero;
    const uint8_t request_id[16] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    };
    require(edge_protocol_set_bytes(&request.request_id, sizeof(request.request_id.bytes),
                                    request_id, sizeof(request_id)),
            "network request id setup failed");
    request.interfaces_count = 1U;
    iot_edge_v1_NetworkInterfaceConfig *interface = &request.interfaces[0];
    strcpy(interface->name, "eth0");
    interface->mode = iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_DHCP;
    interface->operation =
        iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT;
    strcpy(interface->logical_name, "lan");
    strcpy(interface->device, "eth0");
    strcpy(interface->previous_logical_name, "old");
    request.rollback_timeout_sec = 30U;

    uint8_t encoded[128];
    pb_ostream_t stream = pb_ostream_from_buffer(encoded, sizeof(encoded));
    require(pb_encode(&stream, iot_edge_v1_NetworkConfigRequest_fields, &request),
            PB_GET_ERROR(&stream));
    const uint8_t cpp_protobuf_wire[] = {
        0x0a, 0x10, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
        0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x12, 0x1a, 0x0a, 0x04,
        0x65, 0x74, 0x68, 0x30, 0x10, 0x01, 0x48, 0x01, 0x52, 0x03, 0x6c,
        0x61, 0x6e, 0x5a, 0x04, 0x65, 0x74, 0x68, 0x30, 0x62, 0x03, 0x6f,
        0x6c, 0x64, 0x18, 0x1e,
    };
    require(stream.bytes_written == sizeof(cpp_protobuf_wire) &&
                memcmp(encoded, cpp_protobuf_wire, sizeof(cpp_protobuf_wire)) == 0,
            "nanopb wire differs from the C++ Protobuf golden vector");
}

static void test_cpp_protobuf_config_digest_contract(void) {
    iot_edge_v1_ConfigItem item = iot_edge_v1_ConfigItem_init_zero;
    item.revision = 7U;
    item.kind = iot_edge_v1_ConfigItemKind_CONFIG_ITEM_ENDPOINT;
    item.which_item = iot_edge_v1_ConfigItem_endpoint_tag;
    const uint8_t id[16] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f,
    };
    iot_edge_v1_EndpointConfig *endpoint = &item.item.endpoint;
    require(edge_protocol_set_bytes(&endpoint->endpoint_id,
                                    sizeof(endpoint->endpoint_id.bytes), id, sizeof(id)),
            "config endpoint id setup failed");
    strcpy(endpoint->name, "x");
    endpoint->transport = iot_edge_v1_Transport_TRANSPORT_ETHERNET;
    endpoint->mode = iot_edge_v1_LinkMode_LINK_MODE_TCP_CLIENT;
    endpoint->protocol = iot_edge_v1_Protocol_PROTOCOL_MODBUS;
    strcpy(endpoint->ip, "1.2.3.4");
    endpoint->port = 502U;
    endpoint->enabled = true;
    strcpy(endpoint->interface_name, "eth0");

    uint8_t encoded[128];
    pb_ostream_t stream = pb_ostream_from_buffer(encoded, sizeof(encoded));
    require(pb_encode(&stream, iot_edge_v1_ConfigItem_fields, &item),
            PB_GET_ERROR(&stream));
    const uint8_t cpp_protobuf_wire[] = {
        0x08, 0x07, 0x18, 0x01, 0x52, 0x2f, 0x0a, 0x10, 0x00, 0x01, 0x02,
        0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d,
        0x0e, 0x0f, 0x12, 0x01, 0x78, 0x18, 0x01, 0x20, 0x02, 0x28, 0x02,
        0x32, 0x07, 0x31, 0x2e, 0x32, 0x2e, 0x33, 0x2e, 0x34, 0x38, 0xf6,
        0x03, 0x48, 0x01, 0x52, 0x04, 0x65, 0x74, 0x68, 0x30,
    };
    require(stream.bytes_written == sizeof(cpp_protobuf_wire) &&
                memcmp(encoded, cpp_protobuf_wire, sizeof(cpp_protobuf_wire)) == 0,
            "config item wire differs from the C++ Protobuf digest contract");
}

static void test_reject_text_or_oversized_input(void) {
    iot_edge_v1_Envelope decoded;
    const char *error = NULL;
    const uint8_t json[] = "{\"type\":\"hello\"}";
    require(!edge_protocol_decode(json, sizeof(json) - 1U, &decoded, &error),
            "JSON WebSocket body was accepted as protobuf");
    require(!edge_protocol_decode(json, EDGENODE_MAX_WS_MESSAGE + 1U, &decoded, &error),
            "oversized WebSocket body was accepted");
}

static void test_firmware_chunk_round_trip(void) {
    iot_edge_v1_Envelope envelope = iot_edge_v1_Envelope_init_zero;
    uint8_t platform_id[16] = {1U};
    uint8_t random[10] = {2U};
    require(edge_protocol_init_envelope(&envelope, platform_id, NULL, 0U, 1U,
                                        1, random),
            "firmware chunk envelope setup failed");
    envelope.which_payload = iot_edge_v1_Envelope_firmware_chunk_tag;
    iot_edge_v1_FirmwareChunk *chunk = &envelope.payload.firmware_chunk;
    chunk->request_id.size = 16U;
    memset(chunk->request_id.bytes, 3, chunk->request_id.size);
    chunk->offset = 4096U;
    chunk->data.size = 8192U;
    memset(chunk->data.bytes, 0x5a, chunk->data.size);
    chunk->eof = true;

    uint8_t encoded[EDGENODE_MAX_WS_MESSAGE];
    size_t encoded_size = 0U;
    const char *error = NULL;
    require(edge_protocol_encode(&envelope, encoded, sizeof(encoded),
                                 &encoded_size, &error),
            error != NULL ? error : "firmware chunk encode failed");
    iot_edge_v1_Envelope decoded;
    require(edge_protocol_decode(encoded, encoded_size, &decoded, &error),
            error != NULL ? error : "firmware chunk decode failed");
    require(decoded.which_payload == iot_edge_v1_Envelope_firmware_chunk_tag &&
                decoded.payload.firmware_chunk.offset == 4096U &&
                decoded.payload.firmware_chunk.data.size == 8192U &&
                decoded.payload.firmware_chunk.eof,
            "firmware WS chunk changed during round trip");
}

static void test_vpn_config_round_trip(void) {
    iot_edge_v1_Envelope envelope = iot_edge_v1_Envelope_init_zero;
    const uint8_t platform_id[16] = {4U};
    const uint8_t random[10] = {5U};
    const uint8_t request_id[16] = {6U};
    require(edge_protocol_init_envelope(&envelope, platform_id, NULL, 0U, 8U,
                                        1, random),
            "VPN envelope setup failed");
    envelope.which_payload = iot_edge_v1_Envelope_vpn_config_request_tag;
    iot_edge_v1_VpnConfigRequest *request = &envelope.payload.vpn_config_request;
    require(edge_protocol_set_bytes(&request->request_id,
                                    sizeof(request->request_id.bytes), request_id,
                                    sizeof(request_id)),
            "VPN request id setup failed");
    request->config_version = 9U;
    strcpy(request->hub_public_key,
           "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA=");
    strcpy(request->hub_endpoint, "vpn.example.com");
    request->hub_listen_port = 51820U;
    strcpy(request->edge_address, "100.96.0.20/32");
    request->routes_count = 1U;
    strcpy(request->routes[0].route_id, "route-1");
    strcpy(request->routes[0].virtual_cidr, "172.31.10.0/24");
    strcpy(request->routes[0].target_cidr, "192.168.10.0/24");
    strcpy(request->routes[0].mode, "nat");
    strcpy(request->routes[0].nat_mode, "masquerade");
    request->routes[0].enabled = true;
    request->enabled = true;

    uint8_t encoded[EDGENODE_MAX_WS_MESSAGE];
    size_t encoded_size = 0U;
    const char *error = NULL;
    require(edge_protocol_encode(&envelope, encoded, sizeof(encoded), &encoded_size, &error),
            error != NULL ? error : "VPN request encode failed");
    iot_edge_v1_Envelope decoded;
    require(edge_protocol_decode(encoded, encoded_size, &decoded, &error) &&
                decoded.which_payload == iot_edge_v1_Envelope_vpn_config_request_tag,
            error != NULL ? error : "VPN request decode failed");
    const iot_edge_v1_VpnConfigRequest *round_trip = &decoded.payload.vpn_config_request;
    require(round_trip->request_id.size == 16U && round_trip->config_version == 9U &&
                strcmp(round_trip->hub_endpoint, "vpn.example.com") == 0 &&
                round_trip->routes_count == 1U &&
                strcmp(round_trip->routes[0].virtual_cidr, "172.31.10.0/24") == 0 &&
                strcmp(round_trip->routes[0].nat_mode, "masquerade") == 0 &&
                round_trip->enabled,
            "VPN request changed during round trip");
}

static void test_complete_telemetry(void) {
    const uint8_t platform[16] = {1}, random[10] = {2};
    iot_edge_v1_Envelope envelope;
    require(edge_protocol_init_envelope(&envelope, platform, NULL, 1, 1, 1, random),
            "telemetry init");
    envelope.which_payload = iot_edge_v1_Envelope_telemetry_batch_tag;
    envelope.payload.telemetry_batch.records_count = 1;
    iot_edge_v1_TelemetryRecord *record = &envelope.payload.telemetry_batch.records[0];
    // More than both the old 16-value boundary and the reported 22-point device.
    record->values_count = 100;
    record->values = calloc(record->values_count, sizeof(*record->values));
    require(record->values != NULL, "telemetry allocation");
    for (pb_size_t i = 0; i < record->values_count; ++i) {
        snprintf(record->values[i].element_id, sizeof(record->values[i].element_id), "point-%u", i);
        record->values[i].has_value = true;
        record->values[i].value.which_value = iot_edge_v1_ScalarValue_unsigned_value_tag;
        record->values[i].value.value.unsigned_value = i;
    }
    record->has_device_status = true;
    record->values[0].has_value = false;
    strcpy(record->values[0].encoding, "JPEG");
    record->values[0].encoded_value = malloc(PB_BYTES_ARRAY_T_ALLOCSIZE(8192));
    require(record->values[0].encoded_value != NULL, "binary allocation");
    record->values[0].encoded_value->size = 8192;
    memset(record->values[0].encoded_value->bytes, 0xAA, 8192);
    strcpy(record->device_status.state, "connected");
    uint8_t wire[EDGENODE_MAX_WS_MESSAGE];
    size_t size;
    const char *error = NULL;
    require(edge_protocol_encode(&envelope, wire, sizeof(wire), &size, &error), "complete telemetry encode");
    iot_edge_v1_Envelope decoded;
    /* Fail after nanopb allocated the nested binary values, then reuse the
     * same destination without releasing a failed decode. */
    require(size < sizeof(wire), "missing room for invalid trailing tag");
    wire[size] = 0U;
    require(!edge_protocol_decode(wire, size + 1U, &decoded, &error),
            "accepted invalid tag after complete telemetry");
    require(edge_protocol_decode(wire, size, &decoded, &error), "complete telemetry decode");
    const iot_edge_v1_TelemetryRecord *actual = &decoded.payload.telemetry_batch.records[0];
    require(decoded.payload.telemetry_batch.records_count == 1 && actual->values_count == 100,
            "one scan must remain one complete record");
    require(actual->values[0].encoded_value && actual->values[0].encoded_value->size == 8192 &&
            actual->values[0].encoded_value->bytes[8191] == 0xAA &&
            !strcmp(actual->values[0].encoding, "JPEG"), "binary telemetry truncated");
    require(actual->values[99].value.value.unsigned_value == 99 && actual->has_device_status &&
            strcmp(actual->device_status.state, "connected") == 0, "telemetry lost values or status");
    // Re-encoding is the reconnect/outbox replay path.
    require(edge_protocol_encode(&decoded, wire, sizeof(wire), &size, &error), "telemetry replay");
    edge_protocol_release(&decoded);
    edge_protocol_release(&envelope);
}

static void test_config_replay(void) {
    iot_edge_v1_Envelope replay = iot_edge_v1_Envelope_init_zero;
    uint8_t digest[32] = {1};
    replay.which_payload = iot_edge_v1_Envelope_config_begin_tag;
    replay.payload.config_begin.revision = 7;
    replay.payload.config_begin.sha256.size = 32;
    memcpy(replay.payload.config_begin.sha256.bytes, digest, 32);
    require(edge_protocol_config_replay(&replay, 7, digest) == EDGE_CONFIG_REPLAY_IGNORE,
            "matching active begin must not restart acquisition");
    require(edge_protocol_config_replay(&replay, 6, digest) == EDGE_CONFIG_NOT_REPLAY,
            "new revisions still require validation and commit");
    require(edge_protocol_config_replay(&replay, 0, digest) == EDGE_CONFIG_NOT_REPLAY,
            "first configuration must never be skipped");
    replay.payload.config_begin.sha256.bytes[0] = 2;
    require(edge_protocol_config_replay(&replay, 7, digest) == EDGE_CONFIG_REPLAY_CONFLICT,
            "same revision with altered digest must fail");
    memset(&replay.payload, 0, sizeof(replay.payload));
    replay.which_payload = iot_edge_v1_Envelope_config_item_tag;
    replay.payload.config_item.revision = 7;
    require(edge_protocol_config_replay(&replay, 7, digest) == EDGE_CONFIG_REPLAY_IGNORE,
            "active config items must not modify staging state");
    memset(&replay.payload, 0, sizeof(replay.payload));
    replay.which_payload = iot_edge_v1_Envelope_config_commit_tag;
    replay.payload.config_commit.revision = 7;
    replay.payload.config_commit.sha256.size = 32;
    memcpy(replay.payload.config_commit.sha256.bytes, digest, 32);
    require(edge_protocol_config_replay(&replay, 7, digest) == EDGE_CONFIG_REPLAY_ACK,
            "lost ConfigApplied must be reacknowledged without reapplying");
    replay.payload.config_commit.sha256.size = 0;
    require(edge_protocol_config_replay(&replay, 7, digest) == EDGE_CONFIG_REPLAY_CONFLICT,
            "empty commit digest must not acknowledge active configuration");
}

static void test_telemetry_size_packing(void) {
    enum { VALUES = 96, FRAMES = 32 };
    iot_edge_v1_TelemetryRecord record = iot_edge_v1_TelemetryRecord_init_zero;
    record.record_id.size = record.device_id.size = record.endpoint_id.size = 16;
    record.record_id.bytes[0] = 42;
    record.observed_at_ms = 1790000000000LL;
    record.protocol = iot_edge_v1_Protocol_PROTOCOL_MODBUS;
    record.values_count = VALUES;
    record.values = calloc(VALUES, sizeof(*record.values));
    record.raw_payloads_count = record.raw_packet_ids_count = FRAMES;
    record.raw_payloads = calloc(FRAMES, sizeof(*record.raw_payloads));
    record.raw_packet_ids = calloc(FRAMES, sizeof(*record.raw_packet_ids));
    require(record.values && record.raw_payloads && record.raw_packet_ids, "fixture allocation");
    for (size_t i = 0; i < VALUES; ++i) {
        iot_edge_v1_TelemetryValue *value = &record.values[i];
        snprintf(value->element_id, sizeof(value->element_id), "00000000-0000-0000-0000-%012u", (unsigned)i);
        memset(value->name, 'n', sizeof(value->name) - 1);
        value->has_value = true;
        value->value.kind = iot_edge_v1_ValueKind_VALUE_STRING;
        value->value.which_value = iot_edge_v1_ScalarValue_string_value_tag;
        memset(value->value.value.string_value, 'a' + (int)(i % 26),
               sizeof(value->value.value.string_value) - 1);
    }
    for (size_t i = 0; i < FRAMES; ++i) {
        record.raw_payloads[i] = malloc(PB_BYTES_ARRAY_T_ALLOCSIZE(80));
        record.raw_packet_ids[i] = malloc(PB_BYTES_ARRAY_T_ALLOCSIZE(16));
        require(record.raw_payloads[i] && record.raw_packet_ids[i], "frame allocation");
        record.raw_payloads[i]->size = 80;
        memset(record.raw_payloads[i]->bytes, (int)i, 80);
        record.raw_packet_ids[i]->size = 16;
        memset(record.raw_packet_ids[i]->bytes, (int)i, 16);
    }
    size_t original_size;
    require(pb_get_encoded_size(&original_size, iot_edge_v1_TelemetryRecord_fields, &record) &&
            original_size > 14000, "fixture must exercise fragmented reports");
    size_t values = 0, raw = 0, parts = 0, wire_bytes = 0;
    while (values < VALUES || raw < FRAMES) {
        iot_edge_v1_Envelope envelope = iot_edge_v1_Envelope_init_zero;
        const uint8_t platform[16] = {1}, random[10] = {2};
        require(edge_protocol_init_envelope(&envelope, platform, record.device_id.bytes,
                1, parts + 1, record.observed_at_ms, random), "fragment envelope");
        envelope.which_payload = iot_edge_v1_Envelope_telemetry_batch_tag;
        envelope.payload.telemetry_batch.records_count = 1;
        iot_edge_v1_TelemetryRecord *part = &envelope.payload.telemetry_batch.records[0];
        require(edge_protocol_telemetry_slice(&record, values, raw, 14000, part), "pack fragment");
        size_t size;
        require(pb_get_encoded_size(&size, iot_edge_v1_TelemetryRecord_fields, part) && size <= 14000,
                "fragment exceeds limit");
        wire_bytes += size;
        uint8_t wire[EDGENODE_MAX_WS_MESSAGE];
        const char *error = NULL;
        require(edge_protocol_encode(&envelope, wire, sizeof(wire), &size, &error), "encode fragment");
        iot_edge_v1_Envelope decoded;
        require(edge_protocol_decode(wire, size, &decoded, &error), "decode fragment");
        const iot_edge_v1_TelemetryRecord *copy = &decoded.payload.telemetry_batch.records[0];
        require(copy->report_id.size == 16 && !memcmp(copy->report_id.bytes, record.record_id.bytes, 16) &&
                copy->observed_at_ms == record.observed_at_ms, "report identity changed");
        require(copy->values_count == part->values_count && copy->raw_payloads_count == part->raw_payloads_count &&
                copy->raw_packet_ids_count == part->raw_packet_ids_count, "fragment counts changed");
        for (size_t i = 0; i < copy->values_count; ++i) {
            uint8_t a[1024], b[1024];
            pb_ostream_t left = pb_ostream_from_buffer(a, sizeof(a));
            pb_ostream_t right = pb_ostream_from_buffer(b, sizeof(b));
            require(pb_encode(&left, iot_edge_v1_TelemetryValue_fields, &record.values[values + i]) &&
                    pb_encode(&right, iot_edge_v1_TelemetryValue_fields, &copy->values[i]) &&
                    left.bytes_written == right.bytes_written && !memcmp(a, b, left.bytes_written),
                    "point changed or reordered");
        }
        for (size_t i = 0; i < copy->raw_payloads_count; ++i) {
            require(copy->raw_payloads[i]->size == 80 &&
                    !memcmp(copy->raw_payloads[i]->bytes, record.raw_payloads[raw + i]->bytes, 80),
                    "raw frame changed or reordered");
            require(copy->raw_packet_ids[i]->size == 16 &&
                    !memcmp(copy->raw_packet_ids[i]->bytes, record.raw_packet_ids[raw + i]->bytes, 16),
                    "raw frame identity changed");
        }
        values += copy->values_count;
        raw += copy->raw_payloads_count;
        ++parts;
        edge_protocol_release(&decoded);
    }
    const size_t old_parts = (VALUES + 7U) / 8U + (FRAMES + 1U) / 2U;
    require(parts < old_parts && parts <= 3, "size packing did not reduce fragment count");
    printf("telemetry packing: %zu bytes, %zu -> %zu fragments, %zu packed record bytes\n",
           original_size, old_parts, parts, wire_bytes);
    iot_edge_v1_TelemetryRecord part;
    require(!edge_protocol_telemetry_slice(&record, VALUES, FRAMES, 14000, &part), "empty tail accepted");
    require(!edge_protocol_telemetry_slice(&record, VALUES + 1, 0, 14000, &part), "invalid offset accepted");
    require(!edge_protocol_telemetry_slice(&record, 0, 0, 1, &part), "impossible size accepted");
    --record.raw_packet_ids_count;
    require(!edge_protocol_telemetry_slice(&record, 0, 0, 14000, &part), "misaligned frame IDs accepted");
    record.raw_packet_ids_count = 0;
    require(edge_protocol_telemetry_slice(&record, VALUES, 0, 14000, &part) &&
            part.raw_packet_ids_count == 0 && part.raw_payloads_count == FRAMES,
            "legacy frames without IDs rejected");
    record.raw_packet_ids_count = FRAMES;
    require(edge_protocol_telemetry_slice(&record, 0, FRAMES, 14000, &part), "pack boundary fixture");
    size_t exact;
    require(pb_get_encoded_size(&exact, iot_edge_v1_TelemetryRecord_fields, &part), "boundary size");
    const pb_size_t count = part.values_count;
    require(edge_protocol_telemetry_slice(&record, 0, FRAMES, exact, &part) && part.values_count == count,
            "exact boundary rejected");
    require(edge_protocol_telemetry_slice(&record, 0, FRAMES, exact - 1, &part) && part.values_count < count,
            "over-boundary point accepted");
    record.raw_payloads[FRAMES - 1] = realloc(record.raw_payloads[FRAMES - 1], PB_BYTES_ARRAY_T_ALLOCSIZE(14001));
    require(record.raw_payloads[FRAMES - 1] != NULL, "oversized frame allocation");
    record.raw_payloads[FRAMES - 1]->size = 14001;
    require(!edge_protocol_telemetry_slice(&record, VALUES, FRAMES - 1, 14000, &part),
            "indivisible oversized frame accepted");
    record.raw_payloads[FRAMES - 1]->size = 4112;
    memset(record.raw_payloads[FRAMES - 1]->bytes, 0, 4112);
    require(edge_protocol_telemetry_slice(&record, VALUES, FRAMES - 1, 14000, &part) &&
            part.raw_payloads_count == 1 && part.raw_packet_ids_count == 1,
            "maximum supported raw frame rejected");
    for (size_t i = 0; i < FRAMES; ++i) { free(record.raw_payloads[i]); free(record.raw_packet_ids[i]); }
    free(record.values); free(record.raw_payloads); free(record.raw_packet_ids);
}

static void test_raw_exchange_packing(void) {
    enum { FRAMES = 9 };
    iot_edge_v1_TelemetryRecord record = iot_edge_v1_TelemetryRecord_init_zero;
    record.record_id.size = 16;
    record.raw_payloads_count = record.raw_requests_count = FRAMES;
    record.raw_payloads = calloc(FRAMES, sizeof(*record.raw_payloads));
    record.raw_requests = calloc(FRAMES, sizeof(*record.raw_requests));
    require(record.raw_payloads && record.raw_requests, "exchange fixture");
    for (unsigned i = 0; i < FRAMES; ++i) {
        record.raw_payloads[i] = malloc(PB_BYTES_ARRAY_T_ALLOCSIZE(3000));
        record.raw_requests[i] = malloc(PB_BYTES_ARRAY_T_ALLOCSIZE((i ? 31 : 0)));
        require(record.raw_payloads[i] && record.raw_requests[i], "exchange allocation");
        record.raw_payloads[i]->size=3000; memset(record.raw_payloads[i]->bytes, (int)i, 3000);
        record.raw_requests[i]->size=(pb_size_t)(i ? 31 : 0);
        if (i) memset(record.raw_requests[i]->bytes, (int)i, 31);
    }
    for (size_t offset = 0; offset < FRAMES;) {
        iot_edge_v1_TelemetryRecord part;
        require(edge_protocol_telemetry_slice(&record, 0, offset, 14000, &part), "slice raw exchanges");
        require(part.raw_requests_count == part.raw_payloads_count && part.values_count == 0, "exchange association lost");
        iot_edge_v1_Envelope envelope, decoded;
        const uint8_t platform[16] = {1}, random[10] = {2};
        require(edge_protocol_init_envelope(&envelope,platform,NULL,1,1,1,random), "raw envelope");
        envelope.which_payload = iot_edge_v1_Envelope_telemetry_batch_tag;
        envelope.payload.telemetry_batch.records_count = 1;
        envelope.payload.telemetry_batch.records[0] = part;
        uint8_t wire[EDGENODE_MAX_WS_MESSAGE]; size_t size; const char *error = NULL;
        require(edge_protocol_encode(&envelope,wire,sizeof(wire),&size,&error), "encode paired raw exchange");
        require(edge_protocol_decode(wire,size,&decoded,&error), "decode paired raw exchange");
        const iot_edge_v1_TelemetryRecord *copy = &decoded.payload.telemetry_batch.records[0];
        require(copy->raw_requests_count == part.raw_requests_count, "empty request disappeared on wire");
        for (unsigned i=0; i<part.raw_payloads_count; ++i) {
            require(part.raw_payloads[i]->bytes[0]==offset+i, "response order changed");
            require(part.raw_requests[i]->size == (offset+i ? 31U : 0U), "unsolicited request changed");
            if (part.raw_requests[i]->size) require(part.raw_requests[i]->bytes[0]==offset+i, "request paired with wrong response");
            require(copy->raw_requests[i]->size == part.raw_requests[i]->size, "request length changed on wire");
        }
        edge_protocol_release(&decoded);
        offset += part.raw_payloads_count;
    }
    iot_edge_v1_TelemetryRecord part;
    --record.raw_requests_count;
    require(!edge_protocol_telemetry_slice(&record,0,0,14000,&part), "unpaired acquisition accepted");
    record.raw_requests_count=FRAMES; record.values_count=1;
    require(!edge_protocol_telemetry_slice(&record,0,0,14000,&part), "raw acquisition mixed with parsed values");
    for (unsigned i=0; i<FRAMES; ++i) { free(record.raw_payloads[i]); free(record.raw_requests[i]); }
    free(record.raw_payloads); free(record.raw_requests);
}

static void test_io_status_round_trip(void) {
    const uint8_t platform_id[16] = {1}, random_bytes[10] = {2};
    iot_edge_v1_Envelope envelope;
    require(edge_protocol_init_envelope(&envelope, platform_id, NULL, 1, 1,
                                        1784688030123LL, random_bytes), "IO status initialization failed");
    envelope.which_payload = iot_edge_v1_Envelope_external_io_status_tag;
    iot_edge_v1_ExternalIoStatus *status = &envelope.payload.external_io_status;
    status->observed_at_ms = 1784688030123LL;
    status->channels_count = 2;
    iot_edge_v1_ExternalIoChannel *digital = &status->channels[0];
    strcpy(digital->channel, "do0");
    digital->kind = iot_edge_v1_ExternalIoKind_EXTERNAL_IO_DO;
    digital->available = true;
    digital->which_value = iot_edge_v1_ExternalIoChannel_digital_value_tag;
    digital->value.digital_value = false;
    iot_edge_v1_ExternalIoChannel *analog = &status->channels[1];
    strcpy(analog->channel, "AI0");
    analog->kind = iot_edge_v1_ExternalIoKind_EXTERNAL_IO_AI;
    analog->available = true;
    analog->which_value = iot_edge_v1_ExternalIoChannel_milliamps_tag;
    analog->value.milliamps = 12.345;
    uint8_t wire[EDGENODE_MAX_WS_MESSAGE];
    size_t size = 0;
    const char *error = NULL;
    require(edge_protocol_encode(&envelope, wire, sizeof(wire), &size, &error), error ? error : "IO status encode failed");
    iot_edge_v1_Envelope decoded = iot_edge_v1_Envelope_init_zero;
    require(edge_protocol_decode(wire, size, &decoded, &error), error ? error : "IO status decode failed");
    const iot_edge_v1_ExternalIoStatus *copy = &decoded.payload.external_io_status;
    require(copy->channels_count == 2 && copy->channels[0].which_value == iot_edge_v1_ExternalIoChannel_digital_value_tag &&
            !copy->channels[0].value.digital_value, "off output state was lost");
    require(copy->channels[1].which_value == iot_edge_v1_ExternalIoChannel_milliamps_tag &&
            copy->channels[1].value.milliamps == 12.345, "mA current was lost");
    edge_protocol_release(&decoded);
}

static void test_full_io_capability_round_trip(void) {
    const uint8_t platform_id[16] = {1}, random_bytes[10] = {2};
    iot_edge_v1_Envelope envelope;
    require(edge_protocol_init_envelope(&envelope, platform_id, NULL, 1, 1,
                                       1784688030123LL, random_bytes), "capability envelope initialization failed");
    envelope.which_payload = iot_edge_v1_Envelope_capability_report_tag;
    iot_edge_v1_CapabilityReport *report = &envelope.payload.capability_report;
    const iot_edge_v1_Protocol protocols[] = {
        iot_edge_v1_Protocol_PROTOCOL_SL651, iot_edge_v1_Protocol_PROTOCOL_MODBUS,
        iot_edge_v1_Protocol_PROTOCOL_S7, iot_edge_v1_Protocol_PROTOCOL_MC,
        iot_edge_v1_Protocol_PROTOCOL_FINS, iot_edge_v1_Protocol_PROTOCOL_DLT645,
        iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO
    };
    require(sizeof(protocols) <= sizeof(report->supported_protocols), "capability cannot fit seven protocols");
    memcpy(report->supported_protocols, protocols, sizeof(protocols));
    report->supported_protocols_count = sizeof(protocols) / sizeof(protocols[0]);
    report->supports_external_io = true;
    report->external_io_channels_count = 15;
    for (unsigned i = 0; i < 15; ++i) {
        iot_edge_v1_ExternalIoChannel *channel = &report->external_io_channels[i];
        channel->kind = i < 4 ? iot_edge_v1_ExternalIoKind_EXTERNAL_IO_DI :
            i < 11 ? iot_edge_v1_ExternalIoKind_EXTERNAL_IO_DO : iot_edge_v1_ExternalIoKind_EXTERNAL_IO_AI;
        snprintf(channel->channel, sizeof(channel->channel), "%s%u", i < 4 ? "di" : i < 11 ? "do" : "AI", i < 4 ? i : i < 11 ? i - 4 : i - 11);
        channel->available = true;
        channel->controllable = i >= 4 && i < 11;
    }
    uint8_t wire[EDGENODE_MAX_WS_MESSAGE];
    size_t size = 0;
    const char *error = NULL;
    require(edge_protocol_encode(&envelope, wire, sizeof(wire), &size, &error), error ? error : "full IO capability encode failed");
    iot_edge_v1_Envelope decoded = iot_edge_v1_Envelope_init_zero;
    require(edge_protocol_decode(wire, size, &decoded, &error), error ? error : "full IO capability decode failed");
    const iot_edge_v1_CapabilityReport *copy = &decoded.payload.capability_report;
    require(copy->supported_protocols_count == 7 && copy->supported_protocols[6] == iot_edge_v1_Protocol_PROTOCOL_EXTERNAL_IO, "standalone IO protocol was lost");
    require(copy->supports_external_io && copy->external_io_channels_count == 15, "full IO capability was lost");
    require(copy->external_io_channels[10].controllable && !strcmp(copy->external_io_channels[14].channel, "AI3"), "IO channels changed on wire");
    edge_protocol_release(&decoded);
}

static void test_gateway_request_presence(void) {
    iot_edge_v1_Envelope input = iot_edge_v1_Envelope_init_zero;
    const uint8_t id[16] = {1}; const uint8_t random[10] = {2};
    require(edge_protocol_init_envelope(&input, id, id, 1, 1, 1784688000123LL, random), "gateway envelope initialization failed");
    input.which_payload = iot_edge_v1_Envelope_modbus_gateway_request_tag;
    input.payload.modbus_gateway_request.request_id.size = 16;
    input.payload.modbus_gateway_request.request_id.bytes[0] = 1;
    for (unsigned apply = 0; apply < 2; ++apply) {
        input.payload.modbus_gateway_request.has_settings = apply != 0;
        input.payload.modbus_gateway_request.settings.enabled = false;
        input.payload.modbus_gateway_request.settings.port = 1502;
        strcpy(input.payload.modbus_gateway_request.settings.interface_name, "lan");
        input.payload.modbus_gateway_request.settings.unit_id = apply ? 247U : 0U;
        uint8_t wire[EDGENODE_MAX_WS_MESSAGE]; size_t size = 0; const char *error = NULL;
        require(edge_protocol_encode(&input, wire, sizeof(wire), &size, &error), "gateway request encoding failed");
        iot_edge_v1_Envelope output;
        memset(&output, 0xa5, sizeof(output));
        require(edge_protocol_decode(wire, size, &output, &error), "gateway request decoding failed");
        require(!output.payload.modbus_gateway_request.has_order,
                "gateway read or settings request inherited a stale ordering operation");
        require(output.which_payload == iot_edge_v1_Envelope_modbus_gateway_request_tag, "gateway request tag changed");
        require(output.payload.modbus_gateway_request.has_settings == (apply != 0), "read request confused with explicit disable");
        if (apply) require(!output.payload.modbus_gateway_request.settings.enabled && output.payload.modbus_gateway_request.settings.port == 1502, "explicit disable settings lost");
        require(output.payload.modbus_gateway_request.settings.unit_id == (apply ? 247U : 0U),
                "gateway Unit ID field or legacy omitted default changed");
        edge_protocol_release(&output);
    }
    input.payload.modbus_gateway_request.has_settings = false;
    input.payload.modbus_gateway_request.has_order = true;
    iot_edge_v1_ModbusGatewayOrder *order = &input.payload.modbus_gateway_request.order;
    order->expected_digest.size = 32;
    memset(order->expected_digest.bytes, 0x42, 32);
    order->addresses.size = sizeof(order->addresses.bytes);
    for (size_t i = 0; i < order->addresses.size / 2; ++i) {
        const unsigned address = (unsigned)(i * 10);
        order->addresses.bytes[i * 2] = (uint8_t)(address >> 8);
        order->addresses.bytes[i * 2 + 1] = (uint8_t)address;
    }
    uint8_t wire[EDGENODE_MAX_WS_MESSAGE]; size_t size = 0; const char *error = NULL;
    require(edge_protocol_encode(&input, wire, sizeof(wire), &size, &error), "maximum gateway order exceeds WS frame");
    iot_edge_v1_Envelope output = iot_edge_v1_Envelope_init_zero;
    require(edge_protocol_decode(wire, size, &output, &error), "gateway order decoding failed");
    require(output.payload.modbus_gateway_request.has_order &&
        output.payload.modbus_gateway_request.order.addresses.size == order->addresses.size &&
        !memcmp(output.payload.modbus_gateway_request.order.addresses.bytes, order->addresses.bytes, order->addresses.size),
        "maximum gateway order permutation changed");
    edge_protocol_release(&output);
}

int main(void) {
    test_gateway_request_presence();
    test_io_status_round_trip();
    test_full_io_capability_round_trip();
    test_raw_exchange_packing();
    test_telemetry_size_packing();
    test_config_replay();
    test_complete_telemetry();
    test_imei();
    test_hello_round_trip();
    test_heartbeat_mobile_state_round_trip();
    test_command_deadline_proto_compatibility();
    require(EDGENODE_PROTOCOL_VERSION == 6U,
            "firmware streaming did not advance the wire protocol");
    test_terminal_opened_round_trip();
    test_terminal_flow_control_round_trip();
    test_modem_profile_round_trip();
    test_cpp_protobuf_wire_contract();
    test_cpp_protobuf_config_digest_contract();
    test_firmware_chunk_round_trip();
    test_vpn_config_round_trip();
    test_reject_text_or_oversized_input();
    puts("edge protocol tests passed");
    return 0;
}
