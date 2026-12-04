#!/bin/bash
# Run with the pinned net/mwan3 package directory (patched or pristine).
set -eu
root="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
stock="${1:-$root/feeds/packages/net/mwan3}"
jshn_sh="${JSHN_SH:-/usr/share/libubox/jshn.sh}"
for tool in busybox uci ip iptables iptables-restore nft nsenter patch ping unshare; do
	command -v "$tool" >/dev/null || { echo "$tool is required" >&2; exit 1; }
done
[ -r "$stock/files/etc/config/mwan3" ] || { echo 'Pass the pinned net/mwan3 feed directory' >&2; exit 1; }
[ -r "$jshn_sh" ] || { echo 'Set JSHN_SH to the libubox jshn.sh path' >&2; exit 1; }
if [ "${2:-}" != inside ]; then
	exec unshare -Urn bash "$0" "$stock" inside
fi

base="$root/package/base-files/files"
test_root="$(mktemp -d "${TMPDIR:-/tmp}/dtu-mwan3.XXXXXXXX")"
cleanup() {
	if [ -n "${peer_pid:-}" ]; then kill "$peer_pid" 2>/dev/null || :; fi
	if [ -n "${client_pid:-}" ]; then kill "$client_pid" 2>/dev/null || :; fi
	rm -rf "$test_root"
}
trap cleanup EXIT
stock_lib="$test_root/stock/files/lib/mwan3"
mkdir -p "$stock_lib"
cp "$stock/files/lib/mwan3/"{common.sh,mwan3.sh} "$stock_lib/"
patch_file="$root/scripts/mwan3-dtu-last-resort.patch"
if patch -fs --dry-run -R -p1 -d "$test_root/stock" < "$patch_file" >/dev/null 2>&1; then
	: # A feed prepared by install-tas-feeds.sh is already patched.
else
	patch -fs -p1 -d "$test_root/stock" < "$patch_file"
fi

fail() { echo "FAIL ($fixture): $*" >&2; exit 1; }
case_uci() { uci -c "$case_root/config" -C "$case_root/override" -t "$case_root/delta" "$@"; }
expect_value() {
	local actual
	actual="$(case_uci -q get "$1")" || fail "$1: missing"
	[ "$actual" = "$2" ] || fail "$1: expected '$2', got '$actual'"
}
expect_absent() { if case_uci -q get "$1" >/dev/null; then fail "$1 should not exist"; fi; }
expect_uplinks() {
	local config expected trackers members
	config="$(case_uci show mwan3)"
	expected="$(for iface in "$@"; do echo "$iface"; done | LC_ALL=C sort)"
	trackers="$(printf '%s\n' "$config" | awk -F '[.=]' '$3 == "interface" && NF == 3 {print $2}' | LC_ALL=C sort)"
	members="$(printf '%s\n' "$config" | awk -F "'" '/^mwan3\.[^.]+\.interface=/ {print $2}' | LC_ALL=C sort -u)"
	[ "$trackers" = "$expected" ] || fail "expected trackers [$expected], got [$trackers]"
	[ "$members" = "$expected" ] || fail "expected members for [$expected], got [$members]"
	expect_value mwan3.globals.dtu_managed 1
}

setup_fixture() {
	fixture="$1"
	case_root="$test_root/$fixture"
	mkdir -p "$case_root"/{config,override,delta,status}
	cp "$stock/files/etc/config/mwan3" "$case_root/config/mwan3"
	printf '%s\n' "$2" > "$case_root/board_name"
	sed "s|/lib/config/uci.sh|$case_root/uci.sh|g; s|/tmp/sysinfo/board_name|$case_root/board_name|g" \
		"$base/lib/functions.sh" > "$case_root/functions.sh"
	sed '/DATA=/s|/sbin/uci|uci|' "$root/package/system/uci/files/lib/config/uci.sh" > "$case_root/uci.sh"
	sed "s|/etc/init.d/mwan3|$case_root/mwan-service|g" "$base/lib/dtu-mwan3.sh" > "$case_root/dtu-mwan3.sh"
	sed "s|/lib/functions.sh|$case_root/functions.sh|g; s|/lib/dtu-mwan3.sh|$case_root/dtu-mwan3.sh|g" \
		"$base/etc/uci-defaults/99-dtu-mwan3" > "$case_root/defaults"
	sed "s|/lib/dtu-mwan3.sh|$case_root/dtu-mwan3.sh|g" \
		"$root/package/network/config/netifd/files/etc/init.d/network" > "$case_root/network-service"
	# No netifd/procd on the host; exercise the real init reload sequence
	# around a controllable ubus response, with real UCI and nft operations.
	printf '#!/bin/sh\nexit 0\n' > "$case_root/mwan-service"
	chmod +x "$case_root/mwan-service"
	cat > "$case_root/config/network" <<EOF
config device
	option name 'br-lan'
	option type 'bridge'
	list ports '${4:-eth0.1}'
config interface 'lan'
	option device 'br-lan'
	option proto 'static'
	option ipaddr '192.0.2.1/24'
config interface 'wwan_4g'
	option device '$3'
	option proto 'dhcp'
	option metric '10'
EOF
}

fixture_shell() {
	CASE_ROOT="$case_root" IPROUTE="$(command -v ip)" busybox ash -c '
		uci() { command uci -c "$CASE_ROOT/config" -C "$CASE_ROOT/override" -t "$CASE_ROOT/delta" "$@"; }
		. "$CASE_ROOT/functions.sh"
		eval "$1"
	' _ "$1"
}

enroll() { fixture_shell '. "$CASE_ROOT/defaults"'; }
reload_network() {
	fixture_shell '
		ubus() { [ "${UBUS_FAIL:-0}" = 0 ]; }
		include() { :; }
		. "$CASE_ROOT/network-service"
		reload_service
	'
}
add_wan() {
	case_uci batch <<'EOF'
set network.wan=interface
set network.wan.device=eth0.2
set network.wan.proto=dhcp
set network.wan.metric=37
commit network
EOF
}

setup_fixture routed tastek,it694 usb0
add_wan
enroll
expect_uplinks wwan_4g wan
expect_value network.wan.metric 37
expect_value network.lan.proto static
expect_value mwan3.default_rule_v4.use_policy dtu_4g_first
expect_absent mwan3.https
expect_absent mwan3.default_rule_v6
for iface in wan wwan_4g; do
	expect_value "mwan3.$iface.initial_state" offline
	expect_value "mwan3.$iface.track_ip" '223.5.5.5 223.6.6.6'
	expect_value "mwan3.$iface.reliability" 1
	expect_value "mwan3.$iface.family" ipv4
done

case_uci set mwan3.default_rule_v4.use_policy=dtu_wired_first
case_uci commit mwan3
cp "$case_root/config/network" "$case_root/routed-network"
case_uci batch <<'EOF'
set network.lan.proto=dhcp
add_list network.@device[0].ports=eth0.2
commit network
EOF
# A leftover WAN section pointing into the switch is not a second uplink.
if UBUS_FAIL=1 reload_network; then fail 'network reload did not propagate the ubus error'; fi
expect_uplinks wwan_4g wan
reload_network
expect_uplinks wwan_4g lan
expect_value network.lan.metric 20
expect_value network.wan.metric 37
expect_value network.wwan_4g.device usb0
expect_value 'network.@device[0].ports' 'eth0.1 eth0.2'
expect_value mwan3.default_rule_v4.use_policy dtu_wired_first
nft list table ip dtu_mwan3 >/dev/null
# Disabling or removing the old WAN must produce the same LAN selection.
case_uci set network.wan.auto=0
case_uci commit network
reload_network
expect_uplinks wwan_4g lan
case_uci delete network.wan
case_uci commit network
reload_network
expect_uplinks wwan_4g lan
# Repeat enrollment and reload without overwriting an admin preference.
expected="$(case_uci export mwan3)"
enroll
reload_network
[ "$(case_uci export mwan3)" = "$expected" ] || fail 'repeat apply rewrote mwan3 config'
cp "$case_root/routed-network" "$case_root/config/network"
reload_network
expect_uplinks wwan_4g wan
expect_value mwan3.default_rule_v4.use_policy dtu_wired_first
if nft list table ip dtu_mwan3 >/dev/null 2>&1; then fail 'routed mode retained switch NAT'; fi
echo 'PASS routed → switch → rollback uses exactly one wired tracker and preserves preference and saved metrics'

setup_fixture probe_upgrade tastek,it694 usb0
add_wan
enroll
case_uci batch <<'EOF'
delete mwan3.wwan_4g.track_ip
add_list mwan3.wwan_4g.track_ip=1.1.1.1
add_list mwan3.wwan_4g.track_ip=9.9.9.9
add_list mwan3.wwan_4g.track_ip=208.67.222.222
set mwan3.wwan_4g.reliability=2
set mwan3.wwan_4g.timeout=4
set mwan3.default_rule_v4.use_policy=dtu_wired_first
commit mwan3
EOF
reload_network
expect_uplinks wwan_4g wan
expect_value mwan3.wwan_4g.track_ip '223.5.5.5 223.6.6.6'
expect_value mwan3.wwan_4g.reliability 1
expect_value mwan3.wwan_4g.timeout 4
expected="$(case_uci export mwan3)"
reload_network
[ "$(case_uci export mwan3)" = "$expected" ] || fail 'repeat default probe migration rewrote mwan3 config'

# Exercise a reliability-only upgrade with no graph or default list changes.
case_uci batch <<'EOF'
delete mwan3.wan.track_ip
add_list mwan3.wan.track_ip=192.0.2.53
add_list mwan3.wan.track_ip=198.51.100.53
set mwan3.wan.track_method=nslookup
set mwan3.wan.reliability=2
set mwan3.manual=interface
set mwan3.manual.family=ipv4
add_list mwan3.manual.track_ip=203.0.113.53
add_list mwan3.manual.track_ip=203.0.113.54
set mwan3.manual.reliability=2
commit mwan3
EOF
reload_network
expect_value mwan3.wan.track_ip '192.0.2.53 198.51.100.53'
expect_value mwan3.wan.track_method nslookup
expect_value mwan3.wan.reliability 1
expect_value mwan3.manual.track_ip '203.0.113.53 203.0.113.54'
expect_value mwan3.manual.reliability 2
expect_value mwan3.default_rule_v4.use_policy dtu_wired_first
expected="$(case_uci export mwan3)"
reload_network
[ "$(case_uci export mwan3)" = "$expected" ] || fail 'repeat reliability upgrade rewrote mwan3 config'
echo 'PASS old defaults migrate once, managed trackers need only one reply, and custom probes and preference are preserved'

setup_fixture dynamic tastek,it694 usb0
add_wan
enroll
expect_uplinks wwan_4g wan
case_uci batch <<'EOF'
set mwan3.wan.timeout=4
set mwan3.wan.reliability=2
set mwan3.default_rule_v4.use_policy=dtu_wired_first
set mwan3.custom_v6=rule
set mwan3.custom_v6.family=ipv6
set mwan3.custom_v6.use_policy=default
commit mwan3
set network.fiber=interface
set network.fiber.device=eth0.42
set network.fiber.proto=static
set network.fiber.ipaddr=198.51.100.2/24
set network.fiber.gateway=198.51.100.1
set network.office=interface
set network.office.device=eth0.43
set network.office.proto=static
set network.office.ipaddr=203.0.113.1/24
set network.no_default=interface
set network.no_default.device=eth0.44
set network.no_default.proto=dhcp
set network.no_default.defaultroute=0
set network.wan6=interface
set network.wan6.device=@wan
set network.wan6.proto=dhcpv6
commit network
EOF
reload_network
expect_uplinks wwan_4g wan fiber
expect_value mwan3.wan.timeout 4
expect_value mwan3.wan.reliability 1
expect_value mwan3.custom_v6.family ipv6
expect_value mwan3.default_rule_v4.use_policy dtu_wired_first
case_uci batch <<'EOF'
set network.wan.auto=0
delete network.wwan_4g
commit network
EOF
reload_network
expect_uplinks fiber
expect_value mwan3.default_rule_v4.use_policy dtu_wired_first
case_uci batch <<'EOF'
delete network.fiber
set network.wan.auto=1
set network.wwan_4g=interface
set network.wwan_4g.device=usb0
set network.wwan_4g.proto=dhcp
commit network
EOF
reload_network
expect_uplinks wwan_4g wan
echo 'PASS new IPv4 uplinks are added, deleted/disabled uplinks are removed, and custom rules are preserved'

setup_fixture legacy tastek,it694 usb0
add_wan
cat > "$case_root/config/mwan3" <<'EOF'
config globals 'globals'
	option mmx_mask '0x3F00'
	option dtu_wired 'wan'
config interface 'wwan_4g'
	option enabled '1'
	option family 'ipv4'
	list track_ip '1.1.1.1'
	list track_ip '9.9.9.9'
	list track_ip '208.67.222.222'
	option reliability '2'
config interface 'wan'
	option enabled '1'
	option family 'ipv4'
	option reliability '3'
config interface 'lan'
	option enabled '0'
	option family 'ipv4'
config member 'dtu_4g_m1'
	option interface 'wwan_4g'
	option metric '1'
	option weight '1'
config member 'dtu_4g_m2'
	option interface 'wwan_4g'
	option metric '2'
	option weight '1'
config member 'dtu_wired_m1'
	option interface 'wan'
	option metric '1'
	option weight '1'
config member 'dtu_wired_m2'
	option interface 'wan'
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
	option use_policy 'dtu_wired_first'
	option family 'ipv4'
EOF
enroll
expect_uplinks wwan_4g wan
expect_value mwan3.default_rule_v4.use_policy dtu_wired_first
expect_value mwan3.wwan_4g.track_ip '223.5.5.5 223.6.6.6'
expect_value mwan3.wwan_4g.reliability 1
expect_absent mwan3.wan.track_ip
expect_value mwan3.wan.reliability 3
expect_absent mwan3.dtu_wired_m1
expect_absent mwan3.dtu_wired_m2
echo 'PASS the installed legacy layout migrates without a ghost LAN tracker or lost preference'

for pair in 'tastek,it692 eth1' 'ebyte,ecm30 usb0'; do
	read -r board modem <<< "$pair"
	setup_fixture "$board" "$board" "$modem" eth0
	enroll
	expect_uplinks wwan_4g
	expect_absent network.wan
	case_uci batch <<'EOF'
set network.lan.proto=dhcp
set network.lan.metric=10
commit network
EOF
	reload_network
	expect_uplinks wwan_4g lan
	expect_value network.lan.metric 11
	expect_value network.wwan_4g.metric 10
	expect_value 'network.@device[0].ports' eth0
done
echo 'PASS IT692 and ECM30 start modem-only and acquire wired failover on LAN DHCP'

# Exercise the real switch-mode NAT rule with a wrong-source router packet
# and a client packet that must retain its source while crossing the bridge.
read -r peer_pid < <(unshare -n sh -c 'echo $$; exec sleep 15')
read -r client_pid < <(unshare -n sh -c 'echo $$; exec sleep 15')
peer() { nsenter -t "$peer_pid" -n "$@"; }
client() { nsenter -t "$client_pid" -n "$@"; }
ip link add br-lan type bridge
ip link add peer-port type veth peer name uplink
ip link add client-port type veth peer name ethernet
ip link set uplink netns "$peer_pid"
ip link set ethernet netns "$client_pid"
for port in peer-port client-port; do
	ip link set "$port" master br-lan
	ip link set "$port" up
done
ip addr add 192.0.2.2/24 dev br-lan
ip link set br-lan up
peer ip addr add 192.0.2.1/24 dev uplink
peer ip link set uplink up
client ip addr add 192.0.2.3/24 dev ethernet
client ip link set ethernet up
ip link add modem-src type dummy
ip addr add 198.51.100.2/24 dev modem-src
ip link set modem-src up
peer nft -f - <<'EOF'
table ip dtu_test {
	chain input {
		type filter hook input priority filter; policy accept;
		icmp type echo-request ip saddr 192.0.2.2 counter comment "router"
		icmp type echo-request ip saddr 192.0.2.3 counter comment "client"
	}
}
EOF
ping -q -W 2 -c 1 -I 198.51.100.2 192.0.2.1 >/dev/null || fail 'wrong-source router packet did not use LAN masquerade'
client ping -q -W 2 -c 1 192.0.2.1 >/dev/null || fail 'bridge client lost connectivity'
for source in router client; do
	peer nft list chain ip dtu_test input | grep -q "packets 1 .*comment \"$source\"" ||
		fail "wired peer did not receive the intended $source source IP"
done
ip link del peer-port
ip link del client-port
ip link del br-lan
ip link del modem-src
kill "$peer_pid" "$client_pid"
peer_pid= client_pid=
echo 'PASS switch masquerades wrong-source router traffic without translating bridge clients'

setup_fixture custom tastek,it694 usb0
add_wan
case_uci set mwan3.default_rule_v4.use_policy=wan_only
case_uci commit mwan3
expected="$(case_uci export mwan3)"
enroll
reload_network
[ "$(case_uci export mwan3)" = "$expected" ] || fail 'custom configuration was replaced'
expect_absent mwan3.globals.dtu_managed
setup_fixture unrelated generic usb0
add_wan
enroll
expect_absent mwan3.globals.dtu_managed
echo 'PASS custom config and unrelated boards are not enrolled'

setup_fixture policy tastek,it694 usb0
add_wan
case_uci batch <<'EOF'
set network.wan_backup=interface
set network.wan_backup.device=eth0.42
set network.wan_backup.proto=dhcp
set network.wan_backup.metric=50
commit network
EOF
enroll
ip link add modem type dummy
ip link add wired type dummy
ip link add backup type dummy
ip link set modem up
ip link set wired up
ip link set backup up
ip addr add 198.51.100.2/24 dev modem
ip addr add 192.0.2.2/24 dev wired
ip addr add 203.0.113.2/24 dev backup
ip route add default via 198.51.100.1 dev modem metric 10
ip route add default via 192.0.2.1 dev wired metric 37
ip route add default via 203.0.113.1 dev backup metric 50
sed "s|\${IPKG_INSTROOT}/usr/share/libubox/jshn.sh|$jshn_sh|; s|\${IPKG_INSTROOT}/lib/mwan3/common.sh|$stock_lib/common.sh|" \
	"$stock_lib/mwan3.sh" > "$case_root/stock-mwan3.sh"
fixture_shell '
	# Replace only external netifd/UCI state interfaces; rule and route
	# generation are the pinned package, executed against the real kernel.
	ip() { command "$IPROUTE" "$@"; }
	network_get_device() {
		local dev
		case "$2" in wwan_4g) dev=modem ;; wan) dev=wired ;; wan_backup) dev=backup ;; *) return 1 ;; esac
		export "$1=$dev"
	}
	uci_toggle_state() { :; }
	. "$CASE_ROOT/stock-mwan3.sh"
	MWAN3_STATUS_DIR="$CASE_ROOT/status/run"
	MWAN3_STATUS_IPTABLES_LOG_DIR="$CASE_ROOT/status/log"
	NO_IPV6=1
	mwan3_init || exit 1
	mwan3_set_general_rules
	mwan3_create_iface_rules wwan_4g modem
	mwan3_create_iface_rules wan wired
	mwan3_create_iface_rules wan_backup backup
	mwan3_get_iface_id modem_table wwan_4g
	mwan3_get_iface_id wired_table wan
	mwan3_get_iface_id backup_table wan_backup
	ip route add table "$modem_table" default via 198.51.100.1 dev modem onlink
	ip route add table "$wired_table" default via 192.0.2.1 dev wired onlink
	ip route add table "$backup_table" default via 203.0.113.1 dev backup onlink

	assert_out() {
		local policy="$1" expect="$2" mark route
		# The first mark rule is the one taken by an unmarked packet.
		mark="$($IPT4 -S "mwan3_policy_$policy" | awk "/--set-xmark/ { print \$NF; exit }")"
		[ -n "$mark" ] || exit 1
		route="$(ip -4 route get 198.18.1.7 mark "${mark%/*}" 2>&1)"
		case "$expect:$route" in
			unreachable:*unreachable*|unreachable:*"No route to host"*|modem:*" dev modem "*|wired:*" dev wired "*|backup:*" dev backup "*) ;;
			*) printf "%s: expected %s, got %s (%s)\n" "$policy" "$expect" "$route" "$mark" >&2; exit 1 ;;
		esac
		# A managed chain must never match the initially selected main egress.
		if $IPT4 -S "mwan3_policy_$policy" | grep -q " -o "; then exit 1; fi
	}

	mwan3_set_iface_hotplug_state wwan_4g online
	mwan3_set_iface_hotplug_state wan online
	mwan3_set_iface_hotplug_state wan_backup online
	mwan3_set_policies_iptables
	assert_out dtu_4g_first modem
	assert_out dtu_wired_first wired
	mwan3_set_iface_hotplug_state wwan_4g offline
	mwan3_set_policies_iptables
	assert_out dtu_4g_first wired
	assert_out dtu_wired_first wired
	mwan3_set_iface_hotplug_state wan offline
	mwan3_set_policies_iptables
	assert_out dtu_4g_first backup
	assert_out dtu_wired_first backup
	mwan3_set_iface_hotplug_state wan_backup offline
	mwan3_set_policies_iptables
	assert_out dtu_4g_first unreachable
	assert_out dtu_wired_first unreachable
	mwan3_set_iface_hotplug_state wwan_4g online
	mwan3_set_policies_iptables
	assert_out dtu_4g_first modem
	assert_out dtu_wired_first modem
	mwan3_set_iface_hotplug_state wan online
	mwan3_set_policies_iptables
	assert_out dtu_wired_first wired
	mwan3_set_user_rules
	# HTTPS and all other unclassified IPv4 traffic use the same priority.
	[ "$($IPT4 -S mwan3_rules | awk "/^-A/ { print \$NF }")" = mwan3_policy_dtu_4g_first ] || exit 1

	# An opt-out policy retains upstream route-to-device handling.
	uci set mwan3.dtu_4g_first.dtu_require_online=0 || exit 1
	config_load mwan3 || exit 1
	mwan3_set_iface_hotplug_state wwan_4g offline
	mwan3_set_iface_hotplug_state wan offline
	mwan3_set_policies_iptables
	$IPT4 -S mwan3_policy_dtu_4g_first | grep -q " -o modem "
'
echo 'PASS stock mwan3 policy/routing after tracker state transitions, including both failed with live main routes'
