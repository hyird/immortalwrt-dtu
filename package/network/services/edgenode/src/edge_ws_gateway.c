#include "edge_ws_internal.h"
#include "edge_ws_handlers.h"
#include "edge_paths.h"
#include "edge_util.h"
#include <stdio.h>
#include <syslog.h>

static bool gateway_points(edge_session *session,
                           const iot_edge_v1_ModbusGatewayRequest *request,
                           iot_edge_v1_ModbusGatewayResult *result) {
    edge_modbus_gateway *loaded = NULL;
    const edge_modbus_gateway *map = session->app->gateway.map;
    if (!map) {
        loaded = edge_modbus_gateway_load(EDGE_GATEWAY_MAP_PATH);
        map = loaded;
        if (!map) {
            edge_copy_text(result->message, sizeof(result->message),
                      "无法读取寄存器地址预留表");
            return false;
        }
    }
    if (!edge_modbus_gateway_digest(map, session->platform.config->id,
                                    result->mapping_digest.bytes)) {
        edge_modbus_gateway_free(loaded);
        edge_copy_text(result->message, sizeof(result->message), "无法计算映射表版本");
        return false;
    }
    result->mapping_digest.size = 32;
    const bool success = edge_modbus_gateway_points(
        map, session->platform.config->id, &session->platform.runtime_config,
        session->app->config->modbus_gateway,
        edge_modbus_gateway_listening(session->app->gateway.server), request,
        result, edge_monotonic_ms());
    edge_modbus_gateway_free(loaded);
    return success;
}

static bool apply_gateway_order(edge_session *session,
                                const iot_edge_v1_ModbusGatewayRequest *request,
                                char *error, size_t error_size) {
    edge_app *app = session->app;
    if (request->has_settings || request->include_points ||
        !app->config->modbus_gateway ||
        !edge_modbus_gateway_listening(app->gateway.server)) {
        snprintf(error, error_size, "请启用网关并单独提交地址排序");
        return false;
    }
    if (!edge_modbus_gateway_reorder(app->gateway.map, EDGE_GATEWAY_MAP_PATH,
                                     session->platform.config->id, &request->order)) {
        snprintf(error, error_size,
                 "映射已变化、排序无效或保存失败；请重新读取后排序");
        return false;
    }
    edge_modbus_gateway_replace(app->gateway.server, app->gateway.map);
    edge_gateway_export(&app->gateway);
    return true;
}

void edge_ws_handle_gateway_request(edge_session *session,
                                    const iot_edge_v1_Envelope *input) {
    const iot_edge_v1_ModbusGatewayRequest *request =
        &input->payload.modbus_gateway_request;
    if (request->request_id.size != 16U)
        return;
    char error[257] = {0};
    const bool success =
        request->has_order
            ? apply_gateway_order(session, request, error, sizeof(error))
            : !request->has_settings ||
                  edge_gateway_settings(session->app, &request->settings, error,
                                         sizeof(error));
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output))
        return;
    output->which_payload = iot_edge_v1_Envelope_modbus_gateway_result_tag;
    iot_edge_v1_ModbusGatewayResult *result =
        &output->payload.modbus_gateway_result;
    edge_protocol_set_bytes(&result->request_id, sizeof(result->request_id.bytes),
                            request->request_id.bytes, 16U);
    result->success = success;
    result->order_applied = success && request->has_order;
    result->order_supported = true;
    edge_copy_text(result->message, sizeof(result->message), success ? "ok" : error);
    result->has_settings = true;
    result->settings.enabled = session->app->config->modbus_gateway;
    result->settings.port = session->app->config->modbus_gateway_port;
    result->settings.unit_id = session->app->config->modbus_gateway_unit_id;
    edge_copy_text(result->settings.interface_name,
              sizeof(result->settings.interface_name),
              session->app->config->modbus_gateway_interface);
    if (success && !request->has_settings && session->app->gateway.error[0])
        edge_copy_text(result->message, sizeof(result->message),
                  session->app->gateway.error);
    if (result->success && request->include_points)
        result->success = gateway_points(session, request, result);
    if (!edge_ws_send_envelope(session, output))
        syslog(LOG_WARNING, "Modbus gateway configuration reply was not sent");
}
