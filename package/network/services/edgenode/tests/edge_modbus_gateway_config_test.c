#define _GNU_SOURCE
#include "edge_capability.h"
#include "edge_config.h"
#include "edge_network.h"
#include "edge_network_internal.h"
#include "edge_process.h"
#include <arpa/inet.h>
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <ev.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <stdio.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/inotify.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <uci.h>
#include <libubus.h>
#include <libubox/blobmsg.h>

static char directory[] = "/tmp/edge-gateway-config-XXXXXX";
static char savedir[256];
static bool fail_pending, corrupt_backup, restoring;
static unsigned restore_commit_failures, restore_reload_failures, freeze_ubus;
static struct {
    unsigned attempts, commits, completed;
    pid_t owners[8], writers[8];
    bool contention;
} *recovery;
static pid_t last_fork;
static bool owner_here, fail_fork, fail_all_forks;
static unsigned forks;
static int apply_reload_result, apply_dhcp_reload_result;
static int apply_mwan_reload_result;
static bool simulate_mwan_topology;
static const char *lan_status_proto, *lan_status_address;
static struct ubus_context lan_status_bus;
static uint64_t now_ms;
static bool fixture_exists(const char *name);

enum { PAUSE_RELOAD = 1, PAUSE_WINDOW = 2, PAUSE_RESTORE = 4, PAUSE_COMMIT = 8,
       PAUSE_PREPARE = 16, PAUSE_RETRY = 32 };
static bool interrupt_commit;
static unsigned pause_stages;
static int event_read = -1, event_write, resume_read, resume_write;

static void checkpoint(unsigned stage, char name) {
    if (!(pause_stages & stage))
        return;
    char resume;
    assert(write(event_write, &name, 1) == 1);
    assert(read(resume_read, &resume, 1) == 1);
}

static const char *sandbox_path(const char *path, char output[512]) {
    const char *prefix = "/tmp/edgenode/";
    if (!strcmp(path, "/etc/board.json")) {
        snprintf(output, 512, "%s/board.json", directory);
        return output;
    }
    if (!strcmp(path, "/proc/net/vlan/config")) {
        snprintf(output, 512, "%s/live-vlans", directory);
        return output;
    }
    if (strncmp(path, prefix, strlen(prefix)))
        return path;
    const int length = snprintf(output, 512, "%s/%s", directory, path + strlen(prefix));
    assert(length > 0 && length < 512);
    return output;
}

unsigned __wrap_if_nametoindex(const char *name) {
    static const char *const present[] = {"lo", "eth0", "eth0.1", "phy0-ap0", "guest-test",
                                         "eth1", "usb0"};
    for (size_t i = 0; i < sizeof(present) / sizeof(present[0]); ++i)
        if (!strcmp(name, present[i]))
            return (unsigned)i + 1U;
    return 0U;
}

static int address_error;
int __wrap_ioctl(int fd, unsigned long operation, ...) {
    (void)fd;
    va_list args;
    va_start(args, operation);
    struct ifreq *request = va_arg(args, struct ifreq *);
    va_end(args);
    if (strcmp(request->ifr_name, "br-test")) {
        errno = ENODEV;
        return -1;
    }
    switch (operation) {
    case SIOCGIFFLAGS:
        request->ifr_flags = IFF_UP | IFF_RUNNING;
        return 0;
    case SIOCGIFHWADDR:
        memset(request->ifr_hwaddr.sa_data, 0, 6U);
        return 0;
    case SIOCGIFADDR:
        if (address_error) {
            errno = address_error;
            return -1;
        }
        break;
    case SIOCGIFNETMASK:
        break;
    default:
        assert(!"unexpected interface query");
    }
    const char *text = operation == SIOCGIFADDR ? "192.0.2.117" : "255.255.255.0";
    struct sockaddr_in address = {.sin_family = AF_INET};
    assert(inet_pton(AF_INET, text, &address.sin_addr) == 1);
    memcpy(&request->ifr_addr, &address, sizeof(address));
    return 0;
}

DIR *__real_opendir(const char *path);
DIR *__wrap_opendir(const char *path) {
    static const char sysfs[] = "/sys/class/net";
    if (strncmp(path, sysfs, sizeof(sysfs) - 1U) != 0)
        return __real_opendir(path);
    char mapped[512];
    snprintf(mapped, sizeof(mapped), "%s/sys-net%s", directory, path + sizeof(sysfs) - 1U);
    return __real_opendir(mapped);
}

struct ubus_context *__wrap_ubus_connect(const char *path) {
    assert(!path);
    if (freeze_ubus == 1)
        raise(SIGSTOP);
    return &lan_status_bus;
}

void __wrap_ubus_free(struct ubus_context *bus) { assert(bus == &lan_status_bus); }

int __wrap_ubus_lookup_id(struct ubus_context *bus, const char *path, uint32_t *id) {
    assert(bus == &lan_status_bus && !strcmp(path, "network.interface.lan"));
    if (freeze_ubus == 2)
        raise(SIGSTOP);
    *id = 1;
    return 0;
}

int __wrap_ubus_invoke_fd(struct ubus_context *bus, uint32_t id, const char *method,
    struct blob_attr *message, ubus_data_handler_t reply, void *context, int timeout, int fd) {
    assert(bus == &lan_status_bus && id == 1 && !strcmp(method, "status") && !message &&
           timeout > 0 && fd == -1);
    if (freeze_ubus == 3)
        raise(SIGSTOP);
    struct blob_buf result = {0};
    struct ubus_request request = {.priv = context};
    assert(!blob_buf_init(&result, 0));
    blobmsg_add_u8(&result, "up", 1);
    blobmsg_add_string(&result, "proto", lan_status_proto);
    blobmsg_add_string(&result, "device", "br-lan");
    blobmsg_add_string(&result, "l3_device", "br-lan");
    void *addresses = blobmsg_open_array(&result, "ipv4-address");
    if (lan_status_address) {
        void *address = blobmsg_open_table(&result, NULL);
        blobmsg_add_string(&result, "address", lan_status_address);
        blobmsg_close_table(&result, address);
    }
    blobmsg_close_array(&result, addresses);
    reply(&request, 0, result.head);
    blob_buf_free(&result);
    return 0;
}

int __real_open(const char *path, int flags, ...);
int __wrap_open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, int);
        va_end(args);
    }
    char mapped[512];
    return __real_open(sandbox_path(path, mapped), flags, mode);
}

int __real_link(const char *from, const char *to);
int __wrap_link(const char *from, const char *to) {
    if (fail_pending && !strcmp(to, "/tmp/edgenode/network.pending")) {
        errno = EACCES;
        return -1;
    }
    char source[512], target[512];
    return __real_link(sandbox_path(from, source), sandbox_path(to, target));
}

FILE *__real_fopen(const char *path, const char *mode);
FILE *__wrap_fopen(const char *path, const char *mode) {
    char mapped[512];
    if (!strcmp(path, "/tmp/sysinfo/model")) {
        snprintf(mapped, sizeof(mapped), "%s/model", directory);
        return __real_fopen(mapped, mode);
    }
    if (!restoring && !strcmp(mode, "r") &&
        (!strcmp(path, "/tmp/edgenode/network.backup") ||
         !strcmp(path, "/tmp/edgenode/dhcp.backup") ||
         !strcmp(path, "/tmp/edgenode/mwan3.backup"))) {
        restoring = true;
        ++recovery->attempts;
        if (recovery->attempts == 1U)
            checkpoint(PAUSE_RESTORE, 'R');
    }
    if (corrupt_backup && !strcmp(path, "/tmp/edgenode/network.backup") &&
        !strcmp(mode, "r")) {
        snprintf(mapped, sizeof(mapped), "%s/malformed-backup", directory);
        return __real_fopen(mapped, mode);
    }
    return __real_fopen(sandbox_path(path, mapped), mode);
}

int __real_access(const char *path, int mode);
int __wrap_access(const char *path, int mode) {
    if ((!strcmp(path, "/etc/init.d/odhcpd") || !strcmp(path, "/etc/init.d/mwan3")) && mode == X_OK)
        return 0;
    char mapped[512];
    return __real_access(sandbox_path(path, mapped), mode);
}

int __real_unlink(const char *path);
int __wrap_unlink(const char *path) {
    char mapped[512];
    return __real_unlink(sandbox_path(path, mapped));
}

int __wrap_edge_process_run(const char *const argv[], int input, int output) {
    assert(!strcmp(argv[1], "reload") && input == -1 && output == -1);
    const bool dnsmasq = !strcmp(argv[0], "/etc/init.d/dnsmasq");
    const bool odhcpd = !strcmp(argv[0], "/etc/init.d/odhcpd");
    const bool mwan3 = !strcmp(argv[0], "/etc/init.d/mwan3");
    if (mwan3 || dnsmasq || odhcpd)
        assert(!argv[2]);
    else
        assert(!strcmp(argv[0], "/etc/init.d/network"));
    char path[512];
    const char *log = mwan3 ? "mwan-reloads" : dnsmasq || odhcpd ? "dhcp-reloads" : "reloads";
    snprintf(path, sizeof(path), "%s/%s", directory, log);
    const char event = mwan3 ? 'M' : dnsmasq ? 'D' : odhcpd ? 'O' : 'R';
    FILE *file = __real_fopen(path, "a");
    assert(file && fputc(event, file) == event && !fclose(file));
    if (mwan3)
        return !restoring ? apply_mwan_reload_result : 0;
    if (dnsmasq || odhcpd)
        return dnsmasq && !restoring ? apply_dhcp_reload_result : 0;
    if (simulate_mwan_topology) {
        assert(argv[2] && !strcmp(argv[2], restoring ? "restore-managed-mwan3" : "defer-managed-mwan3"));
        if (!restoring) {
            snprintf(path, sizeof(path), "%s/mwan3", directory);
            file = __real_fopen(path, "a");
            assert(file && fputs("\nconfig interface 'newtest'\n option dtu_managed '1'\n", file) >= 0 &&
                   !fclose(file));
        }
    }
    if (!restoring) {
        checkpoint(PAUSE_RELOAD, 'A');
        if (pause_stages & PAUSE_RELOAD)
            now_ms += 35000U;
        return apply_reload_result;
    }
    return recovery->attempts <= restore_reload_failures ? 7 : 0;
}

int __wrap_edge_process_run_in_group(const char *const argv[], int input, int output,
                                     bool merge_stderr, unsigned timeout_ms) {
    assert(restoring && getpgrp() == getpid() && !merge_stderr && timeout_ms);
    return __wrap_edge_process_run(argv, input, output);
}

pid_t __real_fork(void);
pid_t __wrap_fork(void) {
    ++forks;
    if (owner_here) {
        owner_here = false;
        return 0;
    }
    if (fail_fork || fail_all_forks) {
        fail_fork = false;
        errno = EAGAIN;
        return -1;
    }
    last_fork = __real_fork();
    return last_fork;
}

void __wrap_edge_process_close_inherited_fds(int keep) { (void)keep; }

int __real_edge_process_wait_readable(int fd, uint64_t deadline);
int __wrap_edge_process_wait_readable(int fd, uint64_t deadline) {
    if (fd >= 0 && deadline == now_ms + EDGE_NETWORK_WRITER_TIMEOUT_MS)
        return __real_edge_process_wait_readable(fd,
            recovery->contention ? now_ms + 200U : deadline);
    if (fd >= 0 && deadline == now_ms + EDGE_NETWORK_WRITER_EXIT_MS)
        return __real_edge_process_wait_readable(fd, deadline);
    if (fd >= 0) {
        assert(deadline == now_ms + 30000U);
        checkpoint(PAUSE_WINDOW, 'C');
        char events[128];
        if (read(fd, events, sizeof(events)) > 0)
            return 1;
        assert(errno == EAGAIN);
    } else {
        assert(deadline == now_ms + 1000U);
        if (recovery->contention && recovery->attempts == 1U)
            checkpoint(PAUSE_RETRY, 'T');
    }
    now_ms = deadline;
    return 0;
}

int __real_clock_gettime(clockid_t clock, struct timespec *time);
int __wrap_clock_gettime(clockid_t clock, struct timespec *time) {
    if (clock != CLOCK_MONOTONIC)
        return __real_clock_gettime(clock, time);
    time->tv_sec = now_ms / 1000U;
    time->tv_nsec = (now_ms % 1000U) * 1000000U;
    return 0;
}

/* Link-time wrapping changes only the test's real libuci configuration root.
 * Production keeps its normal /etc/config path and has no test switches. */
int __real_uci_commit(struct uci_context *, struct uci_package **, bool);
int __wrap_uci_commit(struct uci_context *context, struct uci_package **package, bool overwrite) {
    if (overwrite && recovery->contention) {
        assert(recovery->commits < 8U);
        recovery->owners[recovery->commits] = getppid();
        if (recovery->commits)
            assert(kill(recovery->writers[recovery->commits - 1U], 0) < 0 && errno == ESRCH);
        recovery->writers[recovery->commits++] = getpid();
    }
    const int result = __real_uci_commit(context, package, overwrite);
    if (overwrite && recovery->contention)
        ++recovery->completed;
    if (!overwrite && result == UCI_OK) {
        checkpoint(PAUSE_COMMIT, 'W');
        if (interrupt_commit)
            raise(SIGKILL);
    }
    return result;
}

struct uci_context *__real_uci_alloc_context(void);
struct uci_context *__wrap_uci_alloc_context(void) {
    if (!restoring)
        checkpoint(PAUSE_PREPARE, 'P');
    struct uci_context *context = __real_uci_alloc_context();
    if (context) {
        assert(uci_set_confdir(context, directory) == UCI_OK);
        assert(uci_set_conf2dir(context, NULL) == UCI_OK);
        /* set_savedir adds a path; it does not remove the host's default
         * delta directory. Remove that default before installing ours. */
        while (!uci_list_empty(&context->delta_path)) {
            struct uci_element *entry = list_to_element(context->delta_path.next);
            entry->list.next->prev = entry->list.prev;
            entry->list.prev->next = entry->list.next;
            free(entry);
        }
        assert(uci_set_savedir(context, savedir) == UCI_OK);
        if (restoring && recovery->attempts <= restore_commit_failures) {
            char missing[512];
            snprintf(missing, sizeof(missing), "%s/missing", directory);
            assert(uci_set_confdir(context, missing) == UCI_OK);
        }
    }
    return context;
}

static void config_file(const char *name, const char *contents) {
    char path[256];
    assert(snprintf(path, sizeof(path), "%s/%s", directory, name) > 0);
    FILE *file = fopen(path, "w");
    assert(file && fputs(contents, file) >= 0 && fclose(file) == 0);
}

int __real_inotify_add_watch(int fd, const char *path, uint32_t mask);
int __wrap_inotify_add_watch(int fd, const char *path, uint32_t mask) {
    char mapped[256];
    if (!strcmp(path, "/etc/config")) {
        snprintf(mapped, sizeof(mapped), "%s/watched-config", directory);
        path = mapped;
    } else if (!strcmp(path, "/tmp/edgenode")) {
        path = directory;
    } else if (!strcmp(path, "/tmp/edgenode/network.pending")) {
        snprintf(mapped, sizeof(mapped), "%s/network.pending", directory);
        path = mapped;
    }
    return __real_inotify_add_watch(fd, path, mask);
}

static void logical_changed(void *context, bool available) {
    (void)context;
    (void)available;
}

static void inventory_changed(void *context) {
    unsigned *changes = context;
    ++*changes;
}

static void network_file_events(void) {
    char config_path[256], pending_path[256];
    snprintf(config_path, sizeof(config_path), "%s/watched-config", directory);
    snprintf(pending_path, sizeof(pending_path), "%s/network.pending", directory);
    assert(!mkdir(config_path, 0700));
    struct ev_loop *loop = EV_DEFAULT;
    assert(loop);
    unsigned changes = 0U;
    bool ubus_available;
    edge_network_watch *watch = edge_network_watch_open(loop, logical_changed,
        inventory_changed, NULL, &changes, &ubus_available);
    assert(watch);
    config_file("watched-config/network", "config interface 'lan'\n");
    ev_run(loop, EVRUN_NOWAIT);
    assert(changes > 0U);
    const unsigned after_config = changes;
    config_file("watched-config/dhcp", "config dhcp 'lan'\n");
    ev_run(loop, EVRUN_NOWAIT);
    assert(changes > after_config);
    const unsigned after_dhcp = changes;
    config_file("watched-config/mwan3", "config rule 'default_rule_v4'\n");
    ev_run(loop, EVRUN_NOWAIT);
    assert(changes > after_dhcp);
    const unsigned after_mwan3 = changes;
    config_file("network.pending", "pending");
    assert(!unlink(pending_path));
    ev_run(loop, EVRUN_NOWAIT);
    assert(changes > after_mwan3);
    edge_network_watch_close(watch);
    ev_loop_destroy(loop);
    snprintf(config_path, sizeof(config_path), "%s/watched-config/network", directory);
    assert(!unlink(config_path));
    snprintf(config_path, sizeof(config_path), "%s/watched-config/dhcp", directory);
    assert(!unlink(config_path));
    snprintf(config_path, sizeof(config_path), "%s/watched-config/mwan3", directory);
    assert(!unlink(config_path));
    snprintf(config_path, sizeof(config_path), "%s/watched-config", directory);
    assert(!rmdir(config_path));
}

static void node_file(const char *unit) {
    char contents[512];
    snprintf(contents, sizeof(contents),
        "config node 'node'\n option model 'test'\n option modbus_gateway '0'\n"
        " option modbus_gateway_interface 'br-lan'\n%s", unit);
    config_file("edgenode", contents);
}

static char *uci_snapshot(const char *name) {
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    char *text = NULL;
    size_t size = 0;
    FILE *output = open_memstream(&text, &size);
    assert(context && output && uci_load(context, name, &package) == UCI_OK);
    assert(uci_export(context, output, package, true) == UCI_OK && !fclose(output));
    uci_unload(context, package);
    uci_free_context(context);
    return text;
}

static char *network_snapshot(void) {
    return uci_snapshot("network");
}

static void expect_network(const char *expected) {
    char *actual = network_snapshot();
    assert(!strcmp(actual, expected));
    free(actual);
}

static bool fixture_exists(const char *name) {
    char path[512];
    snprintf(path, sizeof(path), "%s/%s", directory, name);
    return access(path, F_OK) == 0;
}

static void expect_backup(const char *expected) {
    char path[512];
    snprintf(path, sizeof(path), "%s/network.backup", directory);
    FILE *file = fopen(path, "r");
    assert(file);
    for (const char *next = expected; *next; ++next)
        assert(fgetc(file) == (unsigned char)*next);
    assert(fgetc(file) == EOF && !ferror(file) && !fclose(file));
}

static unsigned reload_count(void) {
    char path[512];
    snprintf(path, sizeof(path), "%s/reloads", directory);
    FILE *file = fopen(path, "r");
    unsigned count = 0;
    if (file) {
        while (fgetc(file) != EOF)
            ++count;
        assert(!ferror(file) && !fclose(file));
    }
    return count;
}

static void reset_network(void) {
    fail_pending = corrupt_backup = restoring = false;
    simulate_mwan_topology = false;
    restore_commit_failures = restore_reload_failures = 0U;
    memset(recovery, 0, sizeof(*recovery));
    now_ms = 1000U;
    fail_fork = fail_all_forks = false;
    apply_reload_result = apply_dhcp_reload_result = apply_mwan_reload_result = 0;
    lan_status_proto = "dhcp";
    lan_status_address = NULL;
    const char *files[] = {"network.backup", "network.pending", "network.owner",
        "network.rolled-back", "network.rollback-failed", "reloads", "delta/network",
        "dhcp", "dhcp.backup", "dhcp-reloads", "delta/dhcp", "malformed-backup",
        "mwan3", "mwan3.backup", "mwan-reloads", "delta/mwan3"};
    char path[512];
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
        snprintf(path, sizeof(path), "%s/%s", directory, files[i]);
        assert(!unlink(path) || errno == ENOENT);
    }
    config_file("network",
        "config interface 'lan'\n option proto 'static'\n option device 'eth-test'\n"
        " option ipaddr '192.0.2.1'\n list dns '192.0.2.53'\n list dns '192.0.2.54'\n"
        "config interface 'guest'\n option proto 'dhcp'\n option device 'guest-test'\n"
        "config route\n option interface 'lan'\n option target '198.51.100.0/24'\n");
    config_file("malformed-backup", "config interface 'unterminated\n");
}

static iot_edge_v1_NetworkConfigRequest network_request(void) {
    iot_edge_v1_NetworkConfigRequest request = iot_edge_v1_NetworkConfigRequest_init_zero;
    request.request_id.size = 16U;
    memset(request.request_id.bytes, 0x42, 16U);
    request.rollback_timeout_sec = 30U;
    request.interfaces_count = 2U;
    request.interfaces[0].operation =
        iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_DELETE;
    strcpy(request.interfaces[0].logical_name, "guest");
    request.interfaces[1].operation =
        iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT;
    strcpy(request.interfaces[1].logical_name, "newtest");
    strcpy(request.interfaces[1].device, "lo");
    request.interfaces[1].mode = iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_DHCP;
    return request;
}

static void prepare_network(const iot_edge_v1_NetworkConfigRequest *request) {
    char error[257] = {0};
    assert(edge_network_prepare(request, "protected-test", error, sizeof(error)));
    assert(fixture_exists("network.backup"));
}

static pid_t start_network_worker(const uint8_t platform[16], const uint8_t request[16],
                                  unsigned stages, bool switch_mode) {
    recovery->attempts = 0U;
    int events[2], resume[2];
    if (stages)
        assert(!pipe(events) && !pipe(resume));
    const pid_t worker = fork();
    assert(worker >= 0);
    if (!worker) {
        if (stages) {
            assert(!close(events[0]) && !close(resume[1]));
            event_write = events[1];
            resume_read = resume[0];
            pause_stages = stages;
        }
        owner_here = true;
        (void)edge_network_activate(30U, switch_mode, platform, request);
        _exit(99);
    }
    if (stages) {
        assert(!close(events[1]) && !close(resume[0]));
        event_read = events[0];
        resume_write = resume[1];
    }
    return worker;
}

static pid_t start_worker(const uint8_t platform[16], const uint8_t request[16],
                          unsigned stages) {
    return start_network_worker(platform, request, stages, false);
}

static void expect_checkpoint(char expected) {
    char actual;
    assert(read(event_read, &actual, 1) == 1 && actual == expected);
}

static void resume_worker(void) {
    assert(write(resume_write, "G", 1) == 1);
}

static void finish_worker(pid_t worker, int expected_status) {
    int status = 0;
    assert(waitpid(worker, &status, 0) == worker);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == expected_status);
    if (event_read >= 0) {
        assert(!close(event_read) && !close(resume_write));
        event_read = -1;
    }
}

static void expect_rollback(const uint8_t platform[16], const uint8_t request[16],
                            bool expected_restored) {
    edge_network_marker marker;
    bool restored;
    assert(edge_network_read_rollback(&marker, &restored));
    assert(!memcmp(marker.platform_id, platform, 16U) && !memcmp(marker.request_id, request, 16U));
    assert(restored == expected_restored);
    ++marker.request_id[0];
    assert(!edge_network_ack_rollback(&marker, restored));
    assert(edge_network_read_rollback(&marker, &restored));
    assert(!memcmp(marker.request_id, request, 16U) && restored == expected_restored);
    assert(edge_network_ack_rollback(&marker, restored));
    assert(!edge_network_read_rollback(&marker, &restored));
}

typedef struct {
    bool ready, failed, confirmed;
    uint8_t id[16];
} check_result;

static void checked(void *context, const uint8_t *request_id, bool confirmed) {
    check_result *result = context;
    result->confirmed = confirmed;
    result->failed = !request_id;
    result->ready = request_id != NULL;
    if (request_id)
        memcpy(result->id, request_id, 16U);
}

static check_result check_network(const uint8_t owner[16], const uint8_t *confirmation) {
    check_result result = {0};
    struct edge_network_check *check = NULL;
    struct ev_loop *loop = EV_DEFAULT;
    ev_now_update(loop);
    edge_network_check_start(loop, &check, owner, confirmation, checked, &result);
    if (check) {
        ev_run(loop, 0);
        assert(!check);
    }
    if (result.ready)
        assert(result.confirmed == (confirmation != NULL));
    return result;
}

static bool probe_network(const uint8_t owner[16], uint8_t id[16]) {
    const check_result result = check_network(owner, NULL);
    if (result.ready)
        memcpy(id, result.id, 16U);
    return result.ready;
}

static bool confirm_probe(const uint8_t owner[16], const uint8_t request[16]) {
    return check_network(owner, request).ready;
}

static void pending_changed(void *context) {
    if (!edge_network_pending())
        ev_break(context, EVBREAK_ALL);
}

static void recovery_timeout(struct ev_loop *loop, ev_timer *timer, int events) {
    (void)loop;
    (void)timer;
    (void)events;
    assert(!"orphan transaction not recovered");
}

static void owner_lost(pid_t owner, bool restart, const uint8_t platform[16],
                       const uint8_t request[16]) {
    struct ev_loop *loop = EV_DEFAULT;
    const unsigned before = forks;
    assert(edge_network_guard_start(loop));
    ev_run(loop, EVRUN_NOWAIT);
    assert(forks == before && edge_network_pending());
    if (restart)
        edge_network_guard_stop(loop);
    assert(!kill(owner, SIGKILL));
    int status;
    assert(waitpid(owner, &status, 0) == owner && WIFSIGNALED(status));
    assert(!confirm_probe(platform, request));
    assert(!close(event_read) && !close(resume_write));
    event_read = -1;
    if (restart)
        assert(edge_network_guard_start(loop));
    edge_network_guard_notify(pending_changed, loop);
    ev_timer deadline;
    ev_timer_init(&deadline, recovery_timeout, 2., 0.);
    ev_timer_start(loop, &deadline);
    ev_run(loop, 0);
    ev_timer_stop(loop, &deadline);
    edge_network_guard_stop(loop);
    assert(!edge_network_pending() && !fixture_exists("network.backup"));
}

/* The real detached owner and real libuci contend with an unrelated writer.
 * Compress only the pidfd deadline; the lock is acquired before expiry of
 * the confirmation window and remains held through at least one SIGKILL. */
static void locked_rollback(bool release_on_retry, bool takeover) {
    reset_network();
    const uint8_t platform[16] = {1, 2, 3};
    iot_edge_v1_NetworkConfigRequest request = network_request();
    char *baseline = network_snapshot();
    int sockets[2], events[2], resume[2];
    assert(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sockets));
    assert(!pipe(events) && !pipe(resume));
    event_write = events[1];
    resume_read = resume[0];
    pause_stages = PAUSE_WINDOW | PAUSE_RETRY;
    char error[257] = {0};
    assert(edge_network_start(&request, "protected-test", platform, sockets[1], error, sizeof(error)));
    pid_t owner = last_fork;
    int pidfd = edge_process_pidfd_open(owner);
    assert(pidfd >= 0);
    pause_stages = 0;
    assert(!close(sockets[1]) && !close(events[1]) && !close(resume[0]));
    event_read = events[0];
    resume_write = resume[1];
    assert(__real_edge_process_wait_readable(event_read, now_ms + 2000U) == 1);
    expect_checkpoint('C');
    edge_network_job_reply reply;
    assert(recv(sockets[0], &reply, sizeof(reply), MSG_DONTWAIT) == sizeof(reply));
    assert(reply.activated && !close(sockets[0]));
    char *staged = network_snapshot();
    assert(strcmp(staged, baseline));
    char path[512];
    snprintf(path, sizeof(path), "%s/network", directory);
    const int lock = open(path, O_RDWR | O_CLOEXEC);
    assert(lock >= 0 && !flock(lock, LOCK_EX | LOCK_NB));
    recovery->contention = true;
    resume_worker();

    assert(__real_edge_process_wait_readable(event_read, now_ms + 2000U) == 1);
    expect_checkpoint('T');
    assert(recovery->commits == 1 && recovery->owners[0] == owner && !recovery->completed);
    assert(kill(recovery->writers[0], 0) < 0 && errno == ESRCH);
    assert(edge_network_pending() && !confirm_probe(platform, request.request_id.bytes));
    assert(!edge_network_start(&request, "protected-test", platform, -1, error, sizeof(error)));
    expect_backup(baseline);
    if (release_on_retry)
        assert(!flock(lock, LOCK_UN));
    int status;
    if (takeover) {
        /* A replacement on daemon startup is a supervisor too, not an
         * unbounded UCI caller. Leave the unrelated lock in place. */
        assert(!kill(owner, SIGKILL));
        assert(__real_edge_process_wait_readable(pidfd, now_ms + 2000U) == 1);
        assert(waitpid(owner, &status, WNOHANG) == owner && WIFSIGNALED(status));
        assert(!close(pidfd) && edge_network_guard_start(EV_DEFAULT));
        assert(last_fork != owner);
        owner = last_fork;
        pidfd = edge_process_pidfd_open(owner);
        assert(pidfd >= 0);
    } else {
        resume_worker();
    }
    assert(__real_edge_process_wait_readable(pidfd, now_ms + 2000U) == 1);
    assert(waitpid(owner, &status, WNOHANG) == owner && WIFEXITED(status));
    if (takeover)
        edge_network_guard_stop(EV_DEFAULT);
    assert(WEXITSTATUS(status) == (release_on_retry ? 0 : 1));
    assert(!close(pidfd) && !close(lock) && !close(event_read) && !close(resume_write));
    event_read = -1;
    assert(!edge_network_pending());
    assert(recovery->commits == (release_on_retry ? 2U : takeover ? 4U : 3U));
    for (unsigned i = 1; i < recovery->commits; ++i)
        assert(recovery->owners[i] == owner);
    assert(recovery->completed == (release_on_retry ? 1U : 0U));
    assert(reload_count() == (release_on_retry ? 2U : 1U));
    expect_rollback(platform, request.request_id.bytes, release_on_retry);
    expect_network(release_on_retry ? baseline : staged);
    if (release_on_retry) {
        assert(!fixture_exists("network.backup"));
    } else {
        assert(!edge_network_start(&request, "protected-test", platform, -1, error, sizeof(error)));
        expect_backup(baseline);
    }
    free(staged);
    free(baseline);
}

static void supervised_network_checks(void) {
    const uint8_t owner[16] = {1, 2, 3};
    iot_edge_v1_NetworkConfigRequest request = network_request();
    reset_network();
    char *baseline = network_snapshot();
    char error[257] = {0};
    fail_fork = true;
    assert(!edge_network_start(&request, "protected-test", owner, -1, error, sizeof(error)));
    assert(!edge_network_pending() && !fixture_exists("network.backup"));
    expect_network(baseline);

    /* Stop observing after reservation, after commit, or after activation.
     * In the fourth case the writer itself dies immediately after commit. */
    const unsigned stages[] = {PAUSE_PREPARE, PAUSE_COMMIT, PAUSE_WINDOW, PAUSE_COMMIT,
                               PAUSE_PREPARE, PAUSE_COMMIT, PAUSE_WINDOW, PAUSE_WINDOW};
    const char checkpoints[] = {'P', 'W', 'C', 'W', 'P', 'W', 'C', 'C'};
    for (size_t index = 0; index < sizeof(stages) / sizeof(stages[0]); ++index) {
        reset_network();
        int sockets[2], events[2], resume[2];
        assert(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sockets));
        assert(!pipe(events) && !pipe(resume));
        const pid_t worker = fork();
        assert(worker >= 0);
        if (!worker) {
            close(sockets[0]);
            close(events[0]);
            close(resume[1]);
            event_write = events[1];
            resume_read = resume[0];
            pause_stages = stages[index];
            interrupt_commit = index == 3;
            owner_here = true;
            (void)edge_network_start(&request, "protected-test", owner, sockets[1], error, sizeof(error));
            _exit(99);
        }
        close(sockets[1]);
        close(events[1]);
        close(resume[0]);
        event_read = events[0];
        resume_write = resume[1];
        expect_checkpoint(checkpoints[index]);
        assert(edge_network_pending());
        uint8_t id[16];
        if (stages[index] != PAUSE_WINDOW)
            assert(!probe_network(owner, id));
        if (index >= 4U) {
            /* Kill the owner before save, while committing, while awaiting a
             * pong or after durable confirmation but before cleanup. */
            char *saved = NULL;
            if (index == 7U) {
                assert(probe_network(owner, id) && confirm_probe(owner, id));
                saved = network_snapshot();
            }
            close(sockets[0]);
            owner_lost(worker, index >= 6U, owner, request.request_id.bytes);
            expect_network(saved ? saved : baseline);
            free(saved);
            if (index == 5U || index == 6U)
                expect_rollback(owner, request.request_id.bytes, true);
            else
                assert(!fixture_exists("network.rolled-back"));
            assert(reload_count() == (index == 4U ? 0U : index == 6U ? 2U : 1U));
            continue;
        }
        if (index != 3)
            close(sockets[0]);
        resume_worker();
        if (index == 3) {
            edge_network_job_reply reply;
            assert(recv(sockets[0], &reply, sizeof(reply), 0) == sizeof(reply));
            assert(!reply.activated);
            close(sockets[0]);
        }
        finish_worker(worker, index == 3 ? 1 : 0);
        assert(!edge_network_pending() && !fixture_exists("network.backup"));
        expect_network(baseline);
        expect_rollback(owner, request.request_id.bytes, true);
        assert(reload_count() == (index == 3 ? 1U : 2U));
    }
    free(baseline);
}

static void network_confirmation_checks(iot_edge_v1_NetworkConfigRequest request,
                                        const char *baseline) {
    const uint8_t owner[16] = {1, 2, 3};
    const uint8_t unrelated[16] = {1, 2, 4};
    uint8_t prior_request[16], id[16];
    bool restored;

    reset_network();
    prepare_network(&request);
    char *staged = network_snapshot();
    pid_t worker = start_worker(owner, request.request_id.bytes, PAUSE_RELOAD | PAUSE_WINDOW);
    expect_checkpoint('A');
    assert(edge_network_pending());
    assert(!probe_network(owner, id));
    assert(!confirm_probe(owner, request.request_id.bytes));
    now_ms += 35000U; /* The apply reload has already outlasted the confirmation window. */
    assert(!probe_network(owner, id));
    resume_worker();
    expect_checkpoint('C');
    assert(!probe_network(unrelated, id));
    assert(!confirm_probe(unrelated, request.request_id.bytes));
    assert(probe_network(owner, id));
    assert(!memcmp(id, request.request_id.bytes, sizeof(id)));
    assert(confirm_probe(owner, id));
    assert(!probe_network(owner, id) && !confirm_probe(owner, id));
    resume_worker();
    finish_worker(worker, 0);
    expect_network(staged);
    free(staged);
    assert(reload_count() == 1U && !edge_network_pending());
    edge_network_marker marker;
    assert(!fixture_exists("network.backup") && !edge_network_read_rollback(&marker, &restored));

    reset_network();
    memcpy(prior_request, request.request_id.bytes, sizeof(prior_request));
    ++request.request_id.bytes[0];
    prepare_network(&request);
    worker = start_worker(owner, request.request_id.bytes, PAUSE_WINDOW);
    expect_checkpoint('C');
    assert(probe_network(owner, id));
    assert(!confirm_probe(owner, prior_request));
    /* Confirmation must close at the deadline even if the worker has not
     * yet woken up to begin restoring. */
    now_ms += 31000U;
    assert(!probe_network(owner, id));
    assert(!confirm_probe(owner, request.request_id.bytes));
    resume_worker();
    finish_worker(worker, 0);
    expect_network(baseline);
    char error[257] = {0};
    assert(!edge_network_prepare(&request, "protected-test", error, sizeof(error)));
    expect_rollback(owner, request.request_id.bytes, true);

    reset_network();
    prepare_network(&request);
    apply_reload_result = 7;
    worker = start_worker(owner, request.request_id.bytes, PAUSE_WINDOW | PAUSE_RESTORE);
    expect_checkpoint('R'); /* A failed apply must never wait for a pong. */
    assert(edge_network_pending());
    assert(!probe_network(owner, id));
    assert(!confirm_probe(owner, request.request_id.bytes));
    resume_worker();
    finish_worker(worker, 0);
    expect_network(baseline);
    assert(reload_count() == 2U && !edge_network_pending());
    expect_rollback(owner, request.request_id.bytes, true);
}

static void expect_uci_list(struct uci_context *context, struct uci_section *section,
                            const char *name, const char *const *expected, size_t count) {
    struct uci_option *option = uci_lookup_option(context, section, name);
    assert(option && option->type == UCI_TYPE_LIST);
    size_t index = 0;
    struct uci_element *item;
    uci_foreach_element(&option->v.list, item) {
        assert(index < count && !strcmp(item->name, expected[index]));
        ++index;
    }
    assert(index == count);
}

static void expect_bridge_settings(void) {
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    assert(context && uci_load(context, "network", &package) == UCI_OK);
    struct uci_section *lan = uci_lookup_section(context, package, "lan");
    assert(lan && !strcmp(uci_lookup_option_string(context, lan, "device"), "br-lan"));
    assert(!uci_lookup_option(context, lan, "ifname") && !uci_lookup_option(context, lan, "type"));
    assert(!strcmp(uci_lookup_option_string(context, lan, "ipaddr"), "192.0.2.10"));
    assert(!strcmp(uci_lookup_option_string(context, lan, "netmask"), "255.255.255.0"));
    assert(!strcmp(uci_lookup_option_string(context, lan, "gateway"), "192.0.2.254"));
    expect_uci_list(context, lan, "dns", (const char *[]){"192.0.2.53", "192.0.2.54"}, 2U);
    struct uci_section *bridge = edge_network_bridge_section(context, package, "br-lan");
    assert(bridge && !strcmp(uci_lookup_option_string(context, bridge, "stp"), "1"));
    assert(!strcmp(uci_lookup_option_string(context, bridge, "mtu"), "1496"));
    assert(!uci_lookup_option(context, bridge, "ifname"));
    expect_uci_list(context, bridge, "ports", (const char *[]){"eth0.1", "eth0.2"}, 2U);
    uci_unload(context, package);
    assert(uci_load(context, "wireless", &package) == UCI_OK);
    struct uci_section *ap = uci_lookup_section(context, package, "ap");
    assert(ap && !strcmp(uci_lookup_option_string(context, ap, "network"), "lan") &&
           !strcmp(uci_lookup_option_string(context, ap, "mode"), "ap"));
    uci_free_context(context);
}

static void expect_bridge_capabilities(pb_size_t ports) {
    iot_edge_v1_CapabilityReport report = iot_edge_v1_CapabilityReport_init_zero;
    assert(edge_capability_collect_network(&report, "protected-test"));
    unsigned existing = 0U, dormant = 0U;
    for (pb_size_t i = 0; i < report.interfaces_count; ++i) {
        const iot_edge_v1_InterfaceCapability *interface = &report.interfaces[i];
        if (!strcmp(interface->name, "eth0.1"))
            ++existing;
        if (!strcmp(interface->name, "eth0.2")) {
            assert(!interface->up && interface->ipv4[0] == '\0');
            ++dormant;
        }
        assert(strcmp(interface->name, "phy0-ap0") && strcmp(interface->name, "eth0.3") &&
               strcmp(interface->name, "eth0.4") && strcmp(interface->name, "eth0.5") &&
               strcmp(interface->name, "missing0.2"));
    }
    assert(existing == 1U && dormant == 1U);
    for (pb_size_t i = 0; i < report.networks_count; ++i) {
        const iot_edge_v1_NetworkCapability *lan = &report.networks[i];
        if (strcmp(lan->name, "lan"))
            continue;
        assert(lan->bridge && !strcmp(lan->device, "br-lan") && lan->bridge_ports_count == ports);
        assert(!strcmp(lan->bridge_ports[0], "eth0.1"));
        if (ports == 2U)
            assert(!strcmp(lan->bridge_ports[1], "eth0.2"));
        return;
    }
    assert(!"configured LAN was not reported");
}

static void confirm_network(const iot_edge_v1_NetworkConfigRequest *request) {
    const uint8_t platform[16] = {1, 2, 3};
    uint8_t id[16];
    const pid_t worker = start_network_worker(platform, request->request_id.bytes, PAUSE_WINDOW,
                                               request->switch_mode);
    expect_checkpoint('C');
    assert(probe_network(platform, id));
    assert(confirm_probe(platform, id));
    resume_worker();
    finish_worker(worker, 0);
}

static void expect_dhcp_report(const char *logical, bool known, bool enabled) {
    iot_edge_v1_CapabilityReport report = iot_edge_v1_CapabilityReport_init_zero;
    assert(edge_capability_collect_network(&report, "protected-test"));
    for (pb_size_t index = 0; index < report.networks_count; ++index) {
        const iot_edge_v1_NetworkCapability *network = &report.networks[index];
        if (strcmp(network->name, logical) != 0)
            continue;
        assert(network->has_dhcp_server == known);
        if (known)
            assert(network->dhcp_server == enabled);
        return;
    }
    assert(!"logical network was not reported");
}

static void expect_dhcp_pool(const char *logical, const char *mode) {
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    assert(context && uci_load(context, "dhcp", &package) == UCI_OK);
    struct uci_section *pool = uci_lookup_section(context, package, "pool");
    assert(pool && !strcmp(uci_lookup_option_string(context, pool, "interface"), logical));
    assert(!strcmp(uci_lookup_option_string(context, pool, "dhcpv4"), mode));
    assert(!uci_lookup_option(context, pool, "ignore"));
    assert(!strcmp(uci_lookup_option_string(context, pool, "ra"), "server"));
    assert(!strcmp(uci_lookup_option_string(context, pool, "dhcpv6"), "relay"));
    assert(!strcmp(uci_lookup_option_string(context, pool, "ndp"), "relay"));
    assert(!strcmp(uci_lookup_option_string(context, pool, "start"), "0.0.0.4"));
    assert(!strcmp(uci_lookup_option_string(context, pool, "limit"), "12"));
    expect_uci_list(context, pool, "dhcp_option", (const char *[]){"6,192.0.2.53"}, 1U);
    uci_free_context(context);
}

static void expect_dhcp_reloads(const char *expected) {
    char path[512];
    snprintf(path, sizeof(path), "%s/dhcp-reloads", directory);
    FILE *file = fopen(path, "r");
    assert(file);
    for (; *expected; ++expected)
        assert(fgetc(file) == *expected);
    assert(fgetc(file) == EOF && !ferror(file) && !fclose(file));
}

static void reject_dhcp(const iot_edge_v1_NetworkConfigRequest *request, const char *reason) {
    char error[257];
    assert(!edge_network_prepare(request, "protected-test", error, sizeof(error)));
    assert(strstr(error, reason));
    assert(!fixture_exists("network.backup") && !fixture_exists("dhcp.backup"));
}

static void check_runtime_addresses(bool vlan_parent) {
    for (unsigned dhcp = 0; dhcp <= 1; ++dhcp) {
        config_file("network", dhcp ?
            "config interface 'test'\n option proto 'dhcp'\n option device 'br-test'\n" :
            "config interface 'test'\n option proto 'static'\n option device 'br-test'\n"
            " option ipaddr '198.51.100.1'\n option netmask '255.255.255.128'\n"
            " option gateway '198.51.100.2'\n");
        const int errors[] = {EADDRNOTAVAIL, EIO, 0, EADDRNOTAVAIL};
        for (size_t i = 0; i < sizeof(errors) / sizeof(errors[0]); ++i) {
            address_error = errors[i];
            iot_edge_v1_CapabilityReport report = iot_edge_v1_CapabilityReport_init_zero;
            const bool collected = edge_capability_collect_network(&report, "protected-test");
            if (address_error == EIO) {
                assert(!collected);
                continue;
            }
            assert(collected && report.networks_count == 1U);
            assert(report.interfaces_count == 1U);
            assert(!strcmp(report.interfaces[0].name, vlan_parent ? "br-test.10" : "br-test"));
            const iot_edge_v1_NetworkCapability *lan = report.networks;
            assert(lan->up && !strcmp(lan->device, "br-test"));
            assert(lan->mode == (dhcp ? iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_DHCP :
                                       iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC));
            assert(!strcmp(lan->ipv4, address_error ? "" : "192.0.2.117"));
            assert(lan->prefix_length == (address_error ? 0U : 24U));
            assert(!lan->gateway[0]);
        }
    }
}

static void network_address_checks(void) {
    reset_network();
    char path[512];
    snprintf(path, sizeof(path), "%s/sys-net", directory);
    assert(!mkdir(path, 0700));
    config_file("sys-net/br-test", "");
    check_runtime_addresses(false);
    config_file("sys-net/br-test.10", "");
    check_runtime_addresses(true);
    snprintf(path, sizeof(path), "%s/sys-net/br-test.10", directory);
    assert(!unlink(path));
    snprintf(path, sizeof(path), "%s/sys-net/br-test", directory);
    assert(!unlink(path));
    snprintf(path, sizeof(path), "%s/sys-net", directory);
    assert(!rmdir(path));
}

static void network_dhcp_checks(void) {
    static const char pools[] =
        "config dnsmasq\n option domain 'home'\n"
        "config dhcp 'pool'\n option interface 'lan'\n option dhcpv4 'disabled'\n"
        " option start '0.0.0.4'\n option limit '12'\n option ra 'server'\n"
        " option dhcpv6 'relay'\n option ndp 'relay'\n list dhcp_option '6,192.0.2.53'\n"
        "config dhcp 'lan'\n option interface 'guest'\n option ignore '1'\n";
    const uint8_t platform[16] = {1, 2, 3};
    reset_network();
    char path[512];
    snprintf(path, sizeof(path), "%s/sys-net", directory);
    assert(!mkdir(path, 0700));
    expect_dhcp_report("lan", false, false);

    iot_edge_v1_NetworkConfigRequest request = network_request();
    request.interfaces_count = 1U;
    iot_edge_v1_NetworkInterfaceConfig *lan = &request.interfaces[0];
    lan->operation = iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT;
    strcpy(lan->logical_name, "lan");
    strcpy(lan->device, "eth0");
    lan->mode = iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC;
    lan->prefix_length = 24U;
    reject_dhcp(&request, "static IPv4 address is invalid");
    strcpy(lan->ip, "192.0.2.1");
    lan->dhcp_server = true; /* Value alone must not set the optional field. */
    config_file("dhcp", pools);
    char *baseline = uci_snapshot("dhcp");
    expect_dhcp_report("lan", true, false);
    prepare_network(&request);
    assert(!fixture_exists("dhcp.backup"));
    confirm_network(&request);
    assert(!fixture_exists("dhcp-reloads"));
    char *actual = uci_snapshot("dhcp");
    assert(!strcmp(actual, baseline));
    free(actual);

    lan->has_dhcp_server = true;
    lan->mode = iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_DHCP;
    reject_dhcp(&request, "requires static IPv4");
    lan->mode = iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC;
    lan->operation = iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_DELETE;
    reject_dhcp(&request, "requires an interface upsert");
    lan->operation = iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT;
    config_file("dhcp", "config dhcp\n option interface 'lan'\n"
                         "config dhcp\n list interface 'lan'\n");
    expect_dhcp_report("lan", false, false);
    reject_dhcp(&request, "ambiguous");
    config_file("dhcp", "config dhcp\n option interface 'lan'\n option limit '0'\n");
    reject_dhcp(&request, "no usable addresses");
    config_file("dhcp", "config dhcp\n option interface 'lan'\n option ignore 'on'\n"
                         " option ra 'server'\n");
    expect_dhcp_report("lan", true, false);
    reject_dhcp(&request, "ignored section with IPv6 services");

    config_file("dhcp", pools);
    prepare_network(&request);
    assert(fixture_exists("dhcp.backup"));
    expect_dhcp_pool("lan", "server");
    expect_dhcp_report("lan", true, true);
    confirm_network(&request);
    assert(!fixture_exists("dhcp.backup"));
    expect_dhcp_reloads("DO");
    char *enabled = uci_snapshot("dhcp");
    char *before = network_snapshot();

    lan->dhcp_server = false;
    strcpy(lan->ip, "192.0.2.2");
    prepare_network(&request);
    expect_dhcp_pool("lan", "disabled");
    expect_dhcp_report("lan", true, false);
    config_file("delta/dhcp", "dhcp.pool.ra='disabled'\n");
    finish_worker(start_worker(platform, request.request_id.bytes, 0U), 0);
    expect_rollback(platform, request.request_id.bytes, true);
    expect_network(before);
    actual = uci_snapshot("dhcp");
    assert(!strcmp(actual, enabled) && !fixture_exists("dhcp.backup"));
    free(actual);
    expect_dhcp_reloads("DODODO");

    prepare_network(&request);
    apply_dhcp_reload_result = 7;
    pid_t worker = start_worker(platform, request.request_id.bytes, PAUSE_RESTORE | PAUSE_WINDOW);
    expect_checkpoint('R'); /* A service reload failure must not open confirmation. */
    resume_worker();
    finish_worker(worker, 0);
    expect_rollback(platform, request.request_id.bytes, true);
    expect_network(before);
    expect_dhcp_report("lan", true, true);
    expect_dhcp_reloads("DODODODDO");
    apply_dhcp_reload_result = 0;
    free(before);
    free(enabled);

    /* Switching away from static mode can explicitly clear DHCPv4. */
    lan->mode = iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_DHCP;
    lan->ip[0] = '\0';
    lan->prefix_length = 0U;
    prepare_network(&request);
    expect_dhcp_report("lan", true, false);
    confirm_network(&request);
    actual = uci_snapshot("dhcp");
    assert(!strcmp(actual, baseline));
    free(actual);
    free(baseline);

    lan->has_dhcp_server = false;
    lan->mode = iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC;
    strcpy(lan->ip, "192.0.2.2");
    lan->prefix_length = 24U;
    strcpy(lan->previous_logical_name, "lan");
    strcpy(lan->logical_name, "guest");
    reject_dhcp(&request, "rename target is in use");
    strcpy(lan->logical_name, "renamed");
    prepare_network(&request);
    expect_dhcp_pool("renamed", "disabled");
    confirm_network(&request);
    lan->previous_logical_name[0] = '\0';
    lan->has_dhcp_server = lan->dhcp_server = true;
    prepare_network(&request);
    confirm_network(&request);
    lan->has_dhcp_server = false;
    lan->operation = iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_DELETE;
    prepare_network(&request);
    confirm_network(&request);
    lan->operation = iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT;
    prepare_network(&request);
    expect_dhcp_report("renamed", true, false);
    confirm_network(&request);

    /* A /30 masks the default start of 100 into the subnet. A gateway
     * occupying its other host makes the very same pool unusable. */
    lan->has_dhcp_server = true;
    lan->prefix_length = 30U;
    strcpy(lan->gateway, "192.0.2.1");
    reject_dhcp(&request, "no usable addresses");
    lan->gateway[0] = '\0';
    prepare_network(&request);
    expect_dhcp_report("renamed", true, true);
    confirm_network(&request);

    lan->prefix_length = 24U;
    config_file("dhcp", "config dhcp 'untouched'\n option interface 'renamed'\n"
                         " option ignore '1'\n option dhcpv6 'disabled'\n");
    prepare_network(&request);
    expect_dhcp_report("renamed", true, true);
    confirm_network(&request);
    assert(!rmdir(path));
}

static void network_bridge_checks(void) {
    reset_network();
    char path[512];
    snprintf(path, sizeof(path), "%s/sys-net", directory);
    assert(!mkdir(path, 0700));
    config_file("sys-net/eth0", "");
    config_file("sys-net/eth0.1", "");
    config_file("sys-net/phy0-ap0", "");
    config_file("board.json",
        "{\"switch\":{\"switch0\":{\"ports\":[{\"num\":6,\"device\":\"eth0\"}]},"
        "\"disabled\":{\"ports\":[{\"num\":6,\"device\":\"eth0\"}]},"
        "\"missing\":{\"ports\":[{\"num\":6,\"device\":\"missing0\"}]}}}");
    config_file("wireless", "config wifi-iface 'ap'\n option mode 'ap'\n option network 'lan'\n");
    const char *const topology =
        "config switch 'switch0'\n option enable_vlan '1'\n"
        "config switch_vlan\n option device 'switch0'\n option vlan '3'\n option ports '0 6'\n"
        "config switch_vlan\n option device 'switch0'\n option vlan '1'\n option ports '1 2 6t'\n"
        "config switch_vlan\n option device 'switch0'\n option vlan '2'\n option ports '0 6t'\n"
        "config switch_vlan\n option device 'switch0'\n option vlan '4'\n option ports '0 6t'\n"
        "config device\n option name 'eth0.4'\n option type '8021ad'\n"
        " option ifname 'eth0'\n option vid '4'\n"
        "config switch 'disabled'\n option enable_vlan '0'\n"
        "config switch_vlan\n option device 'disabled'\n option vlan '5'\n option ports '0 6t'\n"
        "config switch 'missing'\n option enable_vlan '1'\n"
        "config switch_vlan\n option device 'missing'\n option vlan '2'\n option ports '0 6t'\n"
        "config device\n option name 'br-guest'\n option type 'bridge'\n list ports 'guest-test'\n"
        "config interface 'guest'\n option proto 'dhcp'\n option device 'br-guest'\n";
    const char *const dns = " list dns '192.0.2.53'\n list dns '192.0.2.54'\n";
    char network[4096];
    snprintf(network, sizeof(network), "%s%s%s", topology,
        "config device\n option name 'br-lan'\n option type 'bridge'\n"
        " list ports 'eth0.1'\n list ports 'phy0-ap0'\n option stp '1'\n option mtu '1496'\n"
        "config interface 'lan'\n option proto 'static'\n option device 'br-lan'\n", dns);
    config_file("network", network);
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    char vlans[8][33];
    assert(context && uci_load(context, "network", &package) == UCI_OK);
    assert(edge_network_configured_vlans(context, package, vlans, 8U) == 2U);
    assert((!strcmp(vlans[0], "eth0.1") && !strcmp(vlans[1], "eth0.2")) ||
           (!strcmp(vlans[0], "eth0.2") && !strcmp(vlans[1], "eth0.1")));
    uci_free_context(context);
    expect_bridge_capabilities(1U);

    iot_edge_v1_NetworkConfigRequest request = network_request();
    request.interfaces_count = 1U;
    iot_edge_v1_NetworkInterfaceConfig *lan = &request.interfaces[0];
    lan->operation = iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT;
    strcpy(lan->logical_name, "lan");
    lan->mode = iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC;
    strcpy(lan->ip, "192.0.2.10");
    lan->prefix_length = 24U;
    strcpy(lan->gateway, "192.0.2.254");
    lan->bridge = true;
    lan->bridge_ports_count = 3U;
    strcpy(lan->bridge_ports[0], "eth0.1");
    strcpy(lan->bridge_ports[2], "phy0-ap0"); /* Older reports included the hotplug AP. */

    char error[257];
    const char *const rejected[] = {"eth0.99", "eth0.3", "eth0.4", "eth0.5", "missing0.2",
        "guest-test", "eth0.2"};
    for (size_t i = 0; i < sizeof(rejected) / sizeof(rejected[0]); ++i) {
        if (!strcmp(rejected[i], "eth0.2")) {
            char active_wan[4300];
            snprintf(active_wan, sizeof(active_wan), "%s%s", network,
                "config interface 'wan'\n option proto 'dhcp'\n option device 'eth0.2'\n");
            config_file("network", active_wan);
        }
        char *before = network_snapshot();
        strcpy(lan->bridge_ports[1], rejected[i]);
        assert(!edge_network_prepare(&request, "protected-test", error, sizeof(error)));
        const bool occupied = !strcmp(rejected[i], "guest-test") || !strcmp(rejected[i], "eth0.2");
        assert(strstr(error, occupied ? "owned by another" : "unknown device") &&
               !fixture_exists("network.backup"));
        expect_network(before);
        free(before);
    }
    config_file("network", network);
    for (unsigned i = 0; i < 2U; ++i) {
        ++request.request_id.bytes[0];
        prepare_network(&request);
        expect_bridge_settings();
        expect_bridge_capabilities(2U);
        confirm_network(&request);
    }

    /* An inline bridge is promoted to a named device without dropping its settings. */
    snprintf(network, sizeof(network), "%s%s%s", topology,
        "config interface 'lan'\n option proto 'static'\n option type 'bridge'\n"
        " option ifname 'eth0.1 phy0-ap0'\n option stp '1'\n option mtu '1496'\n", dns);
    config_file("network", network);
    ++request.request_id.bytes[0];
    prepare_network(&request);
    expect_bridge_settings();
    expect_bridge_capabilities(2U);
    confirm_network(&request);

    /* IT694 switch mode moves the former WAN port into br-lan while the
     * modem stays a separate uplink. IPv4 management comes from upstream DHCP. */
    snprintf(network, sizeof(network), "%s%s", topology,
        "config device\n option name 'br-lan'\n option type 'bridge'\n list ports 'eth0.1'\n"
        "config interface 'lan'\n option proto 'static'\n option device 'br-lan'\n"
        "config interface 'wan'\n option proto 'dhcp'\n option device 'eth0.2'\n"
        "config interface 'wwan_4g'\n option proto 'dhcp'\n option device 'usb0'\n");
    config_file("network", network);
    config_file("dhcp", "config dhcp 'lan'\n option interface 'lan'\n"
                        " option ra 'disabled'\n option dhcpv6 'disabled'\n");
    config_file("sys-net/usb0", "");
    ++request.request_id.bytes[0];
    request.interfaces_count = 2U;
    request.interfaces[1] = (iot_edge_v1_NetworkInterfaceConfig)
        iot_edge_v1_NetworkInterfaceConfig_init_zero;
    request.interfaces[1].operation = iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_DELETE;
    strcpy(request.interfaces[1].logical_name, "wan");
    lan->mode = iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_DHCP;
    lan->ip[0] = lan->gateway[0] = '\0';
    lan->prefix_length = 0U;
    lan->bridge_ports_count = 2U;
    lan->has_dhcp_server = true;
    lan->dhcp_server = false;
    strcpy(lan->bridge_ports[1], "usb0");
    assert(!edge_network_prepare(&request, "usb0", error, sizeof(error)));
    assert(!fixture_exists("network.backup"));
    strcpy(lan->bridge_ports[1], "eth0.2");
    assert(edge_network_prepare(&request, "usb0", error, sizeof(error)));
    confirm_network(&request);

    context = uci_alloc_context();
    package = NULL;
    assert(context && uci_load(context, "network", &package) == UCI_OK);
    assert(!uci_lookup_section(context, package, "wan"));
    struct uci_section *bridge = edge_network_bridge_section(context, package, "br-lan");
    assert(bridge);
    expect_uci_list(context, bridge, "ports", (const char *[]){"eth0.1", "eth0.2"}, 2U);
    struct uci_section *wired = uci_lookup_section(context, package, "lan");
    struct uci_section *modem = uci_lookup_section(context, package, "wwan_4g");
    assert(wired && !strcmp(uci_lookup_option_string(context, wired, "proto"), "dhcp"));
    assert(!strcmp(uci_lookup_option_string(context, wired, "device"), "br-lan"));
    assert(modem && !strcmp(uci_lookup_option_string(context, modem, "device"), "usb0"));
    uci_free_context(context);
    expect_dhcp_report("lan", true, false);

    const char *const files[] = {"sys-net/eth0", "sys-net/eth0.1", "sys-net/phy0-ap0",
                                  "sys-net/usb0", "board.json", "wireless"};
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
        snprintf(path, sizeof(path), "%s/%s", directory, files[i]);
        assert(!unlink(path));
    }
    snprintf(path, sizeof(path), "%s/sys-net", directory);
    assert(!rmdir(path));
}

static const char switch_vlan[] =
    "config switch\n option name 'switch0'\n option enable_vlan '1'\n"
    "config switch_vlan\n option device 'switch0'\n option vlan '1'\n option ports '1 2 3 4 6t'\n"
    "config switch_vlan\n option device 'switch0'\n option vlan '2'\n option ports '0 6t'\n";
static const char switch_wan6[] =
    "config interface 'wan6'\n option device 'eth0.2'\n option proto 'dhcpv6'\n option metric '20'\n"
    "config interface 'wan_6'\n option device '@wan'\n option proto 'dhcpv6'\n";

static void managed_fixture(bool routed, const char *extra_network, const char *extra_mwan,
                            const char *policy) {
    reset_network();
    config_file("board.json", routed ?
        "{\"model\":{\"id\":\"tastek,it694\"},\"network\":{\"lan\":{\"device\":\"eth0.1\"},"
        "\"wan\":{\"device\":\"eth0.2\"}},\"switch\":{\"switch0\":{\"ports\":[{\"num\":6,\"device\":\"eth0\"}]}}}" :
        "{\"model\":{\"id\":\"ebyte,ecm30\"},\"network\":{\"lan\":{\"ports\":[\"eth0\",\"eth1\"]}}}");
    config_file("live-vlans", "eth0.1 | 1 | eth0\n");
    char network[4096];
    snprintf(network, sizeof(network), "%s%s%s%s%s", routed ? switch_vlan : "",
        routed ? "config interface 'wan'\n option device 'eth0.2'\n option proto 'dhcp'\n"
                 " option metric '20'\n" : "",
        "config interface 'wwan_4g'\n option device 'usb0'\n option proto 'dhcp'\n option metric '10'\n"
        "config interface 'lan'\n option device 'br-lan'\n option proto 'static'\n"
        " list dns '192.0.2.53'\n list ipaddr '192.0.2.1/24'\n option ip6assign '60'\n"
        "config interface 'guest'\n option proto 'dhcp'\n option device 'guest-test'\n"
        "config route 'guest_route'\n option interface 'guest'\n option target '198.51.100.0/24'\n"
        "config device\n option name 'br-lan'\n option type 'bridge'\n option stp '1'\n",
        routed ? " list ports 'eth0.1'\n" : " list ports 'eth0'\n list ports 'eth1'\n", extra_network);
    config_file("network", network);
    config_file("dhcp",
        "config dhcp 'lan'\n option interface 'lan'\n option start '104'\n"
        " option ra 'server'\n option dhcpv6 'server'\n option ndp 'relay'\n"
        "config dhcp 'wan'\n option interface 'wan'\n option ignore '1'\n"
        "config dhcp 'guest'\n option interface 'guest'\n option dhcpv4 'server'\n");
    config_file("wireless", "config wifi-iface 'ap'\n option network 'lan'\n");
    config_file("firewall", "config zone\n option name 'wan'\n list network 'wan'\n"
                           " list network 'wan6'\n list network 'wwan_4g'\n");
    char mwan3[4096];
    snprintf(mwan3, sizeof(mwan3),
        "config globals 'globals'\n option dtu_managed '1'\n"
        "config interface 'wwan_4g'\n option dtu_managed '1'\n option enabled '1'\n option family 'ipv4'\n"
        "%s"
        "config member 'dtu_4g_m1'\n option dtu_managed '1'\n option interface 'wwan_4g'\n"
        " option metric '1'\n option weight '1'\n"
        "config member 'dtu_4g_m2'\n option dtu_managed '1'\n option interface 'wwan_4g'\n"
        " option metric '3'\n option weight '1'\n"
        "config policy 'dtu_4g_first'\n option dtu_managed '1'\n list use_member 'dtu_4g_m1'\n%s"
        " option last_resort 'unreachable'\n option dtu_require_online '1'\n"
        "config policy 'dtu_wired_first'\n option dtu_managed '1'\n%s list use_member 'dtu_4g_m2'\n"
        " option last_resort 'unreachable'\n option dtu_require_online '1'\n"
        "config rule 'guest'\n option src_ip '198.51.100.0/24'\n option use_policy 'default'\n"
        "config rule 'default_rule_v4'\n option family 'ipv4'\n option dest_ip '0.0.0.0/0'\n"
        " option use_policy '%s'\n%s",
        routed ? "config interface 'wan'\n option dtu_managed '1'\n option enabled '1'\n option family 'ipv4'\n"
                 "config member 'dtu_m_wan'\n option dtu_managed '1'\n option interface 'wan'\n"
                 " option metric '2'\n option weight '1'\n" : "",
        routed ? " list use_member 'dtu_m_wan'\n" : "",
        routed ? " list use_member 'dtu_m_wan'\n" : "", policy, extra_mwan);
    config_file("mwan3", mwan3);
}

static iot_edge_v1_ManagedNetworkCapability managed_report(const char *protected_device) {
    iot_edge_v1_CapabilityReport report = iot_edge_v1_CapabilityReport_init_zero;
    assert(edge_capability_collect_network(&report, protected_device));
    assert(report.has_managed_network ==
           (report.managed_network.uplink_preference != 0 || report.managed_network.switch_ports_count != 0));
    return report.managed_network;
}

static void expect_snapshot(const char *package, const char *expected) {
    char *actual = uci_snapshot(package);
    assert(!strcmp(actual, expected));
    free(actual);
}

static void expect_switch_config(const char *first, const char *second) {
    struct uci_context *context = uci_alloc_context();
    struct uci_package *network = NULL, *dhcp = NULL;
    assert(context && uci_load(context, "network", &network) == UCI_OK &&
           uci_load(context, "dhcp", &dhcp) == UCI_OK);
    struct uci_section *bridge = edge_network_bridge_section(context, network, "br-lan");
    assert(bridge && !strcmp(uci_lookup_option_string(context, bridge, "stp"), "1"));
    expect_uci_list(context, bridge, "ports", (const char *[]){first, second}, 2U);
    struct uci_section *lan = uci_lookup_section(context, network, "lan");
    assert(lan && !strcmp(uci_lookup_option_string(context, lan, "device"), "br-lan") &&
           !strcmp(uci_lookup_option_string(context, lan, "proto"), "dhcp") &&
           !strcmp(uci_lookup_option_string(context, lan, "delegate"), "0") &&
           !strcmp(uci_lookup_option_string(context, lan, "iface6rd"), "0") &&
           !uci_lookup_option(context, lan, "ipaddr") && !uci_lookup_option(context, lan, "ip6assign"));
    expect_uci_list(context, lan, "dns", (const char *[]){"192.0.2.53"}, 1U);
    assert(!uci_lookup_section(context, network, "wan") && !uci_lookup_section(context, network, "wan6") &&
           !uci_lookup_section(context, network, "wan_6") && !uci_lookup_section(context, dhcp, "wan"));
    struct uci_section *modem = uci_lookup_section(context, network, "wwan_4g");
    assert(modem && !strcmp(uci_lookup_option_string(context, modem, "device"), "usb0"));
    assert(uci_lookup_section(context, network, "guest_route"));
    struct uci_section *server = uci_lookup_section(context, dhcp, "lan");
    assert(server && !strcmp(uci_lookup_option_string(context, server, "start"), "104"));
    const char *const keys[] = {"dhcpv4", "dhcpv6", "ra", "ndp"};
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i)
        assert(!strcmp(uci_lookup_option_string(context, server, keys[i]), "disabled"));
    struct uci_section *guest = uci_lookup_section(context, dhcp, "guest");
    assert(guest && !strcmp(uci_lookup_option_string(context, guest, "dhcpv4"), "server"));
    uci_free_context(context);
}

static void managed_network_checks(void) {
    const char *four_g = "dtu_4g_first", *wired = "dtu_wired_first";
    const uint8_t owner[16] = {1, 2, 3};
    uint8_t id[16];
    char error[257], path[256];
    snprintf(path, sizeof(path), "%s/sys-net", directory);
    assert(!mkdir(path, 0700));
    iot_edge_v1_NetworkConfigRequest request = network_request();
    request.interfaces_count = 0U;
    managed_fixture(true, switch_wan6, "", four_g);
    char *network = network_snapshot(), *dhcp = uci_snapshot("dhcp"), *mwan3 = uci_snapshot("mwan3");
    iot_edge_v1_ManagedNetworkCapability reported = managed_report("eth1");
    assert(reported.uplink_preference == 1 && reported.switch_ports_count == 2U &&
           !strcmp(reported.switch_ports[0], "eth0.1") && !strcmp(reported.switch_ports[1], "eth0.2") &&
           !reported.switch_mode_active);
    for (unsigned preference = 2U; preference > 0U; --preference) {
        request.uplink_preference = (iot_edge_v1_NetworkUplinkPreference)preference;
        assert(edge_network_prepare(&request, "eth1", error, sizeof(error)));
        confirm_network(&request);
        assert((unsigned)managed_report("eth1").uplink_preference == preference);
        char *running = uci_snapshot("mwan3");
        assert(strstr(running, "config rule 'guest'") && strstr(running, "option src_ip '198.51.100.0/24'"));
        assert(strstr(running, preference == 2U ? "option use_policy 'dtu_wired_first'" :
                                                 "option use_policy 'dtu_4g_first'"));
        free(running);
    }
    assert(!reload_count() && fixture_exists("mwan-reloads"));
    expect_network(network);
    expect_snapshot("dhcp", dhcp);
    expect_snapshot("mwan3", mwan3);

    /* A manual topology change may rewrite mwan3 during netifd reload. */
    iot_edge_v1_NetworkConfigRequest manual = network_request();
    assert(edge_network_prepare(&manual, "eth1", error, sizeof(error)));
    assert(fixture_exists("mwan3.backup"));
    simulate_mwan_topology = true;
    apply_mwan_reload_result = 7;
    pid_t manual_worker = start_network_worker(owner, manual.request_id.bytes, PAUSE_RESTORE, false);
    expect_checkpoint('R');
    char *candidate = uci_snapshot("mwan3");
    assert(strstr(candidate, "config interface 'newtest'"));
    free(candidate);
    resume_worker();
    finish_worker(manual_worker, 0);
    expect_rollback(owner, manual.request_id.bytes, true);
    expect_network(network);
    expect_snapshot("mwan3", mwan3);
    simulate_mwan_topology = false;
    apply_mwan_reload_result = 0;

    request.switch_mode = true;
    request.uplink_preference = iot_edge_v1_NetworkUplinkPreference_NETWORK_UPLINK_WIRED_FIRST;
    assert(!edge_network_prepare(&request, "eth0.2", error, sizeof(error)) && strstr(error, "protected"));
    assert(managed_report("eth0.2").switch_ports_count == 0U);
    request.interfaces_count = 1U;
    assert(!edge_network_prepare(&request, "eth1", error, sizeof(error)) && strstr(error, "manual"));
    request.interfaces_count = 0U;

    /* A combined apply failure must restore every touched package. */
    assert(edge_network_prepare(&request, "eth1", error, sizeof(error)));
    expect_switch_config("eth0.1", "eth0.2");
    apply_mwan_reload_result = 7;
    pid_t worker = start_network_worker(owner, request.request_id.bytes, PAUSE_RESTORE, true);
    expect_checkpoint('R');
    assert(!probe_network(owner, id));
    resume_worker();
    finish_worker(worker, 0);
    expect_rollback(owner, request.request_id.bytes, true);
    expect_network(network);
    expect_snapshot("dhcp", dhcp);
    expect_snapshot("mwan3", mwan3);
    assert(managed_report("eth1").uplink_preference == 1 && !managed_report("eth1").switch_mode_active);
    apply_mwan_reload_result = 0;

    /* An old static address, no lease, or a link-local address over a
     * working mobile session is not enough to confirm the preset. */
    assert(edge_network_prepare(&request, "eth1", error, sizeof(error)));
    worker = start_network_worker(owner, request.request_id.bytes, PAUSE_WINDOW, true);
    expect_checkpoint('C');
    lan_status_proto = "static";
    lan_status_address = "192.0.2.1";
    assert(!probe_network(owner, id));
    lan_status_proto = "dhcp";
    lan_status_address = "169.254.1.1";
    assert(!probe_network(owner, id));
    lan_status_address = "192.0.2.22";
    for (freeze_ubus = 1; freeze_ubus <= 3U; ++freeze_ubus) {
        const check_result stalled = check_network(owner, freeze_ubus == 3U
                                                         ? request.request_id.bytes : NULL);
        assert(stalled.failed && !stalled.ready);
    }
    freeze_ubus = 0U;
    assert(probe_network(owner, id));
    lan_status_address = NULL;
    assert(!confirm_probe(owner, id)); /* Lease lost between ping and pong. */

    /* Hold a valid result in flight. The independent owner must be able
     * to restore without waiting for the main loop or the ubus worker,
     * and a late success must not resurrect the unlinked transaction. */
    lan_status_address = "192.0.2.22";
    struct edge_network_check *inflight = NULL;
    check_result late = {0};
    edge_network_check_start(EV_DEFAULT, &inflight, owner, id, checked, &late);
    assert(inflight);
    resume_worker();
    finish_worker(worker, 0);
    ev_run(EV_DEFAULT, 0);
    assert(!inflight && !late.ready);
    expect_rollback(owner, request.request_id.bytes, true);
    expect_network(network);
    expect_snapshot("dhcp", dhcp);
    expect_snapshot("mwan3", mwan3);
    free(network);
    free(dhcp);
    free(mwan3);

    const char *const conflict[] = {
        "config interface 'other'\n option proto 'dhcp'\n option device 'eth0.2'\n",
        "config route 'custom'\n option interface 'wan'\n option target '203.0.113.0/24'\n",
        "config interface 'wan6'\n option device 'eth0.2'\n option proto 'dhcpv6'\n"
        " option reqprefix '56'\n",
        "config switch_vlan\n option device 'switch0'\n option vlan '7'\n option ports '0 6t'\n",
        "config device\n option name 'br-custom'\n option type 'bridge'\n list ports 'usb0'\n",
    };
    for (size_t i = 0; i < sizeof(conflict) / sizeof(conflict[0]); ++i) {
        managed_fixture(true, conflict[i], "", four_g);
        assert(!managed_report("usb0").switch_ports_count);
        assert(!edge_network_prepare(&request, "usb0", error, sizeof(error)));
        assert(!fixture_exists("network.backup") && !fixture_exists("mwan3.backup"));
    }
    managed_fixture(true, switch_wan6, "config policy 'custom'\n list use_member 'dtu_m_wan'\n", four_g);
    assert(!managed_report("usb0").switch_ports_count);
    assert(!edge_network_prepare(&request, "usb0", error, sizeof(error)));
    managed_fixture(true, switch_wan6, "", "custom_default");
    assert(!managed_report("usb0").uplink_preference);
    assert(!edge_network_prepare(&request, "usb0", error, sizeof(error)));
    managed_fixture(true, switch_wan6, "", wired);
    config_file("live-vlans", "eth0.1 | 88 | eth0\n");
    assert(!managed_report("usb0").switch_ports_count);
    assert(!edge_network_prepare(&request, "usb0", error, sizeof(error)));
    managed_fixture(true, switch_wan6, "", wired);
    config_file("board.json", "{}");
    reported = managed_report("usb0");
    assert(!reported.switch_ports_count && !reported.uplink_preference);

    for (unsigned routed = 0U; routed <= 1U; ++routed) {
        managed_fixture(routed != 0U, routed ? switch_wan6 : "", "", four_g);
        assert(edge_network_prepare(&request, "usb0", error, sizeof(error)));
        expect_switch_config(routed ? "eth0.1" : "eth0", routed ? "eth0.2" : "eth1");
        lan_status_address = "192.0.2.22";
        confirm_network(&request);
        reported = managed_report("usb0");
        assert(reported.switch_mode_active && reported.switch_ports_count == 2U &&
               reported.uplink_preference == 2);
    }

    /* IT692's eth1 really is the modem, unlike ECM30's second wired port. */
    managed_fixture(false, "", "", four_g);
    config_file("board.json",
        "{\"model\":{\"id\":\"tastek,it692\"},\"network\":{\"lan\":{\"device\":\"eth0.1\"}},"
        "\"switch\":{\"switch0\":{\"ports\":[{\"num\":6,\"device\":\"eth0\"}]}}}");
    config_file("network",
        "config switch\n option name 'switch0'\n option enable_vlan '1'\n"
        "config switch_vlan\n option device 'switch0'\n option vlan '1'\n option ports '0 6t'\n"
        "config device\n option name 'br-lan'\n option type 'bridge'\n list ports 'eth0.1'\n"
        "config interface 'lan'\n option device 'br-lan'\n option proto 'static'\n"
        "config interface 'wwan_4g'\n option device 'eth1'\n option proto 'dhcp'\n option metric '10'\n"
        "config interface 'wwan_4g6'\n option device 'eth1'\n option proto 'dhcpv6'\n option metric '10'\n");
    assert(edge_network_prepare(&request, "eth1", error, sizeof(error)));
    lan_status_address = "192.0.2.22";
    confirm_network(&request);
    reported = managed_report("eth1");
    assert(reported.switch_mode_active && reported.switch_ports_count == 1U &&
           !strcmp(reported.switch_ports[0], "eth0.1"));
    network = network_snapshot();
    assert(strstr(network, "config interface 'wwan_4g6'") && strstr(network, "option device 'eth1'"));
    free(network);
    snprintf(path, sizeof(path), "%s/network", directory);
    assert(!unlink(path));
    reported = managed_report("eth1");
    assert(!reported.switch_ports_count && !reported.uplink_preference);
    snprintf(path, sizeof(path), "%s/sys-net", directory);
    reset_network();
    assert(!rmdir(path));
    const char *const cleanup[] = {"board.json", "wireless", "firewall", "live-vlans"};
    for (size_t i = 0; i < sizeof(cleanup) / sizeof(cleanup[0]); ++i) {
        snprintf(path, sizeof(path), "%s/%s", directory, cleanup[i]);
        assert(!unlink(path));
    }
}

static void network_rollback_checks(void) {
    const uint8_t platform[16] = {1, 2, 3};
    char error[257] = {0};
    iot_edge_v1_NetworkConfigRequest request = network_request();
    reset_network();
    char *baseline = network_snapshot();
    /* A partial in-memory prepare failure must restore the whole package. */
    strcpy(request.interfaces[1].previous_logical_name, "missing");
    assert(!edge_network_prepare(&request, "protected-test", error, sizeof(error)));
    expect_network(baseline);
    assert(reload_count() == 1U && !fixture_exists("network.backup"));
    for (unsigned failure = 0; failure < 3U; ++failure) {
        reset_network();
        corrupt_backup = failure == 0U;
        restore_commit_failures = failure == 1U ? 100U : 0U;
        restore_reload_failures = failure == 2U ? 100U : 0U;
        assert(!edge_network_prepare(&request, "protected-test", error, sizeof(error)));
        restore_commit_failures = 0U;
        assert(strstr(error, "rollback failed") && fixture_exists("network.backup"));
        assert(reload_count() == (failure == 2U ? 1U : 0U));
        corrupt_backup = false;
        assert(!edge_network_prepare(&request, "protected-test", error, sizeof(error)));
        assert(strstr(error, "requires recovery") && fixture_exists("network.backup"));
    }
    request.interfaces[1].previous_logical_name[0] = '\0';
    /* Both synchronous activation failure paths must commit before reloading.
     * Saved deltas from a failed transaction must not survive restoration. */
    for (unsigned pending_failure = 0; pending_failure < 2U; ++pending_failure) {
        reset_network();
        prepare_network(&request);
        config_file("delta/network",
            "network.lan.proto='dhcp'\nnetwork.injected='interface'\n");
        fail_pending = pending_failure != 0U;
        fail_fork = !fail_pending;
        assert(!edge_network_activate(30U, false, platform, request.request_id.bytes));
        expect_network(baseline);
        assert(reload_count() == 1U && !edge_network_pending());
        assert(!fixture_exists("network.backup"));
        expect_rollback(platform, request.request_id.bytes, true);
    }
    /* A persistent fork failure must not fall back to unsupervised UCI. */
    reset_network();
    prepare_network(&request);
    fail_all_forks = true;
    assert(!edge_network_activate(30U, false, platform, request.request_id.bytes));
    assert(!edge_network_pending() && !reload_count() && !recovery->attempts);
    expect_rollback(platform, request.request_id.bytes, false);
    expect_backup(baseline);
    /* Import, actual libuci commit I/O, and reload failures retain recovery
     * material and never claim a successful rollback. */
    for (unsigned failure = 0; failure < 3U; ++failure) {
        for (unsigned pending_failure = 0; pending_failure < 2U; ++pending_failure) {
            reset_network();
            prepare_network(&request);
            fail_pending = pending_failure != 0U;
            fail_fork = !fail_pending;
            corrupt_backup = failure == 0U;
            restore_commit_failures = failure == 1U ? 100U : 0U;
            restore_reload_failures = failure == 2U ? 100U : 0U;
            assert(!edge_network_activate(30U, false, platform, request.request_id.bytes));
            assert(!edge_network_pending());
            assert(reload_count() == (failure == 2U ? 1U : 0U));
            expect_rollback(platform, request.request_id.bytes, false);
            assert(!edge_network_prepare(&request, "protected-test", error, sizeof(error)));
            assert(strstr(error, "requires recovery"));
            expect_backup(baseline);
        }
    }
    for (unsigned failure = 0; failure < 3U; ++failure) {
        reset_network();
        prepare_network(&request);
        restore_commit_failures = failure == 1U ? 1U : 0U;
        restore_reload_failures = failure == 2U ? 1U : 0U;
        finish_worker(start_worker(platform, request.request_id.bytes, 0U), 0);
        expect_network(baseline);
        assert(reload_count() == (failure == 2U ? 3U : 2U) && !edge_network_pending());
        assert(!fixture_exists("network.backup"));
        expect_rollback(platform, request.request_id.bytes, true);
    }
    for (unsigned failure = 0; failure < 3U; ++failure) {
        reset_network();
        prepare_network(&request);
        corrupt_backup = failure == 0U;
        restore_commit_failures = failure == 1U ? 100U : 0U;
        restore_reload_failures = failure == 2U ? 100U : 0U;
        finish_worker(start_worker(platform, request.request_id.bytes, 0U), 1);
        assert(!edge_network_pending());
        assert(failure == 2U ? reload_count() > 2U : reload_count() == 1U);
        expect_rollback(platform, request.request_id.bytes, false);
        assert(!edge_network_prepare(&request, "protected-test", error, sizeof(error)));
        assert(strstr(error, "requires recovery"));
        expect_backup(baseline);
        if (failure == 2U)
            expect_network(baseline);
    }
    network_confirmation_checks(request, baseline);
    reset_network();
    char path[512];
    snprintf(path, sizeof(path), "%s/malformed-backup", directory);
    assert(!unlink(path));
    free(baseline);
}

int main(void) {
    assert(mkdtemp(directory));
    recovery = mmap(NULL, sizeof(*recovery), PROT_READ | PROT_WRITE,
                    MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(recovery != MAP_FAILED);
    snprintf(savedir, sizeof(savedir), "%s/delta", directory);
    assert(!mkdir(savedir, 0700));
    iot_edge_v1_CapabilityReport unready = iot_edge_v1_CapabilityReport_init_zero;
    assert(!edge_capability_collect_network(&unready, "protected-test"));
    network_file_events();
    const char *network =
        "config interface 'lan'\n option proto 'static'\n option type 'bridge'\n option ifname 'eth0 eth1'\n"
        "config interface 'guest'\n option proto 'dhcp'\n option device 'eth2'\n";
    config_file("network", network);
    char device[33], logical[33], error[257] = {0};
    assert(edge_network_gateway_resolve("lan", NULL, device, error, sizeof(error)));
    assert(!strcmp(device, "br-lan"));
    assert(edge_network_gateway_resolve("guest", NULL, device, error, sizeof(error)));
    assert(!strcmp(device, "eth2"));
    /* Disabled settings use the same configured-identity validation: no live
     * device is required, but physical and unknown logical names are rejected. */
    assert(!edge_network_gateway_resolve("br-lan", NULL, device, error, sizeof(error)));
    assert(!edge_network_gateway_resolve("eth0", NULL, device, error, sizeof(error)));
    assert(!edge_network_gateway_resolve("missing", NULL, device, error, sizeof(error)));
    assert(!edge_network_gateway_resolve("loopback", NULL, device, error, sizeof(error)));
    assert(edge_network_gateway_migrate("br-lan", logical, error, sizeof(error)));
    assert(!strcmp(logical, "lan"));
    assert(edge_network_gateway_migrate("lan", logical, error, sizeof(error)));
    assert(!strcmp(logical, "lan"));
    assert(!edge_network_gateway_migrate("unknown", logical, error, sizeof(error)));
    assert(!logical[0] && strstr(error, "no configured"));
    edge_app_config config, loaded;
    config_file("edgenode", "config node 'node'\n");
    config_file("model", "TAS-682F\n");
    assert(edge_config_load(&config, error, sizeof(error)) && !strcmp(config.model, "TAS-682F"));
    config_file("model", "changed\n");
    assert(edge_config_load(&loaded, error, sizeof(error)) && !strcmp(loaded.model, "TAS-682F"));
    char model_path[256];
    snprintf(model_path, sizeof(model_path), "%s/model", directory);
    assert(!unlink(model_path));
    node_file("");
    assert(edge_config_load(&config, error, sizeof(error)));
    assert(!config.gateway.enabled && config.gateway.unit_id == 1);
    assert(edge_network_gateway_migrate(config.gateway.interface_name, logical, error, sizeof(error)));
    strcpy(config.gateway.interface_name, logical);
    config.gateway.unit_id = 247;
    assert(edge_config_save_modbus_gateway(&config.gateway));
    assert(edge_config_load(&loaded, error, sizeof(error)));
    assert(!loaded.gateway.enabled && loaded.gateway.port == 502 &&
        loaded.gateway.unit_id == 247 && !strcmp(loaded.gateway.interface_name, "lan"));
    config.gateway.unit_id = 0;
    assert(!edge_config_save_modbus_gateway(&config.gateway));
    assert(edge_config_load(&loaded, error, sizeof(error)) && loaded.gateway.unit_id == 247);
    const char *invalid[] = {"0", "248", "256", "4294967295", "-1", "garbage"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        char unit[128];
        snprintf(unit, sizeof(unit), " option modbus_gateway_unit_id '%s'\n", invalid[i]);
        node_file(unit);
        assert(!edge_config_load(&loaded, error, sizeof(error)));
        assert(strstr(error, "between 1 and 247"));
    }
    config_file("network",
        "config interface 'lan'\n option proto 'static'\n option device 'br-lan'\n"
        "config interface 'other'\n option proto 'dhcp'\n option device 'br-lan'\n");
    assert(!edge_network_gateway_migrate("br-lan", logical, error, sizeof(error)));
    assert(!logical[0] && strstr(error, "ambiguous"));
    /* Logical deletion/rename cannot silently select another interface. */
    config_file("network", "config interface 'renamed'\n option proto 'static'\n option device 'br-lan'\n");
    assert(!edge_network_gateway_resolve("lan", NULL, device, error, sizeof(error)));
    config_file("network", "config interface 'lan'\n option proto 'static'\n option device 'new-device'\n");
    assert(edge_network_gateway_resolve("lan", NULL, device, error, sizeof(error)));
    assert(!strcmp(device, "new-device"));
    network_bridge_checks();
    network_address_checks();
    {
        iot_edge_v1_NetworkConfigRequest empty = iot_edge_v1_NetworkConfigRequest_init_zero;
        empty.request_id.size = 16U;
        empty.rollback_timeout_sec = 30U;
        empty.interfaces_count = 0U;
        assert(!edge_network_prepare(&empty, "protected-test", error, sizeof(error)));
        assert(strstr(error, "between one and eight") != NULL);
    }
    network_dhcp_checks();
    managed_network_checks();
    supervised_network_checks();
    locked_rollback(true, false);
    locked_rollback(false, false);
    locked_rollback(false, true);
    network_rollback_checks();
    assert(!munmap(recovery, sizeof(*recovery)));
    char path[256];
    snprintf(path, sizeof(path), "%s/network", directory); assert(!unlink(path));
    snprintf(path, sizeof(path), "%s/edgenode", directory); assert(!unlink(path));
    snprintf(path, sizeof(path), "%s/delta/edgenode", directory);
    assert(!unlink(path) || errno == ENOENT);
    assert(!rmdir(savedir));
    assert(!rmdir(directory));
    puts("Modbus gateway UCI configuration checks passed");
    return 0;
}
