#include "edge_ws_internal.h"
#include "edge_ws_handlers.h"
#include "edge_util.h"
#include "log.h"

void edge_ws_handle_log_request(edge_session *session,
                               const iot_edge_v1_Envelope *input) {
    const iot_edge_v1_LogRequest *request = &input->payload.log_request;
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output))
        return;
    if (input->message_id.size == 16U)
        edge_protocol_set_bytes(&output->causation_id,
                                sizeof(output->causation_id.bytes),
                                input->message_id.bytes, 16U);
    output->which_payload = iot_edge_v1_Envelope_log_result_tag;
    edge_log_query(request, &output->payload.log_result);
    if (!edge_ws_send_envelope(session, output))
        edge_log_write("warn", "ws", "log result send failed", "");
}

void edge_ws_handle_log_level_request(edge_session *session,
                                     const iot_edge_v1_Envelope *input) {
    const iot_edge_v1_LogLevelRequest *request = &input->payload.log_level_request;
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output))
        return;
    edge_log_write("info", "log", "log level request received", request->level);
    if (input->message_id.size == 16U)
        edge_protocol_set_bytes(&output->causation_id,
                                sizeof(output->causation_id.bytes),
                                input->message_id.bytes, 16U);
    output->which_payload = iot_edge_v1_Envelope_log_level_result_tag;
    iot_edge_v1_LogLevelResult *result = &output->payload.log_level_result;
    if (request->request_id.size == 16U)
        edge_protocol_set_bytes(&result->request_id,
                                sizeof(result->request_id.bytes),
                                request->request_id.bytes, 16U);
    result->success = edge_log_set_level(request->level);
    edge_copy_text(result->level, sizeof(result->level), edge_log_level());
    edge_copy_text(result->message, sizeof(result->message),
              result->success ? "ok" : "invalid log level");
    if (result->success)
        edge_log_write("info", "log", "log level changed", result->level);
    else
        edge_log_write("warn", "log", "invalid log level", request->level);
    if (!edge_ws_send_envelope(session, output))
        edge_log_write("warn", "ws", "log level result send failed", "");
}
