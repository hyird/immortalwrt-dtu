#include "edge_app_services.h"
#include "edge_ws_reports.h"
#include "edge_ws_handlers.h"
#include "edge_ws_system.h"
#include "edge_network.h"
#include "edge_modem.h"
#include "edge_util.h"
#include "edge_version.h"
#include "log.h"
#include <string.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include "edge_syslog.h"
#include <unistd.h>

static void propagate_clock_loss(edge_session *session, bool was_valid) {
    if (was_valid && !session->heartbeat.clock.valid)
        edge_acquisition_invalidate_command_clock(edge_app_acquisition(session->app),
                                                  session->platform.config->id);
}

void edge_ws_invalidate_command_clock(edge_session *session) {
    const bool was_valid = session->heartbeat.clock.valid;
    edge_command_clock_invalidate(&session->heartbeat.clock);
    propagate_clock_loss(session, was_valid);
}

typedef struct {
    edge_modem_info modem;
    bool modem_valid, modem_available, external_io;
} local_status;

static bool read_status(void *context, void *reply) {
    const edge_session *session = context;
    local_status *status = reply;
    if (session->heartbeat.start_transport)
        status->external_io = access("/etc/init.d/dtu-io", X_OK) == 0;
    const char *path = edge_ws_node_config(session)->modem_status_path;
    if (path[0])
        status->modem_valid = edge_modem_read_status(path, &status->modem, &status->modem_available);
    return true;
}

static void send_when_ready(edge_session *session);

/* Only this read-only probe can be abandoned before SIGCHLD. Leave the
 * watcher and mapping in its slot, but never retain a disconnected session. */
static void release_status(edge_session *session) {
    edge_task *task = session->heartbeat.status;
    if (!task)
        return;
    session->heartbeat.status = NULL;
    task->context = NULL;
    if (edge_task_active(task)) {
        struct ev_loop *loop = edge_ws_loop(session);
        ev_timer_stop(loop, &task->deadline);
        edge_task_abort(loop, task, true);
    }
}

static void status_ready(void *context, bool success, const void *reply) {
    edge_session *session = context;
    if (!session)
        return; /* Reap only; the deadline or disconnect consumed the probe. */
    release_status(session);
    edge_ws_heartbeat *heartbeat = &session->heartbeat;
    const local_status *status = reply;
    heartbeat->modem_valid = success && status->modem_valid;
    if (heartbeat->modem_valid) {
        heartbeat->modem = status->modem;
        heartbeat->modem_available = status->modem_available;
    }
    if (heartbeat->start_transport) {
        void (*start)(edge_session *) = heartbeat->start_transport;
        heartbeat->start_transport = NULL;
        heartbeat->offers_external_io = success && status->external_io;
        start(session);
    } else {
        send_when_ready(session);
    }
}

static void status_expired(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    edge_task *task = timer->data;
    status_ready(task->context, false, NULL);
}

static bool sample_status(edge_session *session) {
    /* The default loop outlives SIGHUP. Even repeated reconnects or reloads
     * cannot accumulate workers stuck in uninterruptible I/O. */
    static edge_task slots[EDGE_MAX_PLATFORMS];
    edge_task *task = &slots[session - edge_app_sessions(session->app)];
    if (!edge_task_start(edge_ws_loop(session), task, "edge-status", 1.,
                         read_status, status_ready, session, sizeof(local_status)))
        return false;
    ev_set_cb(&task->deadline, status_expired);
    session->heartbeat.status = task;
    return true;
}

/* Probe at each connect, before the transport can accept inbound frames.
 * The offer belongs to this connection, not the startup configuration or
 * another platform that might reconnect while approval is pending. */
void edge_ws_prepare_hello(edge_session *session, void (*start_transport)(edge_session *)) {
    session->heartbeat.start_transport = start_transport;
    if (!sample_status(session))
        status_ready(session, false, NULL);
}

void edge_ws_heartbeat_disconnect(edge_session *session) {
    edge_ws_heartbeat *heartbeat = &session->heartbeat;
    ev_timer_stop(edge_ws_loop(session), &heartbeat->timer);
    release_status(session);
    heartbeat->start_transport = NULL;
    heartbeat->offers_external_io = false;
    heartbeat->modem_valid = false;
    heartbeat->last_report_ms = 0U;
    heartbeat->hello_sent_monotonic_ms = 0U;
    heartbeat->initial_pending = false;
    heartbeat->awaiting_traffic = false;
    heartbeat->flush_pending = false;
    heartbeat->flush_nonce = 0U;
}

static void populate_modem_fields(const edge_session *session,
                                  bool *modem_available_out,
                                  char *iccid, size_t iccid_size,
                                  uint32_t *signal_csq, int32_t *signal_rssi_dbm,
                                  uint32_t *signal_percent, bool *mobile_registered,
                                  int32_t *mobile_registration_status,
                                  iot_edge_v1_ModemSimState *sim_state,
                                  char *apn, size_t apn_size,
                                  char *mobile_operator, size_t operator_size,
                                  bool *mobile_connected,
                                  char *mobile_ipv4, size_t ipv4_size) {
    *signal_csq = 99U;
    *signal_rssi_dbm = -1;
    *mobile_registration_status = -1;
    if (session->heartbeat.modem_valid) {
        const edge_modem_info *modem = &session->heartbeat.modem;
        *modem_available_out = session->heartbeat.modem_available;
        edge_copy_text(iccid, iccid_size, modem->iccid);
        *signal_csq = (uint32_t)modem->csq;
        *signal_rssi_dbm = modem->rssi_dbm;
        *signal_percent = modem->signal_percent;
        *mobile_registered = modem->registered;
        *mobile_registration_status = modem->registration_status;
        *sim_state = modem->sim_state;
        edge_copy_text(apn, apn_size, modem->apn);
        edge_copy_text(mobile_operator, operator_size, modem->mobile_operator);
        *mobile_connected = modem->connected;
        edge_copy_text(mobile_ipv4, ipv4_size, modem->mobile_ipv4);
    }
}

bool edge_ws_send_hello(edge_session *session) {
    iot_edge_v1_Envelope *envelope = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_hello_tag);
    if (!envelope)
        return false;
    const edge_app_config *config = edge_ws_node_config(session);
    iot_edge_v1_Hello *hello = &envelope->payload.hello;
    edge_copy_text(hello->imei, sizeof(hello->imei), config->imei);
    edge_copy_text(hello->model, sizeof(hello->model), config->model);
    edge_copy_text(hello->software_version, sizeof(hello->software_version), EDGE_SOFTWARE_VERSION);
    gethostname(hello->hostname, sizeof(hello->hostname) - 1U);
    struct utsname system;
    if (uname(&system) == 0) {
        edge_copy_text(hello->architecture, sizeof(hello->architecture), system.machine);
        edge_copy_text(hello->openwrt_release, sizeof(hello->openwrt_release), system.release);
    }
    hello->last_applied_config_version = session->platform.spool.active_config.revision;
    hello->supported_protocol_versions_count = 1U;
    hello->supported_protocol_versions[0] = EDGENODE_PROTOCOL_VERSION;
    hello->supports_tcp = true;
    hello->supports_serial = true;
    hello->supports_network_config = true;
    hello->supports_terminal = config->terminal_available;
    hello->supports_firmware_update = true;
    hello->supports_firmware_stream = true;
    hello->supports_sparse_heartbeat = true;
    hello->supports_status_reporting = true;
    hello->supports_command_start_before = true;
    hello->supports_device_config = true;
    hello->supports_raw_telemetry = true;
    hello->supports_external_io = session->heartbeat.offers_external_io;
    hello->supports_external_io_milliamps = hello->supports_external_io;
    hello->supports_modbus_gateway = true;
    hello->supports_modbus_gateway_order = true;
    hello->supports_modbus_gateway_config = true;
    hello->supports_derived_output_types = true;
    hello->supports_node_io = hello->supports_external_io;
    hello->network_config_version = 5U;
    hello->supports_logs = true;
    edge_copy_text(hello->log_level, sizeof(hello->log_level), edge_log_level());
    hello->supports_modem_control =
        session->platform.config->bootstrap && config->modem_at_port[0] != '\0';
    populate_modem_fields(
        session, &hello->modem_available, hello->iccid, sizeof(hello->iccid),
        &hello->signal_csq, &hello->signal_rssi_dbm, &hello->signal_percent,
        &hello->mobile_registered, &hello->mobile_registration_status,
        &hello->sim_state, hello->apn, sizeof(hello->apn),
        hello->mobile_operator, sizeof(hello->mobile_operator),
        &hello->mobile_connected, hello->mobile_ipv4, sizeof(hello->mobile_ipv4));
    session->heartbeat.hello_sent_monotonic_ms = edge_monotonic_ms();
    const bool sent = edge_ws_send_envelope(session, envelope);
    if (!sent || session->heartbeat.hello_sent_monotonic_ms == 0U) {
        session->heartbeat.hello_sent_monotonic_ms = 0U;
        edge_ws_invalidate_command_clock(session);
    }
    return sent;
}

static bool send_heartbeat(edge_session *session) {
    edge_ws_heartbeat *state = &session->heartbeat;
    const bool flush = state->flush_pending && session->firmware.traffic_reports_left;
    /* Ordinary overlapping probes may share a nonce. A preflash report
     * needs its own receipt, not an ACK for a previous periodic heartbeat. */
    if (flush)
        state->clock.pending = false;
    const uint64_t probe_sent_ms = edge_monotonic_ms();
    const bool mapping_was_valid = session->heartbeat.clock.valid;
    uint64_t clock_nonce = 0U;
    if (probe_sent_ms == 0U ||
        !edge_command_clock_begin_heartbeat(&session->heartbeat.clock,
                                            probe_sent_ms, &clock_nonce)) {
        edge_ws_invalidate_command_clock(session);
        return false;
    }
    propagate_clock_loss(session, mapping_was_valid);
    iot_edge_v1_Envelope *envelope = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_heartbeat_tag);
    if (!envelope)
        goto failed;
    iot_edge_v1_Heartbeat *heartbeat = &envelope->payload.heartbeat;
    edge_app_sample_traffic(session, &heartbeat->tcp_traffic);
    heartbeat->has_tcp_traffic = heartbeat->tcp_traffic.sample_id != 0U;
    heartbeat->has_vpn_traffic =
        edge_vpn_sample(&session->vpn, edge_monotonic_ms(), &heartbeat->vpn_traffic);
    heartbeat->supports_modem_control =
        session->platform.config->bootstrap && edge_ws_node_config(session)->modem_at_port[0] != '\0';
    edge_copy_text(heartbeat->log_level, sizeof(heartbeat->log_level), edge_log_level());
    populate_modem_fields(
        session, &heartbeat->modem_available, heartbeat->iccid,
        sizeof(heartbeat->iccid), &heartbeat->signal_csq,
        &heartbeat->signal_rssi_dbm, &heartbeat->signal_percent,
        &heartbeat->mobile_registered, &heartbeat->mobile_registration_status,
        &heartbeat->sim_state, heartbeat->apn,
        sizeof(heartbeat->apn), heartbeat->mobile_operator,
        sizeof(heartbeat->mobile_operator), &heartbeat->mobile_connected,
        heartbeat->mobile_ipv4, sizeof(heartbeat->mobile_ipv4));
    struct sysinfo info;
    if (sysinfo(&info) == 0)
        heartbeat->uptime_sec = (uint64_t)info.uptime;
    heartbeat->has_nonce = true;
    heartbeat->nonce = clock_nonce;
    heartbeat->active_config_version = session->platform.spool.active_config.revision;
    heartbeat->managed_endpoint_count = session->platform.runtime_config.endpoint_count;
    heartbeat->managed_device_count = session->platform.runtime_config.device_count;
    edge_spool_maintain(&session->platform.spool);
    heartbeat->outbox_records = session->platform.spool.outbox.count;
    heartbeat->outbox_bytes = session->platform.spool.outbox.bytes;
    if (!edge_ws_send_envelope(session, envelope))
        goto failed;
    if (flush) {
        state->flush_nonce = clock_nonce;
        state->flush_tcp_id = heartbeat->tcp_traffic.sample_id;
        state->flush_vpn_id = heartbeat->vpn_traffic.sample_id;
    }
    state->flush_pending = false;
    session->heartbeat.last_report_ms = edge_monotonic_ms();
    edge_app_status_changed(session->app);
    if (session->heartbeat.initial_pending) {
        session->heartbeat.initial_pending = false;
        ev_timer_again(edge_ws_loop(session), &session->heartbeat.timer);
    }
    return true;

failed:
    if (state->initial_pending || flush) {
        /* No probe left the node. Keep the last accepted time mapping and
         * start a fresh RTT measurement when transport releases credit. */
        session->heartbeat.clock.pending = false;
        session->heartbeat.clock.pending_nonce = 0U;
        session->heartbeat.clock.pending_sent_monotonic_ms = 0U;
    } else {
        edge_ws_invalidate_command_clock(session);
    }
    return false;
}

/* Coalesce concurrent requests. Start the clock probe only after all
 * three sources have completed or timed out. */
static bool sampling(const edge_session *session) {
    return session->heartbeat.awaiting_traffic || edge_ws_vpn_sample_pending(session) ||
           session->heartbeat.status != NULL;
}

static bool request_heartbeat(edge_session *session) {
    if (sampling(session))
        return true;
    if (session->identity.enrolled && session->identity.external_io)
        edge_acquisition_refresh_external_io(edge_app_acquisition(session->app));
    if (edge_ws_node_config(session)->modem_status_path[0] && !sample_status(session))
        session->heartbeat.modem_valid = false;
    (void)edge_ws_vpn_request_sample(session);
    (void)edge_app_request_traffic(session);
    return sampling(session) || send_heartbeat(session);
}

static void send_when_ready(edge_session *session) {
    if (!sampling(session))
        (void)send_heartbeat(session);
}

void edge_ws_vpn_sample_ready(edge_session *session) {
    send_when_ready(session);
}

void edge_ws_traffic_ready(edge_session *session) {
    session->heartbeat.awaiting_traffic = false;
    send_when_ready(session);
}

void edge_ws_start_status_reports(edge_session *session, unsigned interval, bool immediate) {
    session->heartbeat.interval_sec = (uint16_t)interval;
    session->heartbeat.initial_pending = immediate;
    ev_timer_stop(edge_ws_loop(session), &session->heartbeat.timer);
    ev_timer_set(&session->heartbeat.timer, (ev_tstamp)interval, (ev_tstamp)interval);
    /* Keep the regular timer as a fallback even if enqueue failed without
     * outstanding transport credit. HelloAck already handles outbox/rollback. */
    if (immediate)
        (void)request_heartbeat(session);
    if (!immediate || session->heartbeat.initial_pending)
        ev_timer_start(edge_ws_loop(session), &session->heartbeat.timer);
}

bool edge_ws_send_status_report(edge_session *session) {
    if (session->identity.enrolled && session->firmware.traffic_reports_left) {
        session->heartbeat.flush_pending = true;
        session->heartbeat.flush_nonce = 0U;
    }
    if (!request_heartbeat(session))
        return false;
    edge_ws_send_outbox_window(session);
    (void)edge_ws_report_network_rollback(session->app, NULL);
    return true;
}

static void status_report_timer(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    edge_session *session = timer->data;
    if (!session->firmware.traffic_reports_left || !session->heartbeat.flush_nonce)
        (void)edge_ws_send_status_report(session);
}

void edge_ws_heartbeat_init(edge_session *session) {
    ev_timer_init(&session->heartbeat.timer, status_report_timer, 0.0, 0.0);
    session->heartbeat.timer.data = session;
}

void edge_ws_report_transport_writable(void *context) {
    edge_session *session = context;
    edge_ws_transport_flush_results(&session->transport);
    edge_ws_capability_transport_writable(session);
    if (session->heartbeat.initial_pending ||
        (session->heartbeat.flush_pending && session->firmware.traffic_reports_left))
        send_when_ready(session);
    if (session->terminal.open && session->terminal.on_writable != NULL)
        session->terminal.on_writable(session);
    edge_ws_send_pending_modem_result(session);
    edge_ws_firmware_writable(session);
    edge_ws_network_writable(session);
    edge_ws_send_outbox_window(session);
    edge_ws_send_dtu_status(session);
}

void edge_ws_handle_hello_ack(edge_session *session, const iot_edge_v1_HelloAck *ack) {
    if (ack->assigned_node_id.size != 16U ||
        ack->negotiated_protocol_version != EDGENODE_PROTOCOL_VERSION ||
        ack->session_epoch == 0U) {
        edge_ws_transport_close(&session->transport, 1002, "invalid hello ack");
        return;
    }
    if (session->identity.enrolled && session->identity.epoch == ack->session_epoch)
        return;
    const uint64_t hello_ack_received_ms = session->heartbeat.last_inbound_ms;
    if (ack->has_database_time_ms && session->heartbeat.hello_sent_monotonic_ms != 0U) {
        const bool was_valid = session->heartbeat.clock.valid;
        (void)edge_command_clock_accept_hello(
            &session->heartbeat.clock, ack->database_time_ms,
            session->heartbeat.hello_sent_monotonic_ms, hello_ack_received_ms);
        propagate_clock_loss(session, was_valid);
    } else {
        edge_ws_invalidate_command_clock(session);
    }
    session->heartbeat.hello_sent_monotonic_ms = 0U;
    memcpy(session->identity.node_id, ack->assigned_node_id.bytes, 16U);
    session->identity.epoch = ack->session_epoch;
    session->identity.enrolled = true;
    session->identity.raw_telemetry = ack->raw_telemetry;
    session->identity.external_io = ack->external_io && ack->raw_telemetry &&
                                    session->heartbeat.offers_external_io;
    session->identity.node_io = session->identity.external_io && ack->node_io;
    if (!edge_acquisition_set_raw_telemetry(edge_app_acquisition(session->app),
                                           session->platform.config->id, session->identity.raw_telemetry)) {
        edge_ws_transport_close(&session->transport, 1002, "cannot activate telemetry format");
        return;
    }
    if (!edge_acquisition_set_external_io(edge_app_acquisition(session->app), session->platform.config->id, session->identity.external_io)) {
        edge_ws_transport_close(&session->transport, 1002, "cannot activate external IO");
        return;
    }
    if (session->identity.external_io)
        edge_app_sync_acquisition_io(session->app);
    edge_syslog(LOG_INFO, "platform %s enrollment approved on existing WebSocket",
           session->platform.config->name);
    const unsigned heartbeat = ack->heartbeat_interval_sec != 0U
                                   ? ack->heartbeat_interval_sec
                                   : edge_ws_node_config(session)->heartbeat_interval_sec;
    edge_retry_application_ready(&session->retry, edge_monotonic_ms());
    edge_ws_initial_reports(session);
    if (edge_network_pending())
        edge_ws_arm_network_probe(session);
    edge_ws_network_writable(session);
    (void)edge_ws_report_network_rollback(session->app, NULL);
    for (size_t i = 0; i < session->dtu.status_count; ++i) session->dtu.status_dirty[i] = true;
    edge_ws_send_dtu_status(session);
    edge_ws_start_status_reports(session, heartbeat, true);
    edge_ws_send_outbox_window(session);
    edge_ws_send_pending_modem_result(session);
    edge_ws_firmware_resume(session);
}

void edge_ws_handle_heartbeat_ack(edge_session *session,
                                 const iot_edge_v1_HeartbeatAck *ack) {
    const bool was_valid = session->heartbeat.clock.valid;
    (void)edge_command_clock_accept_heartbeat(
        &session->heartbeat.clock, ack->has_nonce, ack->nonce,
        ack->has_database_time_ms, ack->database_time_ms,
        session->heartbeat.last_inbound_ms);
    propagate_clock_loss(session, was_valid);
    edge_app_ack_traffic(session, ack->traffic_sample_id);
    edge_vpn_ack(&session->vpn, ack->vpn_traffic_sample_id);
    if (ack->request_capability_report)
        edge_ws_queue_capability_report(session, true);
    if (ack->request_device_status)
        edge_ws_send_device_status(session, true);
    /* Unsolicited ACKs carry no nonce. Legacy peers without nonce echo
     * can still identify a report by its nonempty traffic sample IDs. */
    edge_ws_heartbeat *state = &session->heartbeat;
    if (session->firmware.traffic_reports_left && state->flush_nonce &&
        (ack->has_nonce ? ack->nonce == state->flush_nonce :
                          state->flush_tcp_id || state->flush_vpn_id) &&
        ack->traffic_sample_id == state->flush_tcp_id &&
        ack->vpn_traffic_sample_id == state->flush_vpn_id) {
        state->flush_nonce = 0U;
        edge_ws_firmware_traffic_ack(session);
    }
}
