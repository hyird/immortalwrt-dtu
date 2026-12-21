# Grouped source manifest for the EdgeNode daemon binary.
# Shared by OpenWrt package Makefile and host verification builds.

EDGENODE_CORE_SRCS := \
	edge_protocol.c \
	edge_report.c \
	edge_traffic.c \
	edge_retry.c \
	edge_url.c \
	edge_config.c \
	edge_memory.c \
	edge_outbox.c \
	log.c \
	edge_spool.c \
	edge_runtime_config.c \
	edge_process.c

EDGENODE_SYSTEM_SRCS := \
	edge_interface.c \
	edge_capability.c \
	edge_network.c \
	edge_network_uci.c \
	edge_network_watch.c \
	edge_network_managed.c \
	edge_firmware_stream.c \
	edge_firmware.c \
	edge_status.c \
	edge_vpn.c \
	edge_vpn_plan.c \
	edge_terminal.c \
	edge_modem.c

EDGENODE_WS_SRCS := \
	edge_ws.c \
	edge_ws_dispatch.c \
	edge_ws_heartbeat.c \
	edge_ws_report.c \
	edge_ws_acquisition.c \
	edge_ws_firmware.c \
	edge_ws_config.c \
	edge_ws_gateway.c \
	edge_ws_modem.c \
	edge_ws_network.c \
	edge_ws_terminal.c \
	edge_ws_vpn.c \
	edge_ws_transport.c

EDGENODE_ACQ_SRCS := \
	edge_derived.c \
	edge_dtu.c \
	edge_external_io.c \
	edge_acquisition.c \
	edge_acquisition_config.c \
	edge_acquisition_report.c \
	edge_acquisition_debug.c \
	edge_acquisition_transport.c \
	edge_acquisition_codec.c \
	edge_acquisition_sl651.c \
	edge_acquisition_extio.c \
	edge_acquisition_serial.c \
	edge_device_runtime.c

EDGENODE_DRIVER_SRCS := \
	edge_modbus.c \
	edge_modbus_gateway.c \
	edge_modbus_gateway_transport.c \
	edge_s7.c \
	edge_industrial.c \
	edge_sl651.c

EDGENODE_SRCS := \
	$(EDGENODE_CORE_SRCS) \
	$(EDGENODE_SYSTEM_SRCS) \
	$(EDGENODE_WS_SRCS) \
	$(EDGENODE_ACQ_SRCS) \
	$(EDGENODE_DRIVER_SRCS) \
	main.c
