#include "edge_network.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <net/if.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <uci.h>
#include <ev.h>
#include <libubus.h>
#include <libubox/blobmsg.h>
#include <stdlib.h>

#include "edge_interface.h"
#include "edge_process.h"
#include "edge_util.h"

#define NETWORK_BACKUP "/tmp/edgenode/network.backup"
#define NETWORK_PENDING "/tmp/edgenode/network.pending"
#define NETWORK_CONFIRMED UINT64_MAX
#define NETWORK_ROLLED_BACK "/tmp/edgenode/network.rolled-back"
#define NETWORK_ROLLBACK_FAILED "/tmp/edgenode/network.rollback-failed"

#define NETWORK_RESTORE_ATTEMPTS 3U

typedef struct {
    uint8_t platform_id[16];
    uint8_t request_id[16];
} edge_network_marker;

typedef struct {
    edge_network_marker ids;
    uint64_t deadline_ms;
} edge_network_transaction;

static bool reload_network(void);
static bool restore_network_once(void);

static void set_error(char *output, size_t capacity, const char *message) {
    edge_set_error(output, capacity, message != NULL ? message : "network error");
}

bool edge_network_pending(void) {
    return access(NETWORK_PENDING, F_OK) == 0;
}

static bool parse_ipv4(const char *text, uint32_t *value) {
    struct in_addr address;
    if (text == NULL || inet_pton(AF_INET, text, &address) != 1)
        return false;
    *value = ntohl(address.s_addr);
    return true;
}

bool edge_network_validate_static(const char *ip, uint32_t prefix_length,
                                  const char *gateway, char *error, size_t error_size) {
    uint32_t address = 0U;
    if (!parse_ipv4(ip, &address)) {
        set_error(error, error_size, "static IPv4 address is invalid");
        return false;
    }
    if (prefix_length == 0U || prefix_length > 30U) {
        set_error(error, error_size, "static IPv4 prefix must be between 1 and 30");
        return false;
    }
    const uint32_t mask = 0xFFFFFFFFU << (32U - prefix_length);
    const uint32_t host = address & ~mask;
    if (host == 0U || host == ~mask) {
        set_error(error, error_size, "static IPv4 cannot be network or broadcast address");
        return false;
    }
    if (gateway != NULL && gateway[0] != '\0') {
        uint32_t gateway_value = 0U;
        if (!parse_ipv4(gateway, &gateway_value) ||
            (gateway_value & mask) != (address & mask) || gateway_value == address) {
            set_error(error, error_size, "gateway must be a different host in the subnet");
            return false;
        }
        const uint32_t gateway_host = gateway_value & ~mask;
        if (gateway_host == 0U || gateway_host == ~mask) {
            set_error(error, error_size, "gateway cannot be network or broadcast address");
            return false;
        }
    }
    return true;
}

static bool valid_section_name(const char *value) {
    if (value == NULL || value[0] == '\0' || strlen(value) > 15U)
        return false;
    for (; *value != '\0'; ++value)
        if (!isalnum((unsigned char)*value) && *value != '_')
            return false;
    return true;
}

static bool valid_device_name(const char *value) {
    if (value == NULL || value[0] == '\0' || strlen(value) > 32U)
        return false;
    for (; *value != '\0'; ++value)
        if (!isalnum((unsigned char)*value) && *value != '_' && *value != '-' &&
            *value != '.' && *value != ':')
            return false;
    return true;
}

static bool protected_device(const char *name, const char *protected_name) {
    if (edge_interface_is_managed_vpn(name))
        return true;
    if (name == NULL || protected_name == NULL || protected_name[0] == '\0')
        return false;
    const size_t length = strlen(protected_name);
    return strcmp(name, protected_name) == 0 ||
           (strncmp(name, protected_name, length) == 0 &&
            (name[length] == '.' || name[length] == ':'));
}

static bool request_modifies(const iot_edge_v1_NetworkConfigRequest *request,
                             const char *logical_name) {
    for (pb_size_t index = 0; index < request->interfaces_count; ++index) {
        const iot_edge_v1_NetworkInterfaceConfig *config = &request->interfaces[index];
        if (strcmp(config->logical_name, logical_name) == 0 ||
            (config->previous_logical_name[0] != '\0' &&
             strcmp(config->previous_logical_name, logical_name) == 0))
            return true;
    }
    return false;
}

static bool request_uses_device(const iot_edge_v1_NetworkConfigRequest *request,
                                const char *device) {
    for (pb_size_t index = 0; index < request->interfaces_count; ++index) {
        const iot_edge_v1_NetworkInterfaceConfig *config = &request->interfaces[index];
        if (config->operation !=
            iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT)
            continue;
        if (!config->bridge && strcmp(config->device, device) == 0)
            return true;
        for (pb_size_t port = 0; port < config->bridge_ports_count; ++port)
            if (strcmp(config->bridge_ports[port], device) == 0)
                return true;
    }
    return false;
}

static bool validate_devices(const iot_edge_v1_NetworkConfigRequest *request,
                             const char *protected_name, char *error, size_t error_size) {
    char selected[64][33] = {{0}};
    size_t selected_count = 0U;
    for (pb_size_t index = 0; index < request->interfaces_count; ++index) {
        const iot_edge_v1_NetworkInterfaceConfig *config = &request->interfaces[index];
        if (config->operation !=
            iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT)
            continue;
        const pb_size_t count = config->bridge ? config->bridge_ports_count : 1U;
        for (pb_size_t item = 0; item < count; ++item) {
            const char *device =
                config->bridge ? config->bridge_ports[item] : config->device;
            if (!valid_device_name(device) || protected_device(device, protected_name)) {
                set_error(error, error_size,
                          "network request contains an invalid or protected 4G device");
                return false;
            }
            if (if_nametoindex(device) == 0U) {
                set_error(error, error_size, "network request contains an unknown device");
                return false;
            }
            for (size_t previous = 0; previous < selected_count; ++previous)
                if (strcmp(selected[previous], device) == 0) {
                    set_error(error, error_size,
                              "one device cannot be assigned to multiple interfaces");
                    return false;
                }
            snprintf(selected[selected_count++], sizeof(selected[0]), "%s", device);
        }
    }
    return true;
}

static size_t split_devices(const char *value, char output[][33], size_t capacity,
                            size_t count) {
    if (value == NULL)
        return count;
    while (*value != '\0' && count < capacity) {
        while (isspace((unsigned char)*value))
            ++value;
        if (*value == '\0')
            break;
        const char *end = value;
        while (*end != '\0' && !isspace((unsigned char)*end))
            ++end;
        const size_t length = (size_t)(end - value);
        if (length != 0U && length < 33U) {
            memcpy(output[count], value, length);
            output[count][length] = '\0';
            ++count;
        }
        value = end;
    }
    return count;
}

static size_t option_devices(struct uci_context *context, struct uci_section *section,
                             const char *name, char output[][33], size_t capacity,
                             size_t count) {
    struct uci_option *option = uci_lookup_option(context, section, name);
    if (option == NULL)
        return count;
    if (option->type == UCI_TYPE_STRING)
        return split_devices(option->v.string, output, capacity, count);
    if (option->type == UCI_TYPE_LIST) {
        struct uci_element *element;
        uci_foreach_element(&option->v.list, element) {
            count = split_devices(element->name, output, capacity, count);
            if (count == capacity)
                break;
        }
    }
    return count;
}

bool edge_network_interface_device(struct uci_context *context, struct uci_section *section,
                                    char device[33]) {
    if (!section || strcmp(section->type, "interface") ||
        !valid_section_name(section->e.name) || !strcmp(section->e.name, "loopback"))
        return false;
    const char *proto = uci_lookup_option_string(context, section, "proto");
    if (!proto || (strcmp(proto, "static") && strcmp(proto, "dhcp"))) return false;
    char devices[8][33] = {{0}};
    size_t count = option_devices(context, section, "device", devices, 8U, 0U);
    if (!count) count = option_devices(context, section, "ifname", devices, 8U, 0U);
    const char *type = uci_lookup_option_string(context, section, "type");
    if (type && !strcmp(type, "bridge"))
        snprintf(device, 33U, "br-%s", section->e.name);
    else if (count == 1U)
        snprintf(device, 33U, "%s", devices[0]);
    else return false;
    return valid_device_name(device);
}

typedef struct { char device[33], l3_device[33]; bool up; } edge_network_status;

static void network_status_reply(struct ubus_request *request, int type, struct blob_attr *message) {
    (void)type;
    static const struct blobmsg_policy policy[] = {
        {.name = "device", .type = BLOBMSG_TYPE_STRING},
        {.name = "l3_device", .type = BLOBMSG_TYPE_STRING},
        {.name = "up", .type = BLOBMSG_TYPE_BOOL},
    };
    struct blob_attr *fields[3] = {0};
    if (!message) return;
    blobmsg_parse(policy, 3, fields, blob_data(message), blob_len(message));
    edge_network_status *status = request->priv;
    if (fields[0] && strlen(blobmsg_get_string(fields[0])) < sizeof(status->device))
        snprintf(status->device, sizeof(status->device), "%s", blobmsg_get_string(fields[0]));
    if (fields[1] && strlen(blobmsg_get_string(fields[1])) < sizeof(status->l3_device))
        snprintf(status->l3_device, sizeof(status->l3_device), "%s", blobmsg_get_string(fields[1]));
    status->up = fields[2] && blobmsg_get_bool(fields[2]);
}

bool edge_network_gateway_resolve(const char *logical_name, bool runtime,
                                   char device[33], char *error, size_t error_size) {
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    bool found = false;
    if (context && valid_section_name(logical_name) &&
        uci_load(context, "network", &package) == UCI_OK) {
        struct uci_section *section = uci_lookup_section(context, package, logical_name);
        found = edge_network_interface_device(context, section, device);
    }
    if (package) uci_unload(context, package);
    if (context) uci_free_context(context);
    if (!found) {
        set_error(error, error_size, "gateway requires an existing UCI logical interface");
        return false;
    }
    if (!runtime) return true;
    struct ubus_context *bus = ubus_connect(NULL);
    char object[64];
    snprintf(object, sizeof(object), "network.interface.%s", logical_name);
    uint32_t id = 0;
    edge_network_status status = {0};
    const bool ok = bus && !ubus_lookup_id(bus, object, &id) &&
        !ubus_invoke(bus, id, "status", NULL, network_status_reply, &status, 1000);
    if (bus) ubus_free(bus);
    /* During reload netifd can still report the old device. Never keep serving
     * that device once UCI has assigned a different one to this identity. */
    if (!ok || !status.up || strcmp(status.device, device)) {
        set_error(error, error_size, "logical interface is down or its runtime device does not match UCI");
        return false;
    }
    const char *resolved = status.l3_device[0] ? status.l3_device : status.device;
    if (!valid_device_name(resolved) || strlen(resolved) >= IFNAMSIZ || !if_nametoindex(resolved)) {
        set_error(error, error_size, "logical interface has no usable L3 device");
        return false;
    }
    snprintf(device, 33U, "%s", resolved);
    return true;
}

bool edge_network_gateway_migrate(const char *previous, char logical_name[33],
                                   char *error, size_t error_size) {
    char device[33];
    if (edge_network_gateway_resolve(previous, false, device, NULL, 0U)) {
        snprintf(logical_name, 33U, "%s", previous);
        return true;
    }
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    size_t matches = 0U;
    if (context && previous && previous[0] &&
        uci_load(context, "network", &package) == UCI_OK) {
        struct uci_element *element;
        uci_foreach_element(&package->sections, element) {
            if (edge_network_interface_device(context, uci_to_section(element), device) &&
                !strcmp(device, previous)) {
                ++matches;
                snprintf(logical_name, 33U, "%s", element->name);
            }
        }
    }
    if (package) uci_unload(context, package);
    if (context) uci_free_context(context);
    if (matches == 1U) return true;
    logical_name[0] = '\0';
    set_error(error, error_size, matches ? "legacy gateway device has ambiguous logical interfaces" :
        "legacy gateway device has no configured logical interface");
    return false;
}

struct edge_network_watch {
    struct ev_loop *loop;
    ev_io io;
    struct ubus_context bus;
    struct ubus_event_handler interface_event, config_event;
    void (*changed)(void *context, bool available);
    void *context;
};

static void network_event(struct ubus_context *bus, struct ubus_event_handler *handler,
                           const char *type, struct blob_attr *message) {
    (void)handler; (void)type; (void)message;
    edge_network_watch *watch = container_of(bus, edge_network_watch, bus);
    watch->changed(watch->context, true);
}

static void network_lost(struct ubus_context *bus) {
    edge_network_watch *watch = container_of(bus, edge_network_watch, bus);
    ev_io_stop(watch->loop, &watch->io);
    watch->changed(watch->context, false);
}

static void network_ready(struct ev_loop *loop, ev_io *io, int events) {
    (void)loop;
    edge_network_watch *watch = io->data;
    if (events & EV_ERROR) network_lost(&watch->bus);
    else ubus_handle_event(&watch->bus);
}

edge_network_watch *edge_network_watch_open(struct ev_loop *loop,
    void (*changed)(void *context, bool available), void *context) {
    edge_network_watch *watch = calloc(1U, sizeof(*watch));
    if (!watch) return NULL;
    if (ubus_connect_ctx(&watch->bus, NULL)) { free(watch); return NULL; }
    watch->loop = loop; watch->changed = changed; watch->context = context;
    watch->bus.connection_lost = network_lost;
    watch->interface_event.cb = watch->config_event.cb = network_event;
    if (ubus_register_event_handler(&watch->bus, &watch->interface_event, "network.interface") ||
        ubus_register_event_handler(&watch->bus, &watch->config_event, "config.change")) {
        ubus_shutdown(&watch->bus); free(watch); return NULL;
    }
    ev_io_init(&watch->io, network_ready, watch->bus.sock.fd, EV_READ);
    watch->io.data = watch;
    ev_io_start(loop, &watch->io);
    return watch;
}

void edge_network_watch_close(edge_network_watch *watch) {
    if (!watch) return;
    ev_io_stop(watch->loop, &watch->io);
    ubus_shutdown(&watch->bus);
    free(watch);
}

static bool validate_existing_ownership(
    const iot_edge_v1_NetworkConfigRequest *request, const char *protected_name,
    char *error, size_t error_size) {
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    if (context == NULL || uci_load(context, "network", &package) != UCI_OK) {
        if (context != NULL)
            uci_free_context(context);
        set_error(error, error_size, "cannot read UCI network configuration");
        return false;
    }
    bool valid = true;
    struct uci_element *element;
    uci_foreach_element(&package->sections, element) {
        struct uci_section *section = uci_to_section(element);
        if (strcmp(section->type, "interface") != 0)
            continue;
        char devices[8][33] = {{0}};
        size_t count = option_devices(context, section, "ifname", devices, 8U, 0U);
        if (count == 0U)
            count = option_devices(context, section, "device", devices, 8U, 0U);
        bool owns_protected_device = false;
        for (size_t index = 0; index < count; ++index)
            if (protected_device(devices[index], protected_name))
                owns_protected_device = true;
        if (request_modifies(request, element->name)) {
            if (owns_protected_device) {
                set_error(error, error_size,
                          "logical interface owns the protected 4G uplink");
                valid = false;
            }
            continue;
        }
        for (size_t index = 0; index < count; ++index)
            if (request_uses_device(request, devices[index])) {
                set_error(error, error_size,
                          "device is already owned by another UCI logical interface");
                valid = false;
                break;
            }
        if (!valid)
            break;
    }
    uci_unload(context, package);
    uci_free_context(context);
    return valid;
}

static bool validate_request(const iot_edge_v1_NetworkConfigRequest *request,
                             const char *protected_name, char *error, size_t error_size) {
    if (request == NULL || request->request_id.size != 16U ||
        request->interfaces_count == 0U || request->interfaces_count > 8U) {
        set_error(error, error_size,
                  "network request must contain between one and eight interfaces");
        return false;
    }
    if (request->rollback_timeout_sec < 30U ||
        request->rollback_timeout_sec > 300U) {
        set_error(error, error_size, "rollback timeout must be between 30 and 300 seconds");
        return false;
    }
    for (pb_size_t index = 0; index < request->interfaces_count; ++index) {
        const iot_edge_v1_NetworkInterfaceConfig *config = &request->interfaces[index];
        if (!valid_section_name(config->logical_name) ||
            strcmp(config->logical_name, "loopback") == 0) {
            set_error(error, error_size, "UCI logical interface name is invalid");
            return false;
        }
        if (config->previous_logical_name[0] != '\0' &&
            (config->operation !=
                 iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT ||
             !valid_section_name(config->previous_logical_name) ||
             strcmp(config->previous_logical_name, "loopback") == 0 ||
             strcmp(config->previous_logical_name, config->logical_name) == 0)) {
            set_error(error, error_size, "previous UCI logical interface name is invalid");
            return false;
        }
        for (pb_size_t previous = 0; previous < index; ++previous)
            if (strcmp(request->interfaces[previous].logical_name,
                       config->logical_name) == 0) {
                set_error(error, error_size, "logical interface is duplicated");
                return false;
            }
        for (pb_size_t previous = 0; previous < index; ++previous)
            if (config->previous_logical_name[0] != '\0' &&
                strcmp(request->interfaces[previous].previous_logical_name,
                       config->previous_logical_name) == 0) {
                set_error(error, error_size, "previous logical interface is duplicated");
                return false;
            }
        if (config->operation ==
            iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_DELETE)
            continue;
        if (config->operation !=
            iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_UPSERT) {
            set_error(error, error_size, "network operation is invalid");
            return false;
        }
        if (config->mode !=
                iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_DHCP &&
            config->mode !=
                iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC) {
            set_error(error, error_size, "address mode must be DHCP or static");
            return false;
        }
        if (config->bridge) {
            if (strlen(config->logical_name) > 12U || config->device[0] != '\0' ||
                config->bridge_ports_count == 0U ||
                config->bridge_ports_count > 8U) {
                set_error(error, error_size, "bridge interface or member list is invalid");
                return false;
            }
        } else if (config->device[0] == '\0' ||
                   config->bridge_ports_count != 0U) {
            set_error(error, error_size, "non-bridge interface must use one device");
            return false;
        }
        if (config->mode ==
            iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC) {
            if (!edge_network_validate_static(config->ip, config->prefix_length,
                                              config->gateway, error, error_size))
                return false;
        } else if (config->ip[0] != '\0' || config->prefix_length != 0U ||
                   config->gateway[0] != '\0') {
            set_error(error, error_size, "DHCP interface cannot contain a static address");
            return false;
        }
    }
    return validate_devices(request, protected_name, error, error_size) &&
           validate_existing_ownership(request, protected_name, error, error_size);
}

static bool backup_network(void) {
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    if (context == NULL || uci_load(context, "network", &package) != UCI_OK) {
        if (context != NULL)
            uci_free_context(context);
        return false;
    }
    const int fd = open(NETWORK_BACKUP, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    FILE *output = fd >= 0 ? fdopen(fd, "w") : NULL;
    if (output == NULL) {
        if (fd >= 0) {
            close(fd);
            unlink(NETWORK_BACKUP);
        }
        uci_unload(context, package);
        uci_free_context(context);
        return false;
    }
    const bool exported = uci_export(context, output, package, true) == UCI_OK &&
                          fflush(output) == 0 && fsync(fileno(output)) == 0;
    const bool closed = fclose(output) == 0;
    uci_unload(context, package);
    uci_free_context(context);
    if (!exported || !closed)
        unlink(NETWORK_BACKUP);
    return exported && closed;
}

static void prefix_to_mask(uint32_t prefix, char output[16]) {
    const uint32_t mask = htonl(0xFFFFFFFFU << (32U - prefix));
    (void)inet_ntop(AF_INET, &mask, output, 16U);
}

static bool set_option(struct uci_context *context, struct uci_package *package,
                       struct uci_section *section, const char *option,
                       const char *value) {
    struct uci_ptr ptr = {
        .p = package,
        .s = section,
        .option = option,
        .value = value,
    };
    return uci_set(context, &ptr) == UCI_OK;
}

static bool delete_option(struct uci_context *context, struct uci_package *package,
                          struct uci_section *section, const char *option) {
    struct uci_option *existing = uci_lookup_option(context, section, option);
    if (existing == NULL)
        return true;
    struct uci_ptr ptr = {
        .p = package,
        .s = section,
        .option = option,
        .o = existing,
    };
    return uci_delete(context, &ptr) == UCI_OK;
}

static bool apply_interface(struct uci_context *context,
                            struct uci_package *package,
                            const iot_edge_v1_NetworkInterfaceConfig *config) {
    if (config->operation ==
        iot_edge_v1_NetworkConfigOperation_NETWORK_CONFIG_DELETE) {
        struct uci_section *existing =
            uci_lookup_section(context, package, config->logical_name);
        if (existing != NULL) {
            struct uci_ptr ptr = {.p = package, .s = existing};
            if (uci_delete(context, &ptr) != UCI_OK)
                return false;
        }
        return true;
    }

    if (config->previous_logical_name[0] != '\0') {
        struct uci_section *previous =
            uci_lookup_section(context, package, config->previous_logical_name);
        if (previous == NULL)
            return false;
        struct uci_ptr rename_ptr = {
            .p = package,
            .s = previous,
            .value = config->logical_name,
        };
        if (uci_rename(context, &rename_ptr) != UCI_OK)
            return false;
    }

    struct uci_ptr section_ptr = {
        .package = "network",
        .p = package,
        .section = config->logical_name,
        .value = "interface",
    };
    if (uci_set(context, &section_ptr) != UCI_OK)
        return false;
    struct uci_section *section =
        uci_lookup_section(context, package, config->logical_name);
    if (section == NULL)
        return false;

    const char *protocol =
        config->mode == iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC
            ? "static"
            : "dhcp";
    bool applied = set_option(context, package, section, "proto", protocol);
    if (config->bridge) {
        char members[272] = {0};
        size_t offset = 0U;
        for (pb_size_t index = 0; index < config->bridge_ports_count; ++index) {
            const int written =
                snprintf(members + offset, sizeof(members) - offset, "%s%s",
                         index == 0U ? "" : " ", config->bridge_ports[index]);
            if (written < 0 || (size_t)written >= sizeof(members) - offset)
                return false;
            offset += (size_t)written;
        }
        applied = applied && set_option(context, package, section, "type", "bridge") &&
                  set_option(context, package, section, "ifname", members) &&
                  delete_option(context, package, section, "device");
    } else {
        applied = applied && delete_option(context, package, section, "type") &&
                  set_option(context, package, section, "ifname", config->device) &&
                  delete_option(context, package, section, "device");
    }
    if (config->mode ==
        iot_edge_v1_NetworkAddressMode_NETWORK_ADDRESS_STATIC) {
        char netmask[16];
        prefix_to_mask(config->prefix_length, netmask);
        applied = applied && set_option(context, package, section, "ipaddr", config->ip) &&
                  set_option(context, package, section, "netmask", netmask);
        applied = applied &&
                  (config->gateway[0] != '\0'
                       ? set_option(context, package, section, "gateway", config->gateway)
                       : delete_option(context, package, section, "gateway"));
    } else {
        applied = applied && delete_option(context, package, section, "ipaddr") &&
                  delete_option(context, package, section, "netmask") &&
                  delete_option(context, package, section, "gateway");
    }
    return applied;
}

bool edge_network_prepare(const iot_edge_v1_NetworkConfigRequest *request,
                          const char *protected_device_name, char *error,
                          size_t error_size) {
    if (edge_network_pending()) {
        set_error(error, error_size, "another network change is waiting for confirmation");
        return false;
    }
    if (access(NETWORK_BACKUP, F_OK) == 0) {
        set_error(error, error_size, "previous network backup requires recovery");
        return false;
    }
    if (!validate_request(request, protected_device_name, error, error_size))
        return false;
    if (!backup_network()) {
        set_error(error, error_size, "cannot back up UCI network configuration");
        return false;
    }
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    bool applied = context != NULL && uci_load(context, "network", &package) == UCI_OK;
    for (pb_size_t index = 0; index < request->interfaces_count && applied; ++index)
        applied = apply_interface(context, package, &request->interfaces[index]);
    if (applied)
        applied = uci_save(context, package) == UCI_OK &&
                  uci_commit(context, &package, false) == UCI_OK;
    if (package != NULL)
        uci_unload(context, package);
    if (context != NULL)
        uci_free_context(context);
    if (!applied) {
        if (restore_network_once()) {
            unlink(NETWORK_BACKUP);
            set_error(error, error_size, "UCI rejected the network configuration");
        } else {
            set_error(error, error_size,
                      "UCI rejected the network configuration; rollback failed, backup retained");
        }
        return false;
    }
    return true;
}

static bool restore_network_once(void) {
    FILE *input = fopen(NETWORK_BACKUP, "r");
    if (input == NULL)
        return false;
    struct uci_context *context = uci_alloc_context();
    struct uci_package *package = NULL;
    bool restored = context != NULL &&
                    uci_import(context, input, "network", &package, true) == UCI_OK &&
                    package != NULL && !ferror(input);
    const bool closed = fclose(input) == 0;
    /* Imported packages have no path or delta backing. Overwrite commit assigns
     * the configured path and writes the complete backup, rather than merging
     * the rejected transaction's changes back into it. */
    if (restored && closed)
        restored = uci_commit(context, &package, true) == UCI_OK;
    else
        restored = false;
    if (package != NULL) {
        uci_unload(context, package);
        package = NULL;
    }
    if (restored) {
        /* A failed prepare commit can leave saved deltas. Drop those too, or
         * the next UCI load would reapply the rejected configuration. */
        struct uci_ptr ptr = {.package = "network"};
        restored = uci_revert(context, &ptr) == UCI_OK;
        if (ptr.p != NULL)
            uci_unload(context, ptr.p);
    }
    if (context != NULL)
        uci_free_context(context);
    if (!restored)
        return false;
    return reload_network();
}

static bool reload_network(void) {
    const char *reload[] = {"/etc/init.d/network", "reload", NULL};
    return edge_process_run(reload, -1, -1) == 0;
}

static bool restore_network(void) {
    for (unsigned attempt = 0U; attempt < NETWORK_RESTORE_ATTEMPTS; ++attempt) {
        if (attempt != 0U)
            sleep(1U);
        if (restore_network_once())
            return true;
    }
    return false;
}

static bool write_marker(const char *path, const edge_network_marker *marker) {
    const int output = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (output < 0)
        return false;
    const bool written = write(output, marker, sizeof(*marker)) ==
                         (ssize_t)sizeof(*marker);
    close(output);
    return written;
}

static bool read_marker(const char *path, edge_network_marker *marker) {
    const int input = open(path, O_RDONLY | O_CLOEXEC);
    if (input < 0)
        return false;
    const bool read_ok = read(input, marker, sizeof(*marker)) ==
                         (ssize_t)sizeof(*marker);
    close(input);
    return read_ok;
}

static bool pending_lock(int fd, int operation) {
    int result;
    do {
        result = flock(fd, operation);
    } while (result < 0 && errno == EINTR);
    return result == 0;
}

static bool set_deadline(int fd, uint64_t deadline) {
    return pwrite(fd, &deadline, sizeof(deadline),
                  offsetof(edge_network_transaction, deadline_ms)) ==
           (ssize_t)sizeof(deadline);
}

/* The detached worker keeps the pending inode across daemon reloads/stops.
 * Its exclusive lock is released only while accepting confirmation. */
static bool wait_for_confirmation(int fd, uint32_t timeout_sec) {
    const uint64_t started_ms = edge_monotonic_ms();
    const uint64_t deadline = started_ms + (uint64_t)timeout_sec * 1000U;
    if (!started_ms || !set_deadline(fd, deadline))
        return false;
    for (;;) {
        (void)pending_lock(fd, LOCK_UN);
        sleep(1U);
        if (!pending_lock(fd, LOCK_EX))
            return false;

        uint64_t state;
        if (pread(fd, &state, sizeof(state),
                  offsetof(edge_network_transaction, deadline_ms)) ==
                (ssize_t)sizeof(state) && state == NETWORK_CONFIRMED)
            return true;
        const uint64_t now_ms = edge_monotonic_ms();
        if (!now_ms || now_ms >= deadline)
            return false;
    }
}

static bool finish_rollback(const edge_network_marker *marker, bool restored) {
    if (restored)
        unlink(NETWORK_BACKUP);
    const bool reported = write_marker(
        restored ? NETWORK_ROLLED_BACK : NETWORK_ROLLBACK_FAILED, marker);
    /* Failed recovery must not gate other mutations forever. The retained
     * backup independently prevents another network apply from replacing it. */
    unlink(NETWORK_PENDING);
    return restored && reported;
}

bool edge_network_activate(uint32_t rollback_timeout_sec,
                           const uint8_t platform_id[16],
                           const uint8_t request_id[16]) {
    if (rollback_timeout_sec < 30U || rollback_timeout_sec > 300U ||
        platform_id == NULL || request_id == NULL)
        return false;
    edge_network_transaction transaction = {0};
    memcpy(transaction.ids.platform_id, platform_id, 16U);
    memcpy(transaction.ids.request_id, request_id, 16U);
    const int fd = open(NETWORK_PENDING, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        if (errno != EEXIST)
            (void)finish_rollback(&transaction.ids, restore_network_once());
        return false;
    }
    if (!pending_lock(fd, LOCK_EX) ||
        write(fd, &transaction, sizeof(transaction)) != (ssize_t)sizeof(transaction)) {
        (void)finish_rollback(&transaction.ids, restore_network_once());
        close(fd);
        return false;
    }
    const int worker = edge_process_detach();
    if (worker < 0)
        (void)finish_rollback(&transaction.ids, restore_network_once());
    if (worker == 0) {
        edge_process_close_inherited_fds(fd);
        sleep(1U);
        if (reload_network() && wait_for_confirmation(fd, rollback_timeout_sec)) {
            unlink(NETWORK_BACKUP);
            unlink(NETWORK_PENDING);
            _exit(0);
        }
        _exit(finish_rollback(&transaction.ids, restore_network()) ? 0 : 1);
    }
    close(fd);
    return worker > 0;
}

static int open_confirmation(const uint8_t platform_id[16],
                             edge_network_transaction *transaction) {
    const int fd = open(NETWORK_PENDING, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return -1;
    struct stat status;
    if (pending_lock(fd, LOCK_EX | LOCK_NB) &&
        read(fd, transaction, sizeof(*transaction)) == (ssize_t)sizeof(*transaction) &&
        transaction->deadline_ms != NETWORK_CONFIRMED &&
        memcmp(transaction->ids.platform_id, platform_id, 16U) == 0 &&
        fstat(fd, &status) == 0 && status.st_nlink != 0) {
        const uint64_t now_ms = edge_monotonic_ms();
        if (now_ms && now_ms < transaction->deadline_ms)
            return fd;
    }
    close(fd);
    return -1;
}

bool edge_network_probe_ready(const uint8_t platform_id[16], uint8_t request_id[16]) {
    if (platform_id == NULL || request_id == NULL)
        return false;
    edge_network_transaction transaction;
    const int fd = open_confirmation(platform_id, &transaction);
    if (fd < 0)
        return false;
    memcpy(request_id, transaction.ids.request_id, 16U);
    close(fd);
    return true;
}

bool edge_network_confirm(const uint8_t platform_id[16], const uint8_t request_id[16]) {
    if (platform_id == NULL || request_id == NULL)
        return false;
    edge_network_transaction transaction;
    const int fd = open_confirmation(platform_id, &transaction);
    if (fd < 0)
        return false;
    const bool confirmed = memcmp(transaction.ids.request_id, request_id, 16U) == 0 &&
                           set_deadline(fd, NETWORK_CONFIRMED);
    close(fd);
    return confirmed;
}

bool edge_network_take_rollback(uint8_t platform_id[16],
                                uint8_t request_id[16], bool *restored) {
    if (platform_id == NULL || request_id == NULL || restored == NULL ||
        edge_network_pending())
        return false;
    edge_network_marker marker;
    const bool succeeded = read_marker(NETWORK_ROLLED_BACK, &marker);
    if (!succeeded && !read_marker(NETWORK_ROLLBACK_FAILED, &marker))
        return false;
    if (unlink(succeeded ? NETWORK_ROLLED_BACK : NETWORK_ROLLBACK_FAILED) != 0)
        return false;
    memcpy(platform_id, marker.platform_id, 16U);
    memcpy(request_id, marker.request_id, 16U);
    *restored = succeeded;
    return true;
}
