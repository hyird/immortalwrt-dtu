#!/bin/bash
# Boot fixtures use real UCI/jshn; the route check uses a private network namespace.
set -eu

for tool in busybox uci jshn ip unshare; do
	command -v "$tool" >/dev/null || { echo "$tool is required" >&2; exit 1; }
done
jshn_sh="${JSHN_SH:-/usr/share/libubox/jshn.sh}"
[ -r "$jshn_sh" ] || { echo 'Set JSHN_SH to the libubox jshn.sh path' >&2; exit 1; }
root="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
base="$root/package/base-files/files"
test_root="$(mktemp -d "${TMPDIR:-/tmp}/dtu-uplinks.XXXXXXXX")"
trap 'rm -rf "$test_root"' EXIT

fixture() {
	local target=ramips/mt76x8
	case_root="$test_root/$1"
	[ "$2" != ebyte,ecm30 ] || target=sunxi
	mkdir -p "$case_root"/{config,override,delta}
	printf '%s\n' "$2" > "$case_root/board_name"
	cat > "$case_root/config/firewall" <<'EOF'
config zone 'internet'
	option name 'wan'
	list network 'wan'
	list network 'wan6'
	option masq '1'
config zone 'trust'
	option name 'lan'
	list network 'lan'
config zone
	option name 'isolated'
	list network 'guest'
EOF

	# Redirect firmware-specific paths, without changing generation or UCI logic.
	sed "s|/lib/config/uci.sh|$case_root/uci.sh|g; s|/tmp/sysinfo/board_name|$case_root/board_name|g" \
		"$base/lib/functions.sh" > "$case_root/functions.sh"
	sed '/DATA=/s|/sbin/uci|uci|' "$root/package/system/uci/files/lib/config/uci.sh" > "$case_root/uci.sh"
	sed "s|/lib/functions.sh|$case_root/functions.sh|g; s|/usr/share/libubox/jshn.sh|$jshn_sh|g; s|/tmp/sysinfo/board_name|$case_root/board_name|g" \
		"$base/lib/functions/uci-defaults.sh" > "$case_root/uci-defaults.sh"
	sed "s|/lib/functions/uci-defaults.sh|$case_root/uci-defaults.sh|g; s|^\. /lib/functions/system.sh$||" \
		"$root/target/linux/$target/base-files/etc/board.d/02_network" > "$case_root/board"
	sed "s|/etc/board.json|$case_root/board.json|g; s|/etc/config/|$case_root/config/|g; s|/usr/share/libubox/jshn.sh|$jshn_sh|g; s|/lib/functions/ipv4.sh|$base/lib/functions/ipv4.sh|g" \
		"$base/bin/config_generate" > "$case_root/generate"
	sed "s|/lib/functions.sh|$case_root/functions.sh|g; s|/etc/config/|$case_root/config/|g" \
		"$base/etc/uci-defaults/98-dtu-uplinks" > "$case_root/defaults"
}

case_uci() {
	uci -c "$case_root/config" -C "$case_root/override" -t "$case_root/delta" "$@"
}

run_fixture() {
	CASE_ROOT="$case_root" busybox ash -c '
		uci() { command uci -c "$CASE_ROOT/config" -C "$CASE_ROOT/override" -t "$CASE_ROOT/delta" "$@"; }
		CFG="$CASE_ROOT/board.json"
		. "$CASE_ROOT/$1"
	' _ "$1"
}

fresh_boot() {
	# preinit executes board.d then config_generate; S10 applies UCI defaults.
	run_fixture board
	run_fixture generate
	run_fixture defaults
	case_uci commit
}

fail() {
	echo "FAIL ${case_root##*/}: $*" >&2
	exit 1
}

expect_value() {
	local actual
	actual="$(case_uci -q get "$1")" || fail "$1 missing"
	[ "$actual" = "$2" ] || fail "$1: got '$actual', expected '$2'"
}

expect_absent() {
	if case_uci -q get "$1" >/dev/null; then fail "$1 should not exist"; fi
}

expect_repeat() {
	run_fixture defaults
	[ -z "$(case_uci changes)" ] || fail 'second defaults run rewrote settings'
}

expect_route_failover() {
	local modem_metric wired_metric
	modem_metric="$(case_uci get network.wwan_4g.metric)"
	wired_metric="$(case_uci get "network.$1.metric")"
	unshare -Urn sh -eu -c '
		ip link add wired type dummy
		ip link add modem type dummy
		ip link set wired up
		ip link set modem up
		ip addr add 192.0.2.2/24 dev wired
		ip addr add 198.51.100.2/24 dev modem
		ip route add default via 192.0.2.1 dev wired metric "$2"
		ip route add default via 198.51.100.1 dev modem metric "$1"
		test "$(ip route get 203.0.113.100 | awk "NR == 1 { print \$5 }")" = modem
		ip link del modem
		test "$(ip route get 203.0.113.100 | awk "NR == 1 { print \$5 }")" = wired
	' _ "$modem_metric" "$wired_metric" || fail 'kernel did not prefer 4G and fall back to wired'
}

fixture it692-fresh tastek,it692
fresh_boot
expect_value network.lan.device br-lan
expect_value network.lan.proto static
expect_value network.wwan_4g.device eth1
expect_absent network.wan
expect_value firewall.trust.network lan
expect_value 'firewall.@zone[2].network' guest
if [ -e /proc/sys/net/ipv6 ]; then
	expect_value network.wwan_4g6.device eth1
	expect_value firewall.internet.network 'wan wan6 wwan_4g wwan_4g6 wwan_4g_6'
fi
expect_repeat
echo 'PASS IT692 generation keeps static LAN and zones generated IPv6 with the modem'

fixture it694-fresh tastek,it694
fresh_boot
expect_value network.wan.device eth0.2
expect_value network.wwan_4g.device usb0
for iface in wan wwan_4g; do
	expect_value "network.$iface.ipv6" 0
	expect_value "network.$iface.iface6rd" 0
	expect_absent "network.${iface}6"
done
expect_value firewall.internet.network 'wan wwan_4g'
expect_value firewall.trust.network lan
expect_route_failover wan
expect_repeat
echo 'PASS IT694 generates IPv4-only uplinks; kernel prefers 4G and falls back to dedicated WAN'

fixture ecm30-fresh ebyte,ecm30
fresh_boot
expect_value 'network.@device[0].ports' 'eth0 eth1'
expect_value network.wwan_4g.ipv6 0
expect_absent network.wwan_4g6
expect_absent network.wan
expect_value firewall.internet.network 'wan wan6 wwan_4g'
expect_value firewall.trust.network lan
expect_repeat
echo 'PASS ECM30 shares modem defaults without converting either LAN port to WAN'

fixture it692-preserved tastek,it692
cat > "$case_root/config/network" <<'EOF'
config interface 'lan'
	option device 'br-lan'
	option proto 'static'
	option ipaddr '192.0.2.24/24'
config interface 'wwan_4g'
	option device 'eth1'
	option proto 'dhcp'
config interface 'wwan_4g6'
	option device '@wwan_4g'
	option proto 'dhcpv6'
config interface 'wan6'
	option device 'vpn0'
	option proto 'dhcpv6'
EOF
for member in wwan_4g wwan_4g wwan_4g wwan_4g; do
	case_uci add_list "firewall.internet.network=$member"
done
for member in wwan_4g wwan_4g6 wwan_4g_6; do
	case_uci add_list "firewall.trust.network=$member"
done
case_uci del_list firewall.internet.network=wan6
case_uci add_list 'firewall.@zone[2].network=wan6'
case_uci commit firewall
run_fixture defaults
case_uci commit
expect_value network.lan.ipaddr '192.0.2.24/24'
expect_value firewall.internet.network 'wan wwan_4g wwan_4g6 wwan_4g_6'
expect_value firewall.trust.network lan
expect_value 'firewall.@zone[2].network' 'guest wan6'
expect_repeat
echo 'PASS legacy positional memberships and duplicate modem entries repaired without moving an unrelated IPv6 interface'

fixture it694-preserved tastek,it694
cat > "$case_root/config/network" <<'EOF'
config device
	option type 'bridge'
	option name 'br-lan'
	list ports 'eth0.1'
	list ports 'eth0.2'
config interface 'lan'
	option device 'br-lan'
	option proto 'static'
	option ipaddr '192.0.2.24/24'
	option gateway '192.0.2.1'
	option metric '0'
config interface 'wwan_4g'
	option device 'usb0'
	option proto 'dhcp'
	option metric '40'
	option ipv6 '0'
config interface 'wwan_4g_6'
	option device 'tun0'
	option proto 'static'
	option auto '0'
EOF
case_uci add_list 'firewall.@zone[2].network=wwan_4g_6'
case_uci commit firewall
run_fixture defaults
case_uci commit
expect_absent network.wan
expect_value 'network.@device[0].ports' 'eth0.1 eth0.2'
expect_value network.lan.ipaddr '192.0.2.24/24'
expect_value network.lan.gateway '192.0.2.1'
expect_value network.wwan_4g.ipv6 0
expect_value network.wwan_4g.iface6rd 0
expect_absent network.wwan_4g6
expect_value network.wwan_4g_6.auto 0
expect_value 'firewall.@zone[2].network' 'guest wwan_4g_6'
expect_route_failover lan
expect_repeat
echo 'PASS upgraded IT694 keeps custom bridged ports and uses the configured static LAN gateway as fallback'

fixture custom-ppp tastek,it694
cat > "$case_root/config/network" <<'EOF'
config interface 'wan'
	option device 'eth0.2'
	option proto 'pppoe'
	option ipv6 'auto'
	option metric '38'
config interface 'wwan_4g'
	option device 'usb0'
	option proto 'dhcp'
	option metric '30'
config interface 'wwan_4g6'
	option device '@wwan_4g'
	option proto 'dhcpv6'
	option auto '0'
EOF
case_uci set firewall.internet.name=remote
case_uci set 'firewall.internet.network=wan vpn wwan_4g'
case_uci add_list 'firewall.@zone[2].network=wwan_4g6'
case_uci add_list 'firewall.@zone[2].network=wan_6'
case_uci commit firewall
run_fixture defaults
case_uci commit
expect_value network.wwan_4g.metric 30
expect_value network.wan.metric 38
expect_value network.wan.ipv6 auto
expect_value firewall.internet.network 'wan vpn wwan_4g wan_6 wwan_4g_6'
expect_value 'firewall.@zone[2].network' 'guest wwan_4g6'
expect_repeat
echo 'PASS PPP and DHCP dynamic aliases follow a custom WAN zone; a disabled manual alias stays untouched'
