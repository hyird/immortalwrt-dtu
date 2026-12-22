#pragma once

#include "edge_ws.h"

/* VPN worker integration (edge_ws_vpn.c) */
void edge_ws_vpn_start(edge_app *app);
void edge_ws_vpn_stop(edge_app *app);
void edge_ws_vpn_disconnect(edge_session *session);
/* One bounded refresh per reporting session; disconnect cancels its callback. */
bool edge_ws_vpn_request_sample(edge_session *session);
bool edge_ws_vpn_sample_pending(const edge_session *session);
void edge_ws_vpn_sample_ready(edge_session *session);
bool edge_ws_vpn_submit(edge_session *session,
                        const iot_edge_v1_VpnConfigRequest *request);
void edge_ws_vpn_completed(edge_session *session,
                           const iot_edge_v1_VpnConfigRequest *request,
                           edge_vpn_result outcome, const char *error);
void edge_ws_vpn_capability_ready(edge_session *session);
bool edge_ws_vpn_mutating(const edge_app *app);
void edge_ws_handle_vpn_config(edge_session *session, const iot_edge_v1_VpnConfigRequest *request);

/* Network config worker, probe and rollback */
void edge_ws_network_start(edge_app *app);
void edge_ws_network_changed(void *context);
void edge_ws_network_disarm(edge_session *session);
void edge_ws_network_writable(edge_session *session);
void edge_ws_network_probe_init(edge_session *session);
void edge_ws_network_pong(edge_session *session, uint64_t nonce);
void edge_ws_arm_network_probe(edge_session *session);
bool edge_ws_report_network_rollback(edge_app *app, const uint8_t *expected_id);
void edge_ws_handle_network_config(edge_session *session,
                                   const iot_edge_v1_NetworkConfigRequest *request);
void edge_ws_network_stop(edge_app *app);

/* Web terminal integration (edge_ws_terminal.c) */
void edge_ws_terminal_init(edge_session *session);
void edge_ws_reset_terminal_flow(edge_session *session);
void edge_ws_handle_terminal_open(edge_session *session,
                                  const iot_edge_v1_TerminalOpen *request);
void edge_ws_handle_terminal_data(edge_session *session,
                                  const iot_edge_v1_TerminalData *data);
void edge_ws_handle_terminal_data_ack(edge_session *session,
                                      const iot_edge_v1_TerminalDataAck *ack);
void edge_ws_handle_terminal_resize(edge_session *session,
                                    const iot_edge_v1_TerminalResize *resize);
void edge_ws_handle_terminal_close(edge_session *session,
                                   const iot_edge_v1_TerminalClose *close_msg);
const char *edge_ws_mutation_error(const edge_app *app, bool network_request);
