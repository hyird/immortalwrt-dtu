/* Exercise the real main-loop reload, with config storage and sessions stubbed. */
#include <assert.h>

#include "edge_app.h"
#include "log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <ev.h>
#include <sys/mman.h>
#include <unistd.h>
#include "edge_network_internal.h"
#include "edge_util.h"

int edgenode_main(int argc, char **argv);
struct edge_app {
    struct ev_loop *loop;
    edge_app_config config;
};

static bool guard_active;
bool edge_network_guard_start(struct ev_loop *loop) {
    assert(loop && !guard_active);
    return guard_active = true;
}
void edge_network_guard_stop(struct ev_loop *loop) {
    assert(loop && guard_active);
    guard_active = false;
}

typedef enum {
    READY, DELAYED, RENAME, RETRY, EMPTY, RELOAD, INTERRUPT, STALLED, REJECTED
} scenario;

static scenario current;
static pid_t service;
static unsigned starts, stops, progress, faults;
static struct {
    unsigned loads;
    uint64_t at[4];
} *history;

bool edge_config_load(edge_app_config *config, char *error, size_t error_size) {
    assert(getpid() != service && guard_active);
    const unsigned load = ++history->loads;
    assert(load <= 4);
    history->at[load - 1] = edge_monotonic_ms();
    memset(config, 0, sizeof(*config));
    if (current == STALLED || current == INTERRUPT || (current == RELOAD && load == 2)) {
        /* Stop/reload must be processed even while UCI holds the worker. */
        if (current != STALLED)
            assert(kill(service, current == INTERRUPT ? SIGINT : SIGHUP) == 0);
        pause();
        abort();
    }
    if (current == REJECTED || (current == RETRY && (load == 2 || load == 3))) {
        snprintf(error, error_size, "config unavailable");
        return false;
    }
    if (current == RENAME && load == 2) {
        /* Publish after subscription but before returning a stale empty snapshot. */
        FILE *file = fopen("edgenode.new", "w");
        assert(file && fclose(file) == 0 && rename("edgenode.new", "edgenode") == 0);
        return true;
    }
    if (current == READY || current == RELOAD || (current != EMPTY && load > 1))
        strcpy(config->imei, "490154203237518");
    config->platform_count = 2;
    config->platforms[0].id[0] = 1;
    config->platforms[1].id[0] = 2;
    return true;
}

edge_app *edge_app_create(struct ev_loop *loop, const edge_app_config *config) {
    static edge_app app;
    app.loop = loop;
    app.config = *config;
    return &app;
}

static void finish_loop(struct ev_loop *loop, struct ev_timer *timer, int events) {
    (void)loop;
    (void)timer;
    (void)events;
    assert(raise(SIGTERM) == 0);
}

void edge_app_start(edge_app *app) {
    ++starts;
    assert(app->config.platform_count == 2);
    assert(app->config.platforms[0].id[0] == 1);
    assert(app->config.platforms[1].id[0] == 2);
    assert(app->config.imei[0]);
    assert(getpid() == service && guard_active);
    assert(raise(current == RELOAD && starts == 1 ? SIGHUP : SIGTERM) == 0);
}

bool edge_app_draining(edge_app *app) {
    assert(app->loop == EV_DEFAULT && guard_active);
    return false;
}

void edge_app_destroy(edge_app *app) {
    assert(app->loop == EV_DEFAULT && guard_active);
    ++stops;
}

void __wrap_edge_process_report_progress(void) {
    assert(getpid() == service && guard_active);
    ++progress;
}

void edge_log_local_fault(const uint8_t platform_id[16], const uint8_t device_id[16],
                          unsigned protocol, edge_local_fault fault, unsigned reason) {
    (void)platform_id; (void)device_id; (void)protocol;
    assert(fault == EDGE_LOCAL_FAULT_CONFIG && reason == 3U);
    ++faults;
}

static void run_case(scenario test, unsigned loads, unsigned sessions) {
    char *argv[] = {"edgenode", NULL};
    const bool rejected = test == STALLED || test == REJECTED;
    current = test;
    memset(history, 0, sizeof(*history));
    starts = stops = progress = faults = 0;
    assert(edgenode_main(1, argv) == (rejected ? EXIT_FAILURE : EXIT_SUCCESS));
    assert(!guard_active && progress && faults == (unsigned)rejected);
    assert(history->loads == loads && starts == sessions && stops == sessions);
}

int main(void) {
    char directory[] = "/tmp/edge-identity-XXXXXX";
    assert(mkdtemp(directory) && chdir(directory) == 0);
    service = getpid();
    history = mmap(NULL, sizeof(*history), PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(history != MAP_FAILED);
    run_case(RENAME, 3, 1);
    assert(unlink("edgenode") == 0);
    run_case(DELAYED, 2, 1);
    run_case(RETRY, 4, 1);
    /* Two failed reads without events: 1s, then 2s rather than fixed polling. */
    assert(history->at[2] >= history->at[1] + 900U);
    assert(history->at[3] >= history->at[2] + 1900U);
    run_case(READY, 1, 1);
    run_case(RELOAD, 3, 2);
    run_case(INTERRUPT, 1, 0);
    run_case(REJECTED, 1, 0);
    run_case(STALLED, 1, 0);

    ev_timer finish;
    ev_timer_init(&finish, finish_loop, 1.2, 0);
    ev_timer_start(EV_DEFAULT, &finish);
    run_case(EMPTY, 2, 0);
    ev_timer_stop(EV_DEFAULT, &finish);
    assert(munmap(history, sizeof(*history)) == 0);
    assert(chdir("/") == 0 && rmdir(directory) == 0);
    puts("identity events, read backoff, supervised startup and reload passed");
    return 0;
}
