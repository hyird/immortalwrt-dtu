#define _GNU_SOURCE

#include "edge_external_io_job.h"
#include "edge_util.h"

#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#include <libubox/blobmsg.h>
#include <libubox/uloop.h>
#include <libubus.h>

static pid_t daemon_pid, service_pid;
static char socket_directory[] = "/tmp/edgenode-io-XXXXXX";
static char socket_path[128];
static void cleanup(void) {
    if (service_pid > 0) { kill(service_pid, SIGTERM); waitpid(service_pid, NULL, 0); }
    if (daemon_pid > 0) { kill(daemon_pid, SIGTERM); waitpid(daemon_pid, NULL, 0); }
    if (socket_path[0]) unlink(socket_path);
    if (socket_path[0]) rmdir(socket_directory);
}
static void require(bool condition, const char *message) {
    if (!condition) { fprintf(stderr, "external IO test: %s\n", message); exit(1); }
}
static bool output_value;
static struct blob_buf reply;

static int status_method(struct ubus_context *ctx, struct ubus_object *object,
                         struct ubus_request_data *request, const char *method,
                         struct blob_attr *message) {
    (void)object; (void)method; (void)message;
    blob_buf_init(&reply, 0);
    blobmsg_add_u8(&reply, "supported", true);
    blobmsg_add_u8(&reply, "change_notifications", true);
    blobmsg_add_string(&reply, "config_error", "");
    const char *groups[] = {"di", "do", "ai"};
    for (unsigned i = 0; i < 3; ++i) {
        void *array = blobmsg_open_array(&reply, groups[i]);
        void *item = blobmsg_open_table(&reply, NULL);
        blobmsg_add_string(&reply, i == 2 ? "name" : "id", i == 0 ? "di0" : i == 1 ? "do0" : "AI0");
        blobmsg_add_u8(&reply, "available", true);
        if (i == 1) blobmsg_add_u8(&reply, "controllable", true);
        if (i == 2) blobmsg_add_string(&reply, "value", "12500");
        else blobmsg_add_u8(&reply, "value", i == 0 ? true : output_value);
        blobmsg_close_table(&reply, item);
        blobmsg_close_array(&reply, array);
    }
    ubus_send_reply(ctx, request, reply.head);
    return UBUS_STATUS_OK;
}

static int set_method(struct ubus_context *ctx, struct ubus_object *object,
                      struct ubus_request_data *request, const char *method,
                      struct blob_attr *message) {
    (void)object; (void)method;
    static const struct blobmsg_policy policy[] = {
        {.name = "channel", .type = BLOBMSG_TYPE_STRING},
        {.name = "value", .type = BLOBMSG_TYPE_BOOL},
    };
    struct blob_attr *fields[2];
    blobmsg_parse(policy, 2, fields, blob_data(message), blob_len(message));
    if (!fields[0] || !fields[1]) return UBUS_STATUS_INVALID_ARGUMENT;
    if (!strcmp(blobmsg_get_string(fields[0]), "no-reply")) {
        static struct ubus_request_data held;
        ubus_defer_request(ctx, request, &held);
        return UBUS_STATUS_OK;
    }
    if (strcmp(blobmsg_get_string(fields[0]), "do0")) return UBUS_STATUS_INVALID_ARGUMENT;
    output_value = blobmsg_get_bool(fields[1]);
    if (object->has_subscribers)
        ubus_notify(ctx, object, "changed", NULL, -1);
    blob_buf_init(&reply, 0);
    blobmsg_add_u8(&reply, "value", output_value);
    ubus_send_reply(ctx, request, reply.head);
    return UBUS_STATUS_OK;
}

static const struct blobmsg_policy set_policy[] = {
    {.name = "channel", .type = BLOBMSG_TYPE_STRING},
    {.name = "value", .type = BLOBMSG_TYPE_BOOL},
};
static const struct ubus_method methods[] = {
    UBUS_METHOD_NOARG("status", status_method),
    UBUS_METHOD("set_output", set_method, set_policy),
};
static struct ubus_object_type object_type = UBUS_OBJECT_TYPE("dtu.io", methods);
static struct ubus_object object = {.name = "dtu.io", .type = &object_type, .methods = methods, .n_methods = 2};

static bool allow_write(void *context) { (void)context; return true; }
static bool deny_write(void *context) { (void)context; return false; }

static bool readable(int fd, int timeout_ms) {
    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    return poll(&pfd, 1, timeout_ms) == 1 && (pfd.revents & POLLIN);
}

static edge_external_io_reply collect_child(edge_external_io_job *job, int signal_fd) {
    struct signalfd_siginfo info;
    require(readable(signal_fd, 2000) &&
            read(signal_fd, &info, sizeof(info)) == sizeof(info) &&
            info.ssi_pid == (uint32_t)job->pid, "IO helper did not exit");
    edge_external_io_reply reply;
    require(edge_external_io_collect(job, &reply), "IO helper was not reaped on exit");
    return reply;
}

static void frozen_greeting(int signal_fd) {
    const int listener = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    require(strlen(socket_path) < sizeof(address.sun_path), "socket path too long");
    strcpy(address.sun_path, socket_path);
    require(listener >= 0 && !bind(listener, (struct sockaddr *)&address, sizeof(address)) &&
            !listen(listener, 1), "cannot stage stalled ubus greeting");
    edge_external_io_job job;
    require(edge_external_io_start(&job, socket_path, "do0", true, allow_write, NULL),
            "cannot start isolated output");
    require(readable(listener, 1000), "output did not connect to stalled ubus");
    const int peer = accept4(listener, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
    require(peer >= 0, "cannot accept stalled connection");
    const uint64_t now = edge_monotonic_ms();
    require(job.deadline_ms > now && !readable(signal_fd, (int)(job.deadline_ms - now)),
            "helper did not stay in the frozen greeting until its deadline");
    edge_external_io_cancel(&job);
    const edge_external_io_reply reply = collect_child(&job, signal_fd);
    require(!reply.success && !reply.started, "a frozen greeting must not start an output");
    close(peer);
    close(listener);
    require(unlink(socket_path) == 0, "cannot release stalled socket");
}

static void interrupted_write(int signal_fd) {
    edge_external_io_job job;
    require(edge_external_io_start(&job, socket_path, "no-reply", true, allow_write, NULL),
            "cannot start unacknowledged output");
    require(readable(job.fd, 2000), "write never crossed the invocation boundary");
    edge_external_io_cancel(&job);
    const edge_external_io_reply reply = collect_child(&job, signal_fd);
    require(!reply.success && reply.started, "a lost write must remain uncertain, not retryable");

    require(edge_external_io_start(&job, socket_path, NULL, false, NULL, NULL),
            "cannot start snapshot after interrupted output");
    const edge_external_io_reply recovered = collect_child(&job, signal_fd);
    require(recovered.success && recovered.snapshot.channels[1].value == 1,
            "a stalled request poisoned the following status read");
}

int main(int argc, char **argv) {
    require(argc == 2, "expected ubusd binary");
    require(mkdtemp(socket_directory) != NULL, "cannot create temporary socket directory");
    snprintf(socket_path, sizeof(socket_path), "%s/ubus.sock", socket_directory);
    atexit(cleanup);
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGCHLD);
    require(!sigprocmask(SIG_BLOCK, &mask, NULL), "cannot block SIGCHLD");
    const int signal_fd = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
    require(signal_fd >= 0, "cannot watch IO helpers");
    frozen_greeting(signal_fd);
    const int created = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    require(created >= 0 && inotify_add_watch(created, socket_directory, IN_CREATE) >= 0,
            "cannot watch daemon startup");
    daemon_pid = fork();
    require(daemon_pid >= 0, "cannot start ubusd");
    if (!daemon_pid) { execl(argv[1], argv[1], "-s", socket_path, (char *)NULL); _exit(127); }
    require(readable(created, 2000), "ubusd did not create its socket");
    close(created);
    int ready[2]; require(pipe(ready) == 0, "pipe failed");
    service_pid = fork();
    require(service_pid >= 0, "cannot start fake IO service");
    if (!service_pid) {
        close(ready[0]);
        if (uloop_init()) _exit(1);
        struct ubus_context *bus = ubus_connect(socket_path);
        if (!bus || ubus_add_object(bus, &object)) _exit(2);
        ubus_add_uloop(bus);
        if (write(ready[1], "1", 1) != 1) _exit(3);
        close(ready[1]);
        uloop_run();
        ubus_free(bus); uloop_done(); _exit(0);
    }
    close(ready[1]); char marker;
    require(readable(ready[0], 2000) && read(ready[0], &marker, 1) == 1, "fake IO service did not start");
    close(ready[0]);
    edge_external_io_snapshot snapshot;
    require(edge_external_io_read(socket_path, &snapshot), "cannot read status");
    require(snapshot.supported && snapshot.count == 3 && snapshot.channels[0].value == 1 &&
            snapshot.channels[1].controllable && snapshot.channels[2].value == 12500,
            "channel values or capabilities changed");
    edge_external_io_job watch;
    edge_external_io_sample sample;
    require(edge_external_io_watch_start(&watch, socket_path) && readable(watch.fd, 2000) &&
            recv(watch.fd, &sample, sizeof(sample), 0) == sizeof(sample) &&
            sample.notifications && sample.snapshot.channels[1].value == 0,
            "initial subscription did not deliver current output");
    bool started = false, actual = false;
    require(!edge_external_io_write(socket_path, "do0", true, deny_write, NULL, &started, &actual) && !started,
            "revoked write must not be invoked");
    require(edge_external_io_write(socket_path, "do0", true, allow_write, NULL, &started, &actual) && started && actual,
            "output write/readback failed");
    uint8_t event;
    require(readable(watch.fd, 2000) && recv(watch.fd, &event, 1, MSG_TRUNC) == 1 &&
            event == EDGE_IO_CHANGED, "output change did not invalidate the subscription");
    require(send(watch.fd, &event, 1, MSG_NOSIGNAL) == 1 && readable(watch.fd, 2000) &&
            recv(watch.fd, &sample, sizeof(sample), 0) == sizeof(sample) &&
            sample.notifications && sample.snapshot.channels[1].value == 1,
            "on-demand sample did not resolve the invalidation");
    require(edge_external_io_read(socket_path, &snapshot) && snapshot.channels[1].value == 1,
            "output status did not change");
    require(!edge_external_io_write(socket_path, "do7", false, allow_write, NULL, &started, &actual) && started,
            "invalid output must fail after invocation");
    interrupted_write(signal_fd);
    require(kill(service_pid, SIGTERM) == 0 && waitpid(service_pid, NULL, 0) == service_pid,
            "could not remove IO service");
    service_pid = 0;
    require(readable(watch.fd, 2000) && recv(watch.fd, &event, 1, 0) == 0,
            "subscription did not close when dtu.io disappeared");
    require(waitpid(watch.pid, NULL, 0) == watch.pid, "subscription was not reaped");
    close(watch.fd);
    close(signal_fd);
    puts("external IO ubus test passed");
    return 0;
}
