#include "edge_ws_internal.h"
#include "edge_ws_handlers.h"
#include "edge_gateway.h"
#include "edge_util.h"
#include <syslog.h>

static void gateway_reply(edge_session *session, const iot_edge_v1_ModbusGatewayRequest *request,
                          bool success, const char *error) {
    iot_edge_v1_Envelope *output = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_modbus_gateway_result_tag);
    if (!output)
        return;
    iot_edge_v1_ModbusGatewayResult *result =
        &output->payload.modbus_gateway_result;
    edge_protocol_set_id(&result->request_id, request->request_id.bytes);
    result->success = success;
    result->order_applied = success && request->has_order;
    result->order_supported = true;
    edge_copy_text(result->message, sizeof(result->message), success ? "ok" : error);
    edge_gateway_describe(session->app, &session->platform, request, result);
    if (!edge_ws_send_envelope(session, output))
        syslog(LOG_WARNING, "Modbus gateway configuration reply was not sent");
}

static void settings_resolved(void *context, const edge_network_binding *binding) {
    edge_session *session = context;
    const edge_gateway_change *change = edge_gateway_end_change(session->app);
    if (!session->websocket_open || !session->identity.enrolled ||
        session->identity.epoch != change->epoch)
        return;

    char error[257] = {0};
    const bool success = !change->stale &&
        edge_gateway_settings(session->app, &change->settings, binding, error, sizeof(error));
    /* This is a top-level IO callback, outside receive/dispatch. Borrow
     * the inbound workspace just for the request fields used by the reply. */
    iot_edge_v1_ModbusGatewayRequest *request =
        &edge_ws_workspace(session)->inbound.payload.modbus_gateway_request;
    request->request_id = change->id;
    request->has_settings = true;
    request->has_order = false;
    request->include_points = change->include_points;
    request->offset = change->offset;
    request->limit = change->limit;
    gateway_reply(session, request, success, change->stale ? "网络状态已变化，请稍后重试" : error);
}

void edge_ws_handle_gateway_request(edge_session *session, const iot_edge_v1_Envelope *input) {
    const iot_edge_v1_ModbusGatewayRequest *request = &input->payload.modbus_gateway_request;
    if (request->request_id.size != 16U)
        return;
    edge_app *app = session->app;
    char error[257] = {0};
    bool success = true;
    if (request->has_order) {
        success = edge_gateway_order(app, session->platform.config->id, request, error, sizeof(error));
    } else if (request->has_settings && request->settings.enabled) {
        success = edge_gateway_begin_change(app, request, session->identity.epoch,
                                            settings_resolved, session, error, sizeof(error));
        if (success)
            return;
    } else if (request->has_settings) {
        success = edge_gateway_settings(app, &request->settings, NULL, error, sizeof(error));
    }
    gateway_reply(session, request, success, error);
}
