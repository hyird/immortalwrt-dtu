include $(TOPDIR)/rules.mk

PKG_NAME:=edgenode
PKG_VERSION:=0.3.97
PKG_RELEASE:=1

NANOPB_VERSION:=0.4.9.1
PKG_SOURCE:=nanopb-$(NANOPB_VERSION).tar.gz
PKG_SOURCE_URL:=https://codeload.github.com/nanopb/nanopb/tar.gz/refs/tags/$(NANOPB_VERSION)?
PKG_HASH:=4575944a468718ef25f05eb01d994364650b581563089a9841986bb1e460eac3
PKG_BUILD_DIR:=$(BUILD_DIR)/nanopb-$(NANOPB_VERSION)
PKG_LICENSE:=Zlib MIT
PKG_LICENSE_FILES:=LICENSE
PKG_BUILD_FLAGS:=lto

include $(INCLUDE_DIR)/package.mk

define Package/edgenode
  SECTION:=net
  CATEGORY:=Network
  TITLE:=Small multi-platform IoT edge node
  URL:=https://github.com/hyird/iot-engine
  DEPENDS:=+libev +libuci +libubus +libubox +libjson-c +libwebsockets-mbedtls +libmbedtls +libustream-mbedtls +ca-bundle \
    +kmod-wireguard +wireguard-tools +kmod-veth +ip-full +kmod-nf-conntrack-netlink
endef

define Package/edgenode/description
 A small OpenWrt edge daemon using HTTP/HTTPS WebSocket upgrades and nanopb. The node is
 identified by IMEI and writes raw nanopb config/outbox messages to tmpfs without a database.
endef

define Package/edgenode/conffiles
/etc/config/edgenode
/etc/edgenode-modbus.map
endef

define Build/Prepare
	$(call Build/Prepare/Default)
	$(INSTALL_DIR) $(PKG_BUILD_DIR)/edge/src $(PKG_BUILD_DIR)/edge/proto \
		$(PKG_BUILD_DIR)/edge/generated
	$(CP) $(CURDIR)/src/* $(PKG_BUILD_DIR)/edge/src/
	$(CP) $(CURDIR)/proto/* $(PKG_BUILD_DIR)/edge/proto/
	$(CP) $(CURDIR)/generated/* $(PKG_BUILD_DIR)/edge/generated/
endef

define Build/Compile
	$(TARGET_CC) $(TARGET_CFLAGS) -std=gnu11 -Os -flto -D_FILE_OFFSET_BITS=64 \
		-DEDGE_SOFTWARE_VERSION='"$(PKG_VERSION)"' -DPB_ENABLE_MALLOC \
		-Wall -Wextra -Werror -Wno-strict-aliasing \
		-ffunction-sections -fdata-sections -fno-unwind-tables \
		-I$(PKG_BUILD_DIR) -I$(PKG_BUILD_DIR)/edge/src \
		-I$(PKG_BUILD_DIR)/edge/generated \
		$(PKG_BUILD_DIR)/pb_common.c \
		$(PKG_BUILD_DIR)/pb_encode.c \
		$(PKG_BUILD_DIR)/pb_decode.c \
		$(PKG_BUILD_DIR)/edge/generated/edge.pb.c \
		$(PKG_BUILD_DIR)/edge/src/edge_protocol.c \
		$(PKG_BUILD_DIR)/edge/src/edge_report.c \
		$(PKG_BUILD_DIR)/edge/src/edge_traffic.c \
		$(PKG_BUILD_DIR)/edge/src/edge_retry.c \
		$(PKG_BUILD_DIR)/edge/src/edge_url.c \
		$(PKG_BUILD_DIR)/edge/src/edge_config.c \
		$(PKG_BUILD_DIR)/edge/src/edge_memory.c \
		$(PKG_BUILD_DIR)/edge/src/edge_outbox.c \
		$(PKG_BUILD_DIR)/edge/src/log.c \
		$(PKG_BUILD_DIR)/edge/src/edge_spool.c \
		$(PKG_BUILD_DIR)/edge/src/edge_runtime_config.c \
		$(PKG_BUILD_DIR)/edge/src/edge_process.c \
		$(PKG_BUILD_DIR)/edge/src/edge_interface.c \
		$(PKG_BUILD_DIR)/edge/src/edge_capability.c \
		$(PKG_BUILD_DIR)/edge/src/edge_network.c \
		$(PKG_BUILD_DIR)/edge/src/edge_firmware_stream.c \
		$(PKG_BUILD_DIR)/edge/src/edge_firmware.c \
		$(PKG_BUILD_DIR)/edge/src/edge_status.c \
		$(PKG_BUILD_DIR)/edge/src/edge_vpn.c \
		$(PKG_BUILD_DIR)/edge/src/edge_vpn_plan.c \
		$(PKG_BUILD_DIR)/edge/src/edge_terminal.c \
		$(PKG_BUILD_DIR)/edge/src/edge_ws.c \
		$(PKG_BUILD_DIR)/edge/src/edge_ws_gateway.c \
		$(PKG_BUILD_DIR)/edge/src/edge_ws_modem.c \
		$(PKG_BUILD_DIR)/edge/src/edge_ws_terminal.c \
		$(PKG_BUILD_DIR)/edge/src/edge_ws_vpn.c \
		$(PKG_BUILD_DIR)/edge/src/edge_ws_transport.c \
		$(PKG_BUILD_DIR)/edge/src/edge_derived.c \
		$(PKG_BUILD_DIR)/edge/src/edge_dtu.c \
		$(PKG_BUILD_DIR)/edge/src/edge_external_io.c \
		$(PKG_BUILD_DIR)/edge/src/edge_acquisition.c \
		$(PKG_BUILD_DIR)/edge/src/edge_acquisition_transport.c \
		$(PKG_BUILD_DIR)/edge/src/edge_acquisition_codec.c \
		$(PKG_BUILD_DIR)/edge/src/edge_acquisition_sl651.c \
		$(PKG_BUILD_DIR)/edge/src/edge_acquisition_extio.c \
		$(PKG_BUILD_DIR)/edge/src/edge_acquisition_serial.c \
		$(PKG_BUILD_DIR)/edge/src/edge_device_runtime.c \
		$(PKG_BUILD_DIR)/edge/src/edge_modbus.c \
		$(PKG_BUILD_DIR)/edge/src/edge_modbus_gateway.c \
		$(PKG_BUILD_DIR)/edge/src/edge_modbus_gateway_transport.c \
		$(PKG_BUILD_DIR)/edge/src/edge_s7.c \
		$(PKG_BUILD_DIR)/edge/src/edge_industrial.c \
		$(PKG_BUILD_DIR)/edge/src/edge_sl651.c \
		$(PKG_BUILD_DIR)/edge/src/edge_modem.c \
		$(PKG_BUILD_DIR)/edge/src/main.c \
		$(TARGET_LDFLAGS) -Wl,--gc-sections -flto \
		-lev -lwebsockets -luci -lubus -lubox -ljson-c -lmbedcrypto -lm \
		-o $(PKG_BUILD_DIR)/edgenode
endef

define Package/edgenode/install
	$(INSTALL_DIR) $(1)/usr/sbin
	$(INSTALL_BIN) $(PKG_BUILD_DIR)/edgenode $(1)/usr/sbin/edgenode
	$(INSTALL_BIN) $(CURDIR)/files/edgenode-start $(1)/usr/sbin/edgenode-start
	$(INSTALL_DIR) $(1)/etc/init.d
	$(INSTALL_BIN) $(CURDIR)/files/edgenode.init $(1)/etc/init.d/edgenode
	$(INSTALL_DIR) $(1)/etc/hotplug.d/iface
	$(INSTALL_BIN) $(CURDIR)/files/95-edgenode-uplink $(1)/etc/hotplug.d/iface/95-edgenode-uplink
	$(INSTALL_DIR) $(1)/etc/config
	$(INSTALL_CONF) $(CURDIR)/files/edgenode.config $(1)/etc/config/edgenode
	$(INSTALL_CONF) $(CURDIR)/files/edgenode-modbus.map $(1)/etc/edgenode-modbus.map
	$(INSTALL_DIR) $(1)/etc/uci-defaults
	$(INSTALL_BIN) $(CURDIR)/files/95-edgenode-platform $(1)/etc/uci-defaults/95-edgenode-platform
	$(INSTALL_DIR) $(1)/usr/share/edgenode
	$(INSTALL_DATA) $(CURDIR)/files/NOTICE $(1)/usr/share/edgenode/NOTICE
endef

$(eval $(call BuildPackage,edgenode))
