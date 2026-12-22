#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <sys/inotify.h>
#include <unistd.h>

#include <ev.h>

#include "edge_config.h"
#include "edge_network_internal.h"
#include "edge_process.h"
#include "edge_app.h"
#include "log.h"

static bool reload_requested;

static void signal_received(struct ev_loop *loop, ev_signal *watcher, int events) {
    (void)events;
    reload_requested = watcher->signum == SIGHUP;
    ev_break(loop, EVBREAK_ALL);
}

#ifndef EDGE_IDENTITY_DIRECTORY
#define EDGE_IDENTITY_DIRECTORY "/etc/config"
#endif

static void identity_ready(struct ev_loop *loop, ev_timer *watcher, int events) {
    (void)events;
    edge_app_config candidate;
    char error[256];
    edge_process_report_progress();
    if (!edge_config_load(&candidate, error, sizeof(error))) {
        /* A transient UCI failure need not produce another filesystem event. */
        ev_timer_set(watcher, 1., 0.);
        ev_timer_start(loop, watcher);
    } else if (candidate.imei[0]) {
        reload_requested = true;
        ev_break(loop, EVBREAK_ALL);
    }
}

static void identity_changed(struct ev_loop *loop, ev_io *io, int events) {
    (void)events;
    union { struct inotify_event align; char bytes[4096]; } buffer;
    const ssize_t size = read(io->fd, buffer.bytes, sizeof(buffer.bytes));
    for (ssize_t n = 0; n < size;) {
        const struct inotify_event *event = (const void *)(buffer.bytes + n);
        n += sizeof(*event) + event->len;
        if ((event->mask & IN_Q_OVERFLOW) || (event->len && !strcmp(event->name, "edgenode"))) {
            ev_timer *check = io->data;
            ev_timer_stop(loop, check);
            ev_timer_set(check, 0., 0.);
            ev_timer_start(loop, check);
            break;
        }
    }
}

static void waiting_progress(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop;
    (void)timer;
    (void)events;
    edge_process_report_progress();
}

static bool wait_for_identity(struct ev_loop *loop) {
    const int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0)
        return false;
    if (inotify_add_watch(fd, EDGE_IDENTITY_DIRECTORY, IN_CLOSE_WRITE | IN_MOVED_TO) < 0) {
        close(fd);
        return false;
    }
    ev_io changes;
    ev_timer check, progress;
    ev_io_init(&changes, identity_changed, fd, EV_READ);
    changes.data = &check;
    ev_io_start(loop, &changes);
    /* Close the load/subscribe race before waiting for 4GINFO's UCI rename. */
    ev_timer_init(&check, identity_ready, 0., 0.);
    ev_timer_start(loop, &check);
    ev_timer_init(&progress, waiting_progress, 0., 30.);
    ev_timer_start(loop, &progress);
    ev_run(loop, 0);
    ev_timer_stop(loop, &progress);
    ev_timer_stop(loop, &check);
    ev_io_stop(loop, &changes);
    close(fd);
    return true;
}

int main(int argc, char **argv) {
    if (argc != 1) {
        fprintf(stderr, "usage: %s\n", argv[0]);
        return EXIT_FAILURE;
    }

    openlog("edgenode", LOG_PID, LOG_DAEMON);
    struct ev_loop *loop = EV_DEFAULT;
    if (loop == NULL) {
        syslog(LOG_ERR, "cannot create event loop");
        edge_log_local_fault(NULL, NULL, 0U, EDGE_LOCAL_FAULT_CONFIG, 1U);
        return EXIT_FAILURE;
    }

    ev_signal terminate;
    ev_signal interrupt;
    ev_signal reload;
    ev_signal_init(&terminate, signal_received, SIGTERM);
    ev_signal_init(&interrupt, signal_received, SIGINT);
    ev_signal_init(&reload, signal_received, SIGHUP);
    ev_signal_start(loop, &terminate);
    ev_signal_start(loop, &interrupt);
    ev_signal_start(loop, &reload);

    int exit_code = EXIT_SUCCESS;
    if (!edge_network_guard_start(loop)) {
        syslog(LOG_ERR, "cannot supervise network rollback");
        exit_code = EXIT_FAILURE;
        goto done;
    }
    do {
        reload_requested = false;
        edge_app_config config;
        char error[256];
        if (!edge_config_load(&config, error, sizeof(error))) {
            syslog(LOG_ERR, "configuration rejected: %s", error);
            edge_log_local_fault(NULL, NULL, 0U, EDGE_LOCAL_FAULT_CONFIG, 3U);
            exit_code = EXIT_FAILURE;
            break;
        }
        if (!config.imei[0]) {
            syslog(LOG_INFO, "waiting for modem IMEI before starting platform sessions");
            if (!wait_for_identity(loop)) {
                syslog(LOG_ERR, "cannot watch modem identity");
                exit_code = EXIT_FAILURE;
                break;
            }
            if (reload_requested)
                continue;
            break;
        }
        edge_app *app = edge_app_create(loop, &config);
        if (!app) {
            syslog(LOG_ERR, "cannot initialize platform sessions");
            edge_log_local_fault(NULL, NULL, 0U, EDGE_LOCAL_FAULT_CONFIG, 4U);
            exit_code = EXIT_FAILURE;
            break;
        }
        syslog(LOG_INFO, "starting IMEI %s with %u platform session(s)", config.imei,
               (unsigned)config.platform_count);
        edge_app_start(app);
        ev_run(loop, 0);
        edge_app_destroy(app);
    } while (reload_requested);

    edge_network_guard_stop(loop);
done:
    ev_signal_stop(loop, &reload);
    ev_signal_stop(loop, &interrupt);
    ev_signal_stop(loop, &terminate);
    closelog();
    return exit_code;
}
