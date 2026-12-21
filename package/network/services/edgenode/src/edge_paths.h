#pragma once

/* Centralized runtime, state, lock, and persistence paths for EdgeNode.
 * Every macro remains overridable via compiler flags or test fixtures. */

#ifndef EDGE_RUNTIME_DIR
#define EDGE_RUNTIME_DIR "/tmp/edgenode"
#endif

#ifndef EDGE_PERSIST_DIR
#define EDGE_PERSIST_DIR "/etc/edgenode"
#endif

#ifndef EDGE_SPOOL_ROOT
#define EDGE_SPOOL_ROOT EDGE_RUNTIME_DIR
#endif

#ifndef EDGE_DTU_CONFIG_ROOT
#define EDGE_DTU_CONFIG_ROOT "/etc/edgenode-dtu"
#endif

#ifndef EDGE_LOG_ROOT
#define EDGE_LOG_ROOT EDGE_RUNTIME_DIR
#endif

#ifndef EDGE_LOG_SPACE_PATH
#define EDGE_LOG_SPACE_PATH "/tmp"
#endif

#ifndef EDGE_STATUS_PATH
#define EDGE_STATUS_PATH EDGE_RUNTIME_DIR "/status.json"
#endif

#ifndef EDGE_LOOP_HEALTH_PATH
#define EDGE_LOOP_HEALTH_PATH EDGE_RUNTIME_DIR "/loop.health"
#endif

#ifndef EDGE_LOOP_HEALTH_TMP_PATH
#define EDGE_LOOP_HEALTH_TMP_PATH EDGE_RUNTIME_DIR "/loop.health.new"
#endif

#ifndef EDGE_FIRMWARE_DIRECTORY
#define EDGE_FIRMWARE_DIRECTORY EDGE_RUNTIME_DIR
#endif

#ifndef EDGE_NETWORK_STATE_DIR
#define EDGE_NETWORK_STATE_DIR EDGE_RUNTIME_DIR
#endif

#ifndef EDGE_NETWORK_PENDING_NAME
#define EDGE_NETWORK_PENDING_NAME "network.pending"
#endif

#ifndef EDGE_NETWORK_PENDING_PATH
#define EDGE_NETWORK_PENDING_PATH EDGE_NETWORK_STATE_DIR "/" EDGE_NETWORK_PENDING_NAME
#endif

#ifndef EDGE_NETWORK_BACKUP_PATH
#define EDGE_NETWORK_BACKUP_PATH EDGE_NETWORK_STATE_DIR "/network.backup"
#endif

#ifndef EDGE_DHCP_BACKUP_PATH
#define EDGE_DHCP_BACKUP_PATH EDGE_NETWORK_STATE_DIR "/dhcp.backup"
#endif

#ifndef EDGE_MWAN3_BACKUP_PATH
#define EDGE_MWAN3_BACKUP_PATH EDGE_NETWORK_STATE_DIR "/mwan3.backup"
#endif

#ifndef EDGE_NETWORK_ROLLED_BACK_PATH
#define EDGE_NETWORK_ROLLED_BACK_PATH EDGE_NETWORK_STATE_DIR "/network.rolled-back"
#endif

#ifndef EDGE_NETWORK_ROLLBACK_FAILED_PATH
#define EDGE_NETWORK_ROLLBACK_FAILED_PATH EDGE_NETWORK_STATE_DIR "/network.rollback-failed"
#endif

#ifndef EDGE_VPN_KEY_DIRECTORY
#define EDGE_VPN_KEY_DIRECTORY EDGE_PERSIST_DIR
#endif

#ifndef EDGE_GATEWAY_MAP_PATH
#define EDGE_GATEWAY_MAP_PATH "/etc/edgenode-modbus.map"
#endif

#ifndef EDGE_GATEWAY_CSV_PATH
#define EDGE_GATEWAY_CSV_PATH "/tmp/edgenode-modbus.csv"
#endif
