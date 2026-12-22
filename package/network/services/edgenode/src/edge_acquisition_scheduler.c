#define _GNU_SOURCE

#include "edge_acquisition_events.h"
#include "edge_acquisition_driver.h"
#include "edge_acquisition_ipc.h"
#include "edge_protocol.h"
#include "edge_util.h"
#include "log.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>

#define EDGE_WRITES_PER_TICK 4U

static const edge_driver_ops *command_driver(const edge_acquisition_device *device,
                                              const iot_edge_v1_CommandRequest *request) {
    if (request && request->external_io)
        return &edge_local_driver;
    return device ? device->driver : NULL;
}

/* Admission validates immutable configuration once. The worker owns dedup,
 * port arbitration and the final time checks, including after queueing. */
void edge_acq_execute_command(edge_acquisition *acquisition, const edge_acq_command *input) {
    const iot_edge_v1_CommandRequest *request = input->request;
    const uint8_t *platform = input->platform_id;
    const uint8_t *id = input->write ? input->write->command_id : request->command_id.bytes;
    edge_acquisition_device *device = input->device_id
        ? edge_acq_find_device(acquisition, platform, input->device_id) : NULL;
    const bool local = request && request->external_io;
    const edge_driver_ops *driver = command_driver(device, request);
    char error[256] = {0};
    if (!driver || (!local && (input->write != NULL) != (device->exchange != NULL))) {
        edge_set_error(error, sizeof(error), "device command rejected");
    } else if (!local && edge_device_runtime_command_id_seen(&device->runtime, id)) {
        return;
    } else if (!local) {
        const uint64_t now = edge_monotonic_ms();
        if (!now || now >= input->start_before_monotonic_ms || now >= input->mapping_valid_until_monotonic_ms ||
            !command_clock_generation_is_current(acquisition, platform, input->command_clock_generation))
            edge_set_error(error, sizeof(error),
                           "command start deadline or database-time mapping expired or was invalidated");
        else if (edge_acq_serial_paused(device))
            edge_set_error(error, sizeof(error), "serial port is paused for manual debugging");
    }
    if (!error[0] && driver->submit(acquisition, device, input, error, sizeof(error)))
        return;

    iot_edge_v1_CommandResult result = iot_edge_v1_CommandResult_init_zero;
    edge_protocol_set_id(&result.command_id, id);
    if (input->device_id)
        edge_protocol_set_id(&result.device_id, input->device_id);
    if (request)
        edge_copy_text(result.node_io_channel, sizeof(result.node_io_channel), request->node_io_channel);
    const bool started = device && device->runtime.southbound_write_started &&
        device->southbound_command_id_valid && !memcmp(device->southbound_command_id, id, 16U);
    result.state = started ? iot_edge_v1_CommandState_COMMAND_STATE_FAILED
                           : iot_edge_v1_CommandState_COMMAND_STATE_REJECTED;
    result.write_ack_missing = started && !device->runtime.write_ack_received;
    result.completed_at_ms = edge_realtime_ms();
    edge_copy_text(result.message, sizeof(result.message), error[0] ? error : "device command rejected");
    edge_log_local_fault(platform, input->device_id, device ? (unsigned)device->config->protocol : 0U,
                         EDGE_LOCAL_FAULT_COMMAND, started ? 2U : 0U);
    (void)acquisition->callbacks.command(acquisition->callback_context, platform, &result);
}

bool edge_acquisition_command_for_platform_until(
    edge_acquisition *acquisition, const uint8_t platform_id[16],
    const iot_edge_v1_CommandRequest *request,
    uint64_t start_before_monotonic_ms, uint64_t mapping_valid_until_monotonic_ms,
    char *error, size_t error_size) {
    const uint64_t now = edge_monotonic_ms();
    if (request == NULL || !request->has_start_before_ms ||
        start_before_monotonic_ms == 0U || mapping_valid_until_monotonic_ms == 0U ||
        now == 0U || now >= start_before_monotonic_ms ||
        now >= mapping_valid_until_monotonic_ms) {
        edge_set_error(error, error_size,
                  "command start deadline or database-time mapping is missing, invalid, or expired");
        return false;
    }
    if (acquisition == NULL || acquisition->worker_pid <= 0 ||
        acquisition->worker_fd < 0 || acquisition->swap_state != EDGE_ACQ_RUNNING || platform_id == NULL) {
        edge_set_error(error, error_size, "acquisition worker is unavailable");
        return false;
    }
    const uint32_t command_clock_generation =
        command_clock_current_generation(acquisition, platform_id);
    if (command_clock_generation == 0U) {
        edge_set_error(error, error_size, "platform database-time mapping is unavailable");
        return false;
    }
    edge_acq_command input = {
        .platform_id = platform_id,
        .request = request,
        .start_before_monotonic_ms = start_before_monotonic_ms,
        .mapping_valid_until_monotonic_ms = mapping_valid_until_monotonic_ms,
        .command_clock_generation = command_clock_generation,
    };
    edge_acquisition_device *device = request->device_id.size == 16U
        ? edge_acq_find_device(acquisition, platform_id, request->device_id.bytes) : NULL;
    const edge_driver_ops *driver = command_driver(device, request);
    if (!driver) {
        edge_set_error(error, error_size, "edge device is not active in this platform config");
        return false;
    }
    edge_write_command write;
    if (!driver->prepare(acquisition, device, &input, &write, error, error_size))
        return false;
    if (!request->external_io && device->exchange) {
        input.write = &write;
        input.device_id = request->device_id.bytes;
    }
    return edge_acq_ipc_command(acquisition, &input, error, error_size);
}

/* Keep descriptor indexes stable across a dispatch. Only the owner of a
 * shared passive link registers interest. A codec can yield to this same
 * dispatcher without relinquishing the active request or its receive buffer. */
enum { IPC, LINK, CHILD, TIMER, STREAM, LOCAL_IO, SERIAL, PASSIVE = SERIAL + EDGE_MAX_PLATFORMS };

typedef struct {
    int connecting;
    uint64_t reconnect_ms, retry_ms;
} device_event;

struct edge_acq_events {
    device_event *devices;
    struct pollfd *fds;
    size_t cursor, status_index;
    uint64_t status_ms, write_budget_ms;
    unsigned writes, consecutive_writes;
    bool stop, controls, links, children, status_dirty, blocked_status, blocked_drain;
};

static uint64_t earlier(uint64_t a, uint64_t b) {
    return a < b ? a : b;
}

static bool finish_drain(edge_acquisition *acquisition) {
    if (acquisition->swap_state != EDGE_ACQ_DRAINING || !acquisition->platform_count ||
        acquisition->local_job->bus.pid || acquisition->local_job->watch.pid || acquisition->local_job->head)
        return true;
    for (size_t i = 0; i < acquisition->platform_count; ++i)
        if (acquisition->node_io[i].pending)
            return true;
    for (size_t i = 0; i < acquisition->device_count; ++i) {
        const edge_acquisition_device *device = &acquisition->devices[i];
        if (device->driver->pending(device, false) ||
            (device->extio && device->driver != &edge_local_driver && edge_local_driver.pending(device, false)))
            return true;
    }
    if (!edge_acq_ipc_quiesced(acquisition)) {
        if (errno != EAGAIN && errno != EWOULDBLOCK)
            acquisition->events->stop = true;
        return false;
    }
    acquisition->swap_state = EDGE_ACQ_QUIESCED;
    return true;
}

static void status_changed(struct edge_acq_events *events) {
    events->status_dirty = true;
}

static void publish_status(edge_acquisition *acquisition, uint64_t now) {
    struct edge_acq_events *events = acquisition->events;
    /* Finish a backpressured pass before revisiting earlier platforms. */
    if (!events->status_index)
        events->status_dirty = false;
    while (events->status_index < acquisition->platform_count) {
        const size_t index = events->status_index;
        const uint8_t *platform = acquisition->platform_ids[index];
        iot_edge_v1_DeviceStatusReport *status = edge_acq_ipc_status_buffer(acquisition);
        edge_acq_acquisition_status_local(acquisition, platform, status);
        if (!edge_acq_ipc_send_status(acquisition, platform)) {
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                events->stop = true;
            if (!index)
                events->status_dirty = true;
            events->blocked_status = true;
            return;
        }
        ++events->status_index;
    }
    events->status_index = 0;
    events->status_ms = now + EDGE_ACQUISITION_PROGRESS_MS;
}

static uint64_t dtu_deadline(const edge_acquisition *acquisition) {
    uint64_t next = UINT64_MAX;
    for (size_t i = 0; i < acquisition->dtu_count; ++i)
        if (!acquisition->dtu[i].pid)
            next = earlier(next, acquisition->dtu[i].retry_at);
    return next;
}

static uint64_t serial_interest(edge_acquisition *acquisition, uint64_t now) {
    edge_serial_channels.tick(acquisition, now);
    uint64_t next = UINT64_MAX;
    for (size_t i = 0; i < EDGE_MAX_PLATFORMS; ++i) {
        const edge_serial_session *session = &acquisition->serial_sessions[i];
        struct pollfd *fd = &acquisition->events->fds[SERIAL + i];
        fd->fd = -1;
        if (!session->active) continue;
        next = earlier(next, session->expires_ms);
        fd->fd = session->fd;
        fd->events = POLLIN;
        if (session->pending_size) {
            fd->events |= POLLOUT;
            next = earlier(next, session->pending_deadline);
        }
    }
    return next;
}

static uint64_t passive_interest(edge_acquisition_device *device, device_event *event,
                                 struct pollfd *fd, uint64_t now) {
    uint64_t next = edge_acq_sl651_deadline(device);
    const short interest = edge_acq_sl651_events(device);
    edge_acquisition_link *link = device->link;
    if (!interest || (device->link_state_known && !device->link_up)) {
        close_fd(&event->connecting);
        return next;
    }
    if (event->connecting >= 0 && event->reconnect_ms <= now) {
        close_fd(&event->connecting);
        event->reconnect_ms = now + EDGE_ACQUISITION_TICK_MS;
    }
    if (event->connecting < 0 && link->fd < 0 && link->listen_fd < 0 &&
        event->reconnect_ms <= now) {
        edge_acq_passive_open(device, &event->connecting);
        if (event->connecting >= 0)
            event->reconnect_ms = now + EDGE_IO_TIMEOUT_MS;
        else if (link->fd < 0 && link->listen_fd < 0)
            event->reconnect_ms = now + EDGE_ACQUISITION_TICK_MS;
    }
    if (link->fd >= 0) {
        fd->fd = link->fd;
        fd->events = interest;
    } else if (link->listen_fd >= 0) {
        fd->fd = link->listen_fd;
        fd->events = POLLIN;
    } else {
        fd->fd = event->connecting;
        fd->events = POLLOUT;
        next = earlier(next, event->reconnect_ms);
    }
    return next;
}

static void passive_ready(edge_acquisition_device *device, device_event *event,
                          const struct pollfd *fd, uint64_t now) {
    edge_acquisition_link *link = device->link;
    if (fd->fd == event->connecting) {
        edge_acq_passive_connected(device, event->connecting);
        event->connecting = -1;
    } else if (fd->fd == link->listen_fd) {
        if (fd->revents & (POLLERR | POLLHUP | POLLNVAL))
            close_fd(&link->listen_fd);
        else
            edge_acq_passive_open(device, &event->connecting);
    } else if (fd->fd == link->fd) {
        edge_acq_sl651_ready(device, fd->revents, now);
    }
    if (link->fd < 0 && link->listen_fd < 0)
        event->reconnect_ms = now + EDGE_ACQUISITION_TICK_MS;
}

static uint64_t passive_channels(edge_acquisition *acquisition, uint64_t now) {
    /* A station timer can release a shared session or queue an ACK on its
     * owner. Settle all timers before taking the readiness snapshot. */
    struct edge_acq_events *events = acquisition->events;
    for (size_t i = 0; i < acquisition->device_count; ++i) {
        edge_acquisition_device *device = &acquisition->devices[i];
        if (device->sl651 && !edge_acq_serial_paused(device) &&
            edge_acq_sl651_deadline(device) <= now) {
            device->driver->tick(device, now);
            status_changed(events);
        }
    }
    uint64_t next = UINT64_MAX;
    for (size_t i = 0; i < acquisition->device_count; ++i) {
        edge_acquisition_device *device = &acquisition->devices[i];
        struct pollfd *fd = &events->fds[PASSIVE + i];
        fd->fd = -1;
        if (device->sl651 && !edge_acq_serial_paused(device))
            next = earlier(next, passive_interest(device, &events->devices[i], fd, now));
    }
    return next;
}

/* The normal scan and the fast-report window are independent. A deferred
 * heartbeat drain or a failed publication must not spin on an overdue timer. */
static uint64_t read_deadline(const edge_device_runtime *runtime) {
    if (runtime->read_deferred) return 0;
    uint64_t next = runtime->next_io_at_ms;
    if (runtime->fast_report_until_ms)
        next = earlier(next, earlier(runtime->next_fast_report_at_ms, runtime->fast_report_until_ms));
    return next;
}

static uint64_t select_task(edge_acquisition *acquisition, uint64_t now,
                            edge_acquisition_device **task) {
    struct edge_acq_events *events = acquisition->events;
    uint64_t next = UINT64_MAX;
    const int64_t realtime = edge_realtime_ms();
    size_t read_index = SIZE_MAX;
    if (events->write_budget_ms <= now)
        events->writes = 0;
    for (size_t i = 0; i < acquisition->device_count; ++i) {
        edge_acquisition_device *device = &acquisition->devices[i];
        device_event *event = &events->devices[i];
        edge_device_runtime *runtime = &device->runtime;
        if (event->retry_ms > now) {
            next = earlier(next, event->retry_ms);
            continue;
        }
        if (device->derived && (!device->raw_telemetry || acquisition->gateway_enabled)) {
            if ((device->derived_pending || device->derived_deadline <= realtime) &&
                !edge_acq_publish_derived_expiry(device)) {
                event->retry_ms = now + EDGE_ACQUISITION_TICK_MS;
                next = earlier(next, event->retry_ms);
                continue;
            }
            if (device->derived_deadline != INT64_MAX && device->derived_deadline > realtime)
                next = earlier(next, now + (uint64_t)(device->derived_deadline - realtime));
        }
        if (!device->exchange) continue;
        const bool paused = edge_acq_serial_paused(device);
        if (runtime->write_count) {
            const edge_write_command *command = &runtime->writes[runtime->write_head];
            if (!runtime->write_readback_pending) {
                const uint64_t expiry = earlier(command->start_before_monotonic_ms,
                                                 command->mapping_valid_until_monotonic_ms);
                if (now >= expiry || !command_clock_generation_is_current(
                        acquisition, device->platform_id, command->command_clock_generation)) {
                    edge_device_runtime_reject_write(runtime);
                    next = 0;
                    continue;
                }
                next = earlier(next, expiry);
            }
            if (paused) continue;
            if (events->writes >= EDGE_WRITES_PER_TICK)
                next = earlier(next, events->write_budget_ms);
            else if (!*task)
                *task = device; /* configuration is sorted by platform priority */
            continue;
        }
        if (paused || acquisition->swap_state != EDGE_ACQ_RUNNING) continue;
        const uint64_t due = read_deadline(runtime);
        if (due > now)
            next = earlier(next, due);
        else if (read_index == SIZE_MAX || (read_index < events->cursor && i >= events->cursor))
            read_index = i;
    }
    /* Even if each command takes longer than the write-budget window,
     * a sustained command source cannot starve unrelated sampling. */
    if (read_index != SIZE_MAX && (!*task || events->consecutive_writes >= EDGE_WRITES_PER_TICK))
        *task = &acquisition->devices[read_index];
    return *task ? 0 : next;
}

static void run_task(edge_acquisition *acquisition, edge_acquisition_device *device, uint64_t now) {
    struct edge_acq_events *events = acquisition->events;
    const size_t index = (size_t)(device - acquisition->devices);
    if (device->runtime.write_count) {
        if (!events->writes++)
            events->write_budget_ms = now + EDGE_ACQUISITION_TICK_MS;
        if (events->consecutive_writes < EDGE_WRITES_PER_TICK)
            ++events->consecutive_writes;
    } else {
        events->consecutive_writes = 0;
        events->cursor = index + 1U;
    }
    const edge_io_result result = device->driver->tick(device, now);
    status_changed(events);
    if (result == EDGE_IO_DEFERRED ||
        (!device->runtime.write_count && read_deadline(&device->runtime) <= now))
        events->devices[index].retry_ms = edge_monotonic_ms() + EDGE_ACQUISITION_TICK_MS;
}

static bool service_controls(edge_acquisition *acquisition) {
    struct edge_acq_events *events = acquisition->events;
    if (events->links) {
        status_changed(events);
        edge_acq_drain_link_events(acquisition->devices, acquisition->device_count, events->fds[LINK].fd);
        events->links = false;
    }
    if (events->controls && !edge_acq_ipc_pending(acquisition)) {
        status_changed(events);
        events->controls = false;
        if (!edge_acq_ipc_controls(acquisition, &events->stop, 16U) || events->stop)
            return false;
        edge_acq_check_resume(acquisition);
    }
    return true;
}

static bool dispatch_ready(edge_acquisition *acquisition, uint64_t now) {
    struct edge_acq_events *events = acquisition->events;
    struct pollfd *fds = events->fds;
    if (fds[IPC].revents & (POLLERR | POLLHUP | POLLNVAL)) return false;
    if (fds[IPC].revents & POLLOUT) {
        if (!edge_acq_ipc_flush(acquisition)) return false;
        events->blocked_status = events->blocked_drain = false;
    }
    if (fds[IPC].revents & POLLIN) events->controls = true;
    if (fds[LINK].revents & (POLLERR | POLLHUP | POLLNVAL)) {
        close_fd(&fds[LINK].fd);
        edge_log_local_fault(NULL, NULL, 0U, EDGE_LOCAL_FAULT_NETWORK, 17U);
    } else if (fds[LINK].revents & POLLIN) {
        events->links = true;
    }
    if (fds[LOCAL_IO].revents) {
        const bool connected = acquisition->io_connected;
        edge_acq_local_ready(acquisition, now);
        if (connected != acquisition->io_connected) status_changed(events);
    }
    if (fds[CHILD].revents & POLLIN) {
        struct signalfd_siginfo child;
        if (read(fds[CHILD].fd, &child, sizeof(child)) == sizeof(child))
            events->children = true;
    }
    if (fds[TIMER].revents & POLLIN) {
        uint64_t expirations;
        if (read(fds[TIMER].fd, &expirations, sizeof(expirations)) < 0 &&
            errno != EAGAIN && errno != EINTR) return false;
    }
    for (size_t i = 0; i < EDGE_MAX_PLATFORMS; ++i) {
        const edge_serial_session *session = &acquisition->serial_sessions[i];
        if (fds[SERIAL + i].revents && now < session->expires_ms &&
            (!session->pending_size || now < session->pending_deadline))
            edge_acq_serial_ready(acquisition, i, fds[SERIAL + i].revents);
    }
    for (size_t i = 0; i < acquisition->device_count; ++i) {
        const struct pollfd *fd = &fds[PASSIVE + i];
        if (fd->revents) {
            passive_ready(&acquisition->devices[i], &events->devices[i], fd, now);
            status_changed(events);
        }
    }
    return true;
}

/* One-shot absolute timers let an already-due task compete with IPC and
 * transport readiness without a zero-time probe or a periodic scheduler tick. */
static bool dispatch_once(edge_acquisition *acquisition, uint64_t deadline_us) {
    struct edge_acq_events *events = acquisition->events;
    struct pollfd *fds = events->fds;
    const struct itimerspec timer = {.it_value = {
        .tv_sec = (time_t)(deadline_us / 1000000U),
        .tv_nsec = deadline_us ? (long)(deadline_us % 1000000U) * 1000L : 1L,
    }};
    if (timerfd_settime(fds[TIMER].fd, TFD_TIMER_ABSTIME, &timer, NULL) != 0)
        return false;
    const bool pending = edge_acq_ipc_pending(acquisition);
    fds[IPC].events = (pending || events->controls ? 0 : POLLIN) |
        (pending || events->blocked_status || events->blocked_drain ? POLLOUT : 0);
    fds[LINK].events = events->links ? 0 : POLLIN;
    fds[STREAM].revents = 0;
    const int ready = poll(fds, PASSIVE + acquisition->device_count, -1);
    if (ready < 0) return errno == EINTR;
    return dispatch_ready(acquisition, edge_monotonic_ms());
}

static int dispatch(edge_acquisition *acquisition, bool active, uint64_t deadline_us) {
    struct edge_acq_events *events = acquisition->events;
    bool turn = false;
    while (!events->stop) {
        edge_acq_check_resume(acquisition);
        /* Controls can change UART ownership, replace decoded values, or
         * enqueue writes. Apply them only at an active transaction boundary. */
        if (!active && !service_controls(acquisition)) break;
        const uint64_t now_us = edge_acq_now_us();
        if (active && now_us >= deadline_us) return 0;
        const uint64_t now = now_us / 1000U;
        edge_acq_worker_progress(acquisition);
        uint64_t next = acquisition->worker_progress_sent_ms + EDGE_ACQUISITION_PROGRESS_MS;
        if (events->children) {
            /* Standard SIGCHLD notifications may coalesce across children. */
            events->children = false;
            edge_acq_local_exited(acquisition);
            status_changed(events);
            if (acquisition->dtu_count) edge_dtu_channels.tick(acquisition, now);
        }
        uint64_t dtu = dtu_deadline(acquisition);
        if (dtu <= now) {
            edge_dtu_channels.tick(acquisition, now);
            dtu = dtu_deadline(acquisition);
        }
        next = earlier(next, dtu);
        next = earlier(next, serial_interest(acquisition, now));
        if (!edge_acq_ipc_pending(acquisition)) {
            uint64_t local = edge_acq_local_deadline(acquisition);
            if (local <= now) {
                edge_local_driver.tick_shared(acquisition, now);
                local = edge_acq_local_deadline(acquisition);
            }
            next = earlier(next, local);
        }
        next = earlier(next, edge_acq_local_interest(acquisition, &events->fds[LOCAL_IO], now));
        next = earlier(next, passive_channels(acquisition, now));
        if (!active && !edge_acq_ipc_pending(acquisition)) {
            if (!events->blocked_drain)
                events->blocked_drain = !finish_drain(acquisition);
            if ((events->status_dirty || events->status_index) && !events->blocked_status) {
                if (now >= events->status_ms)
                    publish_status(acquisition, now);
                else
                    next = earlier(next, events->status_ms);
            }
            if (events->stop) break;
            edge_acquisition_device *task = NULL;
            next = earlier(next, select_task(acquisition, now, &task));
            if (task && turn && !edge_acq_ipc_pending(acquisition)) {
                turn = false;
                run_task(acquisition, task, now);
                continue;
            }
        }
        if (!dispatch_once(acquisition, earlier(next * 1000U, deadline_us))) break;
        const short ready = events->fds[STREAM].revents;
        if (active && ready) {
            if (edge_acq_now_us() >= deadline_us) return 0;
            if (ready & events->fds[STREAM].events) return 1;
            return -1;
        }
        turn = true;
    }
    events->stop = true;
    return -1;
}

int edge_acq_dispatch_stream(edge_acquisition *acquisition, int fd, short interest,
                             uint64_t deadline_us) {
    struct edge_acq_events *events = acquisition->events;
    struct pollfd stream = {.fd = fd, .events = interest};
    if (!events) {
        /* A directly driven codec has no worker channels to dispatch. */
        const uint64_t now = edge_acq_now_us();
        if (deadline_us <= now) return 0;
        const uint64_t delay = deadline_us - now;
        struct timespec timeout = {.tv_sec = (time_t)(delay / 1000000U),
                                   .tv_nsec = (long)(delay % 1000000U) * 1000L};
        const int ready = ppoll(&stream, 1, &timeout, NULL);
        return ready <= 0 ? ready : (stream.revents & interest) ? 1 : -1;
    }
    events->fds[STREAM] = stream;
    const int ready = dispatch(acquisition, true, deadline_us);
    events->fds[STREAM].fd = -1;
    return ready;
}

void edge_acq_run_scheduler(edge_acquisition *acquisition) {
    struct edge_acq_events events = {.status_dirty = true};
    struct edge_acq_local_job local = {.advertised = access("/etc/init.d/dtu-io", X_OK) == 0};
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &mask, NULL) != 0) return;
    events.fds = calloc(PASSIVE + acquisition->device_count, sizeof(*events.fds));
    if (!events.fds) return;
    if (acquisition->device_count) {
        events.devices = calloc(acquisition->device_count, sizeof(*events.devices));
        if (!events.devices) {
            free(events.fds);
            return;
        }
        for (size_t i = 0; i < acquisition->device_count; ++i)
            events.devices[i].connecting = -1;
    }
    acquisition->events = &events;
    acquisition->local_job = &local;
    events.fds[IPC].fd = acquisition->worker_fd;
    events.fds[LINK].fd = edge_acq_open_link_monitor();
    if (events.fds[LINK].fd < 0)
        edge_log_local_fault(NULL, NULL, 0U, EDGE_LOCAL_FAULT_NETWORK, 16U);
    events.fds[CHILD] = (struct pollfd){.fd = signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC), .events = POLLIN};
    events.fds[TIMER] = (struct pollfd){.fd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC), .events = POLLIN};
    events.fds[STREAM].fd = -1;
    if (events.fds[CHILD].fd >= 0 && events.fds[TIMER].fd >= 0)
        (void)dispatch(acquisition, false, UINT64_MAX);
    edge_acq_local_stop(acquisition);
    edge_serial_channels.stop(acquisition);
    edge_dtu_channels.stop(acquisition);
    close_fd(&events.fds[LINK].fd);
    close_fd(&events.fds[CHILD].fd);
    close_fd(&events.fds[TIMER].fd);
    for (size_t i = 0; i < acquisition->device_count; ++i)
        close_fd(&events.devices[i].connecting);
    free(events.devices);
    free(events.fds);
    acquisition->events = NULL;
    acquisition->local_job = NULL;
}
