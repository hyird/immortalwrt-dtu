#include "edge_network_preset.h"

#include <fcntl.h>
#include <net/if.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include <json-c/json.h>
#include <uci.h>

#include "edge_network_interfaces.h"
#include "edge_network_internal.h"
#include "edge_network_uci.h"

/* Discovery owns the board metadata until topology validation finishes.
 * Only the static board descriptor and borrowed UCI sections reach staging. */
typedef struct {
    struct json_object *metadata;
    edge_net_preset preset;
    bool policies_checked, policies_valid, active;
} managed_network;

static const edge_net_selection wired = {.names = {"lan", "wan", "wan6", "wan_6"}, .count = 4U};
static const edge_net_selection wan = {.names = {"wan", "wan6", "wan_6"}, .count = EDGE_NET_WAN_COUNT};

static const edge_net_board managed_boards[] = {
    {"tastek,it692", "eth1", {"eth0.1"}, true},
    {"tastek,it694", "usb0", {"eth0.1", "eth0.2"}, true},
    {"ebyte,ecm30", "usb0", {"eth0", "eth1"}, false},
};

const char *const edge_net_uplink_policies[3] = {NULL, "dtu_4g_first", "dtu_wired_first"};

static bool equals(const char *actual, const char *expected) {
    return actual != NULL && !strcmp(actual, expected);
}

static bool value_is(struct uci_context *context, struct uci_section *section,
                     const char *key, const char *value) {
    return section && equals(uci_lookup_option_string(context, section, key), value);
}

static bool type_is(const struct uci_section *section, const char *type) {
    return section && !strcmp(section->type, type);
}

static bool has_token(const char *value, const char *name) {
    const size_t name_length = strlen(name);
    size_t length;
    const char *token;
    while ((token = edge_net_next_device_token(&value, &length)) != NULL)
        if (length == name_length && !memcmp(token, name, length))
            return true;
    return false;
}

static bool only_options(const struct uci_section *section, const char *keys) {
    struct uci_element *option;
    uci_foreach_element(&section->options, option)
        if (!has_token(keys, option->name))
            return false;
    return true;
}

/* Match every token (not just a truncated copy of a UCI string or list). */
static bool match_tokens(const char *value, const char *const names[], size_t count,
                         unsigned *seen) {
    size_t length;
    const char *token;
    while ((token = edge_net_next_device_token(&value, &length)) != NULL) {
        size_t i = 0;
        for (; i < count; ++i)
            if (strlen(names[i]) == length && !memcmp(token, names[i], length))
                break;
        if (i == count || (*seen & (1U << i)))
            return false;
        *seen |= 1U << i;
    }
    return true;
}

static bool option_mask(struct uci_context *context, struct uci_section *section,
                        const char *option, const char *const names[], size_t count,
                        unsigned *seen) {
    struct uci_option *value = uci_lookup_option(context, section, option);
    if (!value)
        return true;
    if (value->type == UCI_TYPE_STRING)
        return match_tokens(value->v.string, names, count, seen);
    struct uci_element *item;
    uci_foreach_element(&value->v.list, item)
        if (!match_tokens(item->name, names, count, seen))
            return false;
    return true;
}

static struct json_object *board_field(struct json_object *object, const char *key) {
    struct json_object *result;
    return json_object_object_get_ex(object, key, &result) ? result : NULL;
}

static const char *board_string(struct json_object *object, const char *key) {
    struct json_object *field = board_field(object, key);
    return json_object_is_type(field, json_type_string) ? json_object_get_string(field) : NULL;
}

static struct json_object *read_board(void) {
    const int fd = open(NETWORK_BOARD, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    struct json_object *board = json_object_from_fd(fd);
    close(fd);
    return board;
}

static bool exact_binding(struct uci_context *context, struct uci_section *section,
                          const char *first, const char *second) {
    const char *const names[] = {first, second};
    const size_t count = second ? 2U : 1U;
    unsigned seen = 0U;
    return option_mask(context, section, "device", names, count, &seen) &&
           option_mask(context, section, "ifname", names, count, &seen) &&
           (seen == 1U || seen == 2U);
}

static const edge_net_board *find_managed_board(struct json_object *board) {
    const char *id = board_string(board_field(board, "model"), "id");
    for (size_t i = 0; i < sizeof(managed_boards) / sizeof(managed_boards[0]); ++i)
        if (equals(id, managed_boards[i].id))
            return &managed_boards[i];
    return NULL;
}

static bool switch_modem_available(struct uci_context *context, struct uci_package *network,
                                   const edge_net_board *board) {
    struct uci_section *modem = uci_lookup_section(context, network, "wwan_4g");
    return type_is(modem, "interface") && value_is(context, modem, "proto", "dhcp") &&
           exact_binding(context, modem, board->modem, NULL) &&
           !uci_lookup_option(context, modem, "ports") &&
           !edge_net_section_type(context, modem, "bridge") && if_nametoindex(board->modem) != 0U;
}

/* A missing VLAN can be instantiated by netifd from verified board/UCI
 * topology. An existing name must actually be the expected Linux 802.1Q link. */
static bool live_stock_vlans(bool two_ports) {
    unsigned needed = 0U;
    if (if_nametoindex("eth0.1"))
        needed |= 1U << 1U;
    if (two_ports && if_nametoindex("eth0.2"))
        needed |= 1U << 2U;
    if (!needed)
        return true;
    FILE *file = fopen("/proc/net/vlan/config", "r");
    if (!file)
        return false;
    char line[128];
    while (needed && fgets(line, sizeof(line), file)) {
        char name[IFNAMSIZ], parent[IFNAMSIZ];
        unsigned vid;
        if (sscanf(line, "%15s | %u | %15s", name, &vid, parent) != 3 || strcmp(parent, "eth0"))
            continue;
        if (vid == 1U && !strcmp(name, "eth0.1"))
            needed &= ~(1U << 1U);
        else if (vid == 2U && !strcmp(name, "eth0.2"))
            needed &= ~(1U << 2U);
    }
    fclose(file);
    return needed == 0U;
}

static bool stock_swconfig_ports(struct json_object *board, struct uci_context *context,
                                 struct uci_package *network, bool two_ports) {
    struct json_object *sw = board_field(board_field(board, "switch"), "switch0");
    struct json_object *ports = board_field(sw, "ports");
    bool cpu = false;
    if (!json_object_is_type(ports, json_type_array) || !if_nametoindex("eth0"))
        return false;
    for (size_t i = 0; i < json_object_array_length(ports); ++i) {
        struct json_object *port = json_object_array_get_idx(ports, i);
        if (!equals(board_string(port, "device"), "eth0"))
            continue;
        struct json_object *num = board_field(port, "num");
        if (cpu || !json_object_is_type(num, json_type_int) || json_object_get_int(num) != 6)
            return false;
        cpu = true;
    }
    if (!cpu)
        return false;

    const char *const single[] = {"0", "6t"};
    const char *const routed[] = {"1", "2", "3", "4", "6t"};
    unsigned vlans = 0, switches = 0;
    struct uci_element *element;
    uci_foreach_element(&network->sections, element) {
        struct uci_section *section = uci_to_section(element);
        if (type_is(section, "switch")) {
            if (strcmp(element->name, "switch0") && !value_is(context, section, "name", "switch0"))
                continue;
            if (++switches != 1U || !value_is(context, section, "enable_vlan", "1"))
                return false;
        } else if (type_is(section, "switch_port") && value_is(context, section, "device", "switch0")) {
            /* Any per-port VLAN override makes the observed layout ambiguous. */
            return false;
        } else if (type_is(section, "switch_vlan") && value_is(context, section, "device", "switch0")) {
            unsigned long vid;
            unsigned members = 0U;
            if (!edge_net_vlan_id(uci_lookup_option_string(context, section, "vlan"), &vid) ||
                vid > (two_ports ? 2U : 1U) || (vlans & (1U << vid)) ||
                !only_options(section, "device vlan ports"))
                return false;
            const bool lan = two_ports && vid == 1U;
            const size_t count = lan ? 5U : 2U;
            if (!option_mask(context, section, "ports", lan ? routed : single, count, &members) ||
                members != (1U << count) - 1U ||
                !edge_net_vlan_device_compatible(context, network, vid == 1U ? "eth0.1" : "eth0.2",
                                                 "eth0", vid))
                return false;
            vlans |= 1U << vid;
        }
    }
    return switches == 1U && vlans == (two_ports ? 6U : 2U) && live_stock_vlans(two_ports);
}

static bool stock_board_ports(const edge_net_board *board, struct json_object *metadata,
                              struct uci_context *context, struct uci_package *network) {
    struct json_object *lan = board_field(board_field(metadata, "network"), "lan");
    if (board->swconfig) {
        struct json_object *wan = board_field(board_field(metadata, "network"), "wan");
        return equals(board_string(lan, "device"), board->ports[0]) &&
               (!board->ports[1] || equals(board_string(wan, "device"), board->ports[1])) &&
               stock_swconfig_ports(metadata, context, network, board->ports[1] != NULL);
    }
    struct json_object *ports = board_field(lan, "ports");
    unsigned seen = 0U;
    if (!json_object_is_type(ports, json_type_array) || json_object_array_length(ports) != 2U)
        return false;
    for (size_t i = 0; i < 2U; ++i) {
        struct json_object *port = json_object_array_get_idx(ports, i);
        if (!json_object_is_type(port, json_type_string) ||
            !match_tokens(json_object_get_string(port), board->ports, 2U, &seen))
            return false;
    }
    return seen == 3U && if_nametoindex(board->ports[0]) && if_nametoindex(board->ports[1]);
}

static bool edge_net_managed_mwan3(struct uci_context *context, struct uci_package *mwan3) {
    if (!mwan3)
        return false;
    /* Network startup migrates recognized legacy layouts before EdgeNode starts. */
    struct uci_section *globals = uci_lookup_section(context, mwan3, "globals");
    return type_is(globals, "globals") && value_is(context, globals, "dtu_managed", "1");
}

static bool generated_mwan3_section(struct uci_context *context, struct uci_section *section) {
    return value_is(context, section, "dtu_managed", "1") &&
           (type_is(section, "interface") || type_is(section, "member") ||
            (type_is(section, "policy") &&
             (equals(section->e.name, edge_net_uplink_policies[1]) ||
              equals(section->e.name, edge_net_uplink_policies[2]))));
}

static bool managed_policy(struct uci_context *context, struct uci_package *mwan3,
                           const char *name) {
    struct uci_section *policy = uci_lookup_section(context, mwan3, name);
    if (!type_is(policy, "policy") || !value_is(context, policy, "dtu_managed", "1") ||
        !only_options(policy, "dtu_managed use_member last_resort dtu_require_online") ||
        !value_is(context, policy, "last_resort", "unreachable") ||
        !value_is(context, policy, "dtu_require_online", "1"))
        return false;

    struct uci_option *members = uci_lookup_option(context, policy, "use_member");
    if (members == NULL)
        return true; /* Preference still applies when eligible uplinks are added. */
    if (members->type != UCI_TYPE_LIST)
        return false;
    struct uci_element *item;
    uci_foreach_element(&members->v.list, item) {
        struct uci_section *member = uci_lookup_section(context, mwan3, item->name);
        uint32_t metric;
        if (!type_is(member, "member") || !value_is(context, member, "dtu_managed", "1") ||
            !edge_net_parse_uint32(uci_lookup_option_string(context, member, "metric"), 10, &metric) ||
            metric == 0U || !value_is(context, member, "weight", "1"))
            return false;
        const char *interface = uci_lookup_option_string(context, member, "interface");
        struct uci_section *tracker = interface ? uci_lookup_section(context, mwan3, interface) : NULL;
        if (!type_is(tracker, "interface") || !value_is(context, tracker, "dtu_managed", "1") ||
            !value_is(context, tracker, "family", "ipv4") || !value_is(context, tracker, "enabled", "1"))
            return false;
    }
    return true;
}

static bool edge_net_managed_policies(struct uci_context *context, struct uci_package *mwan3) {
    return managed_policy(context, mwan3, edge_net_uplink_policies[1]) &&
           managed_policy(context, mwan3, edge_net_uplink_policies[2]);
}

static bool mwan3_option_references(const struct uci_option *option, const char *name) {
    if (option == NULL)
        return false;
    if (option->type == UCI_TYPE_STRING)
        return has_token(option->v.string, name);
    struct uci_element *item;
    uci_foreach_element(&option->v.list, item)
        if (has_token(item->name, name))
            return true;
    return false;
}

static bool edge_net_mwan3_dependency_conflicts(struct uci_context *context, struct uci_package *mwan3) {
    struct uci_element *target;
    uci_foreach_element(&mwan3->sections, target) {
        struct uci_section *generated = uci_to_section(target);
        if (!generated_mwan3_section(context, generated))
            continue;
        const char *key = type_is(generated, "interface") ? "interface" :
                          type_is(generated, "member") ? "use_member" : NULL;
        if (key == NULL)
            continue; /* The two policy names survive topology changes. */
        struct uci_element *element;
        uci_foreach_element(&mwan3->sections, element) {
            struct uci_section *section = uci_to_section(element);
            if (!generated_mwan3_section(context, section) &&
                mwan3_option_references(uci_lookup_option(context, section, key), target->name))
                return true;
        }
    }
    return false;
}

bool edge_net_mwan3_for_reload(struct uci_context *context, struct uci_package **out,
                               char *error, size_t error_size) {
    *out = NULL;
    if (access(MWAN3_SERVICE, X_OK) != 0)
        return true;
    struct uci_package *mwan3 = NULL;
    if (edge_net_optional_package(context, "mwan3", &mwan3) != UCI_OK) {
        edge_net_set_error(error, error_size, "cannot read UCI mwan3 configuration");
        return false;
    }
    if (!edge_net_managed_mwan3(context, mwan3))
        return true;
    if (!edge_net_managed_policies(context, mwan3)) {
        edge_net_set_error(error, error_size, "managed IPv4 uplink policies cannot be regenerated safely");
        return false;
    }
    if (edge_net_mwan3_dependency_conflicts(context, mwan3)) {
        edge_net_set_error(error, error_size, "network change conflicts with a custom mwan3 dependency");
        return false;
    }
    *out = mwan3;
    return true;
}

static bool discover_managed(managed_network *managed, char *error, size_t error_size) {
    edge_net_preset *plan = &managed->preset;
    managed->metadata = read_board();
    plan->board = find_managed_board(managed->metadata);
    if (!plan->board) {
        edge_net_set_error(error, error_size, "managed networking requires a known board");
        return false;
    }
    plan->port_count = plan->board->ports[1] ? 2U : 1U;
    if (edge_net_optional_package(plan->context, "mwan3", &plan->mwan3) != UCI_OK) {
        edge_net_set_error(error, error_size, "managed IPv4 uplink policy is unavailable");
        return false;
    }
    return true;
}

/* Capability and combined requests inspect the policies before the switch.
 * Switch-only requests need them only after validating LAN, WAN and DHCP. */
static bool policies_ready(managed_network *managed) {
    if (!managed->policies_checked) {
        edge_net_preset *plan = &managed->preset;
        plan->sync_mwan3 = edge_net_managed_mwan3(plan->context, plan->mwan3) &&
                           access(MWAN3_SERVICE, X_OK) == 0;
        managed->policies_valid = plan->sync_mwan3 &&
                                  edge_net_managed_policies(plan->context, plan->mwan3);
        managed->policies_checked = true;
    }
    return managed->policies_valid;
}

static iot_edge_v1_NetworkUplinkPreference uplink_preference(managed_network *managed) {
    if (!policies_ready(managed))
        return iot_edge_v1_NetworkUplinkPreference_NETWORK_UPLINK_UNSPECIFIED;
    edge_net_preset *plan = &managed->preset;
    struct uci_context *context = plan->context;
    struct uci_section *rule = uci_lookup_section(context, plan->mwan3, "default_rule_v4");
    if (type_is(rule, "rule") && only_options(rule, "dest_ip use_policy family") &&
        value_is(context, rule, "family", "ipv4") && value_is(context, rule, "dest_ip", "0.0.0.0/0")) {
        const char *policy = uci_lookup_option_string(context, rule, "use_policy");
        for (size_t i = 1; i < sizeof(edge_net_uplink_policies) / sizeof(edge_net_uplink_policies[0]); ++i)
            if (equals(policy, edge_net_uplink_policies[i])) {
                plan->default_rule = rule;
                return (iot_edge_v1_NetworkUplinkPreference)i;
            }
    }
    return iot_edge_v1_NetworkUplinkPreference_NETWORK_UPLINK_UNSPECIFIED;
}

static bool option_absent_or(struct uci_context *context, struct uci_section *section,
                             const char *name, const char *allowed) {
    return !uci_lookup_option(context, section, name) ||
           value_is(context, section, name, "") || value_is(context, section, name, allowed);
}

static bool stock_wan(edge_net_preset *plan) {
    struct uci_context *context = plan->context;
    const char *port = plan->board->ports[1];
    for (size_t i = 0; i < EDGE_NET_WAN_COUNT; ++i) {
        struct uci_section *section = uci_lookup_section(context, plan->network, wan.names[i]);
        plan->retire[i].network = section;
        if (!section)
            continue;
        if (!type_is(section, "interface") || !port)
            return false;
        if (i == 0U) {
            if (!exact_binding(context, section, port, NULL) ||
                !value_is(context, section, "proto", "dhcp") ||
                !only_options(section, "device ifname type proto metric ipv6 delegate iface6rd") ||
                !option_absent_or(context, section, "type", ""))
                return false;
        } else if (!plan->retire[0].network ||
                   !exact_binding(context, section, port, "@wan") ||
                   !value_is(context, section, "proto", "dhcpv6") ||
                   !only_options(section, "device ifname proto metric") ||
                   !option_absent_or(context, section, "metric",
                        edge_net_dhcp_option(context, plan->retire[0].network, "metric", ""))) {
            return false;
        }
    }
    return true;
}

static bool switch_dhcp(edge_net_preset *plan) {
    struct uci_context *context = plan->context;
    struct uci_package *dhcp = plan->dhcp;
    const edge_net_ownership owner = {.selection = &wired};
    if (!dhcp || !edge_net_unique_dhcp_section(context, dhcp, "lan", &plan->lan_dhcp))
        return false;
    for (size_t i = 0; i < EDGE_NET_WAN_COUNT; ++i)
        if (!edge_net_unique_dhcp_section(context, dhcp, wan.names[i], &plan->retire[i].dhcp))
            return false;
    struct uci_element *element;
    uci_foreach_element(&dhcp->sections, element) {
        struct uci_section *section = uci_to_section(element);
        if (!type_is(section, "dhcp"))
            continue;
        if (section == plan->lan_dhcp ||
            !edge_net_option_ownership_conflicts(&owner, uci_lookup_option(context, section, "interface"),
                                                 false, false))
            continue;
        bool eligible = false;
        for (size_t i = 0; i < EDGE_NET_WAN_COUNT; ++i)
            eligible |= section == plan->retire[i].dhcp;
        if (!eligible || !edge_net_dhcp_ignored(context, section) ||
            !edge_net_dhcp_ipv6_inactive(context, section) ||
            !only_options(section, "interface ignore dhcpv4 dhcpv6 ra ndp"))
            return false;
    }
    return true;
}

static bool references(struct uci_context *context, struct uci_section *section,
                       const char *key, const edge_net_selection *selection, bool vlan_ports) {
    const edge_net_ownership owner = {.selection = selection, .descendants = true};
    return edge_net_option_ownership_conflicts(&owner, uci_lookup_option(context, section, key),
                                               false, vlan_ports);
}

static bool binding_references(struct uci_context *context, struct uci_section *section,
                               const edge_net_selection *devices) {
    return references(context, section, "device", devices, false) ||
           references(context, section, "ifname", devices, false) ||
           references(context, section, "ports", devices, type_is(section, "bridge-vlan"));
}

static bool retiring_interface(const edge_net_preset *plan, struct uci_section *section) {
    for (size_t i = 0; i < EDGE_NET_WAN_COUNT; ++i)
        if (section == plan->retire[i].network)
            return true;
    return false;
}

static bool switch_network_conflicts(const edge_net_preset *plan, struct uci_section *lan,
    struct uci_section *bridge, const edge_net_selection *devices) {
    struct uci_context *context = plan->context;
    const edge_net_board *board = plan->board;
    const edge_net_selection aliases = {.names = {"@lan", "@wan", "@wan6", "@wan_6"}, .count = 4U};
    const edge_net_selection modem = {.names = {board->modem, "@wwan_4g"}, .count = 2U};
    struct uci_element *element;
    uci_foreach_element(&plan->network->sections, element) {
        struct uci_section *section = uci_to_section(element);
        if (section == lan || section == bridge || retiring_interface(plan, section))
            continue;
        const char *name = type_is(section, "device")
            ? uci_lookup_option_string(context, section, "name") : NULL;
        if (name && edge_net_selection_has_device(devices, name)) {
            if (only_options(section, "name macaddr mtu mtu6"))
                continue; /* Physical-device properties without alternate ownership. */
            if (board->swconfig && (equals(name, board->ports[0]) ||
                                    (board->ports[1] && equals(name, board->ports[1]))) &&
                edge_net_section_type(context, section, "8021q") &&
                only_options(section, "name type ifname vid macaddr mtu mtu6"))
                continue; /* Same parent and VID were verified against stock swconfig. */
            return true;
        }
        const bool modem_interface = type_is(section, "interface") &&
            (equals(element->name, "wwan_4g") ||
             ((equals(element->name, "wwan_4g6") || equals(element->name, "wwan_4g_6")) &&
              value_is(context, section, "proto", "dhcpv6") &&
              exact_binding(context, section, board->modem, "@wwan_4g")));
        if ((!modem_interface && binding_references(context, section, &modem)) ||
            binding_references(context, section, devices) ||
            references(context, section, "name", devices, false) ||
            references(context, section, "device", &aliases, false) ||
            references(context, section, "ifname", &aliases, false) ||
            references(context, section, "interface", &wired, false) ||
            references(context, section, "in", &wired, false) ||
            references(context, section, "out", &wired, false))
            return true;
    }
    return false;
}

static bool switch_external_conflicts(const edge_net_preset *plan, const edge_net_selection *devices) {
    struct uci_context *context = plan->context;
    struct uci_package *mwan3 = plan->mwan3;
    if (mwan3) {
        if (plan->sync_mwan3 && edge_net_mwan3_dependency_conflicts(context, mwan3))
            return true;
        struct uci_element *element;
        uci_foreach_element(&mwan3->sections, element) {
            struct uci_section *section = uci_to_section(element);
            if (plan->sync_mwan3 && generated_mwan3_section(context, section))
                continue;
            if ((type_is(section, "interface") && edge_net_selection_has_device(&wired, element->name)) ||
                references(context, section, "interface", &wired, false) ||
                references(context, section, "device", devices, false))
                return true;
        }
    }
    const char *const packages[] = {"wireless", "firewall"};
    for (size_t i = 0; i < sizeof(packages) / sizeof(packages[0]); ++i) {
        struct uci_package *package = NULL;
        if (edge_net_optional_package(context, packages[i], &package) != UCI_OK)
            return true;
        if (!package)
            continue;
        bool conflict = false;
        struct uci_element *element;
        uci_foreach_element(&package->sections, element) {
            struct uci_section *section = uci_to_section(element);
            const bool wan_zone = i == 1U && type_is(section, "zone") &&
                                  value_is(context, section, "name", "wan");
            const bool custom_lan_zone = i == 1U && type_is(section, "zone") &&
                !value_is(context, section, "name", "lan") &&
                references(context, section, "network",
                           &(const edge_net_selection){.names = {"lan"}, .count = 1U}, false);
            if (custom_lan_zone || (!wan_zone && references(context, section, "network", &wan, false)) ||
                (i == 1U && references(context, section, "device", devices, false))) {
                conflict = true;
                break;
            }
        }
        uci_unload(context, package);
        if (conflict)
            return true;
    }
    return false;
}

/* A legacy bridge can carry its ports on the interface itself. A device-based
 * bridge must own the binding to br-lan; duplicates across either are unsafe. */
static bool stock_lan(const edge_net_preset *plan, struct uci_section *lan,
                      struct uci_section **bridge, bool *bridged_client) {
    struct uci_context *context = plan->context;
    if (!type_is(lan, "interface"))
        return false;
    const bool client = value_is(context, lan, "proto", "dhcp");
    if ((!client && !value_is(context, lan, "proto", "static")) ||
        !edge_net_unique_device_section(context, plan->network, "br-lan", bridge) ||
        !option_absent_or(context, lan, "auto", "1") ||
        !option_absent_or(context, lan, "defaultroute", "1"))
        return false;

    const bool legacy = edge_net_section_type(context, lan, "bridge");
    const bool bound = !legacy && exact_binding(context, lan, "br-lan", NULL);
    if (*bridge && (!edge_net_section_type(context, *bridge, "bridge") ||
                    !option_absent_or(context, *bridge, "vlan_filtering", "0")))
        return false;
    const char *const *names = plan->board->ports;
    const size_t count = plan->port_count;
    unsigned ports = 0U;
    if (legacy) {
        if (!option_absent_or(context, lan, "vlan_filtering", "0") ||
            !option_mask(context, lan, "ports", names, count, &ports))
            return false;
    } else if (bound != (*bridge != NULL) || !option_absent_or(context, lan, "type", "") ||
               uci_lookup_option(context, lan, "ports")) {
        return false;
    }
    if (!bound && (!option_mask(context, lan, "device", names, count, &ports) ||
                   !option_mask(context, lan, "ifname", names, count, &ports)))
        return false;
    if (*bridge && (!option_mask(context, *bridge, "ports", names, count, &ports) ||
                    !option_mask(context, *bridge, "ifname", names, count, &ports)))
        return false;
    *bridged_client = client && bound && ports == (1U << count) - 1U;
    return ports != 0U;
}

static bool switch_active(const edge_net_preset *plan, struct uci_section *lan) {
    for (size_t i = 0; i < EDGE_NET_WAN_COUNT; ++i)
        if (plan->retire[i].network || plan->retire[i].dhcp)
            return false;
    struct uci_context *context = plan->context;
    return value_is(context, lan, "ipv6", "0") && value_is(context, lan, "delegate", "0") &&
           value_is(context, lan, "iface6rd", "0") && !uci_lookup_option(context, lan, "ip6assign") &&
           plan->lan_dhcp && value_is(context, plan->lan_dhcp, "dhcpv4", "disabled") &&
           edge_net_dhcp_ipv6_inactive(context, plan->lan_dhcp);
}

static bool plan_switch(managed_network *managed, char *error, size_t error_size) {
    edge_net_preset *plan = &managed->preset;
    const edge_net_board *board = plan->board;
    struct uci_context *context = plan->context;
    if (!switch_modem_available(context, plan->network, board)) {
        edge_net_set_error(error, error_size, "switch mode requires the board's separate modem uplink");
        return false;
    }
    if (!stock_board_ports(board, managed->metadata, context, plan->network)) {
        edge_net_set_error(error, error_size, "switch mode requires the board's stock Ethernet port topology");
        return false;
    }
    edge_net_selection devices = {.names = {"br-lan"}, .count = 1U};
    for (size_t i = 0; i < plan->port_count; ++i) {
        if (edge_network_protected_device(board->ports[i], plan->protected_name)) {
            edge_net_set_error(error, error_size, "switch mode contains a protected Ethernet device");
            return false;
        }
        devices.names[devices.count++] = board->ports[i];
    }
    struct uci_section *lan = uci_lookup_section(context, plan->network, "lan"), *bridge;
    bool bridged_client;
    if (!stock_lan(plan, lan, &bridge, &bridged_client)) {
        edge_net_set_error(error, error_size, "LAN has custom, unknown, or protected devices or bridge settings");
        return false;
    }
    if (!stock_wan(plan) || !switch_dhcp(plan)) {
        edge_net_set_error(error, error_size, "switch mode would remove a custom WAN, WAN6, or DHCP configuration");
        return false;
    }
    if (!policies_ready(managed) && plan->sync_mwan3) {
        edge_net_set_error(error, error_size, "managed IPv4 uplink policies cannot be regenerated safely");
        return false;
    }
    /* Only network ownership extends to the swconfig parent. External rules
     * are checked against the actual bridge and its Ethernet ports. */
    const size_t external_count = devices.count;
    if (board->swconfig)
        devices.names[devices.count++] = "eth0";
    const bool conflict = switch_network_conflicts(plan, lan, bridge, &devices);
    devices.count = external_count;
    if (conflict || switch_external_conflicts(plan, &devices)) {
        edge_net_set_error(error, error_size, "switch mode conflicts with another network owner or custom rule");
        return false;
    }
    managed->active = bridged_client && switch_active(plan, lan);
    return true;
}

bool edge_network_collect_managed(struct uci_context *context, struct uci_package *network,
    struct uci_package *dhcp, const char *protected_name, iot_edge_v1_ManagedNetworkCapability *out) {
    managed_network managed = {.preset = {.context = context, .network = network,
        .dhcp = dhcp, .protected_name = protected_name}};
    const edge_net_preset *plan = &managed.preset;
    if (discover_managed(&managed, NULL, 0U)) {
        out->uplink_preference = uplink_preference(&managed);
        if (plan_switch(&managed, NULL, 0U)) {
            for (size_t i = 0; i < plan->port_count; ++i) {
                strcpy(out->switch_ports[i], plan->board->ports[i]);
                ++out->switch_ports_count;
            }
            out->switch_mode_active = managed.active;
        }
        if (plan->mwan3)
            uci_unload(context, plan->mwan3);
    }
    json_object_put(managed.metadata);
    return out->uplink_preference != 0 || out->switch_ports_count != 0;
}

static bool plan_request(managed_network *managed, const iot_edge_v1_NetworkConfigRequest *request,
                         char *error, size_t error_size) {
    if (!discover_managed(managed, error, error_size))
        return false;
    edge_net_preset *plan = &managed->preset;
    if (request->uplink_preference != 0) {
        if (!uplink_preference(managed)) {
            edge_net_set_error(error, error_size, "managed IPv4 uplink policy is unavailable");
            return false;
        }
        plan->policy = edge_net_uplink_policies[request->uplink_preference];
    }
    if (!request->switch_mode)
        return true;
    if (uci_load(plan->context, "dhcp", &plan->dhcp) != UCI_OK) {
        edge_net_set_error(error, error_size, "cannot read UCI DHCP configuration");
        return false;
    }
    return plan_switch(managed, error, error_size);
}

edge_net_stage_result edge_net_stage_managed(struct uci_context *context,
    struct uci_package *network, const iot_edge_v1_NetworkConfigRequest *request,
    const char *protected_name, edge_net_changes *changes, char *error, size_t error_size) {
    managed_network managed = {.preset = {.context = context, .network = network,
        .protected_name = protected_name}};
    const bool eligible = plan_request(&managed, request, error, error_size);
    json_object_put(managed.metadata);
    if (!eligible)
        return EDGE_NET_STAGE_INVALID;
    return edge_net_stage_preset(&managed.preset, changes, error, error_size);
}
