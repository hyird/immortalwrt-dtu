#include "edge_app_internal.h"
#include "edge_modbus_gateway_map.h"
#include "edge_syslog.h"
#include "edge_util.h"
#include "edge_ws_handlers.h"
#include "edge_ws_reports.h"
#include "log.h"
#include <stdlib.h>
#include <string.h>

size_t edge_app_sources(
    edge_app *app, const edge_session *replacement_session,
    const edge_runtime_config *replacement_config,
    edge_acquisition_source sources[EDGE_MAX_PLATFORMS]) {
    const size_t count = app->config.platform_count;
    for (size_t index = 0U; index < count; ++index) {
        edge_session *session = &app->sessions[index];
        sources[index].platform_id = session->platform.config->id;
        sources[index].priority = session->platform.config->priority;
        sources[index].bootstrap = session->platform.config->bootstrap;
        sources[index].raw_telemetry = session->identity.raw_telemetry;
        sources[index].external_io = session->identity.external_io;
        sources[index].config = session == replacement_session
                                    ? replacement_config
                                    : &session->platform.runtime_config;
    }
    return count;
}

typedef struct acquisition_plan {
    edge_runtime_config config;
    edge_acquisition *acquisition;
    edge_modbus_gateway *map;
    bool retiring;
} acquisition_plan;

static void advance_commits(edge_app *app);

void edge_app_sync_acquisition_io(edge_app *app) {
    const int fd = edge_acquisition_event_fd(app->acquisition);
    if (!ev_is_active(&app->acquisition_io) || app->acquisition_io.fd != fd) {
        ev_io_stop(app->loop, &app->acquisition_io);
        if (fd >= 0) {
            ev_io_set(&app->acquisition_io, fd, EV_READ);
            ev_io_start(app->loop, &app->acquisition_io);
        }
    }
    const int pid = edge_acquisition_child(app->acquisition);
    if (!ev_is_active(&app->acquisition_child) || app->acquisition_child.pid != pid) {
        ev_child_stop(app->loop, &app->acquisition_child);
        if (pid > 0) {
            ev_child_set(&app->acquisition_child, pid, 0);
            ev_child_start(app->loop, &app->acquisition_child);
        }
    }
    const uint64_t deadline = edge_acquisition_deadline(app->acquisition);
    if (!deadline) {
        ev_timer_stop(app->loop, &app->acquisition_timer);
    } else {
        const uint64_t now = edge_monotonic_ms();
        edge_timer_once(app->loop, &app->acquisition_timer,
                        deadline > now ? (deadline - now) / 1000.0 : 0.0);
    }
}

static void process_acquisition(edge_app *app) {
    edge_acquisition_tick(app->acquisition, edge_monotonic_ms());
    for (size_t i = 0; i < app->config.platform_count; ++i)
        edge_ws_send_dtu_status(&app->sessions[i]);
    advance_commits(app);
    edge_app_sync_acquisition_io(app);
}

static void acquisition_timer(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop;
    (void)events;
    process_acquisition(timer->data);
}

static void acquisition_io(struct ev_loop *loop, ev_io *watcher, int events) {
    (void)loop;
    (void)events;
    process_acquisition(watcher->data);
}

static void acquisition_exit(struct ev_loop *loop, ev_child *child, int events) {
    (void)events;
    ev_child_stop(loop, child);
    process_acquisition(child->data);
}

void edge_app_acquisition_init(edge_app *app) {
    ev_timer_init(&app->acquisition_timer, acquisition_timer, 0.0, 0.0);
    app->acquisition_timer.data = app;
    ev_io_init(&app->acquisition_io, acquisition_io, 0, EV_READ);
    app->acquisition_io.data = app;
    ev_child_init(&app->acquisition_child, acquisition_exit, 0, 0);
    app->acquisition_child.data = app;
}

static bool route_result(void *context, const uint8_t platform_id[16],
                         const iot_edge_v1_CommandResult *result) {
    return edge_gateway_consume_result(context, platform_id, result) ||
           edge_ws_acquisition_callbacks.command(context, platform_id, result);
}

static edge_apply_result prepare(edge_app *app, edge_session *replacement,
                                 acquisition_plan *plan, char *error, size_t error_size) {
    edge_acquisition_source sources[EDGE_MAX_PLATFORMS];
    const size_t count = edge_app_sources(app, replacement, &plan->config, sources);
    edge_acquisition_options options = {
        .callbacks = edge_ws_acquisition_callbacks, .context = app,
        .serial_path = app->config.serial_port, .serial_rs485 = app->config.serial_rs485,
        .external_io_available = app->config.external_io_available,
    };
    options.callbacks.sample = edge_gateway_sample;
    options.callbacks.command = route_result;
    options.callbacks.is_local_command = edge_gateway_owns_result;
    plan->acquisition = edge_acquisition_create(&options);
    if (!plan->acquisition) {
        edge_set_error(error, error_size, "cannot allocate acquisition runtime");
        return EDGE_APPLY_RUNTIME;
    }
    (void)edge_acquisition_set_gateway_enabled(plan->acquisition, app->config.gateway.enabled);
    if (!edge_acquisition_apply_multi(plan->acquisition, sources, count,
                                      edge_monotonic_ms(), error, error_size))
        return EDGE_APPLY_RUNTIME;
    return EDGE_APPLY_OK;
}

static bool prepare_map(void *context, void *reply) {
    edge_app *app = context;
    edge_acquisition_source sources[EDGE_MAX_PLATFORMS];
    const size_t count = edge_app_sources(app, app->commits->session, &app->plan->config, sources);
    edge_modbus_gateway *map = edge_gateway_prepare(sources, count, &app->config.gateway);
    if (!map)
        return false;
    edge_gateway_snapshot_save(reply, map);
    edge_modbus_gateway_free(map);
    return true;
}

static void stop_current(edge_app *app) {
    ev_io_stop(app->loop, &app->acquisition_io);
    for (size_t i = 0; i < app->config.platform_count; ++i)
        edge_ws_close_serial_debug(&app->sessions[i],
                                   "device configuration changed; reopen serial debug");
    edge_modbus_gateway_replace(app->gateway.server, app->gateway.map);
    edge_acquisition_retire(app->acquisition, edge_monotonic_ms());
    edge_gateway_commands_stopped(app);
}

static void abort_plan(edge_app *app, acquisition_plan *plan, bool stopped) {
    /* Both workers borrow their configuration. Release physical I/O first. */
    edge_acquisition_destroy(plan->acquisition);
    edge_modbus_gateway_free(plan->map);
    edge_runtime_config_free(&plan->config);
    if (stopped) {
        char error[128] = {0};
        if (!edge_acquisition_start(app->acquisition, error, sizeof(error)))
            edge_log_write("error", "acquisition", "previous acquisition worker could not restart", error);
        edge_app_sync_acquisition_io(app);
    }
}

/* The worker owns every filesystem mutation, never pointers in the parent.
 * An ordinary rejection has already rolled back; a killed writer needs a
 * separate recovery job before another platform can change the map. */
static bool persist(void *context, void *output) {
    edge_app *app = context;
    const edge_config_commit *commit = app->commits;
    edge_apply_result *result = output;
    edge_map_change change;
    const edge_spool *owner = commit->session ? &commit->session->platform.spool : NULL;
    if (!edge_gateway_publish(app->plan->map, &change, owner)) {
        *result = EDGE_APPLY_GATEWAY;
        return true;
    }
    const bool ok = !commit->session || edge_spool_config_persist(
        &commit->session->platform.spool, commit->revision, commit->digest);
    edge_gateway_finish(change, ok);
    *result = ok ? EDGE_APPLY_OK : EDGE_APPLY_CONFIG;
    return true;
}

static bool recover(void *context, void *output) {
    edge_app *app = context;
    edge_session *session = app->commits->session;
    bool committed = false;
    if (session && !edge_spool_config_recover(&session->platform.spool, &committed))
        return false;
    if (edge_modbus_gateway_dirty(app->plan->map)) {
        if (committed)
            edge_gateway_finish(EDGE_MAP_REPLACED, true);
        else if (session) {
            /* Recovery moved any uncommitted promotion back to staging.
             * A writer killed before publication may not own the backup. */
            if (!edge_gateway_resolve_checkpoint(session->platform.spool.directory, false))
                return false;
        } else if (!edge_gateway_recover()) {
            return false;
        }
    }
    *(edge_apply_result *)output = committed ? EDGE_APPLY_OK : EDGE_APPLY_CONFIG;
    return true;
}

static void activate(edge_app *app, acquisition_plan *plan, const edge_config_commit *commit) {
    edge_acquisition_destroy(app->acquisition);
    app->acquisition = plan->acquisition;
    edge_gateway_activate(&app->gateway, plan->map);
    if (commit->session) {
        edge_platform *platform = &commit->session->platform;
        edge_spool *spool = &platform->spool;
        /* Frozen from validation to completion by edge_app_commit_pending. */
        (void)edge_memory_config_commit(&spool->active_config, &spool->staging_config,
                                        commit->revision, commit->digest);
        edge_runtime_config_free(&platform->runtime_config);
        platform->runtime_config = plan->config;
    }
    edge_acquisition_source sources[EDGE_MAX_PLATFORMS];
    edge_app_sources(app, NULL, NULL, sources);
    edge_acquisition_activate(app->acquisition, sources);
}

bool edge_app_acquisition_busy(const edge_app *app) {
    return app->commit_count != 0;
}

static edge_config_commit *pending_commit(const edge_session *session) {
    for (size_t i = 0; i < session->app->commit_count; ++i)
        if (session->app->commits[i].session == session)
            return &session->app->commits[i];
    return NULL;
}

bool edge_app_commit_pending(const edge_session *session) {
    return pending_commit(session) != NULL;
}

static void complete(edge_app *app, edge_apply_result result, const char *error) {
    const edge_config_commit commit = app->commits[0];
    if (result == EDGE_APPLY_OK)
        activate(app, app->plan, &commit);
    else if (app->plan)
        abort_plan(app, app->plan, app->plan->retiring);
    free(app->plan);
    app->plan = NULL;
    --app->commit_count;
    memmove(app->commits, app->commits + 1, app->commit_count * sizeof(commit));
    if (!commit.session) {
        if (result == EDGE_APPLY_OK) {
            if (!app->stopping) edge_app_ready(app);
        } else {
            edge_syslog(LOG_ERR, "acquisition or gateway initialization rejected: %s", error);
            edge_log_local_fault(NULL, NULL, 0U, EDGE_LOCAL_FAULT_CONFIG, 6U);
            ev_break(app->loop, EVBREAK_ALL);
        }
        return;
    }
    edge_session *session = commit.session;
    edge_app_status_changed(app);
    if (session->identity.enrolled && session->identity.epoch == commit.epoch &&
        session->connection_generation == commit.connection_generation)
        edge_ws_config_complete(session, commit.revision, result, error);
    else if (result == EDGE_APPLY_OK)
        edge_ws_config_applied(session);
}

static void resume_commits(edge_app *app) {
    advance_commits(app);
    if (app->acquisition) edge_app_sync_acquisition_io(app);
}

static void recovered(void *context, bool ok, const void *reply) {
    edge_app *app = context;
    if (!ok) {
        /* Do not run either configuration against an indeterminate map. */
        edge_syslog(LOG_ERR, "cannot recover interrupted configuration publication");
        ev_break(app->loop, EVBREAK_ALL);
        return;
    }
    const edge_apply_result result = *(const edge_apply_result *)reply;
    complete(app, result, result == EDGE_APPLY_GATEWAY ? "cannot persist gateway address map"
                                                      : "configuration publication failed");
    resume_commits(app);
}

static void published(void *context, bool ok, const void *reply) {
    edge_app *app = context;
    if (ok || !edge_task_start(app->loop, &app->publication, "edge-undo", 5.,
                               recover, recovered, app, sizeof(edge_apply_result)))
        recovered(app, ok, reply);
}

static void map_ready(void *context, bool ok, const void *reply) {
    edge_app *app = context;
    if (ok) app->plan->map = edge_gateway_snapshot_load(reply);
    if (!app->plan->map)
        complete(app, EDGE_APPLY_GATEWAY, "gateway map unavailable, full, or listener port conflicts");
    else if (app->acquisition && !edge_acquisition_begin_swap(app->acquisition, edge_monotonic_ms()))
        complete(app, EDGE_APPLY_IO_BUSY, "acquisition worker busy");
    resume_commits(app);
}

/* One staged snapshot per platform, one physical owner. Never build a map
 * against an unpublished predecessor. The first plan has no replacement. */
static void advance_commits(edge_app *app) {
    while (app->commit_count && !app->stopping && !edge_task_active(&app->publication)) {
        edge_session *session = app->commits->session;
        char error[256] = "cannot allocate acquisition plan";
        if (!app->plan) {
            app->plan = calloc(1, sizeof(*app->plan));
            if (!app->plan) {
                complete(app, EDGE_APPLY_RUNTIME, error);
                continue;
            }
            if (session && !edge_runtime_config_load(&app->plan->config, &session->platform.spool.staging_config,
                                                     error, sizeof(error))) {
                complete(app, EDGE_APPLY_CONFIG, error);
                continue;
            }
            const edge_apply_result result = prepare(app, session, app->plan, error, sizeof(error));
            if (result != EDGE_APPLY_OK) {
                complete(app, result, error);
                continue;
            }
            if (app->config.gateway.enabled) {
                if (edge_task_start(app->loop, &app->publication, "edge-map", 5., prepare_map,
                                    map_ready, app, sizeof(edge_gateway_snapshot)))
                    return;
                complete(app, EDGE_APPLY_GATEWAY, "cannot prepare gateway map");
                continue;
            }
            if (session && !edge_acquisition_begin_swap(app->acquisition, edge_monotonic_ms())) {
                complete(app, EDGE_APPLY_IO_BUSY, "acquisition worker busy");
                continue;
            }
        }
        if (session && !app->plan->retiring) {
            if (edge_acquisition_draining(app->acquisition))
                return;
            if (!edge_acquisition_drained(app->acquisition)) {
                complete(app, EDGE_APPLY_IO_BUSY, "acquisition results have not been queued");
                continue;
            }
            stop_current(app);
            app->plan->retiring = true;
        }
        if (app->acquisition && edge_acquisition_child(app->acquisition))
            return;
        if (!edge_acquisition_stage(app->plan->acquisition, error, sizeof(error))) {
            complete(app, EDGE_APPLY_RUNTIME, error);
            continue;
        }
        if (!session && !edge_modbus_gateway_dirty(app->plan->map)) {
            complete(app, EDGE_APPLY_OK, NULL);
            continue;
        }
        if (edge_task_start(app->loop, &app->publication, "edge-publish", 10., persist,
                            published, app, sizeof(edge_apply_result)))
            return;
        complete(app, EDGE_APPLY_CONFIG, "cannot start configuration publication");
    }
}

void edge_app_acquisition_start(edge_app *app) {
    app->commit_count = 1;
    advance_commits(app);
}

edge_apply_result edge_app_apply(edge_app *app, edge_session *replacement,
                                 uint64_t revision, const uint8_t digest[32],
                                 char *error, size_t error_size) {
    edge_config_commit *commit = pending_commit(replacement);
    if (commit && commit->revision == revision && !memcmp(commit->digest, digest, 32U)) {
        /* Only the receipt moves to the new connection. Never restart a writer. */
        commit->epoch = replacement->identity.epoch;
        commit->connection_generation = replacement->connection_generation;
        return EDGE_APPLY_PENDING;
    }
    if (app->stopping || edge_gateway_busy(app) || commit) {
        edge_set_error(error, error_size, "configuration change in progress");
        return EDGE_APPLY_IO_BUSY;
    }
    if (!edge_spool_config_valid(&replacement->platform.spool, revision, digest)) {
        edge_set_error(error, error_size, "configuration digest or item count failed");
        return EDGE_APPLY_CONFIG;
    }
    commit = &app->commits[app->commit_count++];
    commit->session = replacement;
    commit->epoch = replacement->identity.epoch;
    commit->connection_generation = replacement->connection_generation;
    commit->revision = revision;
    memcpy(commit->digest, digest, sizeof(commit->digest));
    if (app->commit_count == 1)
        resume_commits(app);
    return EDGE_APPLY_PENDING;
}

void edge_app_acquisition_close(edge_app *app) {
    edge_task_cancel(app->loop, &app->publication);
    ev_child_stop(app->loop, &app->acquisition_child);
    ev_timer_stop(app->loop, &app->acquisition_timer);
    ev_io_stop(app->loop, &app->acquisition_io);
    if (app->plan) {
        abort_plan(app, app->plan, false);
        free(app->plan);
    }
    edge_acquisition_destroy(app->acquisition);
}
