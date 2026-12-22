#define _GNU_SOURCE

#include "edge_acquisition_internal.h"
#include "edge_acquisition_driver.h"
#include "edge_acquisition_ipc.h"
#include "edge_process.h"
#include "edge_protocol.h"
#include "edge_util.h"
#include "log.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

edge_acquisition *edge_acquisition_create(const edge_acquisition_options *options) {
    if (!options || !options->callbacks.telemetry || !options->callbacks.command)
        return NULL;
    edge_acquisition *value = calloc(1U, sizeof(*value));
    if (value == NULL)
        return NULL;
    value->shared = mmap(NULL, sizeof(*value->shared),
                         PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (value->shared == MAP_FAILED) {
        free(value);
        return NULL;
    }
    atomic_init(&value->shared->worker_progress_ms, 0U);
    atomic_init(&value->shared->resume_token, 0U);
    if (!atomic_is_lock_free(&value->shared->worker_progress_ms)) {
        edge_log_write("error", "acquisition",
                       "shared 32-bit worker state is not lock-free",
                       "acquisition worker disabled");
        edge_log_local_fault(NULL, NULL, 0U,
                             EDGE_LOCAL_FAULT_CONFIG, 12U);
        (void)munmap(value->shared, sizeof(*value->shared));
        free(value);
        return NULL;
    }
    for (size_t index = 0U; index < EDGE_MAX_PLATFORMS; ++index) {
        atomic_init(&value->shared->command_clock_generations[index], 1U);
        value->cached_status[index] =
            (iot_edge_v1_DeviceStatusReport)iot_edge_v1_DeviceStatusReport_init_zero;
    }
    value->ipc = edge_acq_ipc_create();
    if (value->ipc == NULL) {
        (void)munmap(value->shared, sizeof(*value->shared));
        free(value);
        return NULL;
    }
    value->callbacks = options->callbacks;
    value->callback_context = options->context;
    value->gateway_enabled = options->callbacks.sample != NULL;
    if (options->serial_path)
        edge_copy_text(value->serial_path, sizeof(value->serial_path), options->serial_path);
    value->serial_rs485 = options->serial_rs485;
    value->external_io_available = options->external_io_available;
    value->worker_required = value->serial_path[0] != '\0';
    for (size_t i = 0; i < EDGE_MAX_PLATFORMS; ++i)
        value->serial_sessions[i].fd = -1;
    value->worker_fd = -1;
    return value;
}

edge_acquisition_device *edge_acq_find_device(edge_acquisition *acquisition,
                                     const uint8_t platform_id[16],
                                     const uint8_t id[16]) {
    for (size_t index = 0U; index < acquisition->device_count; ++index)
        if (memcmp(acquisition->devices[index].platform_id, platform_id, 16U) == 0 &&
            edge_protocol_same_id(&acquisition->devices[index].config->device_id, id))
            return &acquisition->devices[index];
    return NULL;
}

size_t edge_acq_platform_index(const edge_acquisition *acquisition, const uint8_t platform_id[16]) {
    if (!acquisition || !platform_id)
        return SIZE_MAX;
    for (size_t i = 0; i < acquisition->platform_count; ++i)
        if (!memcmp(acquisition->platform_ids[i], platform_id, 16U))
            return i;
    return SIZE_MAX;
}

uint32_t command_clock_current_generation(const edge_acquisition *acquisition,
                                                        const uint8_t platform_id[16]) {
    const size_t index = edge_acq_platform_index(acquisition, platform_id);
    if (index == SIZE_MAX || acquisition->shared == NULL)
        return 0U;
    return atomic_load_explicit(&acquisition->shared->command_clock_generations[index],
                                memory_order_seq_cst);
}

bool command_clock_generation_is_current(const edge_acquisition *acquisition,
                                                       const uint8_t platform_id[16],
                                                       uint32_t generation) {
    return generation != 0U &&
        command_clock_current_generation(acquisition, platform_id) == generation;
}

bool command_first_write_is_valid(edge_acquisition_device *device) {
    const uint64_t now = edge_monotonic_ms();
    const uint32_t generation =
        command_clock_current_generation(device->owner, device->platform_id);
    if (device->command_clock_generation == 0U ||
        generation != device->command_clock_generation || now == 0U ||
        now >= device->mapping_valid_until_monotonic_ms ||
        now >= device->command_start_before_monotonic_ms) {
        device->command_start_expired = true;
        return false;
    }
    return true;
}

void edge_acquisition_invalidate_command_clock(
    edge_acquisition *acquisition, const uint8_t platform_id[16]) {
    const size_t index = edge_acq_platform_index(acquisition, platform_id);
    if (index == SIZE_MAX || acquisition->shared == NULL)
        return;
    /* Zero is reserved: wrapping UINT32_MAX disables this mapping permanently. */
    _Atomic uint32_t *generation = &acquisition->shared->command_clock_generations[index];
    if (atomic_load_explicit(generation, memory_order_seq_cst) != 0U)
        (void)atomic_fetch_add_explicit(generation, 1U, memory_order_seq_cst);
}

typedef struct { edge_acquisition *acquisition; const uint8_t *platform_id; } dtu_report_context;

static bool worker_dtu_status(void *context, const iot_edge_v1_DtuStatus *status) {
    const dtu_report_context *report = context;
    const bool sent = edge_acq_ipc_dtu(report->acquisition, report->platform_id, status);
    if (!sent)
        edge_log_local_fault(report->platform_id, NULL, 0U,
                             EDGE_LOCAL_FAULT_DTU, 2U);
    return sent;
}

static void supervise_dtu(edge_acquisition *acquisition, uint64_t now) {
    for (size_t i = 0; i < acquisition->dtu_count; ++i) {
        edge_dtu_channel *channel = &acquisition->dtu[i];
        if (channel->pid > 0 && edge_process_reap_nonblock(&channel->pid)) {
            edge_log_local_fault(channel->platform_id, NULL, 0U, EDGE_LOCAL_FAULT_DTU, 3U);
            channel->retry_at = now + 1000;
        }
        if (channel->pid || now < channel->retry_at) continue;
        pid_t parent = getpid();
        channel->pid = fork();
        if (channel->pid == 0) {
            edge_process_reset_signals();
            if (!edge_process_bind_parent(parent, SIGKILL, NULL)) _exit(1);
            (void)munmap(acquisition->shared, sizeof(*acquisition->shared));
            acquisition->shared = NULL;
            acquisition->worker_child = false;
            edge_process_close_inherited_fds(acquisition->worker_fd);
            dtu_report_context report = {acquisition, channel->platform_id};
            edge_dtu_run(&channel->config, worker_dtu_status, &report);
            _exit(1);
        }
        if (channel->pid < 0) {
            edge_log_local_fault(channel->platform_id, NULL, 0U,
                                 EDGE_LOCAL_FAULT_DTU, 4U);
            channel->pid = 0;
            channel->retry_at = now + 1000;
        }
    }
}

static void stop_dtu(edge_acquisition *acquisition) {
    for (size_t i = 0; i < acquisition->dtu_count; ++i)
        edge_process_stop_child(&acquisition->dtu[i].pid);
}

const edge_channel_ops edge_dtu_channels = {.tick = supervise_dtu, .stop = stop_dtu};

void edge_acq_worker_progress(edge_acquisition *acquisition) {
    if (acquisition == NULL || !acquisition->worker_child)
        return;
    const uint64_t now = edge_monotonic_ms();
    if (now == 0U || now - acquisition->worker_progress_sent_ms < EDGE_ACQUISITION_PROGRESS_MS)
        return;
    atomic_store_explicit(&acquisition->shared->worker_progress_ms, (uint32_t)now,
                          memory_order_relaxed);
    acquisition->worker_progress_sent_ms = now;
}

/* Negotiation can change during flash publication. Deliver it atomically
 * with permission to start, before the first acquisition or subscription. */
typedef struct {
    bool raw[EDGE_MAX_PLATFORMS], io[EDGE_MAX_PLATFORMS];
} activation;

static void apply_activation(edge_acquisition *acquisition, const activation *state) {
    for (size_t i = 0; i < acquisition->platform_count; ++i) {
        const uint8_t *id = acquisition->platform_ids[i];
        edge_acq_apply_telemetry_format(acquisition, id, state->raw[i]);
        edge_acq_apply_external_io(acquisition, id, state->io[i]);
    }
}

static void acquisition_worker(edge_acquisition *acquisition, int worker_fd, pid_t parent,
                               bool staged) {
    edge_process_reset_signals();
    if (!edge_process_bind_parent(parent, SIGKILL, NULL))
        _exit(1);
    edge_process_close_inherited_fds(worker_fd);
    acquisition->worker_child = true;
    acquisition->worker_pid = 0;
    acquisition->worker_fd = worker_fd;
    if (staged) {
        activation state;
        if (edge_process_wait_readable(worker_fd, edge_monotonic_ms() + 30000U) != 1 ||
            recv(worker_fd, &state, sizeof(state), MSG_DONTWAIT | MSG_TRUNC) != sizeof(state))
            _exit(1);
        apply_activation(acquisition, &state);
    }
    edge_acq_ipc_bind_worker(acquisition);
    edge_acq_run_scheduler(acquisition);
    close(worker_fd);
    _exit(0);
}

static bool start_worker(edge_acquisition *acquisition, bool staged,
                         char *error, size_t error_size) {
    acquisition->swap_state = EDGE_ACQ_RUNNING;
    acquisition->swap_deadline_ms = 0;
    if (!acquisition->worker_required)
        return true;
    int sockets[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, sockets) != 0) {
        edge_set_error(error, error_size, "cannot create acquisition worker channel");
        return false;
    }
    for (size_t index = 0U; index < acquisition->platform_count; ++index)
        edge_acq_acquisition_status_local(acquisition, acquisition->platform_ids[index],
                                 &acquisition->cached_status[index]);
    /* The prior worker is reaped before this mapping is reused. Seed the
     * new generation before fork so the parent cannot overwrite its progress. */
    acquisition->worker_last_progress_ms = edge_monotonic_ms();
    acquisition->worker_progress_sent_ms = 0U;
    atomic_store_explicit(&acquisition->shared->worker_progress_ms,
                          (uint32_t)acquisition->worker_last_progress_ms, memory_order_relaxed);
    const pid_t parent = getpid();
    pid_t child = fork();
    if (child < 0) {
        close(sockets[0]);
        close(sockets[1]);
        edge_set_error(error, error_size, "cannot start acquisition worker");
        return false;
    }
    if (child == 0) {
        close(sockets[0]);
        acquisition_worker(acquisition, sockets[1], parent, staged);
    }
    close(sockets[1]);
    acquisition->worker_pid = child;
    acquisition->worker_fd = sockets[0];
    acquisition->worker_restart_at_ms = 0U;
    return true;
}

bool edge_acquisition_stage(edge_acquisition *acquisition, char *error, size_t error_size) {
    return start_worker(acquisition, true, error, error_size);
}

static void worker_reaped(edge_acquisition *acquisition, uint64_t now_ms);

void edge_acquisition_activate(edge_acquisition *acquisition, const edge_acquisition_source *sources) {
    activation state = {0};
    for (size_t i = 0; i < acquisition->platform_count; ++i) {
        state.raw[i] = sources[i].raw_telemetry;
        state.io[i] = sources[i].external_io;
    }
    apply_activation(acquisition, &state);
    const int fd = acquisition->worker_fd;
    if (fd >= 0 && send(fd, &state, sizeof(state), MSG_DONTWAIT | MSG_NOSIGNAL) != sizeof(state)) {
        /* libev may have reaped the staged child during publication, before
         * its watcher was installed. In that case no further SIGCHLD is due. */
        close_fd(&acquisition->worker_fd);
        if (edge_process_reap_nonblock(&acquisition->worker_pid))
            worker_reaped(acquisition, edge_monotonic_ms());
        else
            (void)kill(acquisition->worker_pid, SIGKILL);
    }
}

bool edge_acquisition_start(edge_acquisition *acquisition,
                            char *error, size_t error_size) {
    if (acquisition == NULL || acquisition->worker_pid > 0 || acquisition->worker_child) {
        edge_set_error(error, error_size, "invalid acquisition worker state");
        return false;
    }
    if (start_worker(acquisition, false, error, error_size))
        return true;
    acquisition->worker_restart_at_ms = edge_monotonic_ms() + EDGE_ACQUISITION_RESTART_MS;
    return false;
}

int edge_acquisition_event_fd(const edge_acquisition *acquisition) {
    return acquisition != NULL && !acquisition->worker_child
               ? acquisition->worker_fd
               : -1;
}

static void worker_reaped(edge_acquisition *acquisition, uint64_t now_ms) {
    acquisition->swap_deadline_ms = 0;
    acquisition->swap_state = EDGE_ACQ_RUNNING;
    edge_log_local_fault(NULL, NULL, 0U, EDGE_LOCAL_FAULT_NETWORK, 5U);
    if (acquisition->worker_fd >= 0)
        close(acquisition->worker_fd);
    acquisition->worker_fd = -1;
    acquisition->worker_pid = 0;
    acquisition->worker_restart_at_ms = now_ms + EDGE_ACQUISITION_RESTART_MS;
    if (acquisition->callbacks.sample)
        for (size_t i = 0; i < acquisition->platform_count; ++i)
            acquisition->callbacks.sample(acquisition->callback_context, acquisition->platform_ids[i], NULL);
    for (size_t platform = 0U; platform < acquisition->platform_count; ++platform)
        for (pb_size_t index = 0U;
             index < acquisition->cached_status[platform].devices_count; ++index) {
            edge_copy_text(acquisition->cached_status[platform].devices[index].state,
                      sizeof(acquisition->cached_status[platform].devices[index].state),
                      "worker-restarting");
            edge_copy_text(acquisition->cached_status[platform].devices[index].reason,
                      sizeof(acquisition->cached_status[platform].devices[index].reason),
                      "acquisition worker exited");
        }
}

static void edge_acq_drain_worker(edge_acquisition *acquisition, uint64_t now_ms) {
    if (acquisition->worker_pid <= 0 || acquisition->worker_fd < 0)
        return;
    if (!edge_acq_ipc_drain_events(acquisition) && edge_process_reap_nonblock(&acquisition->worker_pid))
        worker_reaped(acquisition, now_ms);
    if (acquisition->worker_pid > 0) {
        const uint32_t published =
            atomic_load_explicit(&acquisition->shared->worker_progress_ms, memory_order_relaxed);
        if (published != (uint32_t)acquisition->worker_last_progress_ms) {
            /* Expand the lock-free millisecond slot using the real clock
             * after loading it, not the pre-drain scheduler timestamp. The
             * 49-day wrap is far longer than the watchdog window; unchanged
             * slots never renew a stalled worker, including at rollover. */
            const uint64_t observed = edge_monotonic_ms();
            const uint32_t age = (uint32_t)observed - published;
            if (age <= observed && observed - age > acquisition->worker_last_progress_ms)
                acquisition->worker_last_progress_ms = observed - age;
        }
    }
}

void edge_acquisition_tick(edge_acquisition *acquisition, uint64_t now_ms) {
    if (acquisition == NULL || acquisition->worker_child)
        return;
    if (acquisition->swap_state == EDGE_ACQ_STOPPING) {
        if (edge_process_reap_nonblock(&acquisition->worker_pid)) {
            acquisition->swap_deadline_ms = 0;
        } else if (acquisition->swap_deadline_ms && now_ms >= acquisition->swap_deadline_ms) {
            (void)kill(acquisition->worker_pid, SIGKILL);
            acquisition->swap_deadline_ms = 0;
        }
        return;
    }
    edge_acq_drain_worker(acquisition, now_ms);
    if (acquisition->swap_state == EDGE_ACQ_DRAINING && now_ms >= acquisition->swap_deadline_ms) {
        /* The wake packet may encounter EAGAIN. Then an earlier packet is
         * already readable; either way the dispatcher sees the shared token. */
        acquisition->swap_state = EDGE_ACQ_RESUMING;
        acquisition->swap_deadline_ms = now_ms + EDGE_ACQUISITION_RESTART_MS;
        atomic_store_explicit(&acquisition->shared->resume_token,
                              acquisition->io_quiesce_token, memory_order_release);
        (void)edge_acq_ipc_quiesce(acquisition, false);
    }
    if (acquisition->worker_pid > 0 && acquisition->worker_fd >= 0 &&
        ((acquisition->swap_state == EDGE_ACQ_RESUMING && now_ms >= acquisition->swap_deadline_ms) ||
         (now_ms >= acquisition->worker_last_progress_ms &&
          now_ms - acquisition->worker_last_progress_ms >= EDGE_ACQUISITION_WATCHDOG_MS))) {
        if (!edge_process_reap_nonblock(&acquisition->worker_pid))
            (void)kill(acquisition->worker_pid, SIGKILL);
        else
            worker_reaped(acquisition, now_ms);
        close_fd(&acquisition->worker_fd);
        edge_log_write("error", "acquisition", "acquisition worker stalled", "action=restart");
        edge_log_local_fault(NULL, NULL, 0U, EDGE_LOCAL_FAULT_NETWORK, 6U);
    }
    if (acquisition->worker_pid > 0 && acquisition->worker_fd < 0 &&
        edge_process_reap_nonblock(&acquisition->worker_pid))
        worker_reaped(acquisition, now_ms);
    if (acquisition->swap_state == EDGE_ACQ_RUNNING && acquisition->worker_required &&
        !acquisition->worker_pid && now_ms >= acquisition->worker_restart_at_ms) {
        char error[128];
        if (!start_worker(acquisition, false, error, sizeof(error)))
            acquisition->worker_restart_at_ms = now_ms + EDGE_ACQUISITION_RESTART_MS;
    }
}

bool edge_acquisition_begin_swap(edge_acquisition *acquisition, uint64_t now_ms) {
    if (!acquisition || acquisition->swap_state != EDGE_ACQ_RUNNING)
        return false;
    if (!acquisition->worker_pid) {
        acquisition->swap_state = EDGE_ACQ_QUIESCED;
        return true;
    }
    if (acquisition->worker_fd < 0)
        return false;
    if (!++acquisition->io_quiesce_token)
        ++acquisition->io_quiesce_token;
    if (!edge_acq_ipc_quiesce(acquisition, true))
        return false;
    acquisition->swap_state = EDGE_ACQ_DRAINING;
    acquisition->swap_deadline_ms = now_ms + EDGE_IO_TIMEOUT_MS + 1200U;
    return true;
}

bool edge_acquisition_draining(const edge_acquisition *acquisition) {
    return acquisition->swap_state == EDGE_ACQ_DRAINING;
}

bool edge_acquisition_drained(const edge_acquisition *acquisition) {
    return acquisition->swap_state == EDGE_ACQ_QUIESCED;
}

void edge_acquisition_retire(edge_acquisition *acquisition, uint64_t now_ms) {
    acquisition->swap_state = EDGE_ACQ_STOPPING;
    if (acquisition->worker_fd >= 0) {
        edge_acq_ipc_stop(acquisition);
        close_fd(&acquisition->worker_fd);
        acquisition->swap_deadline_ms = now_ms + 1000U;
    }
}

uint64_t edge_acquisition_deadline(const edge_acquisition *acquisition) {
    if (acquisition->swap_state == EDGE_ACQ_STOPPING)
        return acquisition->swap_deadline_ms;
    if (!acquisition->worker_pid)
        return acquisition->swap_state == EDGE_ACQ_RUNNING && acquisition->worker_required
            ? acquisition->worker_restart_at_ms : 0;
    if (acquisition->worker_fd < 0)
        return 0;
    const uint64_t watchdog = acquisition->worker_last_progress_ms + EDGE_ACQUISITION_WATCHDOG_MS;
    return acquisition->swap_deadline_ms && acquisition->swap_deadline_ms < watchdog
        ? acquisition->swap_deadline_ms : watchdog;
}

int edge_acquisition_child(const edge_acquisition *acquisition) {
    return acquisition->worker_pid;
}

void edge_acquisition_destroy(edge_acquisition *acquisition) {
    if (acquisition == NULL)
        return;
    if (!acquisition->worker_child) {
        edge_process_stop_child(&acquisition->worker_pid);
        close_fd(&acquisition->worker_fd);
    }
    edge_acq_release_resources(acquisition);
    free(acquisition->ipc);
    (void)munmap(acquisition->shared, sizeof(*acquisition->shared));
    free(acquisition);
}

edge_acquisition_device *edge_acq_devices(edge_acquisition *acquisition, size_t *count) {
    *count = acquisition->device_count;
    return acquisition->devices;
}
