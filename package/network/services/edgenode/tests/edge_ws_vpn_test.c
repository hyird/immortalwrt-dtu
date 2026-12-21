#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <string.h>
#include <sys/random.h>
#include <unistd.h>

static bool entropy_unavailable;
static bool interrupt_key_write, compete_for_key;
static const char competing_key[] =
    "080102030405060708090a0b0c0d0e0f"
    "101112131415161718191a1b1c1d1e40";

static ssize_t fixture_random(void *output, size_t size, unsigned flags) {
    if (entropy_unavailable) {
        /* A blocking caller would stall the consumer rather than fail safely. */
        if (!(flags & GRND_NONBLOCK))
            sleep(5);
        errno = EAGAIN;
        return -1;
    }
    return getrandom(output, size, flags);
}

static ssize_t fixture_key_write(int fd, const void *data, size_t size) {
    if (interrupt_key_write) {
        assert(write(fd, data, 1) == 1);
        _exit(75);
    }
    if (compete_for_key) {
        int winner = open("competing.key", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        assert(winner >= 0);
        assert(write(winner, competing_key, sizeof(competing_key) - 1U) ==
               (ssize_t)(sizeof(competing_key) - 1U));
        assert(close(winner) == 0);
        compete_for_key = false;
    }
    return write(fd, data, size);
}
#define getrandom fixture_random
#define write fixture_key_write
#define EDGE_VPN_KEY_DIRECTORY "."
#include "../src/edge_vpn.c"
#undef getrandom
#undef write
#undef safe_copy
#undef bytes_to_hex

static bool delay_cleanup, require_cleanup;
static bool network_pending, firmware_pending;
bool edge_network_pending(void) { return network_pending; }
bool edge_firmware_active(void) { return firmware_pending; }
bool edge_firmware_lock_active(void) { return firmware_pending; }
static bool fixture_recover(void) {
    const char *path = delay_cleanup ? "cleanup-finished" :
        require_cleanup && access("cleanup-finished", F_OK) != 0 ? "too-early" : NULL;
    if (path) {
        int fd = open(path, O_WRONLY | O_CREAT, 0600);
        assert(fd >= 0);
        close(fd);
    }
    return true;
}
static void fixture_close_fds(int keep_fd) {
    edge_process_close_inherited_fds(keep_fd);
    if (delay_cleanup)
        usleep(400000U); /* Old cleanup has not acquired the mutation lock yet. */
}
static bool fixture_capability(edge_vpn_session *session, iot_edge_v1_VpnCapabilities *capability) {
    (void)session;
    capability->supports_vpn = true;
    strcpy(capability->public_key, "cached-key");
    return true;
}
static bool fixture_refresh(edge_vpn_session *session) {
    session->traffic.upload += 3;
    return true;
}
static void fixture_shutdown(edge_vpn_session *session) {
    session->enabled = false;
    session->traffic.primed = false;
}
static edge_vpn_result fixture_apply(edge_vpn_session *session,
                           const iot_edge_v1_VpnConfigRequest *request,
                           char *error, size_t capacity) {
    if (request->config_version < session->applied_version)
        return edge_vpn_apply(session, request, error, capacity);
    const char *command = request->config_version == 2 ?
        "echo started > blocked; sleep 1; touch escaped" : "sleep .25";
    const char *const argv[] = {"sh", "-c", command, NULL};
    if (vpn_run(argv, -1, -1, 10000U) != 0)
        return EDGE_VPN_FAILED;
    session->enabled = request->enabled;
    session->applied_version = request->config_version;
    session->traffic.upload += 10;
    session->traffic.download += 20;
    return EDGE_VPN_APPLIED;
}
#define EDGE_VPN_JOB_LOCK "vpn-job.lock"
#define EDGE_VPN_JOB_DIRECTORY "."
#define edge_process_close_inherited_fds fixture_close_fds
#define edge_vpn_recover_resources fixture_recover
#define edge_vpn_collect_capability fixture_capability
#define edge_vpn_refresh fixture_refresh
#define edge_vpn_shutdown fixture_shutdown
#define edge_vpn_apply fixture_apply
#include "../src/edge_ws_vpn.c"
#undef edge_process_close_inherited_fds
#undef edge_vpn_recover_resources
#undef edge_vpn_collect_capability
#undef edge_vpn_refresh
#undef edge_vpn_shutdown
#undef edge_vpn_apply

static edge_app *fixture_app;
static unsigned completed[2], timed_out, rejected, ticks;
static bool ack_during_job;
void edge_ws_vpn_completed(edge_session *session,
                           const iot_edge_v1_VpnConfigRequest *request,
                           edge_vpn_result result, const char *error) {
    size_t slot = (size_t)(session - session->app->sessions);
    if (result != EDGE_VPN_APPLIED && slot == 0) {
        assert(result == EDGE_VPN_FAILED && request->config_version == 2 && strstr(error, "timed out or exited"));
        ++timed_out;
    } else if (result != EDGE_VPN_APPLIED) {
        assert(result == EDGE_VPN_STALE && request->config_version == 1 && strstr(error, "stale"));
        ++rejected;
    }
    ++completed[slot];
}
void edge_ws_vpn_capability_ready(edge_session *session) {
    assert(session->vpn_capability.supports_vpn);
}
static void business_tick(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop; (void)events;
    edge_app *app = timer->data;
    ++ticks;
    edge_ws_vpn_worker *worker = app->vpn_worker;
    if (!worker || worker->pid <= 0 || worker->job != VPN_APPLY)
        return;
    assert(edge_ws_vpn_mutating(app));
    if (worker->pending[worker->slot].request.config_version == 2 && access("blocked", F_OK) == 0)
        worker->deadline = 0; /* Inject elapsed deadline without waiting 60 seconds. */
    if (ack_during_job && worker->slot == 0) {
        edge_vpn_ack(&app->sessions[0].vpn, 1);
        ack_during_job = false;
    }
}
static void run_until(struct ev_loop *loop, bool (*done)(void)) {
    const double deadline = ev_time() + 8;
    while (!done() && ev_time() < deadline) {
        ev_run(loop, EVRUN_NOWAIT);
        usleep(1000);
    }
    assert(done());
}
static bool first_done(void) { return completed[0] >= 1; }
static bool timeout_done(void) { return timed_out == 1; }
static bool second_done(void) { return completed[1] >= 1; }
static bool restored_done(void) {
    return rejected == 1 && fixture_app->sessions[0].vpn.enabled &&
           fixture_app->sessions[1].vpn.enabled;
}
static bool reconnected_done(void) { return completed[1] >= 3; }
static iot_edge_v1_VpnConfigRequest request(unsigned version) {
    iot_edge_v1_VpnConfigRequest value = iot_edge_v1_VpnConfigRequest_init_zero;
    value.request_id.size = 16;
    value.request_id.bytes[0] = (uint8_t)version;
    value.config_version = version;
    value.enabled = true;
    return value;
}
static bool generation_done(void) { return completed[1] >= 4; }

static void assert_key_file(const char *path, const char *expected) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    assert(fd >= 0);
    struct stat info;
    assert(fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && (info.st_mode & 0777) == 0600);
    char contents[65];
    assert(read(fd, contents, sizeof(contents)) == 64);
    assert(memcmp(contents, expected, 64) == 0);
    assert(close(fd) == 0);
}

static void test_key_publication(void) {
    char key[65];
    entropy_unavailable = true;
    uint64_t started = edge_monotonic_ms();
    assert(!load_or_create_private_key("private.key", key));
    assert(edge_monotonic_ms() - started < 1000U && access("private.key", F_OK) != 0);
    entropy_unavailable = false;

    assert(mkdir("interrupted", 0700) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        interrupt_key_write = true;
        (void)load_or_create_private_key("interrupted/private.key", key);
        _exit(1);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 75);
    assert(access("interrupted/private.key", F_OK) != 0);
    assert(load_or_create_private_key("interrupted/private.key", key));
    uint8_t decoded[32];
    assert(hex_to_bytes(key, decoded, sizeof(decoded)));
    assert((decoded[0] & 7U) == 0 && (decoded[31] & 192U) == 64U);
    assert_key_file("interrupted/private.key", key);

    compete_for_key = true;
    assert(load_or_create_private_key("competing.key", key));
    assert(strcmp(key, competing_key) == 0);
    assert_key_file("competing.key", competing_key);
    entropy_unavailable = true;
    assert(load_or_create_private_key("competing.key", key));
    assert(strcmp(key, competing_key) == 0);
    entropy_unavailable = false;
    assert(unlink("competing.key") == 0);

    DIR *entries = opendir("interrupted");
    assert(entries);
    struct dirent *entry;
    while ((entry = readdir(entries)) != NULL)
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
            assert(unlinkat(dirfd(entries), entry->d_name, 0) == 0);
    assert(closedir(entries) == 0 && rmdir("interrupted") == 0);
}

int main(void) {
    char directory[] = "/tmp/edgenode-vpn-isolation-XXXXXX";
    assert(mkdtemp(directory));
    int original = open(".", O_RDONLY | O_DIRECTORY);
    assert(original >= 0 && chdir(directory) == 0);
    test_key_publication();

    edge_app *app = calloc(1, sizeof(*app));
    assert(app);
    fixture_app = app;
    edge_app_config config = {.platform_count = 2};
    app->config = &config;
    app->loop = ev_default_loop(0);
    for (size_t i = 0; i < 2; ++i) {
        app->sessions[i].app = app;
        app->sessions[i].enrolled = true;
        app->sessions[i].session_epoch = 1;
        uint8_t id[16] = {(uint8_t)(i + 1)};
        assert(edge_vpn_init(&app->sessions[i].vpn, id, i));
    }
    edge_vpn_session *vpn = &app->sessions[0].vpn;
    vpn->traffic.upload = 100;
    vpn->traffic.download = 200;
    iot_edge_v1_TcpTraffic sample;
    assert(edge_vpn_sample(vpn, edge_monotonic_ms(), &sample) && sample.sample_id == 1);
    ack_during_job = true;
    ev_timer business;
    ev_timer_init(&business, business_tick, 0, .01);
    business.data = app;
    ev_timer_start(app->loop, &business);
    iot_edge_v1_VpnConfigRequest a = request(1);
    assert(edge_ws_vpn_submit(&app->sessions[0], &a));
    assert(!edge_ws_vpn_submit(&app->sessions[0], &a));
    network_pending = true;
    double queued_until = ev_time() + .2;
    while (ev_time() < queued_until) {
        ev_run(app->loop, EVRUN_NOWAIT);
        usleep(1000);
    }
    assert(!completed[0] && !edge_ws_vpn_mutating(app));
    network_pending = false;
    firmware_pending = true;
    queued_until = ev_time() + .2;
    while (ev_time() < queued_until) {
        ev_run(app->loop, EVRUN_NOWAIT);
        usleep(1000);
    }
    assert(!completed[0] && !edge_ws_vpn_mutating(app));
    firmware_pending = false;
    run_until(app->loop, first_done);
    assert(ticks >= 10 && !ack_during_job);
    assert(vpn->traffic.ack_upload == 100 && vpn->traffic.ack_download == 200);
    assert(edge_vpn_sample(vpn, edge_monotonic_ms(), &sample));
    assert(sample.upload_bytes == 10 && sample.download_bytes == 20);

    iot_edge_v1_VpnConfigRequest b = request(3);
    assert(edge_ws_vpn_submit(&app->sessions[1], &b));
    run_until(app->loop, second_done);
    assert(app->sessions[1].vpn.enabled && app->sessions[1].vpn.applied_version == 3);

    /* A timeout tears both tunnels down. B's pending stale update must get
     * one rejection while both last working configurations are restored. */
    a = request(2);
    assert(edge_ws_vpn_submit(&app->sessions[0], &a));
    run_until(app->loop, timeout_done);
    b = request(1);
    assert(edge_ws_vpn_submit(&app->sessions[1], &b));
    run_until(app->loop, restored_done);
    assert(access("escaped", F_OK) != 0);
    assert(vpn->applied_version == 1 && app->sessions[1].vpn.applied_version == 3);
    assert(completed[0] == 2 && completed[1] == 2);

    /* A previous connection's queued request must not be applied after disconnect. */
    b = request(4);
    assert(edge_ws_vpn_submit(&app->sessions[1], &b));
    edge_ws_vpn_disconnect(&app->sessions[1]);
    app->sessions[1].session_epoch = 2;
    b = request(5);
    assert(edge_ws_vpn_submit(&app->sessions[1], &b));
    run_until(app->loop, reconnected_done);
    assert(app->sessions[1].vpn.applied_version == 5 && completed[1] == 3);
    delay_cleanup = true;
    edge_ws_vpn_stop(app);
    delay_cleanup = false;
    require_cleanup = true;
    b = request(6);
    assert(edge_ws_vpn_submit(&app->sessions[1], &b));
    run_until(app->loop, generation_done);
    assert(access("too-early", F_OK) != 0 && access("cleanup-finished", F_OK) == 0);
    ev_timer_stop(app->loop, &business);
    edge_ws_vpn_stop(app);
    double deadline = ev_time() + 3;
    while (ev_run(app->loop, EVRUN_NOWAIT) && ev_time() < deadline)
        usleep(1000);
    assert(!ev_run(app->loop, EVRUN_NOWAIT));
    ev_loop_destroy(app->loop);
    free(app);
    assert(unlink("blocked") == 0 && unlink("vpn-job.lock") == 0);
    assert(unlink("vpn-cleanup.lock") == 0 && unlink("cleanup-finished") == 0);
    assert(fchdir(original) == 0);
    close(original);
    assert(rmdir(directory) == 0);
    puts("VPN job isolation, ACK merge, recovery and atomic key publication passed");
    return 0;
}
