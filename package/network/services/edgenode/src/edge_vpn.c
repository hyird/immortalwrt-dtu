#define _GNU_SOURCE
#include "edge_vpn.h"
#include "edge_vpn_internal.h"
#include "edge_config.h"
#include "edge_paths.h"
#include "edge_version.h"
#include "edge_process.h"
#include "edge_util.h"
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <uci.h>
#include <unistd.h>

#define VPN_COMMAND_TIMEOUT_MS 15000U
/* VPN jobs have their own process group. Keep commands in that group so the
 * supervisor can cancel a stalled job and every in-flight helper together. */
int edge_vpn_run_command(const char *const argv[], int input, int output,
                         unsigned timeout_ms) {
    if (getpgrp() != getpid())
        return -1;
    const pid_t parent = getpid();
    const pid_t child = fork();
    if (child < 0)
        return -1;
    if (child == 0) {
        (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
        if (getppid() != parent)
            _exit(126);
        if ((input >= 0 && dup2(input, STDIN_FILENO) < 0) ||
            (output >= 0 && dup2(output, STDOUT_FILENO) < 0))
            _exit(126);
        edge_process_close_inherited_fds(-1);
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    const uint64_t deadline = edge_monotonic_ms() + timeout_ms;
    for (;;) {
        int status = 0;
        const pid_t waited = waitpid(child, &status, WNOHANG);
        if (waited == child)
            return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        if (waited < 0 && errno != EINTR)
            return -1;
        if (edge_monotonic_ms() >= deadline) {
            (void)kill(-getpid(), SIGKILL);
            _exit(124);
        }
        struct timespec pause = {.tv_nsec = 10000000L};
        (void)nanosleep(&pause, NULL);
    }
}


static bool run(const char *const argv[]) {
    return edge_vpn_run_command(argv, -1, -1, VPN_COMMAND_TIMEOUT_MS) == 0;
}

/* Only short, bounded ip batches and WireGuard key/counter lines use pipes.
 * Write the input before starting the command, then read a single result. */
static bool run_with_io(const char *const argv[], const char *input,
                        char *output, size_t capacity) {
    int reader = -1;
    if (input) {
        int pipe_fds[2];
        if (pipe2(pipe_fds, O_CLOEXEC) != 0)
            return false;
        const bool written = edge_write_all(pipe_fds[1], input, strlen(input));
        close(pipe_fds[1]);
        if (!written) {
            close(pipe_fds[0]);
            return false;
        }
        reader = pipe_fds[0];
    }
    int result[2] = {-1, -1};
    bool success = !output || pipe2(result, O_CLOEXEC) == 0;
    if (success)
        success = edge_vpn_run_command(argv, reader, result[1], VPN_COMMAND_TIMEOUT_MS) == 0;
    if (reader >= 0)
        close(reader);
    if (result[1] >= 0) {
        close(result[1]);
        if (success) {
            const ssize_t count = read(result[0], output, capacity - 1U);
            success = count > 0;
            if (success)
                output[count] = '\0';
        }
        close(result[0]);
    }
    return success;
}

static bool run_ip_batch(const char *namespace_name, const char *commands) {
    const char *const host[] = {"ip", "-batch", "-", NULL};
    const char *const ns[] = {"ip", "-netns", namespace_name, "-batch", "-", NULL};
    return run_with_io(namespace_name ? ns : host, commands, NULL, 0U);
}

static const char alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* A 32-byte WireGuard key has 43 alphabet characters and one padding byte.
 * The hub and wg public keys are passed through, not decoded locally. */
static bool valid_public_key(const char *input) {
    return strspn(input, alphabet) == 43U && input[43] == '=' && input[44] == '\0';
}

static bool base64_encode_key(const uint8_t input[32], char output[45]) {
    size_t out = 0U;
    for (size_t index = 0U; index < 32U; index += 3U) {
        const size_t left = 32U - index;
        const uint32_t value = ((uint32_t)input[index] << 16U) |
                               (left > 1U ? (uint32_t)input[index + 1U] << 8U : 0U) |
                               (left > 2U ? input[index + 2U] : 0U);
        output[out++] = alphabet[(value >> 18U) & 0x3fU];
        output[out++] = alphabet[(value >> 12U) & 0x3fU];
        output[out++] = left > 1U ? alphabet[(value >> 6U) & 0x3fU] : '=';
        output[out++] = left > 2U ? alphabet[value & 0x3fU] : '=';
    }
    output[out] = '\0';
    return out == 44U;
}

static bool read_private_key(int fd, uint8_t key[32]) {
    char buffer[96];
    ssize_t count;
    do {
        count = read(fd, buffer, sizeof(buffer) - 1U);
    } while (count < 0 && errno == EINTR);
    close(fd);
    if (count <= 0)
        return false;
    buffer[count] = '\0';
    buffer[strcspn(buffer, "\r\n \t")] = '\0';
    return strlen(buffer) == 64U && edge_hex_to_bytes(buffer, key, 32U);
}

bool edge_vpn_load_key(const char *key_path, uint8_t key[32]) {
    if (mkdir(EDGE_VPN_KEY_DIRECTORY, 0700) != 0 && errno != EEXIST)
        return false;
    const int existing = open(key_path, O_RDONLY | O_CLOEXEC);
    if (existing >= 0)
        return read_private_key(existing, key);
    if (errno != ENOENT)
        return false;

    if (!edge_random_bytes(key, 32U))
        return false;
    key[0] &= 248U;
    key[31] &= 127U;
    key[31] |= 64U;
    char hex[65];
    edge_bytes_to_hex(key, 32U, hex, sizeof(hex));
    char temporary[256];
    if (snprintf(temporary, sizeof(temporary), "%s.tmp.XXXXXX", key_path) >=
        (int)sizeof(temporary))
        return false;
    const int created = mkostemp(temporary, O_CLOEXEC);
    if (created < 0)
        return false;
    const bool written = edge_write_all(created, hex, 64U) && fsync(created) == 0;
    if (close(created) != 0 || !written) {
        unlink(temporary);
        return false;
    }

    /* Expose only a complete key and never replace another publisher's key. */
    const bool published = link(temporary, key_path) == 0;
    const int publish_error = errno;
    unlink(temporary);
    if (published)
        return true;
    if (publish_error != EEXIST)
        return false;
    const int winner = open(key_path, O_RDONLY | O_CLOEXEC);
    return winner >= 0 && read_private_key(winner, key);
}

static bool private_key_base64(const edge_vpn_plan *plan, char output[45]) {
    uint8_t bytes[32];
    return edge_vpn_load_key(plan->key_path, bytes) && base64_encode_key(bytes, output);
}

static bool read_public_key(const char private_key[45], char output[45]) {
    const char *const command[] = {"wg", "pubkey", NULL};
    char private_line[46], public_line[64];
    snprintf(private_line, sizeof(private_line), "%s\n", private_key);
    if (!run_with_io(command, private_line, public_line, sizeof(public_line)))
        return false;
    public_line[strcspn(public_line, "\r\n \t")] = '\0';
    if (!valid_public_key(public_line))
        return false;
    edge_copy_text(output, 45U, public_line);
    return true;
}

static bool parse_port(const char *value, unsigned *output) {
    if (value == NULL || output == NULL || value[0] == '\0')
        return false;
    char *end = NULL;
    errno = 0;
    const unsigned long port = strtoul(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' || port == 0U || port > 65535U)
        return false;
    *output = (unsigned)port;
    return true;
}

static bool split_endpoint(const char *input, unsigned fallback_port,
                           char host[256], char port[6]) {
    if (input == NULL || input[0] == '\0' || host == NULL || port == NULL ||
        fallback_port == 0U || fallback_port > 65535U)
        return false;
    const size_t length = strlen(input);
    if (input[0] == '[') {
        const char *closing = strchr(input + 1, ']');
        if (closing == NULL || closing == input + 1 ||
            (closing[1] != '\0' && closing[1] != ':'))
            return false;
        const size_t host_size = (size_t)(closing - input - 1);
        if (host_size >= 256U)
            return false;
        memcpy(host, input + 1, host_size);
        host[host_size] = '\0';
        if (closing[1] == ':' && !parse_port(closing + 2, &fallback_port))
            return false;
    } else {
        const char *last_colon = strrchr(input, ':');
        const char *first_colon = strchr(input, ':');
        if (last_colon != NULL && first_colon == last_colon && last_colon[1] != '\0') {
            if (strlen(last_colon + 1) >= 6U || !parse_port(last_colon + 1, &fallback_port))
                return false;
            const size_t host_size = (size_t)(last_colon - input);
            if (host_size == 0U || host_size >= 256U)
                return false;
            memcpy(host, input, host_size);
            host[host_size] = '\0';
        } else {
            if (length >= 256U)
                return false;
            edge_copy_text(host, 256U, input);
        }
    }
    snprintf(port, 6U, "%u", fallback_port);
    return host[0] != '\0';
}

static bool write_atomic(const char *path, const char *content) {
    char temporary[256];
    if (snprintf(temporary, sizeof(temporary), "%s.tmp.%ld", path, (long)getpid()) >=
        (int)sizeof(temporary))
        return false;
    const int fd = open(temporary, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    const bool written = edge_write_all(fd, content, strlen(content)) && fsync(fd) == 0;
    close(fd);
    if (!written || rename(temporary, path) != 0) {
        unlink(temporary);
        return false;
    }
    return true;
}


typedef struct {
    struct uci_context *context;
    struct uci_package *package;
    bool changed;
} vpn_config;

static bool finish_package(vpn_config *config, bool success) {
    if (success && config->changed)
        success = uci_save(config->context, config->package) == UCI_OK &&
                  uci_commit(config->context, &config->package, false) == UCI_OK;
    uci_unload(config->context, config->package);
    config->package = NULL;
    return success;
}

static bool remove_section(vpn_config *config, struct uci_section *section) {
    struct uci_ptr pointer = {.p = config->package, .s = section};
    config->changed = true;
    return uci_delete(config->context, &pointer) == UCI_OK;
}

static bool lan_zone(const vpn_config *config, struct uci_section *section) {
    if (strcmp(section->type, "zone") != 0)
        return false;
    const char *name = uci_lookup_option_string(config->context, section, "name");
    return name && strcmp(name, "lan") == 0;
}

static bool lan_device(vpn_config *config, struct uci_section *lan,
                       const char *name, bool enabled) {
    struct uci_option *devices = uci_lookup_option(config->context, lan, "device");
    bool present = devices && devices->type == UCI_TYPE_STRING &&
                   strcmp(devices->v.string, name) == 0;
    if (devices && devices->type == UCI_TYPE_LIST) {
        struct uci_element *device;
        uci_foreach_element(&devices->v.list, device) {
            if (strcmp(device->name, name) == 0) {
                present = true;
                break;
            }
        }
    }
    if (present == enabled)
        return true;
    config->changed = true;
    struct uci_ptr pointer = {.p = config->package, .s = lan, .option = "device", .value = name};
    return (enabled ? uci_add_list(config->context, &pointer)
                    : uci_del_list(config->context, &pointer)) == UCI_OK;
}

static bool option(const vpn_config *config, struct uci_section *section,
                   const char *name, const char *value) {
    struct uci_ptr pointer = {.p = config->package, .s = section, .option = name, .value = value};
    return uci_set(config->context, &pointer) == UCI_OK;
}

static bool firewall_include(vpn_config *config, const edge_vpn_plan *plan, bool enabled) {
    struct uci_section *include =
        uci_lookup_section(config->context, config->package, plan->include_section);
    if (!enabled)
        return !include || remove_section(config, include);
    if (!include) {
        if (uci_add_section(config->context, config->package, "include", &include) != UCI_OK)
            return false;
        struct uci_ptr pointer = {.p = config->package, .s = include, .value = plan->include_section};
        if (uci_rename(config->context, &pointer) != UCI_OK)
            return false;
    }
    config->changed = true;
    return option(config, include, "type", "nftables") &&
           option(config, include, "path", plan->root_rules_path) &&
           option(config, include, "position", "chain-post") &&
           option(config, include, "chain", "srcnat");
}

static bool reload_firewall(void) {
    const char *const reload[] = {"/etc/init.d/firewall", "reload", NULL};
    return run(reload);
}

static bool firewall_resource(const edge_vpn_plan *plan, bool enabled) {
    vpn_config config = {.context = uci_alloc_context()};
    if (!config.context)
        return false;
    bool success = false;
    if (uci_load(config.context, "firewall", &config.package) == UCI_OK) {
        struct uci_element *element;
        uci_foreach_element(&config.package->sections, element) {
            struct uci_section *section = uci_to_section(element);
            if (lan_zone(&config, section)) {
                success = lan_device(&config, section, plan->host_link, enabled) &&
                          firewall_include(&config, plan, enabled);
                break;
            }
        }
        success = finish_package(&config, success);
    }
    uci_free_context(config.context);
    return success && (!config.changed || reload_firewall());
}

static bool collect_transfer(edge_vpn_session *session) {
    if (!session->enabled)
        return false;
    const char *const command[] = {"ip", "netns", "exec", session->plan.namespace_name,
                                   "wg", "show", "wg", "transfer", NULL};
    char data[192], public_key[45];
    unsigned long long rx = 0U, tx = 0U;
    if (!run_with_io(command, NULL, data, sizeof(data)) ||
        sscanf(data, "%44s %llu %llu", public_key, &rx, &tx) != 3)
        return false;
    edge_vpn_traffic *traffic = &session->traffic;
    traffic->download += traffic->primed && rx >= traffic->raw_rx ? rx - traffic->raw_rx : rx;
    traffic->upload += traffic->primed && tx >= traffic->raw_tx ? tx - traffic->raw_tx : tx;
    traffic->raw_rx = rx; traffic->raw_tx = tx; traffic->primed = true;
    return true;
}
bool edge_vpn_refresh(edge_vpn_session *session) {
    return session != NULL && collect_transfer(session);
}


bool edge_vpn_init(edge_vpn_session *session, const uint8_t platform_id[16], size_t slot) {
    if (!session) return false;
    memset(session, 0, sizeof(*session));
    if (!edge_vpn_plan_init(&session->plan, platform_id, slot)) return false;
    session->traffic.ack_ms = edge_monotonic_ms();
    return true;
}

static bool managed_id(const char *name, const char *prefix) {
    const size_t prefix_size = strlen(prefix);
    if (strlen(name) != prefix_size + 32U || strncmp(name, prefix, prefix_size) != 0) return false;
    for (size_t i = prefix_size; name[i]; ++i)
        if (!((name[i] >= '0' && name[i] <= '9') || (name[i] >= 'a' && name[i] <= 'f'))) return false;
    return true;
}

static bool remove_link(const char *name) {
    char path[80];
    snprintf(path, sizeof(path), "/sys/class/net/%s", name);
    const char *const remove[] = {"ip", "link", "delete", name, NULL};
    return access(path, F_OK) != 0 || run(remove);
}

static bool remove_namespace(const char *name) {
    const char *const remove[] = {"ip", "netns", "delete", name, NULL};
    return run(remove);
}

static bool recover_legacy(vpn_config *config, bool *legacy) {
    if (uci_load(config->context, "network", &config->package) != UCI_OK)
        return false;
    struct uci_section *peer = uci_lookup_section(config->context, config->package, "iot_server");
    const char *description = peer ? uci_lookup_option_string(config->context, peer, "description") : NULL;
    *legacy = peer && strcmp(peer->type, "wireguard_wg") == 0 &&
              description && strcmp(description, "IoT VPN Hub") == 0;
    bool success = !*legacy || remove_section(config, peer);
    if (*legacy && success) {
        struct uci_section *wg = uci_lookup_section(config->context, config->package, "wg");
        if (wg)
            success = remove_section(config, wg);
    }
    return finish_package(config, success);
}

static bool managed_include(const vpn_config *config, struct uci_section *section, bool legacy) {
    if (strcmp(section->type, "include") != 0)
        return false;
    if (managed_id(section->e.name, "edgenode_vpn_"))
        return true;
    const char *path = legacy ? uci_lookup_option_string(config->context, section, "path") : NULL;
    return path && (strcmp(path, EDGE_RUNTIME_DIR "/vpn-dstnat.nft") == 0 ||
                    strcmp(path, EDGE_RUNTIME_DIR "/vpn-forward.nft") == 0 ||
                    strcmp(path, EDGE_RUNTIME_DIR "/vpn-srcnat.nft") == 0);
}

static bool recover_firewall(vpn_config *config, bool legacy) {
    config->changed = false;
    if (uci_load(config->context, "firewall", &config->package) != UCI_OK)
        return false;
    bool success = true;
    struct uci_element *element, *next;
    uci_foreach_element_safe(&config->package->sections, next, element) {
        struct uci_section *section = uci_to_section(element);
        if (managed_include(config, section, legacy)) {
            if (!remove_section(config, section)) {
                success = false;
                break;
            }
        } else if (lan_zone(config, section)) {
            for (size_t slot = 0; success && slot < EDGE_MAX_PLATFORMS; ++slot) {
                char name[16];
                snprintf(name, sizeof(name), "envpn%uh", (unsigned)slot);
                success = lan_device(config, section, name, false);
            }
            if (success && legacy) {
                struct uci_ptr pointer = {.p = config->package, .s = section,
                                          .option = "network", .value = "wg"};
                success = uci_del_list(config->context, &pointer) == UCI_OK;
                config->changed = true;
            }
        }
    }
    return finish_package(config, success);
}

bool edge_vpn_recover_resources(void) {
    /* Startup owns cleanup even for platforms removed or reordered in UCI. */
    DIR *directory = opendir("/var/run/netns");
    if (directory) {
        struct dirent *entry;
        while ((entry = readdir(directory)) != NULL) {
            if (managed_id(entry->d_name, "envpn_") && !remove_namespace(entry->d_name)) {
                closedir(directory);
                return false;
            }
        }
        closedir(directory);
    } else if (errno != ENOENT) {
        return false;
    }
    for (size_t slot = 0; slot < EDGE_MAX_PLATFORMS; ++slot) {
        char name[16];
        for (size_t kind = 0; kind < 2U; ++kind) {
            snprintf(name, sizeof(name), "envpn%u%c", (unsigned)slot, kind ? 'w' : 'h');
            if (!remove_link(name))
                return false;
        }
    }
    vpn_config config = {.context = uci_alloc_context()};
    if (!config.context)
        return false;
    bool legacy = false;
    const bool success = recover_legacy(&config, &legacy) && recover_firewall(&config, legacy);
    uci_free_context(config.context);
    if (!success)
        return false;
    if (legacy) {
        /* Preserve the legacy private key for rollback. */
        unlink("/usr/share/nftables.d/chain-pre/dstnat/30-edgenode-vpn.nft");
        unlink("/usr/share/nftables.d/chain-pre/forward/30-edgenode-vpn.nft");
        unlink("/usr/share/nftables.d/chain-pre/srcnat/30-edgenode-vpn.nft");
        const char *const reload[] = {"ubus", "call", "network", "reload", NULL};
        if (!run(reload))
            return false;
    }
    return !config.changed || reload_firewall();
}

bool edge_vpn_collect_capability(edge_vpn_session *session, iot_edge_v1_VpnCapabilities *capability) {
    if (!session || !capability || access("/proc/self/ns/net", F_OK) != 0) return false;
    memset(capability, 0, sizeof(*capability));
    char private_key[45], public_key[45];
    if (!private_key_base64(&session->plan, private_key) ||
        !read_public_key(private_key, public_key))
        return false;
    capability->supports_vpn = true;
    edge_copy_text(capability->wireguard_version, sizeof(capability->wireguard_version), "kernel-netns");
    edge_copy_text(capability->agent_version, sizeof(capability->agent_version), EDGE_SOFTWARE_VERSION);
    edge_copy_text(capability->public_key, sizeof(capability->public_key), public_key);
    return true;
}

typedef struct {
    char host[512], setup[512], routes[512];
} vpn_batches;

/* Validate every bounded batch before creating namespace resources. */
static bool prepare_batches(vpn_batches *batch, const edge_vpn_plan *plan,
                            const char *edge_address) {
    char peer_link[sizeof(plan->host_link)];
    edge_copy_text(peer_link, sizeof(peer_link), plan->host_link);
    peer_link[strlen(peer_link) - 1U] = 'p';
    const int host = snprintf(
        batch->host, sizeof(batch->host),
        "link set %s netns %s\n"
        "link add %s type veth peer name %s\n"
        "link set %s netns %s\n"
        "addr add %s dev %s\n"
        "link set %s up\n",
        plan->transport_link, plan->namespace_name, plan->host_link, peer_link,
        peer_link, plan->namespace_name, plan->host_address, plan->host_link, plan->host_link);
    const int setup = snprintf(
        batch->setup, sizeof(batch->setup),
        "link set %s name wg\n"
        "link set %s name uplink\n"
        "addr add %s dev uplink\n"
        "link set uplink up\n"
        "addr add %s dev wg\n"
        "link set lo up\n"
        "route add default via %s dev uplink\n",
        plan->transport_link, peer_link, plan->peer_address, edge_address, plan->host_ip);
    /* DNAT targets may be inside another platform's virtual pool. Incoming
     * WG packets use the LAN transit table after translation. */
    const int routes = snprintf(
        batch->routes, sizeof(batch->routes),
        "link set wg mtu 1280 up\n"
        "route add 100.96.0.0/11 dev wg\n"
        "route add 172.16.0.0/12 dev wg\n"
        "route add table 200 default via %s dev uplink\n"
        "rule add priority 100 iif wg lookup 200\n",
        plan->host_ip);
    return host > 0 && (size_t)host < sizeof(batch->host) &&
           setup > 0 && (size_t)setup < sizeof(batch->setup) &&
           routes > 0 && (size_t)routes < sizeof(batch->routes);
}

static bool activate_tunnel(const edge_vpn_plan *plan, const vpn_batches *batch,
                            const char *rules) {
    const char *const nft[] = {"ip", "netns", "exec", plan->namespace_name,
                               "nft", "-f", plan->rules_path, NULL};
    const char *const forwarding[] = {
        "ip", "netns", "exec", plan->namespace_name, "sysctl", "-q", "-w",
        "net.ipv4.ip_forward=1", "net.ipv4.conf.all.rp_filter=0",
        "net.ipv4.conf.uplink.rp_filter=0", "net.ipv4.conf.wg.rp_filter=0",
        "net.ipv4.tcp_mtu_probing=1", NULL};
    char root_rules[256];
    snprintf(root_rules, sizeof(root_rules), "iifname \"%s\" ip saddr %s masquerade\n",
             plan->host_link, plan->peer_host);
    /* Install restrictions and root return-path translation before allowing WG traffic. */
    return run_ip_batch(NULL, batch->host) &&
           run_ip_batch(plan->namespace_name, batch->setup) &&
           write_atomic(plan->rules_path, rules) && run(nft) &&
           write_atomic(plan->root_rules_path, root_rules) && firewall_resource(plan, true) &&
           run_ip_batch(plan->namespace_name, batch->routes) && run(forwarding);
}

edge_vpn_result edge_vpn_apply(edge_vpn_session *session,
                               const iot_edge_v1_VpnConfigRequest *request,
                               char *error, size_t error_size) {
    if (!session || !request || request->request_id.size != 16U || !request->config_version) {
        edge_set_error(error, error_size, "invalid VPN request identity or version");
        return EDGE_VPN_FAILED;
    }
    if (request->config_version < session->applied_version) {
        edge_set_error(error, error_size, "stale VPN configuration version");
        return EDGE_VPN_STALE;
    }
    if (request->config_version == session->applied_version && request->enabled == session->enabled)
        return EDGE_VPN_APPLIED;
    if (!request->enabled) {
        edge_vpn_shutdown(session);
        session->applied_version = request->config_version;
        return EDGE_VPN_APPLIED;
    }
    const edge_vpn_plan *plan = &session->plan;
    char rules[8192], private_key[45], endpoint_host[256], endpoint_port[6], endpoint[272];
    if (!edge_vpn_plan_rules(plan, request, rules, sizeof(rules), error, error_size) ||
        !valid_public_key(request->hub_public_key) ||
        !split_endpoint(request->hub_endpoint, request->hub_listen_port, endpoint_host, endpoint_port)) {
        edge_set_error(error, error_size, "invalid VPN network configuration");
        return EDGE_VPN_FAILED;
    }
    if (!private_key_base64(plan, private_key) ||
        (mkdir(EDGE_RUNTIME_DIR, 0755) != 0 && errno != EEXIST)) {
        edge_set_error(error, error_size, "cannot load platform VPN key");
        return EDGE_VPN_FAILED;
    }
    snprintf(endpoint, sizeof(endpoint), strchr(endpoint_host, ':') ? "[%s]:%s" : "%s:%s", endpoint_host, endpoint_port);
    edge_vpn_shutdown(session);
    char secret[] = EDGE_RUNTIME_DIR "/vpn-private.XXXXXX";
    const int key_file = mkstemp(secret);
    if (key_file < 0) {
        edge_set_error(error, error_size, "cannot stage platform VPN key");
        return EDGE_VPN_FAILED;
    }
    const bool staged = edge_write_all(key_file, private_key, strlen(private_key));
    close(key_file);
    const char *const namespace_add[] = {"ip", "netns", "add", plan->namespace_name, NULL};
    const char *const wg_add[] = {"ip", "link", "add", plan->transport_link, "type", "wireguard", NULL};
    const char *const wg_set[] = {
        "wg", "set", plan->transport_link, "private-key", secret, "peer", request->hub_public_key,
        "endpoint", endpoint, "allowed-ips", "100.96.0.0/11,172.16.0.0/12",
        "persistent-keepalive", "30", NULL};
    vpn_batches batch;
    const bool created = staged && prepare_batches(&batch, plan, request->edge_address) &&
                         run(namespace_add) && run(wg_add) && run(wg_set);
    unlink(secret);
    if (!created || !activate_tunnel(plan, &batch, rules)) {
        edge_vpn_shutdown(session);
        edge_set_error(error, error_size, "cannot apply platform-isolated VPN");
        return EDGE_VPN_FAILED;
    }
    session->enabled = true;
    session->applied_version = request->config_version;
    session->traffic.primed = false;
    (void)collect_transfer(session);
    return EDGE_VPN_APPLIED;
}

void edge_vpn_shutdown(edge_vpn_session *session) {
    if (!session || !session->plan.namespace_name[0]) return;
    (void)collect_transfer(session);
    session->enabled = false; session->traffic.primed = false;
    const edge_vpn_plan *plan = &session->plan;
    char namespace_path[80];
    snprintf(namespace_path, sizeof(namespace_path), "/var/run/netns/%s", plan->namespace_name);
    if (access(namespace_path, F_OK) == 0)
        (void)remove_namespace(plan->namespace_name);
    (void)remove_link(plan->host_link);
    (void)remove_link(plan->transport_link);
    (void)firewall_resource(plan, false);
    unlink(plan->rules_path);
    unlink(plan->root_rules_path);
}

bool edge_vpn_sample(edge_vpn_session *session, uint64_t now_ms, iot_edge_v1_TcpTraffic *report) {
    if (!session || !report) return false;
    edge_vpn_traffic *traffic = &session->traffic;
    if (!traffic->ack_ms) traffic->ack_ms = now_ms;
    if (!traffic->pending) {
        if (traffic->upload == traffic->ack_upload && traffic->download == traffic->ack_download) { memset(report, 0, sizeof(*report)); return false; }
        traffic->pending_upload = traffic->upload; traffic->pending_download = traffic->download;
        traffic->report.upload_bytes = traffic->upload - traffic->ack_upload;
        traffic->report.download_bytes = traffic->download - traffic->ack_download;
        traffic->report.interval_ms = now_ms >= traffic->ack_ms ? now_ms - traffic->ack_ms : 0U;
        traffic->report.sample_id = ++traffic->sequence; traffic->pending = true;
    }
    *report = traffic->report; return true;
}
void edge_vpn_ack(edge_vpn_session *session, uint64_t sample_id) {
    if (!session || !session->traffic.pending || !sample_id || sample_id != session->traffic.report.sample_id) return;
    session->traffic.ack_upload = session->traffic.pending_upload; session->traffic.ack_download = session->traffic.pending_download;
    session->traffic.ack_ms += session->traffic.report.interval_ms; session->traffic.pending = false;
}
