# Flat source groups are also consumed by tests/sources.cmake.
EDGENODE_APP_SRCS := \
	main.c \
	edge_app.c \
	edge_app_services.c \
	edge_app_acquisition.c \
	edge_platform.c \
	edge_gateway.c

EDGENODE_CORE_SRCS := \
	edge_syslog.c \
	edge_report.c \
	edge_traffic.c \
	edge_retry.c \
	edge_url.c \
	edge_config.c \
	edge_process.c

EDGENODE_LOG_SRCS := \
	log.c \
	edge_log_store.c \
	edge_log_platform.c

EDGENODE_STORAGE_SRCS := \
	edge_protocol.c \
	edge_memory.c \
	edge_outbox.c \
	$(EDGENODE_LOG_SRCS) \
	edge_spool.c \
	edge_spool_config.c \
	edge_spool_files.c \
	edge_spool_outbox.c \
	edge_spool_retention.c

EDGENODE_MODEL_SRCS := \
	edge_protocol_catalog.c \
	edge_point.c \
	edge_industrial.c \
	edge_runtime_config.c \
	edge_derived.c

EDGENODE_NETWORK_SRCS := \
	edge_interface.c \
	edge_capability.c \
	edge_network.c \
	edge_network_validate.c \
	edge_network_stage.c \
	edge_network_uci.c \
	edge_network_watch.c \
	edge_network_managed.c \
	edge_network_preset.c

EDGENODE_SYSTEM_SRCS := \
	edge_firmware_stream.c \
	edge_firmware.c \
	edge_status.c \
	edge_vpn.c \
	edge_vpn_plan.c \
	edge_terminal.c \
	edge_modem.c \
	edge_external_io.c

EDGENODE_WS_SRCS := \
	edge_ws.c \
	edge_ws_dispatch.c \
	edge_ws_heartbeat.c \
	edge_ws_report.c \
	edge_ws_outbox.c \
	edge_ws_acquisition.c \
	edge_ws_firmware.c \
	edge_ws_config.c \
	edge_ws_gateway.c \
	edge_ws_log.c \
	edge_ws_modem.c \
	edge_ws_network.c \
	edge_ws_system.c \
	edge_ws_terminal.c \
	edge_ws_vpn.c \
	edge_ws_transport.c

EDGENODE_ACQ_SRCS := \
	edge_dtu.c \
	edge_acquisition.c \
	edge_driver.c \
	edge_acquisition_ipc.c \
	edge_acquisition_scheduler.c \
	edge_acquisition_config.c \
	edge_acquisition_report.c \
	edge_acquisition_debug.c \
	edge_acquisition_link_monitor.c \
	edge_acquisition_stream.c \
	edge_acquisition_transport.c \
	edge_acquisition_scalar.c \
	edge_acquisition_codec.c \
	edge_acquisition_sl651.c \
	edge_acquisition_extio.c \
	edge_external_io_job.c \
	edge_acquisition_serial.c \
	edge_device_runtime.c \
	edge_modbus.c \
	edge_s7.c \
	edge_sl651.c

EDGENODE_GATEWAY_SRCS := \
	edge_modbus_gateway.c \
	edge_modbus_gateway_map.c \
	edge_modbus_gateway_point.c

EDGENODE_SRCS := \
	$(EDGENODE_APP_SRCS) \
	$(EDGENODE_CORE_SRCS) \
	$(EDGENODE_STORAGE_SRCS) \
	$(EDGENODE_MODEL_SRCS) \
	$(EDGENODE_NETWORK_SRCS) \
	$(EDGENODE_SYSTEM_SRCS) \
	$(EDGENODE_WS_SRCS) \
	$(EDGENODE_ACQ_SRCS) \
	$(EDGENODE_GATEWAY_SRCS) \
	edge_modbus_gateway_transport.c
