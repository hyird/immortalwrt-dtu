#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "edge_syslog.h"
#include <sys/inotify.h>
#include <unistd.h>

#include <ev.h>

#include "edge_config.h"
#include "edge_network_internal.h"
#include "edge_process.h"
#include "edge_task.h"
#include "edge_app.h"
#include "log.h"

#ifndef EDGE_CONFIG_TIMEOUT_SEC
#define EDGE_CONFIG_TIMEOUT_SEC 5.
#endif

#ifndef EDGE_IDENTITY_DIRECTORY
#define EDGE_IDENTITY_DIRECTORY "/etc/config"
#endif

typedef struct {
    edge_app_config config;
    char error[256];
    bool valid;
} config_reply;

typedef struct {
    struct ev_loop *loop;
    edge_app *app;
    edge_task load;
    ev_timer check;
    ev_io changes;
    unsigned retry_sec;
    bool changed;
    bool failed;
    int signal;
} startup;

static void signal_received(struct ev_loop *loop, ev_signal *watcher, int events) {
    (void)events;
    startup *state = watcher->data;
    if (!state->signal || watcher->signum != SIGHUP)
        state->signal = watcher->signum;
    ev_break(loop, EVBREAK_ALL);
}

static void schedule_check(startup *state, double delay) {
    ev_timer_stop(state->loop, &state->check);
    ev_timer_set(&state->check, delay, 0.);
    ev_timer_start(state->loop, &state->check);
}

static void identity_changed(struct ev_loop *loop, ev_io *io, int events) {
    (void)loop;
    (void)events;
    startup *state = io->data;
    union { struct inotify_event align; char bytes[4096]; } buffer;
    const ssize_t size = read(io->fd, buffer.bytes, sizeof(buffer.bytes));
    for (ssize_t n = 0; n < size;) {
        const struct inotify_event *event = (const void *)(buffer.bytes + n);
        n += sizeof(*event) + event->len;
        if ((event->mask & IN_Q_OVERFLOW) || (event->len && !strcmp(event->name, "edgenode"))) {
            /* A rename during a read invalidates even a successful snapshot. */
            if (edge_task_active(&state->load))
                state->changed = true;
            else
                schedule_check(state, 0.);
            break;
        }
    }
}

static bool watch_identity(startup *state) {
    const int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0)
        return false;
    if (inotify_add_watch(fd, EDGE_IDENTITY_DIRECTORY, IN_CLOSE_WRITE | IN_MOVED_TO) < 0) {
        close(fd);
        return false;
    }
    ev_io_init(&state->changes, identity_changed, fd, EV_READ);
    state->changes.data = state;
    ev_io_start(state->loop, &state->changes);
    /* Close the load/subscribe race before waiting for 4GINFO's UCI rename. */
    schedule_check(state, 0.);
    return true;
}

static void unwatch_identity(startup *state) {
    if (ev_is_active(&state->changes)) {
        ev_io_stop(state->loop, &state->changes);
        close(state->changes.fd);
    }
}

static bool read_config(void *context, void *output) {
    (void)context;
    config_reply *reply = output;
    reply->valid = edge_config_load(&reply->config, reply->error, sizeof(reply->error));
    return true; /* Return validation errors to the parent too. */
}

static void config_loaded(void *context, bool success, const void *output) {
    startup *state = context;
    const config_reply *reply = output;
    if (state->signal)
        return;
    if (state->changed) {
        state->changed = false;
        schedule_check(state, 0.);
        return;
    }
    const bool waiting = ev_is_active(&state->changes);
    if (!success || !reply->valid) {
        if (waiting) {
            /* A transient UCI failure need not produce another filesystem event. */
            schedule_check(state, state->retry_sec);
            if (state->retry_sec < 32U)
                state->retry_sec *= 2U;
            return;
        }
        edge_syslog(LOG_ERR, "configuration rejected: %s",
               success ? reply->error : "configuration worker failed or timed out");
        edge_log_local_fault(NULL, NULL, 0U, EDGE_LOCAL_FAULT_CONFIG, 3U);
        goto failed;
    }
    const edge_app_config *config = &reply->config;
    if (!config->imei[0]) {
        state->retry_sec = 1U;
        if (waiting)
            return;
        edge_syslog(LOG_INFO, "waiting for modem IMEI before starting platform sessions");
        if (watch_identity(state))
            return;
        edge_syslog(LOG_ERR, "cannot watch modem identity");
        goto failed;
    }
    unwatch_identity(state);
    state->app = edge_app_create(state->loop, config);
    if (!state->app) {
        edge_syslog(LOG_ERR, "cannot initialize platform sessions");
        edge_log_local_fault(NULL, NULL, 0U, EDGE_LOCAL_FAULT_CONFIG, 4U);
        goto failed;
    }
    edge_syslog(LOG_INFO, "starting IMEI %s with %u platform session(s)", config->imei,
           (unsigned)config->platform_count);
    edge_app_start(state->app);
    return;

failed:
    state->failed = true;
    ev_break(state->loop, EVBREAK_ALL);
}

static void load_config(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)events;
    startup *state = timer->data;
    if (!state->signal && !edge_task_start(loop, &state->load, "edge-config",
            EDGE_CONFIG_TIMEOUT_SEC, read_config, config_loaded, state, sizeof(config_reply)))
        config_loaded(state, false, NULL);
}

static void report_progress(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop;
    (void)timer;
    (void)events;
    edge_process_report_progress();
}

int main(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "usage: %s\n", argv[0]);
        return EXIT_FAILURE;
    }

    struct ev_loop *loop = EV_DEFAULT;
    if (loop == NULL) {
        edge_syslog(LOG_ERR, "cannot create event loop");
        edge_log_local_fault(NULL, NULL, 0U, EDGE_LOCAL_FAULT_CONFIG, 1U);
        return EXIT_FAILURE;
    }

    startup state;
    ev_signal terminate;
    ev_signal interrupt;
    ev_signal reload;
    ev_signal_init(&terminate, signal_received, SIGTERM);
    ev_signal_init(&interrupt, signal_received, SIGINT);
    ev_signal_init(&reload, signal_received, SIGHUP);
    terminate.data = interrupt.data = reload.data = &state;
    ev_signal_start(loop, &terminate);
    ev_signal_start(loop, &interrupt);
    ev_signal_start(loop, &reload);

    int exit_code = EXIT_SUCCESS;
    if (!edge_network_guard_start(loop)) {
        edge_syslog(LOG_ERR, "cannot supervise network rollback");
        exit_code = EXIT_FAILURE;
        goto done;
    }
    ev_timer progress;
    ev_timer_init(&progress, report_progress, 0., 30.);
    ev_timer_start(loop, &progress);
    do {
        state = (startup){.loop = loop};
        ev_timer_init(&state.check, load_config, 0., 0.);
        state.check.data = &state;
        ev_timer_start(loop, &state.check);
        ev_run(loop, 0);
        ev_timer_stop(loop, &state.check);
        unwatch_identity(&state);
        edge_task_cancel(loop, &state.load);
        if (state.app) {
            while (edge_app_draining(state.app))
                ev_run(loop, EVRUN_ONCE);
            edge_app_destroy(state.app);
        }
        if (state.failed || !state.signal) {
            exit_code = EXIT_FAILURE;
            break;
        }
    } while (state.signal == SIGHUP);
    ev_timer_stop(loop, &progress);
    edge_network_guard_stop(loop);
done:
    ev_signal_stop(loop, &reload);
    ev_signal_stop(loop, &interrupt);
    ev_signal_stop(loop, &terminate);
    return exit_code;
}
