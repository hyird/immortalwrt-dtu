#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The detached owner bounds each complete prepare or rollback, including
 * all reload commands. A killed writer keeps its exclusion lock until exit. */
#define EDGE_NETWORK_WRITER_TIMEOUT_MS 120000U
#define EDGE_NETWORK_WRITER_EXIT_MS 1000U

void edge_net_set_error(char *output, size_t capacity, const char *message);
bool edge_net_parse_ipv4(const char *text, uint32_t *value);
bool edge_net_valid_section_name(const char *value);
bool edge_net_valid_device_name(const char *value);
bool edge_net_switch_management_ready(void);

struct ev_loop;
struct edge_network_check;

/* Process lifetime, including startup before the first session and reloads. */
bool edge_network_guard_start(struct ev_loop *loop);
void edge_network_guard_stop(struct ev_loop *loop);
void edge_network_guard_notify(void (*changed)(void *context), void *context);

/* NULL confirm_id requests a probe. Successful checks can complete inline;
 * a NULL result indicates a transient worker error. A closed window or an
 * absent management lease waits for the next network event. */
typedef void (*edge_network_checked)(void *context, const uint8_t *request_id, bool confirmed);
void edge_network_check_start(struct ev_loop *loop, struct edge_network_check **slot,
                              const uint8_t platform_id[16], const uint8_t *confirm_id,
                              edge_network_checked done, void *context);
void edge_network_check_cancel(struct ev_loop *loop, struct edge_network_check **slot);
