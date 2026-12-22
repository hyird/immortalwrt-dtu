#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "edge_app_internal.h"
#include "edge_firmware.h"
#include "edge_firmware_internal.h"
#include "edge_network.h"
#include "edge_process.h"
#include "edge_util.h"
#include "edge_vpn_internal.h"
#include "edge_ws_system.h"

ssize_t __real_getrandom(void *output, size_t size, unsigned flags);
ssize_t __real_write(int fd, const void *data, size_t size);
void __real_edge_process_close_inherited_fds(int keep_fd);
edge_vpn_result __real_edge_vpn_apply(edge_vpn_session *session,
                                      const iot_edge_v1_VpnConfigRequest *request,
                                      char *error, size_t capacity);

static unsigned advance_sec;
int __real_clock_gettime(clockid_t clock, struct timespec *value);
int __wrap_clock_gettime(clockid_t clock, struct timespec *value) {
    int result = __real_clock_gettime(clock, value);
    if (!result && clock == CLOCK_MONOTONIC)
        value->tv_sec += advance_sec;
    return result;
}

static struct {
    unsigned recover, capability;
} *attempts;
static bool stall_sample;

static bool entropy_unavailable;
static bool interrupt_key_write, compete_for_key;
static const char competing_key[] =
    "080102030405060708090a0b0c0d0e0f"
    "101112131415161718191a1b1c1d1e40";

ssize_t __wrap_getrandom(void *output, size_t size, unsigned flags) {
    if (entropy_unavailable) {
        /* A blocking caller would stall the consumer rather than fail safely. */
        if (!(flags & GRND_NONBLOCK))
            sleep(5);
        errno = EAGAIN;
        return -1;
    }
    return __real_getrandom(output, size, flags);
}

ssize_t __wrap_write(int fd, const void *data, size_t size) {
    if (interrupt_key_write) {
        assert(__real_write(fd, data, 1) == 1);
        _exit(75);
    }
    if (compete_for_key) {
        int winner = open("competing.key", O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        assert(winner >= 0);
        assert(__real_write(winner, competing_key, sizeof(competing_key) - 1U) ==
               (ssize_t)(sizeof(competing_key) - 1U));
        assert(close(winner) == 0);
        compete_for_key = false;
    }
    return __real_write(fd, data, size);
}

static bool delay_cleanup, require_cleanup;
static int cleanup_gate[2];
static bool network_checked, firmware_pending, firmware_checked;
bool edge_network_pending(void) {
    network_checked = true;
    return access(EDGE_NETWORK_PENDING_PATH, F_OK) == 0;
}
bool edge_firmware_active(void) {
    if (firmware_pending)
        firmware_checked = true;
    return firmware_pending;
}
bool edge_firmware_lock_active(void) { return firmware_pending; }
bool __wrap_edge_vpn_recover_resources(void) {
    if (attempts && ++attempts->recover <= 2U)
        return false;
    const char *path = delay_cleanup ? "cleanup-finished" :
        require_cleanup && access("cleanup-finished", F_OK) != 0 ? "too-early" : NULL;
    if (path) {
        int fd = open(path, O_WRONLY | O_CREAT, 0600);
        assert(fd >= 0);
        close(fd);
    }
    return true;
}
void __wrap_edge_process_close_inherited_fds(int keep_fd) {
    if (delay_cleanup)
        assert(edge_process_wait_readable(cleanup_gate[0], edge_monotonic_ms() + 2000U) == 1);
    __real_edge_process_close_inherited_fds(keep_fd);
}
bool __wrap_edge_vpn_collect_capability(edge_vpn_session *session,
                                        iot_edge_v1_VpnCapabilities *capability) {
    (void)session;
    if (attempts && ++attempts->capability <= 4U)
        return false;
    capability->supports_vpn = true;
    strcpy(capability->public_key, "cached-key");
    return true;
}
bool __wrap_edge_vpn_refresh(edge_vpn_session *session) {
    if (stall_sample)
        raise(SIGSTOP);
    session->traffic.upload += 3;
    return true;
}
void __wrap_edge_vpn_shutdown(edge_vpn_session *session) {
    session->enabled = false;
    session->traffic.primed = false;
}
edge_vpn_result __wrap_edge_vpn_apply(edge_vpn_session *session,
                                      const iot_edge_v1_VpnConfigRequest *request,
                                      char *error, size_t capacity) {
    if (request->config_version < session->applied_version)
        return __real_edge_vpn_apply(session, request, error, capacity);
    const bool blocked = request->config_version == 2;
    const char *command = blocked ?
        "echo started > blocked; sleep 2; touch escaped" : ": > applying; sleep .25";
    const char *const argv[] = {"sh", "-c", command, NULL};
    if (edge_vpn_run_command(argv, -1, -1, 10000U) != 0)
        return EDGE_VPN_FAILED;
    if (!blocked)
        assert(unlink("applying") == 0);
    session->enabled = request->enabled;
    session->applied_version = request->config_version;
    session->traffic.upload += 10;
    session->traffic.download += 20;
    return EDGE_VPN_APPLIED;
}

static edge_app *fixture_app;
static unsigned completed[2], timed_out, rejected, ticks;
static unsigned refreshed[2];
void edge_ws_vpn_sample_ready(edge_session *session) {
    assert(!edge_ws_vpn_sample_pending(session));
    ++refreshed[session - session->app->sessions];
}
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
    assert(session->reporting.vpn_capability.supports_vpn);
}
static void business_tick(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop; (void)timer; (void)events;
    ++ticks;
}
static void marker_event(struct ev_loop *loop, ev_io *watcher, int events) {
    (void)loop; (void)events;
    edge_app *app = watcher->data;
    char buffer[1024];
    assert(read(watcher->fd, buffer, sizeof(buffer)) > 0);
    if (ack_during_job && access("applying", F_OK) == 0) {
        assert(edge_ws_vpn_mutating(app));
        edge_vpn_ack(&app->sessions[0].vpn, 1);
        ack_during_job = false;
    }
}
static void expired(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop; (void)timer; (void)events;
    assert(!"VPN job did not finish before the test deadline");
}
static void run_until(struct ev_loop *loop, bool (*done)(void)) {
    ev_timer deadline;
    ev_timer_init(&deadline, expired, 8., 0.);
    ev_timer_start(loop, &deadline);
    while (!done())
        ev_run(loop, EVRUN_ONCE);
    ev_timer_stop(loop, &deadline);
}
static bool checked_network(void) { return network_checked; }
static bool checked_firmware(void) { return firmware_checked; }
static bool first_done(void) { return completed[0] >= 1; }
static bool refreshed_first(void) { return refreshed[0] == 1; }
static bool stalled_done(void) { return refreshed[0] == 2; }
static bool queued_done(void) { return refreshed[1] == 1; }
static bool timeout_done(void) { return timed_out == 1; }
static bool blocked_started(void) { return access("blocked", F_OK) == 0; }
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

/* No application watchers yet. A job holds at least its child and deadline;
 * a failed attempt leaves only its retry timer. Wake as on a network event. */
static void drive_retry(edge_app *app, unsigned elapsed, unsigned recover, unsigned capability) {
    advance_sec += elapsed;
    edge_ws_vpn_start(app);
    while (ev_run(app->loop, EVRUN_ONCE) > 1)
        ;
    assert(attempts->recover == recover && attempts->capability == capability);
}

static void test_backoff(edge_app *app) {
    attempts = mmap(NULL, sizeof(*attempts), PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(attempts != MAP_FAILED);
    drive_retry(app, 0, 1, 0);
    drive_retry(app, 6, 2, 0);
    drive_retry(app, 6, 2, 0); /* Second failure backs off beyond the first delay. */
    drive_retry(app, 6, 3, 2);
    drive_retry(app, 6, 3, 4);
    drive_retry(app, 6, 3, 4);
    drive_retry(app, 6, 3, 6);
    assert(app->sessions[0].reporting.vpn_capability_ready);
    assert(app->sessions[1].reporting.vpn_capability_ready);
    assert(ev_run(app->loop, EVRUN_NOWAIT) == 0);
    assert(munmap(attempts, sizeof(*attempts)) == 0);
    attempts = NULL;
    advance_sec = 0;
    network_checked = false;
}

static void test_samples(edge_app *app, uint64_t previous_id) {
    edge_session *session = &app->sessions[0];
    assert(!edge_ws_vpn_request_sample(&app->sessions[1]));
    assert(ev_run(app->loop, EVRUN_NOWAIT) == 0); /* Enabled but idle. */
    firmware_pending = true;
    assert(edge_ws_vpn_request_sample(session));
    assert(edge_ws_vpn_request_sample(session));
    ev_run(app->loop, EVRUN_ONCE); /* Fork with the previous sample pending. */
    assert(edge_ws_vpn_sample_pending(session));
    edge_vpn_ack(&session->vpn, previous_id);
    assert(edge_ws_vpn_request_sample(session));
    run_until(app->loop, refreshed_first);
    firmware_pending = false;
    iot_edge_v1_TcpTraffic report;
    assert(edge_vpn_sample(&session->vpn, edge_monotonic_ms(), &report));
    assert(report.sample_id == previous_id + 1 && report.upload_bytes == 3 &&
           report.download_bytes == 0);
    assert(ev_run(app->loop, EVRUN_NOWAIT) == 0);

    /* A stuck wg command must release the report with the last good sample,
     * not start global firewall recovery or install a background poll. */
    stall_sample = true;
    assert(edge_ws_vpn_request_sample(session));
    run_until(app->loop, stalled_done);
    stall_sample = false;
    assert(session->vpn.enabled && !edge_ws_vpn_mutating(app));
    assert(ev_run(app->loop, EVRUN_NOWAIT) == 0);
    assert(edge_vpn_sample(&session->vpn, edge_monotonic_ms(), &report));
    assert(report.sample_id == previous_id + 1 && report.upload_bytes == 3);
}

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
    uint8_t key[32];
    entropy_unavailable = true;
    uint64_t started = edge_monotonic_ms();
    assert(!edge_vpn_load_key("private.key", key));
    assert(edge_monotonic_ms() - started < 1000U && access("private.key", F_OK) != 0);
    entropy_unavailable = false;

    assert(mkdir("interrupted", 0700) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        interrupt_key_write = true;
        (void)edge_vpn_load_key("interrupted/private.key", key);
        _exit(1);
    }
    const int child_fd = edge_process_pidfd_open(child);
    assert(child_fd >= 0 && edge_process_wait_readable(child_fd, edge_monotonic_ms() + 1000U) == 1);
    close(child_fd);
    int status;
    assert(waitpid(child, &status, WNOHANG) == child && WIFEXITED(status) && WEXITSTATUS(status) == 75);
    assert(access("interrupted/private.key", F_OK) != 0);
    assert(edge_vpn_load_key("interrupted/private.key", key));
    assert((key[0] & 7U) == 0 && (key[31] & 192U) == 64U);
    char hex[65];
    edge_bytes_to_hex(key, sizeof(key), hex, sizeof(hex));
    assert_key_file("interrupted/private.key", hex);

    uint8_t winner[32];
    assert(edge_hex_to_bytes(competing_key, winner, sizeof(winner)));
    compete_for_key = true;
    assert(edge_vpn_load_key("competing.key", key));
    assert(memcmp(key, winner, sizeof(key)) == 0);
    assert_key_file("competing.key", competing_key);
    entropy_unavailable = true;
    memset(key, 0, sizeof(key));
    assert(edge_vpn_load_key("competing.key", key));
    assert(memcmp(key, winner, sizeof(key)) == 0);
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
    app->config = config;
    app->loop = ev_default_loop(0);
    for (size_t i = 0; i < 2; ++i) {
        app->sessions[i].app = app;
        app->sessions[i].identity.enrolled = true;
        app->sessions[i].identity.epoch = 1;
        uint8_t id[16] = {(uint8_t)(i + 1)};
        assert(edge_vpn_init(&app->sessions[i].vpn, id, i));
    }
    test_backoff(app);
    edge_vpn_session *vpn = &app->sessions[0].vpn;
    vpn->traffic.upload = 100;
    vpn->traffic.download = 200;
    iot_edge_v1_TcpTraffic sample;
    assert(edge_vpn_sample(vpn, edge_monotonic_ms(), &sample) && sample.sample_id == 1);
    ack_during_job = true;
    const int markers = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    assert(markers >= 0 && inotify_add_watch(markers, ".", IN_CLOSE_WRITE) >= 0);
    ev_io marker;
    ev_io_init(&marker, marker_event, markers, EV_READ);
    marker.data = app;
    ev_io_start(app->loop, &marker);
    ev_timer business;
    ev_timer_init(&business, business_tick, 0, .01);
    business.data = app;
    ev_timer_start(app->loop, &business);
    iot_edge_v1_VpnConfigRequest a = request(1);
    assert(edge_ws_vpn_submit(&app->sessions[0], &a));
    assert(!edge_ws_vpn_submit(&app->sessions[0], &a));
    const int pending = open(EDGE_NETWORK_PENDING_PATH, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(pending >= 0 && close(pending) == 0);
    run_until(app->loop, checked_network);
    assert(!completed[0] && !edge_ws_vpn_mutating(app));
    const int lock = open(FIRMWARE_LOCK, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(lock >= 0);
    firmware_pending = true;
    assert(unlink(EDGE_NETWORK_PENDING_PATH) == 0);
    run_until(app->loop, checked_firmware);
    assert(!completed[0] && !edge_ws_vpn_mutating(app));
    firmware_pending = false;
    assert(close(lock) == 0);
    run_until(app->loop, first_done);
    assert(unlink(FIRMWARE_LOCK) == 0);
    assert(ticks >= 10 && !ack_during_job);
    assert(vpn->traffic.ack_upload == 100 && vpn->traffic.ack_download == 200);
    assert(edge_vpn_sample(vpn, edge_monotonic_ms(), &sample));
    assert(sample.upload_bytes == 10 && sample.download_bytes == 20);
    ev_timer_stop(app->loop, &business);
    ev_io_stop(app->loop, &marker);
    test_samples(app, sample.sample_id);
    ev_io_start(app->loop, &marker);
    ev_timer_start(app->loop, &business);

    iot_edge_v1_VpnConfigRequest b = request(3);
    assert(edge_ws_vpn_submit(&app->sessions[1], &b));
    run_until(app->loop, second_done);
    assert(app->sessions[1].vpn.enabled && app->sessions[1].vpn.applied_version == 3);

    /* A timeout tears both tunnels down. B's pending stale update must get
     * one rejection while both last working configurations are restored. */
    a = request(2);
    assert(edge_ws_vpn_submit(&app->sessions[0], &a));
    run_until(app->loop, blocked_started);
    assert(edge_ws_vpn_request_sample(&app->sessions[1]));
    run_until(app->loop, queued_done);
    assert(!timed_out && edge_ws_vpn_mutating(app));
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
    assert(edge_ws_vpn_request_sample(&app->sessions[1]));
    edge_ws_vpn_disconnect(&app->sessions[1]);
    app->sessions[1].identity.epoch = 2;
    b = request(5);
    assert(edge_ws_vpn_submit(&app->sessions[1], &b));
    run_until(app->loop, reconnected_done);
    assert(app->sessions[1].vpn.applied_version == 5 && completed[1] == 3);
    assert(refreshed[1] == 1 && !edge_ws_vpn_sample_pending(&app->sessions[1]));
    assert(pipe2(cleanup_gate, O_NONBLOCK | O_CLOEXEC) == 0);
    delay_cleanup = true;
    edge_ws_vpn_stop(app);
    delay_cleanup = false;
    require_cleanup = true;
    b = request(6);
    assert(edge_ws_vpn_submit(&app->sessions[1], &b));
    ev_run(app->loop, EVRUN_NOWAIT);
    assert(edge_ws_vpn_mutating(app));
    assert(write(cleanup_gate[1], "x", 1) == 1);
    close(cleanup_gate[0]);
    close(cleanup_gate[1]);
    run_until(app->loop, generation_done);
    assert(access("too-early", F_OK) != 0 && access("cleanup-finished", F_OK) == 0);
    ev_timer_stop(app->loop, &business);

    /* Stop with a live command, not just an idle worker. The retiring worker
     * must reap its process group without delivering a result to the app. */
    assert(unlink("blocked") == 0);
    a = request(2);
    assert(edge_ws_vpn_submit(&app->sessions[0], &a));
    run_until(app->loop, blocked_started);
    edge_ws_vpn_stop(app);
    ev_io_stop(app->loop, &marker);
    close(markers);
    ev_run(app->loop, 0);
    assert(completed[0] == 2 && completed[1] == 4 && access("escaped", F_OK) != 0);
    ev_loop_destroy(app->loop);
    free(app);
    assert(unlink("blocked") == 0);
    assert(unlink("vpn-worker.lock") == 0);
    assert(unlink("vpn-cleanup.lock") == 0 && unlink("cleanup-finished") == 0);
    assert(fchdir(original) == 0);
    close(original);
    assert(rmdir(directory) == 0);
    puts("VPN job isolation, ACK merge, recovery and atomic key publication passed");
    return 0;
}
