#include "edge_ws_internal.h"

static void terminal_sync_watchers(edge_ws_session *session);

void edge_ws_reset_terminal_flow(edge_ws_session *session) {
    edge_ws_terminal_state *term = &session->terminal;
    if (ev_is_active(&term->child))
        ev_child_stop(session->app->loop, &term->child);
    memset(term->output, 0, sizeof(term->output));
    term->output_size = 0U;
    term->output_sequence = 0U;
    term->output_acked_sequence = 0U;
    term->output_deadline_ms = 0U;
    term->input_ack_sequence = 0U;
    term->output_pending = false;
    term->output_sent = false;
    term->input_ack_pending = false;
    term->on_writable = NULL;
}

static bool send_terminal_opened(edge_ws_session *session,
                                 const uint8_t terminal_id[16]) {
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output))
        return false;
    output->which_payload = iot_edge_v1_Envelope_terminal_opened_tag;
    return edge_protocol_set_bytes(
               &output->payload.terminal_opened.terminal_id,
               sizeof(output->payload.terminal_opened.terminal_id.bytes),
               terminal_id, 16U) &&
           edge_ws_send_envelope(session, output);
}

static void send_terminal_close(edge_ws_session *session, const uint8_t terminal_id[16],
                                int32_t exit_code, const char *reason) {
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output))
        return;
    output->which_payload = iot_edge_v1_Envelope_terminal_close_tag;
    edge_protocol_set_bytes(&output->payload.terminal_close.terminal_id,
                            sizeof(output->payload.terminal_close.terminal_id.bytes),
                            terminal_id, 16U);
    output->payload.terminal_close.exit_code = exit_code;
    safe_copy(output->payload.terminal_close.reason,
              sizeof(output->payload.terminal_close.reason), reason);
    edge_ws_send_envelope(session, output);
}

static bool send_terminal_data_ack(edge_ws_session *session,
                                   const uint8_t terminal_id[16],
                                   uint64_t sequence) {
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output))
        return false;
    output->which_payload = iot_edge_v1_Envelope_terminal_data_ack_tag;
    return edge_protocol_set_bytes(
               &output->payload.terminal_data_ack.terminal_id,
               sizeof(output->payload.terminal_data_ack.terminal_id.bytes),
               terminal_id, 16U) &&
           (output->payload.terminal_data_ack.sequence = sequence) != 0U &&
           edge_ws_send_envelope(session, output);
}

static void stage_terminal_input_ack(edge_ws_session *session, uint64_t sequence) {
    edge_ws_terminal_state *term = &session->terminal;
    if (sequence == 0U)
        return;
    term->input_ack_sequence = sequence;
    term->input_ack_pending = true;
    if (send_terminal_data_ack(session, term->id, sequence))
        term->input_ack_pending = false;
}

static bool send_terminal_output(edge_ws_session *session) {
    edge_ws_terminal_state *term = &session->terminal;
    if (!term->output_pending || term->output_size == 0U ||
        term->output_sequence == 0U)
        return false;
    iot_edge_v1_Envelope *output = &session->app->envelope;
    if (!edge_ws_init_envelope(session, output))
        return false;
    output->which_payload = iot_edge_v1_Envelope_terminal_data_tag;
    return edge_protocol_set_bytes(
               &output->payload.terminal_data.terminal_id,
               sizeof(output->payload.terminal_data.terminal_id.bytes),
               term->id, sizeof(term->id)) &&
           edge_protocol_set_bytes(
               &output->payload.terminal_data.data,
               sizeof(output->payload.terminal_data.data.bytes),
               term->output, term->output_size) &&
           (output->payload.terminal_data.sequence = term->output_sequence) != 0U &&
           edge_ws_send_envelope(session, output);
}

static void terminal_stop_watchers(edge_ws_session *session) {
    ev_io_stop(session->app->loop, &session->terminal.io);
    ev_timer_stop(session->app->loop, &session->terminal.timer);
}

/* Event-driven PTY I/O: subscribe only to readable output when no frame is
 * awaiting ACK, and writable PTY input only while input bytes are buffered.
 * The timer runs solely for the 15 s output-ACK deadline (or transport retry). */
static void terminal_sync_watchers(edge_ws_session *session) {
    edge_ws_terminal_state *term = &session->terminal;
    if (!term->open) {
        terminal_stop_watchers(session);
        return;
    }
    const int fd = edge_terminal_fd(term->id);
    int events = 0;
    if (!term->output_pending)
        events |= EV_READ;
    if (edge_terminal_has_pending_input(term->id))
        events |= EV_WRITE;
    if (fd < 0 || events == 0) {
        ev_io_stop(session->app->loop, &term->io);
    } else if (!ev_is_active(&term->io) ||
               term->io.fd != fd ||
               (term->io.events & (EV_READ | EV_WRITE)) != events) {
        ev_io_stop(session->app->loop, &term->io);
        ev_io_set(&term->io, fd, events);
        ev_io_start(session->app->loop, &term->io);
    }

    /* After exit, a descendant may keep the slave open indefinitely. Force
     * one nonblocking drain on exit and after each ACK, even without EOF. */
    if (fd >= 0 && !ev_is_active(&term->child) && !term->output_pending)
        ev_feed_event(session->app->loop, &term->io, EV_READ);

    if (term->output_pending) {
        const uint64_t now = monotonic_ms();
        const uint64_t remaining_ms =
            term->output_deadline_ms > now ? term->output_deadline_ms - now : 0U;
        ev_tstamp delay = remaining_ms == 0U
                              ? 0.001
                              : (ev_tstamp)remaining_ms / 1000.0;
        /* Keep a short fallback retry when WS credit is exhausted and no other
         * transport event wakes us before the ACK deadline. */
        if (!term->output_sent && delay > 0.05)
            delay = 0.05;
        ev_timer_stop(session->app->loop, &term->timer);
        ev_timer_set(&term->timer, delay, 0.0);
        ev_timer_start(session->app->loop, &term->timer);
    } else if (term->input_ack_pending) {
        ev_timer_stop(session->app->loop, &term->timer);
        ev_timer_set(&term->timer, 0.05, 0.0);
        ev_timer_start(session->app->loop, &term->timer);
    } else {
        ev_timer_stop(session->app->loop, &term->timer);
    }
}

static void terminal_child(struct ev_loop *loop, struct ev_child *watcher, int events) {
    (void)events;
    edge_ws_session *session = watcher->data;
    if (!edge_terminal_child_exited(session->terminal.id, watcher->rpid, watcher->rstatus))
        return;
    ev_child_stop(loop, watcher);
    terminal_sync_watchers(session);
}

static void terminal_transport_writable(edge_ws_session *session) {
    edge_ws_terminal_state *term = &session->terminal;
    if (!term->open)
        return;
    if (term->input_ack_pending &&
        send_terminal_data_ack(session, term->id, term->input_ack_sequence))
        term->input_ack_pending = false;
    if (term->output_pending && !term->output_sent && send_terminal_output(session))
        term->output_sent = true;
    terminal_sync_watchers(session);
}

void edge_ws_fail_terminal(edge_ws_session *session, const char *reason) {
    edge_ws_terminal_state *term = &session->terminal;
    uint8_t terminal_id[16];
    memcpy(terminal_id, term->id, sizeof(terminal_id));
    terminal_stop_watchers(session);
    edge_terminal_close(terminal_id);
    term->open = false;
    send_terminal_close(session, terminal_id, -1, reason);
    edge_ws_reset_terminal_flow(session);
}

void edge_ws_handle_terminal_open(edge_ws_session *session,
                                  const iot_edge_v1_TerminalOpen *request) {
    edge_ws_terminal_state *term = &session->terminal;
    uint8_t terminal_id[16] = {0};
    if (request->terminal_id.size == 16U)
        memcpy(terminal_id, request->terminal_id.bytes, sizeof(terminal_id));
    if (term->open) {
        send_terminal_close(session, terminal_id, -1,
                            "another terminal is active on this platform");
        return;
    }
    char error[129] = {0};
    const pid_t child = edge_terminal_open(request, error, sizeof(error));
    if (child < 0) {
        send_terminal_close(session, terminal_id, -1, error);
        return;
    }
    edge_ws_reset_terminal_flow(session);
    memcpy(term->id, terminal_id, sizeof(term->id));
    term->open = true;
    term->on_writable = terminal_transport_writable;
    ev_child_init(&term->child, terminal_child, child, 0);
    term->child.data = session;
    ev_child_start(session->app->loop, &term->child);
    if (!send_terminal_opened(session, terminal_id)) {
        edge_terminal_close(terminal_id);
        term->open = false;
        edge_ws_reset_terminal_flow(session);
        return;
    }
    terminal_sync_watchers(session);
}

void edge_ws_handle_terminal_data(edge_ws_session *session,
                                  const iot_edge_v1_TerminalData *data) {
    edge_ws_terminal_state *term = &session->terminal;
    if (!term->open || !ev_is_active(&term->child))
        return;
    if (data->terminal_id.size != 16U ||
        memcmp(data->terminal_id.bytes, term->id, sizeof(term->id)) != 0) {
        edge_ws_fail_terminal(session, "terminal input identity mismatch");
        return;
    }
    uint64_t acked_sequence = 0U;
    const edge_terminal_input_result result =
        edge_terminal_write(data, &acked_sequence);
    if (result == EDGE_TERMINAL_INPUT_ACKED)
        stage_terminal_input_ack(session, acked_sequence);
    else if (result == EDGE_TERMINAL_INPUT_ERROR) {
        edge_ws_fail_terminal(session, "terminal input sequence or write failed");
        return;
    }
    terminal_sync_watchers(session);
}

void edge_ws_handle_terminal_data_ack(edge_ws_session *session,
                                      const iot_edge_v1_TerminalDataAck *ack) {
    edge_ws_terminal_state *term = &session->terminal;
    if (!term->open)
        return;
    if (ack->terminal_id.size != 16U || ack->sequence == 0U ||
        memcmp(ack->terminal_id.bytes, term->id, sizeof(term->id)) != 0 ||
        (!term->output_pending && ack->sequence != term->output_acked_sequence) ||
        (term->output_pending && ack->sequence != term->output_sequence)) {
        edge_ws_fail_terminal(session, "terminal output acknowledgement mismatch");
    } else if (term->output_pending) {
        term->output_acked_sequence = ack->sequence;
        term->output_size = 0U;
        term->output_deadline_ms = 0U;
        term->output_pending = false;
        term->output_sent = false;
        terminal_sync_watchers(session);
    }
}

void edge_ws_handle_terminal_resize(edge_ws_session *session,
                                    const iot_edge_v1_TerminalResize *resize) {
    edge_ws_terminal_state *term = &session->terminal;
    if (!term->open || !ev_is_active(&term->child))
        return;
    if (resize->terminal_id.size != 16U ||
        memcmp(resize->terminal_id.bytes, term->id, sizeof(term->id)) != 0)
        edge_ws_fail_terminal(session, "terminal resize identity mismatch");
    else if (!edge_terminal_resize(resize))
        edge_ws_fail_terminal(session, "terminal resize failed");
}

void edge_ws_handle_terminal_close(edge_ws_session *session,
                                   const iot_edge_v1_TerminalClose *close_msg) {
    edge_ws_terminal_state *term = &session->terminal;
    if (!term->open)
        return;
    if (close_msg->terminal_id.size != 16U ||
        memcmp(close_msg->terminal_id.bytes, term->id, sizeof(term->id)) != 0) {
        edge_ws_fail_terminal(session, "terminal close identity mismatch");
    } else {
        terminal_stop_watchers(session);
        edge_terminal_close(term->id);
        term->open = false;
        edge_ws_reset_terminal_flow(session);
    }
}

void edge_ws_terminal_io(struct ev_loop *loop, struct ev_io *watcher,
                         int events) {
    (void)loop;
    edge_ws_session *session = session_from_terminal_io(watcher);
    edge_ws_terminal_state *term = &session->terminal;
    if (!term->open)
        return;
    if ((events & EV_WRITE) != 0) {
        uint64_t input_acked_sequence = 0U;
        const edge_terminal_input_result input_result =
            edge_terminal_flush(term->id, &input_acked_sequence);
        if (input_result == EDGE_TERMINAL_INPUT_ERROR) {
            edge_ws_fail_terminal(session, "terminal input write failed");
            return;
        }
        if (input_result == EDGE_TERMINAL_INPUT_ACKED)
            stage_terminal_input_ack(session, input_acked_sequence);
    }
    if ((events & EV_READ) != 0 && !term->output_pending) {
        bool closed = false;
        int32_t exit_code = 0;
        const ssize_t size =
            edge_terminal_read(term->id, term->output, sizeof(term->output),
                               &closed, &exit_code);
        if (size > 0) {
            if (term->output_sequence == UINT64_MAX) {
                edge_ws_fail_terminal(session, "terminal output sequence exhausted");
                return;
            }
            term->output_size = (size_t)size;
            ++term->output_sequence;
            term->output_pending = true;
            term->output_sent = send_terminal_output(session);
            term->output_deadline_ms =
                monotonic_ms() + EDGE_TERMINAL_ACK_TIMEOUT_MS;
        }
        if (closed) {
            terminal_stop_watchers(session);
            term->open = false;
            send_terminal_close(session, term->id, exit_code, "terminal closed");
            edge_ws_reset_terminal_flow(session);
            return;
        }
    }
    terminal_sync_watchers(session);
}

void edge_ws_terminal_timer(struct ev_loop *loop, struct ev_timer *timer,
                            int events) {
    (void)loop;
    (void)events;
    edge_ws_session *session = session_from_terminal(timer);
    edge_ws_terminal_state *term = &session->terminal;
    if (!term->open)
        return;
    if (term->input_ack_pending &&
        send_terminal_data_ack(session, term->id, term->input_ack_sequence))
        term->input_ack_pending = false;

    if (term->output_pending) {
        const uint64_t now = monotonic_ms();
        if (now >= term->output_deadline_ms) {
            edge_ws_fail_terminal(session, "terminal output acknowledgement timed out");
            return;
        }
        if (!term->output_sent && send_terminal_output(session))
            term->output_sent = true;
    }
    terminal_sync_watchers(session);
}
