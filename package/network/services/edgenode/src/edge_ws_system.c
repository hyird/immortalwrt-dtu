#include "edge_ws_internal.h"
#include "edge_ws_system.h"
#include "edge_mutation.h"
#include "edge_util.h"
#include "log.h"
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

const char *edge_ws_mutation_error(const edge_app *app, bool network_request) {
    switch (edge_mutation_check(app->network_job != NULL, network_request, edge_ws_vpn_mutating(app))) {
    case EDGE_MUTATION_NETWORK_BUSY:
        return network_request ? "another network change is waiting for confirmation"
                               : "network configuration is waiting for confirmation";
    case EDGE_MUTATION_FIRMWARE_BUSY: return "firmware update is in progress";
    case EDGE_MUTATION_VPN_BUSY: return "VPN network changes are in progress";
    case EDGE_MUTATION_READY: return NULL;
    }
    return NULL;
}

static void send_vpn_result(edge_session *session,
                            const uint8_t request_id[16], uint64_t config_version,
                            edge_vpn_result outcome, const char *error_message) {
    const bool applied = outcome == EDGE_VPN_APPLIED;
    const bool stale = outcome == EDGE_VPN_STALE;
    if (!applied)
        edge_log_local_fault(session->platform.config->id, NULL, 0U,
                             EDGE_LOCAL_FAULT_VPN, stale ? 1U : 2U);
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output))
        return;
    output->which_payload = iot_edge_v1_Envelope_vpn_config_result_tag;
    iot_edge_v1_VpnConfigResult *result = &output->payload.vpn_config_result;
    edge_protocol_set_bytes(&result->request_id, sizeof(result->request_id.bytes),
                            request_id, 16U);
    result->config_version = config_version;
    result->applied = applied;
    if (!applied) {
        edge_copy_text(result->error_code, sizeof(result->error_code),
                       stale ? "stale_config" : "apply_failed");
        edge_copy_text(result->error_message, sizeof(result->error_message),
                  error_message != NULL ? error_message : "VPN configuration failed");
    }
    if (!edge_ws_send_envelope(session, output))
        edge_log_write("warn", "vpn", "VPN configuration result send failed", "");
}

void edge_ws_vpn_completed(edge_session *session,
                           const iot_edge_v1_VpnConfigRequest *request,
                           edge_vpn_result outcome, const char *error) {
    const bool applied = outcome == EDGE_VPN_APPLIED;
    uint8_t request_id[16] = {0};
    if (request->request_id.size == sizeof(request_id))
        memcpy(request_id, request->request_id.bytes, sizeof(request_id));
    send_vpn_result(session, request_id, request->config_version, outcome,
                    applied ? "" : error);
    char detail[320];
    snprintf(detail, sizeof(detail), "version=%" PRIu64 " applied=%u message=%s",
             request->config_version, applied ? 1U : 0U, applied ? "" : error);
    edge_log_write(applied ? "info" : "warn", "vpn", "VPN configuration", detail);
}

void edge_ws_handle_vpn_config(edge_session *session,
                              const iot_edge_v1_VpnConfigRequest *request) {
    if (request->request_id.size != 16U || !request->config_version)
        edge_ws_vpn_completed(session, request, EDGE_VPN_FAILED,
                              "invalid VPN request identity or version");
    else if (!edge_ws_vpn_submit(session, request))
        edge_ws_vpn_completed(session, request, EDGE_VPN_FAILED, "VPN operation queue is busy");
}
