#include "edge_app_services.h"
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

static bool capability_pending(edge_app *app) {
    for (size_t i = 0; i < edge_app_settings(app)->platform_count; ++i)
        if (edge_app_sessions(app)[i].reporting.state != EDGE_CAPABILITY_IDLE)
            return true;
    return false;
}

static void clear_dtu_snapshots(edge_ws_dtu_state *dtu) {
    for (size_t i = 0; i < dtu->status_count; ++i)
        edge_report_free(&dtu->snapshots[i]);
}

void edge_ws_clear_report_snapshots(edge_session *session) {
    edge_report_free(&session->reporting.capability_snapshot);
    edge_report_free(&session->reporting.device_snapshot);
    clear_dtu_snapshots(&session->dtu);
    session->reporting.config_retry_done = false;
    session->reporting.state = EDGE_CAPABILITY_IDLE;
    session->reporting.force = false;
    if (!capability_pending(session->app))
        edge_ws_reports_stop(session->app);
}

void edge_ws_send_dtu_status(edge_session *session) {
    if (!session->websocket_open || !session->identity.enrolled) return;
    for (size_t i = 0; i < session->dtu.status_count; ++i) {
        if (!session->dtu.status_dirty[i]) continue;
        if (edge_ws_transport_queued_bytes(&session->transport) >= EDGE_WS_SEND_HIGH_WATER) break;
        iot_edge_v1_Envelope *envelope = edge_ws_begin_message(session,
            iot_edge_v1_Envelope_dtu_status_tag);
        if (!envelope) return;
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
    if (index >= EDGE_DTU_MAX_CHANNELS) return;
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
    if (!session->identity.node_io || !session->websocket_open || !session->identity.enrolled) return false;
    const edge_external_io_snapshot *io = edge_acquisition_io_capability(edge_app_acquisition(session->app));
    if (!io || !io->supported) return false;
    iot_edge_v1_Envelope *output = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_external_io_status_tag);
    if (!output) return false;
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
    for (size_t i = 0; i < edge_app_settings(app)->platform_count; ++i) {
        edge_session *session = &edge_app_sessions(app)[i];
        edge_ws_queue_capability_report(session, false);
        (void)send_io_status(session);
    }
}

static bool collect_capabilities(void *context, void *reply) {
    const edge_app_config *config = edge_app_settings(context);
    iot_edge_v1_CapabilityReport *report = reply;
    if (!edge_capability_collect_network(report, config->wan_interface))
        return false;
    report->ttyd_available = edge_capability_has_terminal();
    if (config->serial_port[0] != '\0')
        report->serial_ports[0].available = access(config->serial_port, R_OK | W_OK) == 0;
    return true;
}

static bool send_capability_report(edge_session *session,
    const iot_edge_v1_CapabilityReport *network, bool force) {
    iot_edge_v1_Envelope *envelope = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_capability_report_tag);
    if (!envelope)
        return false;
    iot_edge_v1_CapabilityReport *report = &envelope->payload.capability_report;
    edge_copy_text(report->network_stack, sizeof(report->network_stack), "netifd");
    report->ttyd_available = network->ttyd_available;
    report->supports_dtu = true;
    report->supports_derived_points = true;
    const edge_external_io_snapshot *io = edge_acquisition_io_capability(edge_app_acquisition(session->app));
    if (session->identity.external_io && io && io->supported) {
        report->supports_external_io = true;
        report->external_io_channels_count = (pb_size_t)io->count;
        for (size_t i = 0; i < io->count; ++i)
            fill_channel(&report->external_io_channels[i], &io->channels[i]);
    }
    const edge_app_config *config = edge_ws_node_config(session);
    report->supports_serial_debug = config->serial_port[0] != '\0';
    edge_protocol_capabilities(report, session->identity.external_io);
    report->interfaces_count = network->interfaces_count;
    memcpy(report->interfaces, network->interfaces,
           network->interfaces_count * sizeof(network->interfaces[0]));
    report->networks_count = network->networks_count;
    memcpy(report->networks, network->networks,
           network->networks_count * sizeof(network->networks[0]));
    report->has_managed_network = network->has_managed_network;
    if (report->has_managed_network)
        report->managed_network = network->managed_network;
    report->has_vpn = session->reporting.vpn_capability_ready;
    if (report->has_vpn)
        report->vpn = session->reporting.vpn_capability;
    if (config->serial_port[0] != '\0') {
        report->serial_ports_count = 1U;
        iot_edge_v1_SerialCapability *serial = &report->serial_ports[0];
        edge_copy_text(serial->path, sizeof(serial->path), config->serial_port);
        edge_copy_text(serial->display_name, sizeof(serial->display_name),
                  config->serial_port);
        serial->available = network->serial_ports[0].available;
        serial->rs485 = config->serial_rs485;
    }
    return send_report(session, envelope, &session->reporting.capability_snapshot, force);
}

static void arm_capability_report(edge_app *app, bool reset) {
    edge_capability_queue *queue = edge_app_capabilities(app);
    ev_timer *timer = &queue->timer;
    /* Session capabilities are sampled at delivery, but an inventory change
     * invalidates the fork snapshot. Never start overlapping collections. */
    if (edge_task_active(&queue->collection)) {
        queue->inventory_changed |= reset;
        return;
    }
    /* A queued callback or a collection retry already covers the latest state. */
    if (ev_is_pending(timer) || queue->retry_sec)
        return;
    const uint64_t now = edge_monotonic_ms();
    uint64_t delay = 250U;
    if (ev_is_active(timer)) {
        if (!reset || queue->inventory_retried || now >= queue->deadline_ms)
            return;
        const uint64_t remaining = queue->deadline_ms - now;
        if (remaining < delay)
            delay = remaining;
    } else {
        queue->deadline_ms = now + 2000U;
    }
    edge_timer_once(edge_app_loop(app), timer, (ev_tstamp)delay / 1000.0);
}

void edge_ws_queue_capability_report(edge_session *session, bool force) {
    if (!session->websocket_open || !session->identity.enrolled)
        return;
    session->reporting.state = EDGE_CAPABILITY_PENDING;
    session->reporting.force |= force;
    arm_capability_report(session->app, false);
}

void edge_ws_network_inventory_changed(void *context) {
    edge_app *app = context;
    bool pending = false;
    for (size_t index = 0; index < edge_app_settings(app)->platform_count; ++index) {
        edge_session *session = &edge_app_sessions(app)[index];
        if (session->websocket_open && session->identity.enrolled) {
            session->reporting.state = EDGE_CAPABILITY_PENDING;
            pending = true;
        }
    }
    if (pending)
        arm_capability_report(app, true);
}

static void retry_capability_report(edge_app *app) {
    edge_capability_queue *queue = edge_app_capabilities(app);
    const unsigned previous = queue->retry_sec;
    queue->retry_sec = !previous ? 1U : previous >= 15U ? 30U : previous * 2U;
    edge_timer_once(edge_app_loop(app), &queue->timer, queue->retry_sec);
}

static void capabilities_collected(void *context, bool success, const void *reply) {
    edge_app *app = context;
    edge_capability_queue *queue = edge_app_capabilities(app);
    /* A mutation can begin during the read. Confirmation or rollback schedules
     * a fresh snapshot instead of publishing an intermediate configuration. */
    if (edge_mutation_network_active(edge_app_network_job(app) != NULL)) {
        queue->retry_sec = 0U;
        queue->inventory_retried = false;
        return;
    }
    if (!success) {
        retry_capability_report(app);
        return;
    }
    queue->retry_sec = 0U;
    /* Discard at most one superseded read. Under continuous link churn,
     * deliver the second successful snapshot and keep the newest event
     * scheduled. Only a successful enqueue consumes a forced request. */
    if (queue->inventory_changed && !queue->inventory_retried) {
        queue->inventory_retried = true;
        arm_capability_report(app, false);
        return;
    }
    queue->inventory_retried = false;
    const iot_edge_v1_CapabilityReport *network = reply;
    for (size_t index = 0; index < edge_app_settings(app)->platform_count; ++index) {
        edge_session *session = &edge_app_sessions(app)[index];
        if (session->reporting.state == EDGE_CAPABILITY_IDLE || !session->websocket_open || !session->identity.enrolled)
            continue;
        if (send_capability_report(session, network, session->reporting.force)) {
            session->reporting.state = EDGE_CAPABILITY_IDLE;
            session->reporting.force = false;
            if (queue->inventory_changed)
                edge_ws_queue_capability_report(session, false);
        } else {
            session->reporting.state = EDGE_CAPABILITY_BLOCKED;
        }
    }
}

static void capability_report_timer(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)events;
    edge_app *app = timer->data;
    edge_capability_queue *queue = edge_app_capabilities(app);
    if (!capability_pending(app) || edge_mutation_network_active(edge_app_network_job(app) != NULL)) {
        queue->retry_sec = 0U;
        queue->inventory_retried = false;
        return;
    }
    queue->inventory_changed = false;
    if (!edge_task_start(loop, &queue->collection, "edge-capability", 5.,
                         collect_capabilities, capabilities_collected, app,
                         sizeof(iot_edge_v1_CapabilityReport)))
        retry_capability_report(app);
}

void edge_ws_capability_transport_writable(edge_session *session) {
    if (session->reporting.state == EDGE_CAPABILITY_BLOCKED)
        edge_ws_queue_capability_report(session, false);
}

bool edge_ws_send_device_status(edge_session *session, bool force) {
    if (session == NULL || !session->websocket_open || !session->identity.enrolled ||
        session->platform.runtime_config.endpoint_count == 0U)
        return true;
    iot_edge_v1_Envelope *output = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_device_status_report_tag);
    if (!output)
        return false;
    edge_acquisition_status_for_platform(edge_app_acquisition(session->app),
                                         session->platform.config->id,
                                         &output->payload.device_status_report);
    if (output->payload.device_status_report.devices_count == 0U)
        return true;
    return send_report(session, output, &session->reporting.device_snapshot, force);
}

void edge_ws_vpn_capability_ready(edge_session *session) {
    edge_ws_queue_capability_report(session, false);
}

void edge_ws_reports_init(edge_app *app) {
    ev_timer *timer = &edge_app_capabilities(app)->timer;
    ev_timer_init(timer, capability_report_timer, 0.0, 0.0);
    timer->data = app;
}

void edge_ws_reports_stop(edge_app *app) {
    edge_capability_queue *queue = edge_app_capabilities(app);
    struct ev_loop *loop = edge_app_loop(app);
    ev_timer_stop(loop, &queue->timer);
    edge_task_cancel(loop, &queue->collection);
    queue->retry_sec = 0U;
    queue->inventory_retried = false;
}

void edge_ws_initial_reports(edge_session *session) {
    edge_ws_clear_report_snapshots(session);
    edge_ws_queue_capability_report(session, true);
    (void)send_io_status(session);
    edge_ws_send_device_status(session, true);
}

void edge_ws_config_applied(edge_session *session) {
    edge_app *app = session->app;
    clear_dtu_snapshots(&session->dtu);
    session->dtu.status_count = 0;
    /* Keep one initial-config retry for older gateways/session promotion. */
    edge_ws_queue_capability_report(session, !session->reporting.config_retry_done);
    session->reporting.config_retry_done = true;
    for (size_t index = 0U; index < edge_app_settings(app)->platform_count; ++index)
        edge_ws_send_device_status(&edge_app_sessions(app)[index], false);
}
