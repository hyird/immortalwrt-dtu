#define _GNU_SOURCE
#include "edge_capability.h"
#include "edge_config.h"
#include "edge_network.h"
#include "edge_process.h"
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <ev.h>
#include <stdio.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <uci.h>

static char directory[] = "/tmp/edge-gateway-config-XXXXXX";
static char savedir[256];
static bool fail_pending, corrupt_backup, restoring;
static unsigned restore_commit_failures, restore_reload_failures, restore_attempts, sleeps;
static int detach_result = -1, apply_reload_result;
static uint64_t now_ms;

enum { PAUSE_RELOAD = 1, PAUSE_WINDOW = 2, PAUSE_RESTORE = 4 };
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
    if (strncmp(path, prefix, strlen(prefix)))
        return path;
    const int length = snprintf(output, 512, "%s/%s", directory, path + strlen(prefix));
    assert(length > 0 && length < 512);
    return output;
}

unsigned __wrap_if_nametoindex(const char *name) {
    static const char *const present[] = {"lo", "eth0", "eth0.1", "phy0-ap0", "guest-test"};
    for (size_t i = 0; i < sizeof(present) / sizeof(present[0]); ++i)
        if (!strcmp(name, present[i]))
            return (unsigned)i + 1U;
    return 0U;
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

int __real_open(const char *path, int flags, ...);
int __wrap_open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode = va_arg(args, int);
        va_end(args);
    }
    if (fail_pending && !strcmp(path, "/tmp/edgenode/network.pending") &&
        (flags & O_CREAT)) {
        errno = EACCES;
        return -1;
    }
    char mapped[512];
    return __real_open(sandbox_path(path, mapped), flags, mode);
}

FILE *__real_fopen(const char *path, const char *mode);
FILE *__wrap_fopen(const char *path, const char *mode) {
    char mapped[512];
    if (!strcmp(path, "/tmp/edgenode/network.backup") && !strcmp(mode, "r")) {
        restoring = true;
        assert(restore_attempts < 8U);
        if (restore_attempts++ == 0U)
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
    char mapped[512];
    return __real_access(sandbox_path(path, mapped), mode);
}

int __real_unlink(const char *path);
int __wrap_unlink(const char *path) {
    char mapped[512];
    return __real_unlink(sandbox_path(path, mapped));
}

int __wrap_edge_process_run(const char *const argv[], int input, int output) {
    assert(!strcmp(argv[0], "/etc/init.d/network") &&
           !strcmp(argv[1], "reload") && !argv[2] && input == -1 && output == -1);
    char path[512];
    snprintf(path, sizeof(path), "%s/reloads", directory);
    FILE *file = __real_fopen(path, "a");
    assert(file && fputc('R', file) == 'R' && !fclose(file));
    if (!restoring) {
        checkpoint(PAUSE_RELOAD, 'A');
        if (pause_stages & PAUSE_RELOAD)
            now_ms += 35000U;
        return apply_reload_result;
    }
    if (restore_reload_failures != 0U) {
        --restore_reload_failures;
        return 7;
    }
    return 0;
}

int __wrap_edge_process_detach(void) { return detach_result; }
void __wrap_edge_process_close_inherited_fds(int keep) { (void)keep; }
unsigned __wrap_sleep(unsigned seconds) {
    assert(seconds == 1U);
    if (++sleeps == 2U)
        checkpoint(PAUSE_WINDOW, 'C');
    now_ms += seconds * 1000U;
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
struct uci_context *__real_uci_alloc_context(void);
struct uci_context *__wrap_uci_alloc_context(void) {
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
        if (restore_commit_failures && restoring) {
            --restore_commit_failures;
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
    struct ev_loop *loop = ev_loop_new(0);
    assert(loop);
    unsigned changes = 0U;
    bool ubus_available;
    edge_network_watch *watch = edge_network_watch_open(loop, logical_changed,
        inventory_changed, &changes, &ubus_available);
    assert(watch);
    config_file("watched-config/network", "config interface 'lan'\n");
    ev_run(loop, EVRUN_NOWAIT);
    assert(changes > 0U);
    const unsigned after_config = changes;
    config_file("network.pending", "pending");
    assert(!unlink(pending_path));
    ev_run(loop, EVRUN_NOWAIT);
    assert(changes > after_config);
    edge_network_watch_close(watch);
    ev_loop_destroy(loop);
    snprintf(config_path, sizeof(config_path), "%s/watched-config/network", directory);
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

static char *network_snapshot(void) {
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    char *text = NULL;
    size_t size = 0;
    FILE *output = open_memstream(&text, &size);
    assert(context && output && uci_load(context, "network", &package) == UCI_OK);
    assert(uci_export(context, output, package, true) == UCI_OK && !fclose(output));
    uci_unload(context, package);
    uci_free_context(context);
    return text;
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
    restore_commit_failures = restore_reload_failures = restore_attempts = sleeps = 0U;
    now_ms = 1000U;
    detach_result = -1;
    apply_reload_result = 0;
    const char *files[] = {"network.backup", "network.pending",
        "network.rolled-back", "network.rollback-failed", "reloads", "delta/network",
        "malformed-backup"};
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

static pid_t start_worker(const uint8_t platform[16], const uint8_t request[16],
                          unsigned stages) {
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
        detach_result = 0;
        (void)edge_network_activate(30U, platform, request);
        _exit(99);
    }
    if (stages) {
        assert(!close(events[1]) && !close(resume[0]));
        event_read = events[0];
        resume_write = resume[1];
    }
    return worker;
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
    uint8_t owner[16], id[16];
    bool restored;
    assert(edge_network_take_rollback(owner, id, &restored));
    assert(!memcmp(owner, platform, 16U) && !memcmp(id, request, 16U));
    assert(restored == expected_restored);
    assert(!edge_network_take_rollback(owner, id, &restored));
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
    assert(!edge_network_probe_ready(owner, id));
    assert(!edge_network_confirm(owner, request.request_id.bytes));
    now_ms += 35000U; /* The apply reload has already outlasted the confirmation window. */
    assert(!edge_network_probe_ready(owner, id));
    resume_worker();
    expect_checkpoint('C');
    assert(!edge_network_probe_ready(unrelated, id));
    assert(!edge_network_confirm(unrelated, request.request_id.bytes));
    assert(edge_network_probe_ready(owner, id));
    assert(!memcmp(id, request.request_id.bytes, sizeof(id)));
    assert(edge_network_confirm(owner, id));
    assert(!edge_network_probe_ready(owner, id) && !edge_network_confirm(owner, id));
    resume_worker();
    finish_worker(worker, 0);
    expect_network(staged);
    free(staged);
    assert(reload_count() == 1U && !edge_network_pending());
    assert(!fixture_exists("network.backup") &&
           !edge_network_take_rollback(id, prior_request, &restored));

    reset_network();
    memcpy(prior_request, request.request_id.bytes, sizeof(prior_request));
    ++request.request_id.bytes[0];
    prepare_network(&request);
    worker = start_worker(owner, request.request_id.bytes, PAUSE_WINDOW);
    expect_checkpoint('C');
    assert(edge_network_probe_ready(owner, id));
    assert(!edge_network_confirm(owner, prior_request));
    /* Confirmation must close at the deadline even if the worker has not
     * yet woken up to begin restoring. */
    now_ms += 31000U;
    assert(!edge_network_probe_ready(owner, id));
    assert(!edge_network_confirm(owner, request.request_id.bytes));
    resume_worker();
    finish_worker(worker, 0);
    expect_network(baseline);
    expect_rollback(owner, request.request_id.bytes, true);

    reset_network();
    prepare_network(&request);
    apply_reload_result = 7;
    worker = start_worker(owner, request.request_id.bytes, PAUSE_WINDOW | PAUSE_RESTORE);
    expect_checkpoint('R'); /* A failed apply must never wait for a pong. */
    assert(edge_network_pending());
    assert(!edge_network_probe_ready(owner, id));
    assert(!edge_network_confirm(owner, request.request_id.bytes));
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
    const pid_t worker = start_worker(platform, request->request_id.bytes, PAUSE_WINDOW);
    expect_checkpoint('C');
    assert(edge_network_probe_ready(platform, id));
    assert(edge_network_confirm(platform, id));
    resume_worker();
    finish_worker(worker, 0);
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

    const char *const files[] = {"sys-net/eth0", "sys-net/eth0.1", "sys-net/phy0-ap0",
                                  "board.json", "wireless"};
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
        snprintf(path, sizeof(path), "%s/%s", directory, files[i]);
        assert(!unlink(path));
    }
    snprintf(path, sizeof(path), "%s/sys-net", directory);
    assert(!rmdir(path));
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
        assert(!edge_network_activate(30U, platform, request.request_id.bytes));
        expect_network(baseline);
        assert(reload_count() == 1U && !edge_network_pending());
        assert(!fixture_exists("network.backup"));
        expect_rollback(platform, request.request_id.bytes, true);
    }
    /* Import, actual libuci commit I/O, and reload failures retain recovery
     * material and never claim a successful rollback. */
    for (unsigned failure = 0; failure < 3U; ++failure) {
        for (unsigned pending_failure = 0; pending_failure < 2U; ++pending_failure) {
            reset_network();
            prepare_network(&request);
            fail_pending = pending_failure != 0U;
            corrupt_backup = failure == 0U;
            restore_commit_failures = failure == 1U ? 100U : 0U;
            restore_reload_failures = failure == 2U ? 100U : 0U;
            assert(!edge_network_activate(30U, platform, request.request_id.bytes));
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
    assert(edge_network_gateway_resolve("lan", false, device, error, sizeof(error)));
    assert(!strcmp(device, "br-lan"));
    assert(edge_network_gateway_resolve("guest", false, device, error, sizeof(error)));
    assert(!strcmp(device, "eth2"));
    /* Disabled settings use the same configured-identity validation: no live
     * device is required, but physical and unknown logical names are rejected. */
    assert(!edge_network_gateway_resolve("br-lan", false, device, error, sizeof(error)));
    assert(!edge_network_gateway_resolve("eth0", false, device, error, sizeof(error)));
    assert(!edge_network_gateway_resolve("missing", false, device, error, sizeof(error)));
    assert(!edge_network_gateway_resolve("loopback", false, device, error, sizeof(error)));
    assert(edge_network_gateway_migrate("br-lan", logical, error, sizeof(error)));
    assert(!strcmp(logical, "lan"));
    assert(edge_network_gateway_migrate("lan", logical, error, sizeof(error)));
    assert(!strcmp(logical, "lan"));
    assert(!edge_network_gateway_migrate("unknown", logical, error, sizeof(error)));
    assert(!logical[0] && strstr(error, "no configured"));
    node_file("");
    edge_app_config config, loaded;
    assert(edge_config_load(&config, error, sizeof(error)));
    assert(!config.modbus_gateway && config.modbus_gateway_unit_id == 1);
    assert(edge_network_gateway_migrate(config.modbus_gateway_interface, logical, error, sizeof(error)));
    strcpy(config.modbus_gateway_interface, logical);
    config.modbus_gateway_unit_id = 247;
    assert(edge_config_save_modbus_gateway(&config));
    assert(edge_config_load(&loaded, error, sizeof(error)));
    assert(!loaded.modbus_gateway && loaded.modbus_gateway_port == 502 &&
        loaded.modbus_gateway_unit_id == 247 && !strcmp(loaded.modbus_gateway_interface, "lan"));
    config.modbus_gateway_unit_id = 0;
    assert(!edge_config_save_modbus_gateway(&config));
    assert(edge_config_load(&loaded, error, sizeof(error)) && loaded.modbus_gateway_unit_id == 247);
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
    assert(!edge_network_gateway_resolve("lan", false, device, error, sizeof(error)));
    config_file("network", "config interface 'lan'\n option proto 'static'\n option device 'new-device'\n");
    assert(edge_network_gateway_resolve("lan", false, device, error, sizeof(error)));
    assert(!strcmp(device, "new-device"));
    network_bridge_checks();
    network_rollback_checks();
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
