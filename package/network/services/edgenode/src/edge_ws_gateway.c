#include "edge_ws_internal.h"
#include "edge_ws_handlers.h"
#include "edge_gateway.h"
#include "edge_util.h"
#include <syslog.h>

void edge_ws_handle_gateway_request(edge_session *session,
                                    const iot_edge_v1_Envelope *input) {
    const iot_edge_v1_ModbusGatewayRequest *request =
        &input->payload.modbus_gateway_request;
    if (request->request_id.size != 16U)
        return;
    char error[257] = {0};
    const bool success =
        request->has_order
            ? edge_gateway_order(session->app, session->platform.config->id, request,
                                 error, sizeof(error))
            : !request->has_settings ||
                  edge_gateway_settings(session->app, &request->settings, error,
                                         sizeof(error));
    iot_edge_v1_Envelope *output = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_modbus_gateway_result_tag);
    if (!output)
        return;
    iot_edge_v1_ModbusGatewayResult *result =
        &output->payload.modbus_gateway_result;
    edge_protocol_set_bytes(&result->request_id, sizeof(result->request_id.bytes),
                            request->request_id.bytes, 16U);
    result->success = success;
    result->order_applied = success && request->has_order;
    result->order_supported = true;
    edge_copy_text(result->message, sizeof(result->message), success ? "ok" : error);
    edge_gateway_describe(session->app, &session->platform, request, result);
    if (!edge_ws_send_envelope(session, output))
        syslog(LOG_WARNING, "Modbus gateway configuration reply was not sent");
}
