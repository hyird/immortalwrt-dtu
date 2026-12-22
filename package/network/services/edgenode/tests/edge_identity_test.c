/* Exercise the real main-loop reload, with config storage and sessions stubbed. */
#include <assert.h>

#include "edge_app.h"
#include "log.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <ev.h>
#include <unistd.h>
#include "edge_network_internal.h"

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

static unsigned loads, starts, stops, progress;
static unsigned unavailable_reads;
static bool initially_ready, remain_empty, await_rename;

static void publish_identity(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop; (void)timer; (void)events;
    assert(loads == 2 && starts == 0);
    await_rename = false;
    FILE *file = fopen("edgenode.new", "w");
    assert(file && fclose(file) == 0 && rename("edgenode.new", "edgenode") == 0);
}
static struct ev_timer finish;

bool edge_config_load(edge_app_config *config, char *error, size_t error_size) {
    (void)error;
    (void)error_size;
    memset(config, 0, sizeof(*config));
    ++loads;
    if (!initially_ready && loads > 1 && loads <= unavailable_reads + 1)
        return false;
    if (initially_ready || (!remain_empty && !await_rename && loads > unavailable_reads + 1))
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
    (void)timer;
    (void)events;
    if (remain_empty)
        raise(SIGTERM);
    else
        ev_break(loop, EVBREAK_ALL);
}

void edge_app_start(edge_app *app) {
    ++starts;
    assert(app->config.platform_count == 2);
    assert(app->config.platforms[0].id[0] == 1);
    assert(app->config.platforms[1].id[0] == 2);
    assert(app->config.imei[0]);
    ev_timer_init(&finish, finish_loop, .1, 0);
    ev_timer_start(app->loop, &finish);
}

void edge_app_destroy(edge_app *app) {
    ++stops;
    ev_timer_stop(app->loop, &finish);
}

void edge_process_report_progress(void) {
    ++progress;
}

void edge_log_local_fault(const uint8_t platform_id[16], const uint8_t device_id[16],
                          unsigned protocol, edge_local_fault fault, unsigned reason) {
    (void)platform_id; (void)device_id; (void)protocol; (void)fault; (void)reason;
    assert(!"unexpected startup fault");
}

int main(void) {
    char *argv[] = {"edgenode", NULL};
    char directory[] = "/tmp/edge-identity-XXXXXX";
    assert(mkdtemp(directory) && chdir(directory) == 0);
    ev_timer publish;
    await_rename = true;
    ev_timer_init(&publish, publish_identity, .05, 0);
    ev_timer_start(EV_DEFAULT, &publish);
    assert(edgenode_main(1, argv) == 0);
    assert(loads == 4 && starts == 1 && stops == 1 && !guard_active);
    assert(unlink("edgenode") == 0);
    loads = starts = stops = 0;
    assert(edgenode_main(1, argv) == 0);
    assert(loads == 3 && starts == 1 && stops == 1 && progress >= 2);

    loads = starts = stops = 0;
    unavailable_reads = 1;
    assert(edgenode_main(1, argv) == 0);
    assert(loads == 4 && starts == 1 && stops == 1);

    loads = starts = stops = 0;
    initially_ready = true;
    assert(edgenode_main(1, argv) == 0);
    assert(loads == 1 && starts == 1 && stops == 1);

    loads = starts = stops = 0;
    initially_ready = false;
    remain_empty = true;
    unavailable_reads = 0;
    progress = 0;
    ev_timer_init(&finish, finish_loop, 1.2, 0);
    ev_timer_start(EV_DEFAULT, &finish);
    assert(edgenode_main(1, argv) == 0);
    ev_timer_stop(EV_DEFAULT, &finish);
    assert(loads == 2 && starts == 0 && stops == 0 && progress >= 2);
    assert(chdir("/") == 0 && rmdir(directory) == 0);
    puts("delayed identity, transient config error, existing identity and stoppable waiting passed");
    return 0;
}
