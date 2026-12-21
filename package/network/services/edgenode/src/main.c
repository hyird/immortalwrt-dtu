#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>

#include <ev.h>

#include "edge_config.h"
#include "edge_modem.h"
#include "edge_process.h"
#include "edge_app.h"
#include "log.h"

static bool reload_requested;

static void signal_received(struct ev_loop *loop, ev_signal *watcher, int events) {
    (void)events;
    reload_requested = watcher->signum == SIGHUP;
    ev_break(loop, EVBREAK_ALL);
}

static void identity_ready(struct ev_loop *loop, ev_timer *watcher, int events) {
    (void)watcher;
    (void)events;
    edge_app_config candidate;
    char error[256];
    edge_process_report_progress();
    /* 4GINFO persists the identity asynchronously. Read it again before
     * starting any platform session, without blocking the init service. */
    if (!edge_config_load(&candidate, error, sizeof(error)) || !candidate.imei[0])
        return;
    syslog(LOG_INFO, "modem identity is ready; loading configuration");
    reload_requested = true;
    ev_break(loop, EVBREAK_ALL);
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
            ev_timer identity;
            syslog(LOG_INFO, "waiting for modem IMEI before starting platform sessions");
            edge_process_report_progress();
            ev_timer_init(&identity, identity_ready, 1.0, 1.0);
            ev_timer_start(loop, &identity);
            ev_run(loop, 0);
            ev_timer_stop(loop, &identity);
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

    ev_signal_stop(loop, &reload);
    ev_signal_stop(loop, &interrupt);
    ev_signal_stop(loop, &terminate);
    closelog();
    return exit_code;
}
