#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "edge.pb.h"

struct uci_context;
struct uci_package;
struct uci_section;
struct ev_loop;
typedef struct edge_network_watch edge_network_watch;

/* Shared UCI identity/device parsing for capability reporting and gateway use. */
bool edge_network_protected_device(const char *name, const char *protected_name);
size_t edge_network_option_devices(struct uci_context *context, struct uci_section *section,
                                   const char *name, char output[][33], size_t capacity,
                                   size_t count);
bool edge_network_interface_device(struct uci_context *context, struct uci_section *section,
                                    char device[33]);
/* Returns the named device only if it is defined unambiguously as a bridge. */
struct uci_section *edge_network_bridge_section(struct uci_context *context,
    struct uci_package *package, const char *device);
/* Number of switch VLAN names written, including VLANs not instantiated yet. */
size_t edge_network_configured_vlans(struct uci_context *context,
    struct uci_package *package, char names[][33], size_t capacity);
/* Returns a known configured DHCPv4 server state (not live service health). */
bool edge_network_dhcp_server(struct uci_context *context, struct uci_package *package,
                              const char *logical, bool static_ipv4, bool *enabled);
bool edge_network_collect_managed(struct uci_context *context, struct uci_package *network,
    struct uci_package *dhcp, const char *protected_name, iot_edge_v1_ManagedNetworkCapability *out);
typedef struct {
    char logical_name[33], device[33], l3_device[33];
    unsigned ifindex;
    bool up;
} edge_network_binding;

/* NULL checks configured identity only (disabled or migrating gateway).
 * An enabled listener always requires the reply to its own current query. */
bool edge_network_gateway_resolve(const char *logical_name, const edge_network_binding *runtime,
                                   char device[33], char *error, size_t error_size);
/* Startup only: keep an existing logical identity, otherwise require exactly
 * one configured logical interface owning the old physical device. */
bool edge_network_gateway_migrate(const char *previous, char logical_name[33],
                                   char *error, size_t error_size);
edge_network_watch *edge_network_watch_open(struct ev_loop *loop,
    void (*logical_changed)(void *context, bool available),
    void (*inventory_changed)(void *context), void (*uplink_recovered)(void *context),
    void *context, bool *ubus_available);
void edge_network_watch_close(edge_network_watch *watch);
/* On success, deliver a fresh snapshot or NULL on subscription loss.
 * Closing the watcher cancels outstanding callbacks. */
typedef void (*edge_network_resolved)(void *context, const edge_network_binding *binding);
bool edge_network_watch_resolve(edge_network_watch *watch, const char *logical_name,
                                edge_network_resolved callback, void *context);

bool edge_network_validate_static(const char *ip, uint32_t prefix_length,
                                  const char *gateway, char *error, size_t error_size);

bool edge_network_pending(void);

typedef struct {
    bool activated;
    char message[257];
} edge_network_job_reply;

/* Reserve the transaction and detach its rollback owner before any UCI write.
 * The caller owns notify_fd; the owner sends one edge_network_job_reply. */
bool edge_network_start(const iot_edge_v1_NetworkConfigRequest *request,
                        const char *protected_device_name, const uint8_t platform_id[16],
                        int notify_fd, char *error, size_t error_size);

/* Validates, backs up, stages, and commits a bounded UCI interface transaction. */
bool edge_network_prepare(const iot_edge_v1_NetworkConfigRequest *request,
                          const char *protected_device_name, char *error,
                          size_t error_size);

/* Reloads network and starts a rollback watchdog. */
bool edge_network_activate(uint32_t rollback_timeout_sec,
                           bool switch_mode,
                           const uint8_t platform_id[16],
                           const uint8_t request_id[16]);

typedef struct {
    uint8_t platform_id[16];
    uint8_t request_id[16];
} edge_network_marker;

/* Reading keeps the watchdog outcome available until a recipient accepts it.
 * A false restored flag means the backup was retained for recovery. */
bool edge_network_read_rollback(edge_network_marker *marker, bool *restored);
bool edge_network_ack_rollback(const edge_network_marker *marker, bool restored);
