#include "edge_ws_internal.h"
#include "edge_ws_reports.h"
#include "edge_capability.h"
#include "edge_mutation.h"
#include "edge_protocol_catalog.h"
#include "edge_util.h"
#include "log.h"
#include <string.h>
#include <unistd.h>

static bool send_report(edge_session *session, iot_edge_v1_Envelope *envelope,
                        edge_report_snapshot *snapshot, bool force) {
    edge_report_snapshot candidate = {0};
    const edge_report_decision decision = edge_report_prepare(snapshot, envelope, force, &candidate);
    if (decision == EDGE_REPORT_UNCHANGED) return true;
    if (decision == EDGE_REPORT_ERROR) {
        /* Allocation/encoding failure and event-bearing reports must not hide changes. */
        edge_report_free(snapshot);
        return edge_ws_send_envelope(session, envelope);
    }
    const bool sent = edge_ws_send_envelope(session, envelope);
    if (sent) {
        edge_report_free(snapshot);
        *snapshot = candidate;
    } else {
        edge_report_free(&candidate);
    }
    return sent;
}

static bool capability_pending(const edge_app *app) {
    for (size_t i = 0; i < app->config->platform_count; ++i)
        if (app->sessions[i].capability_state != EDGE_CAPABILITY_IDLE)
            return true;
    return false;
}

void edge_ws_clear_report_snapshots(edge_session *session) {
    edge_report_free(&session->capability_snapshot);
    edge_report_free(&session->device_snapshot);
    for (size_t i = 0; i < 8; ++i) edge_report_free(&session->dtu.snapshots[i]);
    session->capability_config_retry_done = false;
    session->capability_state = EDGE_CAPABILITY_IDLE;
    session->capability_force = false;
    if (!capability_pending(session->app)) {
        ev_timer_stop(session->app->loop, &session->app->capability_timer);
        session->app->capability_retry_sec = 0U;
    }
}

void edge_ws_send_dtu_status(edge_session *session) {
    if (!session->websocket_open || !session->enrolled) return;
    for (size_t i = 0; i < session->dtu.status_count; ++i) {
        if (!session->dtu.status_dirty[i]) continue;
        if (edge_ws_transport_queued_bytes(&session->transport) >= 65536) break;
        iot_edge_v1_Envelope *envelope = &session->app->envelope;
        if (!edge_ws_init_envelope(session, envelope)) return;
        envelope->which_payload = iot_edge_v1_Envelope_dtu_status_tag;
        envelope->payload.dtu_status = session->dtu.status[i];
        if (send_report(session, envelope, &session->dtu.snapshots[i], false))
            session->dtu.status_dirty[i] = false;
    }
}

void edge_ws_acquisition_dtu(void *context, const uint8_t platform_id[16],
                             const iot_edge_v1_DtuStatus *status) {
    if (status->error[0] != '\0')
        edge_log_local_fault(platform_id, NULL, 0U,
                             EDGE_LOCAL_FAULT_DTU, 1U);
    edge_app *app = context;
    edge_session *session = edge_app_session(app, platform_id);
    if (!session) return;
    size_t index = 0;
    while (index < session->dtu.status_count &&
           memcmp(session->dtu.status[index].channel_id.bytes, status->channel_id.bytes, 16)) ++index;
    if (index >= 8) return;
    if (index == session->dtu.status_count) ++session->dtu.status_count;
    session->dtu.status[index] = *status;
    session->dtu.status_dirty[index] = true;
    edge_ws_send_dtu_status(session);
}

static void fill_channel(iot_edge_v1_ExternalIoChannel *channel,
                         const edge_external_io_channel *source) {
    edge_copy_text(channel->channel, sizeof(channel->channel), source->channel);
    channel->kind = source->kind;
    channel->available = source->available;
    channel->controllable = source->controllable;
}

static bool send_io_status(edge_session *session) {
    if (!session->node_io || !session->websocket_open || !session->enrolled) return false;
    const edge_external_io_snapshot *io = edge_acquisition_io_capability(session->app->acquisition);
    if (!io || !io->supported) return false;
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output)) return false;
    output->which_payload = iot_edge_v1_Envelope_external_io_status_tag;
    iot_edge_v1_ExternalIoStatus *status = &output->payload.external_io_status;
    status->observed_at_ms = edge_realtime_ms();
    status->channels_count = (pb_size_t)io->count;
    for (size_t i = 0; i < io->count; ++i) {
        iot_edge_v1_ExternalIoChannel *channel = &status->channels[i];
        fill_channel(channel, &io->channels[i]);
        if (channel->available && channel->kind == iot_edge_v1_ExternalIoKind_EXTERNAL_IO_AI) {
            channel->which_value = iot_edge_v1_ExternalIoChannel_milliamps_tag;
            channel->value.milliamps = (double)io->channels[i].value / 1000.0;
        } else if (channel->available) {
            channel->which_value = iot_edge_v1_ExternalIoChannel_digital_value_tag;
            channel->value.digital_value = io->channels[i].value != 0;
        }
    }
    const bool sent = edge_ws_send_envelope(session, output);
    if (!sent) edge_ws_transport_close(&session->transport,1011,"IO status enqueue failed");
    return sent;
}

void edge_ws_acquisition_io_capability(void *context, const edge_external_io_snapshot *snapshot) {
    (void)snapshot;
    edge_app *app = context;
    for (size_t i = 0; i < app->config->platform_count; ++i) {
        edge_session *session = &app->sessions[i];
        edge_ws_queue_capability_report(session, false);
        (void)send_io_status(session);
    }
}

static bool send_capability_report(edge_session *session,
    const iot_edge_v1_CapabilityReport *network, bool force) {
    iot_edge_v1_Envelope *envelope = &session->app->envelope;
    if (!edge_ws_init_envelope(session, envelope))
        return false;
    envelope->which_payload = iot_edge_v1_Envelope_capability_report_tag;
    iot_edge_v1_CapabilityReport *report = &envelope->payload.capability_report;
    edge_copy_text(report->network_stack, sizeof(report->network_stack), "netifd");
    report->ttyd_available = edge_capability_has_terminal();
    report->supports_dtu = true;
    report->supports_derived_points = true;
    const edge_external_io_snapshot *io = edge_acquisition_io_capability(session->app->acquisition);
    if (session->external_io && io && io->supported) {
        report->supports_external_io = true;
        report->external_io_channels_count = (pb_size_t)io->count;
        for (size_t i = 0; i < io->count; ++i)
            fill_channel(&report->external_io_channels[i], &io->channels[i]);
    }
    report->supports_serial_debug = session->app->config->serial_port[0] != '\0';
    edge_protocol_capabilities(report);
    report->interfaces_count = network->interfaces_count;
    memcpy(report->interfaces, network->interfaces,
           network->interfaces_count * sizeof(network->interfaces[0]));
    report->networks_count = network->networks_count;
    memcpy(report->networks, network->networks,
           network->networks_count * sizeof(network->networks[0]));
    report->has_managed_network = network->has_managed_network;
    if (report->has_managed_network)
        report->managed_network = network->managed_network;
    report->has_vpn = session->vpn_capability_ready;
    if (report->has_vpn)
        report->vpn = session->vpn_capability;
    if (session->app->config->serial_port[0] != '\0') {
        report->serial_ports_count = 1U;
        iot_edge_v1_SerialCapability *serial = &report->serial_ports[0];
        edge_copy_text(serial->path, sizeof(serial->path), session->app->config->serial_port);
        edge_copy_text(serial->display_name, sizeof(serial->display_name),
                  session->app->config->serial_port);
        serial->available = access(session->app->config->serial_port, R_OK | W_OK) == 0;
        serial->rs485 = session->app->config->serial_rs485;
    }
    return send_report(session, envelope, &session->capability_snapshot, force);
}

static void arm_capability_report(edge_app *app, bool reset) {
    struct ev_timer *timer = &app->capability_timer;
    /* A queued callback or a collection retry already covers the latest state. */
    if (ev_is_pending(timer) || app->capability_retry_sec)
        return;
    const uint64_t now = edge_monotonic_ms();
    uint64_t delay = 250U;
    if (ev_is_active(timer)) {
        if (!reset || now >= app->capability_deadline_ms)
            return;
        const uint64_t remaining = app->capability_deadline_ms - now;
        if (remaining < delay)
            delay = remaining;
        ev_timer_stop(app->loop, timer);
    } else {
        app->capability_deadline_ms = now + 2000U;
    }
    ev_timer_set(timer, (ev_tstamp)delay / 1000.0, 0.);
    ev_timer_start(app->loop, timer);
}

void edge_ws_queue_capability_report(edge_session *session, bool force) {
    if (!session->websocket_open || !session->enrolled)
        return;
    session->capability_state = EDGE_CAPABILITY_PENDING;
    session->capability_force |= force;
    arm_capability_report(session->app, false);
}

void edge_ws_network_inventory_changed(void *context) {
    edge_app *app = context;
    bool pending = false;
    for (size_t index = 0; index < app->config->platform_count; ++index) {
        edge_session *session = &app->sessions[index];
        if (session->websocket_open && session->enrolled) {
            session->capability_state = EDGE_CAPABILITY_PENDING;
            pending = true;
        }
    }
    if (pending)
        arm_capability_report(app, true);
}

static void capability_report_timer(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)events;
    edge_app *app = timer->data;
    /* Confirmation or rollback schedules a fresh snapshot, not an intermediate one. */
    if (!capability_pending(app) || edge_mutation_network_active(app->network_job != NULL)) {
        app->capability_retry_sec = 0U;
        return;
    }
    iot_edge_v1_CapabilityReport *network = &app->capability_scratch;
    *network = (iot_edge_v1_CapabilityReport)iot_edge_v1_CapabilityReport_init_zero;
    if (!edge_capability_collect_network(network, app->config->wan_interface)) {
        const unsigned previous = app->capability_retry_sec;
        app->capability_retry_sec = !previous ? 1U : previous >= 15U ? 30U : previous * 2U;
        ev_timer_set(timer, app->capability_retry_sec, 0.);
        ev_timer_start(loop, timer);
        return;
    }
    app->capability_retry_sec = 0U;
    for (size_t index = 0; index < app->config->platform_count; ++index) {
        edge_session *session = &app->sessions[index];
        if (session->capability_state == EDGE_CAPABILITY_IDLE || !session->websocket_open || !session->enrolled)
            continue;
        if (send_capability_report(session, network, session->capability_force)) {
            session->capability_state = EDGE_CAPABILITY_IDLE;
            session->capability_force = false;
        } else {
            session->capability_state = EDGE_CAPABILITY_BLOCKED;
        }
    }
}

void edge_ws_capability_transport_writable(edge_session *session) {
    if (session->capability_state == EDGE_CAPABILITY_BLOCKED)
        edge_ws_queue_capability_report(session, false);
}

bool edge_ws_send_device_status(edge_session *session, bool force) {
    if (session == NULL || !session->websocket_open || !session->enrolled ||
        session->platform.runtime_config.endpoint_count == 0U)
        return true;
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output))
        return false;
    output->which_payload = iot_edge_v1_Envelope_device_status_report_tag;
    edge_acquisition_status_for_platform(session->app->acquisition,
                                         session->platform.config->id,
                                         &output->payload.device_status_report);
    if (output->payload.device_status_report.devices_count == 0U)
        return true;
    return send_report(session, output, &session->device_snapshot, force);
}

void edge_ws_vpn_capability_ready(edge_session *session) {
    edge_ws_queue_capability_report(session, false);
}

void edge_ws_reports_init(edge_app *app) {
    ev_timer_init(&app->capability_timer, capability_report_timer, 0.0, 0.0);
    app->capability_timer.data = app;
}

void edge_ws_initial_reports(edge_session *session) {
    edge_ws_clear_report_snapshots(session);
    edge_ws_queue_capability_report(session, true);
    (void)send_io_status(session);
    edge_ws_send_device_status(session, true);
}

void edge_ws_config_applied(edge_session *session) {
    edge_app *app = session->app;
    session->dtu.status_count = 0;
    for (size_t i = 0; i < 8; ++i)
        edge_report_free(&session->dtu.snapshots[i]);
    /* Keep one initial-config retry for older gateways/session promotion. */
    edge_ws_queue_capability_report(session, !session->capability_config_retry_done);
    session->capability_config_retry_done = true;
    for (size_t index = 0U; index < app->config->platform_count; ++index)
        edge_ws_send_device_status(&app->sessions[index], false);
}
