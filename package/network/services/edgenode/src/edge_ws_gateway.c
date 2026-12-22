#include "edge_ws_internal.h"
#include "edge_ws_handlers.h"
#include "edge_app_services.h"
#include "edge_gateway.h"
#include "edge_syslog.h"
#include "edge_util.h"

static void describe(edge_session *session, const iot_edge_v1_ModbusGatewayRequest *request,
                     const char *error, iot_edge_v1_ModbusGatewayResult *result) {
    edge_protocol_set_id(&result->request_id, request->request_id.bytes);
    result->success = !error;
    result->order_applied = !error && request->has_order;
    result->order_supported = true;
    edge_copy_text(result->message, sizeof(result->message), error ? error : "ok");
    edge_gateway_describe(session->app, &session->platform, request, result);
}

static void send_result(edge_session *session, iot_edge_v1_Envelope *output) {
    if (!edge_ws_send_envelope(session, output))
        edge_syslog(LOG_WARNING, "Modbus gateway configuration reply was not sent");
}

static iot_edge_v1_ModbusGatewayRequest *page_request(edge_session *session) {
    const edge_gateway *gateway = edge_app_gateway(session->app);
    iot_edge_v1_ModbusGatewayRequest *request =
        &edge_ws_workspace(session)->inbound.payload.modbus_gateway_request;
    request->request_id = gateway->page_id;
    request->has_settings = gateway->page_settings;
    request->has_order = false;
    request->include_points = true;
    request->offset = gateway->page_offset;
    request->limit = gateway->page_limit;
    return request;
}

static bool load_page(void *context, void *reply) {
    edge_session *session = context;
    describe(session, page_request(session), NULL, reply);
    return true;
}

static void page_ready(void *context, bool success, const void *reply) {
    edge_session *session = context;
    const edge_gateway *gateway = edge_app_gateway(session->app);
    /* Pending connections all have epoch zero. A read-only page belongs to
     * the connection that requested it, even if it enrolled in the meantime. */
    if (!session->websocket_open || session->connection_generation != gateway->page_generation ||
        (gateway->page_settings && (!session->identity.enrolled ||
                                    session->identity.epoch != gateway->page_epoch)))
        return;
    iot_edge_v1_Envelope *output = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_modbus_gateway_result_tag);
    if (!output) return;
    iot_edge_v1_ModbusGatewayResult *result = &output->payload.modbus_gateway_result;
    if (success)
        *result = *(const iot_edge_v1_ModbusGatewayResult *)reply;
    else
        describe(session, page_request(session), "无法读取寄存器地址预留表", result);
    send_result(session, output);
}

static void gateway_reply(edge_session *session, const iot_edge_v1_ModbusGatewayRequest *request,
                          const char *error) {
    edge_gateway *gateway = edge_app_gateway(session->app);
    /* A disabled gateway has no live map. Read reservations on flash only
     * in a bounded child, including when the request just disabled it. */
    if (!error && request->include_points && !gateway->map) {
        if (!edge_task_active(&gateway->page)) {
            gateway->page_epoch = session->identity.epoch;
            gateway->page_generation = session->connection_generation;
            gateway->page_id = request->request_id;
            gateway->page_settings = request->has_settings;
            gateway->page_offset = request->offset;
            gateway->page_limit = request->limit;
            if (edge_task_start(edge_app_loop(session->app), &gateway->page, "edge-gw-page", 3.,
                                load_page, page_ready, session, sizeof(iot_edge_v1_ModbusGatewayResult)))
                return;
        }
        error = "映射表忙，请稍后重试";
    }
    iot_edge_v1_Envelope *output = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_modbus_gateway_result_tag);
    if (!output) return;
    describe(session, request, error, &output->payload.modbus_gateway_result);
    send_result(session, output);
}

static void change_complete(edge_session *session, const char *error) {
    const edge_gateway_change *change = &edge_app_gateway(session->app)->change;
    /* No pointer to the inbound workspace survives dispatch. */
    iot_edge_v1_ModbusGatewayRequest *request =
        &edge_ws_workspace(session)->inbound.payload.modbus_gateway_request;
    request->request_id = change->id;
    request->has_settings = !change->order;
    request->has_order = change->order;
    request->include_points = change->include_points;
    request->offset = change->offset;
    request->limit = change->limit;
    gateway_reply(session, request, error);
}

void edge_ws_handle_gateway_request(edge_session *session, const iot_edge_v1_Envelope *input) {
    const iot_edge_v1_ModbusGatewayRequest *request = &input->payload.modbus_gateway_request;
    if (request->request_id.size != 16U)
        return;
    if (request->has_order || request->has_settings) {
        char error[257] = {0};
        if (!edge_gateway_begin_change(session, request, change_complete, error, sizeof(error)))
            gateway_reply(session, request, error);
    } else {
        gateway_reply(session, request, NULL);
    }
}
