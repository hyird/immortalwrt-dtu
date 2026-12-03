# Managed IPv4 failover for IT692, IT694 and ECM30.

dtu_mwan3_modem_device() {
	case "$(board_name)" in
		tastek,it692) printf '%s\n' eth1 ;;
		tastek,it694|ebyte,ecm30) printf '%s\n' usb0 ;;
		*) return 1 ;;
	esac
}

dtu_mwan3_device() {
	local device
	device="$(uci -q get "network.$1.device")"
	[ -n "$device" ] || device="$(uci -q get "network.$1.ifname")"
	printf '%s\n' "$device"
}

dtu_mwan3_can_route() {
	[ -n "$2" ] && [ "$(uci -q get "network.$1")" = interface ] || return 1
	[ "$(get_bool "$(uci -q get "network.$1.auto")" 1)" = 1 ] &&
		[ "$(get_bool "$(uci -q get "network.$1.defaultroute")" 1)" = 1 ] || return 1
	case "$(uci -q get "network.$1.proto")" in
		dhcp|ppp|pppoe|pppoa) return 0 ;;
		# A dedicated static WAN may use a separate UCI route section; only
		# treat static LAN as an uplink when it declares a gateway.
		static) [ "$1" = wan ] || [ -n "$(uci -q get "network.$1.gateway")" ] ;;
		*) return 1 ;;
	esac
}

dtu_mwan3_check_bridge_port() {
	local name type ports
	config_get name "$1" name
	config_get type "$1" type
	[ "$name" = "$lan_device" ] && [ "$type" = bridge ] || return 0
	config_get ports "$1" ports
	if list_contains ports "$wan_device"; then
		wan_is_bridged=1
	fi
}

dtu_mwan3_select_wired() {
	local modem="$1" wan_device lan_device wan_is_bridged=0
	wan_device="$(dtu_mwan3_device wan)"
	lan_device="$(dtu_mwan3_device lan)"
	# Use the saved topology, not current link or DHCP status. A disconnected
	# dedicated WAN must stay tracked so it can recover without a reload.
	if dtu_mwan3_can_route wan "$wan_device" &&
		[ "$wan_device" != "$modem" ] && [ "$wan_device" != "$lan_device" ] &&
		[ "$wan_device" != '@lan' ] && [ "$wan_device" != '@wwan_4g' ]; then
		LOAD_STATE= config_load network || return 1
		config_foreach dtu_mwan3_check_bridge_port device
		if [ "$wan_is_bridged" = 0 ]; then
			printf '%s\n' wan
			return
		fi
	fi
	if [ "$lan_device" = br-lan ] && dtu_mwan3_can_route lan "$lan_device"; then
		printf '%s\n' lan
	else
		printf '%s\n' none
	fi
}

dtu_mwan3_metric_valid() {
	case "$1" in ''|*[!0-9]*) return 1 ;; esac
	[ "$1" -le 4294967295 ] 2>/dev/null
}

dtu_mwan3_metrics() {
	local wired="$1" modem_metric wired_metric original changed=0
	modem_metric="$(uci -q get network.wwan_4g.metric)"
	if ! dtu_mwan3_metric_valid "$modem_metric"; then
		modem_metric=10
		uci -q set "network.wwan_4g.metric=$modem_metric" || return 1
		changed=1
	fi
	if [ "$wired" != none ]; then
		original="$(uci -q get "network.$wired.metric")"
		wired_metric="$original"
		if ! dtu_mwan3_metric_valid "$wired_metric"; then
			wired_metric=20
			# No saved preference: choose a distinguishable fallback metric.
			[ "$modem_metric" -lt 20 ] || wired_metric="$modem_metric"
		fi
		if [ "$wired_metric" -eq "$modem_metric" ]; then
			if [ "$modem_metric" -eq 4294967295 ]; then
				wired_metric=4294967294
			else
				modem_metric="${modem_metric#"${modem_metric%%[!0]*}"}"
				wired_metric=$((${modem_metric:-0} + 1))
			fi
		fi
		if [ "$wired_metric" != "$original" ]; then
			uci -q set "network.$wired.metric=$wired_metric" || return 1
			changed=1
		fi
	fi
	[ "$changed" = 0 ] || uci -q commit network
}

dtu_mwan3_tracker() {
	cat <<EOF
config interface '$1'
	option enabled '$2'
	option family 'ipv4'
	option initial_state 'offline'
	option track_method 'ping'
	list track_ip '1.1.1.1'
	list track_ip '9.9.9.9'
	list track_ip '208.67.222.222'
	option reliability '2'
	option count '1'
	option timeout '2'
	option interval '5'
	option failure_interval '3'
	option recovery_interval '3'
	option down '3'
	option up '2'
EOF
}

dtu_mwan3_config() {
	local wired="$1" wired_member=wan wan=0 lan=0
	case "$wired" in wan) wan=1 ;; lan) lan=1; wired_member=lan ;; esac
	cat <<EOF
config globals 'globals'
	option mmx_mask '0x3F00'
	option dtu_wired '$wired'
EOF
	dtu_mwan3_tracker wwan_4g 1
	dtu_mwan3_tracker wan "$wan"
	dtu_mwan3_tracker lan "$lan"
	cat <<EOF
config member 'dtu_4g_m1'
	option interface 'wwan_4g'
	option metric '1'
	option weight '1'

config member 'dtu_4g_m2'
	option interface 'wwan_4g'
	option metric '2'
	option weight '1'

config member 'dtu_wired_m1'
	option interface '$wired_member'
	option metric '1'
	option weight '1'

config member 'dtu_wired_m2'
	option interface '$wired_member'
	option metric '2'
	option weight '1'

config policy 'dtu_4g_first'
	list use_member 'dtu_4g_m1'
	list use_member 'dtu_wired_m2'
	option last_resort 'unreachable'
	option dtu_require_online '1'

config policy 'dtu_wired_first'
	list use_member 'dtu_wired_m1'
	list use_member 'dtu_4g_m2'
	option last_resort 'unreachable'
	option dtu_require_online '1'

config rule 'default_rule_v4'
	option dest_ip '0.0.0.0/0'
	option use_policy 'dtu_4g_first'
	option family 'ipv4'
EOF
}

dtu_mwan3_enroll() {
	local modem wired checksum
	modem="$(dtu_mwan3_modem_device)" || return 0
	[ -x /etc/init.d/mwan3 ] && [ "$(uci -q get network.wwan_4g)" = interface ] &&
		[ "$(dtu_mwan3_device wwan_4g)" = "$modem" ] || return 0
	# Compare UCI's canonical export of the pinned 25.12 mwan3 2.12.0-r3
	# stock sample. Never replace an existing custom policy or rule.
	checksum="$(uci -q export mwan3 | sha256sum)"
	[ "${checksum%% *}" = 6b31c9351c70bedc362cb2e9a61eaf4f7a72337d4ba91ac4fb5ec89d43fe77c1 ] || return 0
	wired="$(dtu_mwan3_select_wired "$modem")" || return 1
	dtu_mwan3_metrics "$wired" && dtu_mwan3_config "$wired" | uci -q import mwan3
}

dtu_mwan3_wired_managed() {
	local member=wan wan=0 lan=0
	case "$1" in
		wan) wan=1 ;;
		lan) lan=1; member=lan ;;
		none) ;;
		*) return 1 ;;
	esac
	# Leave manual changes to the topology-managed fields alone. Tracker
	# settings and policy/rule choices are never rewritten on reload.
	[ "$(uci -q get mwan3.wan.enabled)" = "$wan" ] &&
		[ "$(uci -q get mwan3.lan.enabled)" = "$lan" ] &&
		[ "$(uci -q get mwan3.dtu_wired_m1.interface)" = "$member" ] &&
		[ "$(uci -q get mwan3.dtu_wired_m2.interface)" = "$member" ]
}

dtu_mwan3_network_prepare() {
	local modem current wired
	modem="$(dtu_mwan3_modem_device)" || return 0
	[ -x /etc/init.d/mwan3 ] || return 0
	current="$(uci -q get mwan3.globals.dtu_wired)"
	if ! dtu_mwan3_wired_managed "$current"; then
		dtu_mwan3_next=unmanaged
		return 0
	fi
	wired="$(dtu_mwan3_select_wired "$modem")" && dtu_mwan3_metrics "$wired" || return 1
	dtu_mwan3_next="$wired"
}

dtu_mwan3_lan_nat() {
	if [ "$1" != lan ]; then
		local tables
		tables="$(nft list tables ip)" || return 1
		printf '%s\n' "$tables" | grep -qx 'table ip dtu_mwan3' || return 0
		nft delete table ip dtu_mwan3
		return $?
	fi
	# An OUTPUT route change may leave a modem source address on a packet
	# steered to br-lan. Only translate new, locally sourced IPv4 flows.
	# A separate table survives fw4 reloads and never changes LAN zoning.
	nft -f - <<'EOF'
add table ip dtu_mwan3
flush table ip dtu_mwan3
table ip dtu_mwan3 {
	chain postrouting {
		type nat hook postrouting priority srcnat + 1; policy accept;
		meta iif 0 oifname "br-lan" ct direction original fib saddr . oif type != local masquerade
	}
}
EOF
}

dtu_mwan3_network_apply() {
	local wired="$1" reload="${2:-reload}" member=wan wan=0 lan=0
	[ -n "$wired" ] || return 0
	dtu_mwan3_lan_nat "$wired" || return 1
	[ "$wired" != unmanaged ] && [ "$wired" != "$(uci -q get mwan3.globals.dtu_wired)" ] || return 0
	case "$wired" in wan) wan=1 ;; lan) lan=1; member=lan ;; esac
	# uci batch does not return individual command failures.
	uci -q set "mwan3.wan.enabled=$wan" &&
		uci -q set "mwan3.lan.enabled=$lan" &&
		uci -q set "mwan3.dtu_wired_m1.interface=$member" &&
		uci -q set "mwan3.dtu_wired_m2.interface=$member" &&
		uci -q set "mwan3.globals.dtu_wired=$wired" &&
		uci -q commit mwan3 || return 1
	# Stock mwan3 only reloads on mwan3 config.change, but this topology
	# change is driven by network reload. EdgeNode reloads it itself after
	# all the services in its transaction have the committed configuration.
	if [ "$reload" = reload ] && /etc/init.d/mwan3 running; then
		# Do not let mwan3 procd_lock reuse netifd's inherited lock descriptor.
		/etc/init.d/mwan3 reload 1000>&-
	fi
}
