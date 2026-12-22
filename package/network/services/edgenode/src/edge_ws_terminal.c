#include "edge_ws_internal.h"
#include "edge_ws_system.h"
#include "edge_terminal.h"
#include "edge_util.h"
#include <string.h>

#define EDGE_TERMINAL_OPEN_TIMEOUT_SEC 5.0
#define EDGE_TERMINAL_EXIT_TIMEOUT_MS 1000U
#define EDGE_TERMINAL_WRITE_TIMEOUT_MS 15000U
#define EDGE_TERMINAL_ACK_TIMEOUT_MS 15000U

/* Closed PTYs outlive their sessions across reload. The deadline watcher
 * borrows no session memory and the default loop reaps SIGCHLD. */
static void terminal_grace(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)events;
    const uint64_t deadline = edge_terminal_reap();
    if (deadline) {
        const uint64_t now = edge_monotonic_ms();
        edge_timer_once(loop, timer, deadline > now ? (deadline - now) / 1000.0 : 0);
    }
}

static void reap_closed(struct ev_loop *loop) {
    static ev_timer grace;
    if (!ev_is_active(&grace)) {
        ev_timer_init(&grace, terminal_grace, 0., 0.);
        terminal_grace(loop, &grace, 0);
    }
}

void edge_ws_reset_terminal_flow(edge_session *session) {
    edge_ws_terminal_state *term = &session->terminal;
    ev_io_stop(edge_ws_loop(session), &term->io);
    ev_timer_stop(edge_ws_loop(session), &term->timer);
    if (ev_is_active(&term->child))
        ev_child_stop(edge_ws_loop(session), &term->child);
    if (term->opening || term->open)
        edge_terminal_close(term->id);
    reap_closed(edge_ws_loop(session));
    term->input_deadline_ms = 0;
    term->write_deadline_ms = 0;
    term->exit_deadline_ms = 0;
    term->opening = false;
    term->open = false;
    memset(term->output, 0, sizeof(term->output));
    term->output_size = 0U;
    term->output_sequence = 0U;
    term->output_deadline_ms = 0U;
    term->input_ack_sequence = 0U;
    term->output_sent = false;
    term->on_writable = NULL;
}

static bool send_terminal_opened(edge_session *session,
                                 const uint8_t terminal_id[16]) {
    iot_edge_v1_Envelope *output = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_terminal_opened_tag);
    if (!output)
        return false;
    return edge_protocol_set_id(&output->payload.terminal_opened.terminal_id, terminal_id) &&
           edge_ws_send_envelope(session, output);
}

static void send_terminal_close(edge_session *session, const uint8_t terminal_id[16],
                                int32_t exit_code, const char *reason) {
    iot_edge_v1_Envelope *output = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_terminal_close_tag);
    if (!output)
        return;
    edge_protocol_set_id(&output->payload.terminal_close.terminal_id, terminal_id);
    output->payload.terminal_close.exit_code = exit_code;
    edge_copy_text(output->payload.terminal_close.reason,
              sizeof(output->payload.terminal_close.reason), reason);
    edge_ws_send_envelope(session, output);
}

static void stage_terminal_input_ack(edge_session *session, uint64_t sequence) {
    if (!sequence)
        return;
    edge_ws_terminal_state *term = &session->terminal;
    if (!term->input_ack_sequence)
        term->input_deadline_ms = edge_monotonic_ms() + EDGE_TERMINAL_ACK_TIMEOUT_MS;
    term->input_ack_sequence = sequence;
    iot_edge_v1_Envelope *output = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_terminal_data_ack_tag);
    if (!output)
        return;
    iot_edge_v1_TerminalDataAck *ack = &output->payload.terminal_data_ack;
    ack->sequence = sequence;
    if (edge_protocol_set_id(&ack->terminal_id, term->id) &&
        edge_ws_send_envelope(session, output))
        term->input_ack_sequence = 0U;
}

static bool send_terminal_output(edge_session *session) {
    edge_ws_terminal_state *term = &session->terminal;
    iot_edge_v1_Envelope *output = edge_ws_begin_message(session,
        iot_edge_v1_Envelope_terminal_data_tag);
    if (!output)
        return false;
    output->payload.terminal_data.sequence = term->output_sequence;
    return edge_protocol_set_id(&output->payload.terminal_data.terminal_id, term->id) &&
           edge_protocol_set_bytes(
               &output->payload.terminal_data.data,
               sizeof(output->payload.terminal_data.data.bytes),
               term->output, term->output_size) &&
           edge_ws_send_envelope(session, output);
}

/* Event-driven PTY I/O: subscribe only to readable output when no frame is
 * awaiting ACK, and writable PTY input only while input bytes are buffered.
 * Transport credit wakes pending sends. Hangup waits for SIGCHLD, not
 * repeated readability on the hung-up master. */
static void terminal_sync_watchers(edge_session *session) {
    edge_ws_terminal_state *term = &session->terminal;
    const int fd = edge_terminal_fd(term->id);
    int events = term->output_size ? 0 : EV_READ;
    if (edge_terminal_has_pending_input(term->id)) {
        events |= EV_WRITE;
        /* Partial writes and transport wakeups must not extend this frame's
         * deadline. The ACK has its own budget once all bytes are written. */
        if (!term->write_deadline_ms)
            term->write_deadline_ms = edge_monotonic_ms() + EDGE_TERMINAL_WRITE_TIMEOUT_MS;
    } else {
        term->write_deadline_ms = 0;
    }
    if (fd < 0 || events == 0 || term->exit_deadline_ms) {
        ev_io_stop(edge_ws_loop(session), &term->io);
    } else if (!ev_is_active(&term->io) ||
               term->io.fd != fd ||
               (term->io.events & (EV_READ | EV_WRITE)) != events) {
        ev_io_stop(edge_ws_loop(session), &term->io);
        ev_io_set(&term->io, fd, events);
        ev_io_start(edge_ws_loop(session), &term->io);
    }

    /* After exit, a descendant may keep the slave open indefinitely. Force
     * one nonblocking drain on exit and after each ACK, even without EOF. */
    if (fd >= 0 && !ev_is_active(&term->child) && !term->output_size)
        ev_feed_event(edge_ws_loop(session), &term->io, EV_READ);

    ev_timer_stop(edge_ws_loop(session), &term->timer);
    uint64_t deadline = term->output_size ? term->output_deadline_ms : term->exit_deadline_ms;
    if (term->input_ack_sequence && (!deadline || term->input_deadline_ms < deadline))
        deadline = term->input_deadline_ms;
    if (term->write_deadline_ms && (!deadline || term->write_deadline_ms < deadline))
        deadline = term->write_deadline_ms;
    if (deadline) {
        const uint64_t now = edge_monotonic_ms();
        edge_timer_once(edge_ws_loop(session), &term->timer,
                        deadline > now ? (deadline - now) / 1000.0 : 0);
    }
}

static void terminal_child(struct ev_loop *loop, struct ev_child *watcher, int events) {
    (void)events;
    edge_session *session = watcher->data;
    if (!edge_terminal_child_exited(session->terminal.id, watcher->rpid, watcher->rstatus))
        return;
    ev_child_stop(loop, watcher);
    session->terminal.exit_deadline_ms = 0;
    /* During startup the channel still carries the result, including a
     * possible exec error. Never switch the watcher to the PTY early. */
    if (!session->terminal.opening)
        terminal_sync_watchers(session);
}

static void terminal_transport_writable(edge_session *session) {
    edge_ws_terminal_state *term = &session->terminal;
    stage_terminal_input_ack(session, term->input_ack_sequence);
    if (term->output_size && !term->output_sent)
        term->output_sent = send_terminal_output(session);
    terminal_sync_watchers(session);
}

static void edge_ws_fail_terminal(edge_session *session, const char *reason) {
    edge_ws_reset_terminal_flow(session);
    send_terminal_close(session, session->terminal.id, -1, reason);
}

/* EV_WRITE and the deadline can be ready in the same loop iteration. */
static bool terminal_write_timed_out(edge_session *session) {
    const uint64_t deadline = session->terminal.write_deadline_ms;
    if (!deadline || edge_monotonic_ms() < deadline)
        return false;
    edge_ws_fail_terminal(session, "terminal input write timed out");
    return true;
}

void edge_ws_handle_terminal_open(edge_session *session,
                                  const iot_edge_v1_TerminalOpen *request) {
    edge_ws_terminal_state *term = &session->terminal;
    uint8_t terminal_id[16] = {0};
    if (request->terminal_id.size == 16U)
        memcpy(terminal_id, request->terminal_id.bytes, sizeof(terminal_id));
    if (term->opening || term->open) {
        send_terminal_close(session, terminal_id, -1,
                            "another terminal is active on this platform");
        return;
    }
    char error[129] = {0};
    int startup_fd;
    const pid_t child = edge_terminal_open(request, &startup_fd, error, sizeof(error));
    if (child < 0) {
        reap_closed(edge_ws_loop(session));
        send_terminal_close(session, terminal_id, -1, error);
        return;
    }
    memcpy(term->id, terminal_id, sizeof(term->id));
    term->opening = true;
    ev_child_init(&term->child, terminal_child, child, 0);
    term->child.data = session;
    ev_child_start(edge_ws_loop(session), &term->child);
    ev_io_set(&term->io, startup_fd, EV_READ);
    ev_io_start(edge_ws_loop(session), &term->io);
    edge_timer_once(edge_ws_loop(session), &term->timer, EDGE_TERMINAL_OPEN_TIMEOUT_SEC);
}

static void terminal_finish_open(edge_session *session) {
    edge_ws_terminal_state *term = &session->terminal;
    char error[129];
    ev_io_stop(edge_ws_loop(session), &term->io);
    const edge_terminal_open_result result =
        edge_terminal_finish_open(term->id, error, sizeof(error));
    if (result == EDGE_TERMINAL_OPEN_PENDING) {
        ev_io_start(edge_ws_loop(session), &term->io);
        return;
    }
    if (result == EDGE_TERMINAL_OPEN_FAILED) {
        edge_ws_fail_terminal(session, error);
        return;
    }
    term->opening = false;
    term->open = true;
    term->on_writable = terminal_transport_writable;
    if (!send_terminal_opened(session, term->id)) {
        edge_ws_reset_terminal_flow(session);
        return;
    }
    terminal_sync_watchers(session);
}

void edge_ws_handle_terminal_data(edge_session *session,
                                  const iot_edge_v1_TerminalData *data) {
    edge_ws_terminal_state *term = &session->terminal;
    if (!term->open || term->exit_deadline_ms || !ev_is_active(&term->child))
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

void edge_ws_handle_terminal_data_ack(edge_session *session,
                                      const iot_edge_v1_TerminalDataAck *ack) {
    edge_ws_terminal_state *term = &session->terminal;
    if (!term->open)
        return;
    if (ack->terminal_id.size != 16U || ack->sequence == 0U ||
        memcmp(ack->terminal_id.bytes, term->id, sizeof(term->id)) != 0 ||
        ack->sequence != term->output_sequence) {
        edge_ws_fail_terminal(session, "terminal output acknowledgement mismatch");
    } else if (term->output_size) {
        /* A duplicate ACK for the last sequence is harmless after draining. */
        term->output_size = 0U;
        term->output_deadline_ms = 0U;
        term->output_sent = false;
        terminal_sync_watchers(session);
    }
}

void edge_ws_handle_terminal_resize(edge_session *session,
                                    const iot_edge_v1_TerminalResize *resize) {
    edge_ws_terminal_state *term = &session->terminal;
    if (!term->open || term->exit_deadline_ms || !ev_is_active(&term->child))
        return;
    if (resize->terminal_id.size != 16U ||
        memcmp(resize->terminal_id.bytes, term->id, sizeof(term->id)) != 0)
        edge_ws_fail_terminal(session, "terminal resize identity mismatch");
    else if (!edge_terminal_resize(resize))
        edge_ws_fail_terminal(session, "terminal resize failed");
}

void edge_ws_handle_terminal_close(edge_session *session,
                                   const iot_edge_v1_TerminalClose *close_msg) {
    edge_ws_terminal_state *term = &session->terminal;
    if (!term->opening && !term->open)
        return;
    if (close_msg->terminal_id.size != 16U ||
        memcmp(close_msg->terminal_id.bytes, term->id, sizeof(term->id)) != 0) {
        edge_ws_fail_terminal(session, "terminal close identity mismatch");
    } else {
        edge_ws_reset_terminal_flow(session);
    }
}

static void edge_ws_terminal_io(struct ev_loop *loop, struct ev_io *watcher,
                         int events) {
    (void)loop;
    edge_session *session = watcher->data;
    edge_ws_terminal_state *term = &session->terminal;
    if (term->opening) {
        terminal_finish_open(session);
        return;
    }
    if (!term->open)
        return;
    if ((events & EV_WRITE) != 0) {
        if (terminal_write_timed_out(session))
            return;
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
    if ((events & EV_READ) != 0 && !term->output_size) {
        bool closed = false;
        int32_t exit_code = 0;
        const ssize_t size =
            edge_terminal_read(term->id, term->output, sizeof(term->output),
                               &closed, &exit_code);
        if (size == EDGE_TERMINAL_WAIT_EXIT) {
            term->exit_deadline_ms = edge_monotonic_ms() + EDGE_TERMINAL_EXIT_TIMEOUT_MS;
        } else if (size > 0) {
            if (term->output_sequence == UINT64_MAX) {
                edge_ws_fail_terminal(session, "terminal output sequence exhausted");
                return;
            }
            term->output_size = (size_t)size;
            ++term->output_sequence;
            term->output_sent = send_terminal_output(session);
            term->output_deadline_ms =
                edge_monotonic_ms() + EDGE_TERMINAL_ACK_TIMEOUT_MS;
        }
        if (closed) {
            term->open = false; /* edge_terminal_read already closed the PTY. */
            edge_ws_reset_terminal_flow(session);
            send_terminal_close(session, term->id, exit_code, "terminal closed");
            return;
        }
    }
    terminal_sync_watchers(session);
}

static void edge_ws_terminal_timer(struct ev_loop *loop, struct ev_timer *timer,
                            int events) {
    (void)loop;
    (void)events;
    edge_session *session = timer->data;
    edge_ws_terminal_state *term = &session->terminal;
    if (term->opening) {
        edge_ws_fail_terminal(session, "terminal startup timed out");
        return;
    }
    if (!term->open || terminal_write_timed_out(session))
        return;
    if (term->exit_deadline_ms && edge_monotonic_ms() >= term->exit_deadline_ms) {
        edge_ws_fail_terminal(session, "terminal exit timed out");
        return;
    }
    if (term->input_ack_sequence && edge_monotonic_ms() >= term->input_deadline_ms) {
        edge_ws_fail_terminal(session, "terminal input acknowledgement timed out");
        return;
    }
    if (term->output_size && edge_monotonic_ms() >= term->output_deadline_ms) {
        stage_terminal_input_ack(session, term->input_ack_sequence);
        edge_ws_fail_terminal(session, "terminal output acknowledgement timed out");
        return;
    }
    terminal_transport_writable(session);
}

void edge_ws_terminal_init(edge_session *session) {
    ev_io_init(&session->terminal.io, edge_ws_terminal_io, 0, EV_READ);
    session->terminal.io.data = session;
    ev_timer_init(&session->terminal.timer, edge_ws_terminal_timer, 0.0, 0.0);
    session->terminal.timer.data = session;
}
