#!/bin/bash
# Use real UCI with isolated config and delta directories, never the host's network.
set -eu

command -v uci >/dev/null || { echo 'uci is required' >&2; exit 1; }
root="$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)"
test_root="$(mktemp -d "${TMPDIR:-/tmp}/network-migrate.XXXXXXXX")"
trap 'rm -rf "$test_root"' EXIT
# UCI still searches its default delta directory with -t; use a unique name.
test_package="network_migrate_${test_root##*.}"
mkdir "$test_root/override"

# Redirect only firmware-specific absolute paths on the host.
sed '1s|^\. /lib/functions.sh$|. "$test_root/functions.sh"|' \
	"$root/package/base-files/files/etc/uci-defaults/11_network-migrate-bridges" > "$test_root/hook"
sed 's|/lib/config/uci.sh|"$test_root/uci.sh"|g' \
	"$root/package/base-files/files/lib/functions.sh" > "$test_root/functions.sh"
sed '/DATA=/s|/sbin/uci .* -S -n export|uci -S -n export|' \
	"$root/package/system/uci/files/lib/config/uci.sh" > "$test_root/uci.sh"

fixture() {
	case_root="$test_root/$1"
	mkdir -p "$case_root/config" "$case_root/delta"
	cat > "$case_root/config/$test_package"
}

case_uci() {
	local arg args=()
	for arg in "$@"; do
		case "$arg" in
			network|network.*) arg="$test_package${arg#network}";;
		esac
		args+=("$arg")
	done
	command uci -c "$case_root/config" -C "$test_root/override" \
		-t "$case_root/delta" "${args[@]}"
}

run_migration() (
	# Match the firmware's non-strict subshell and isolate its UCI helpers.
	set +eu
	unset IPKG_INSTROOT
	uci() { case_uci "$@"; }
	. "$test_root/hook"
)

fail() {
	printf '%s: %s\n' "${case_root##*/}" "$*" >&2
	exit 1
}

expect_value() {
	local value
	value="$(case_uci get "network.$1")" || fail "missing network.$1"
	[[ "$value" = "$2" ]] || fail "network.$1: expected '$2', got '$value'"
}

expect_absent() {
	if case_uci -q get "network.$1" >/dev/null; then
		fail "unexpected network.$1"
	fi
}

expect_no_changes() {
	local changes
	changes="$(case_uci changes network)"
	[[ -z "$changes" ]] || fail "unexpected UCI changes: $changes"
}

fixture authoritative <<'EOF'
config device
	option name 'br-lan'
	option type 'bridge'
	option stp '1'
	option mtu '1492'
	list ports 'eth0.1'
	list ports 'obsolete-default'
	option ifname 'obsolete-legacy'

config interface 'lan'
	option type 'bridge'
	option device 'br-lan'
	option ifname 'eth0.1 eth0.2'
	option proto 'static'
	option ipaddr '192.0.2.1'
EOF
run_migration
expect_value '@device[0].name' br-lan
expect_value '@device[0].ports' 'eth0.1 eth0.2'
expect_value '@device[0].stp' 1
expect_value '@device[0].mtu' 1492
expect_absent '@device[0].ifname'
expect_absent '@device[1]'
expect_value lan.device br-lan
expect_value lan.ipaddr '192.0.2.1'
expect_absent lan.ifname
expect_absent lan.type
case_uci commit network
run_migration
expect_no_changes
echo 'PASS legacy interface ports replace stale bridge ports without duplicating the bridge'

fixture legacy <<'EOF'
config device 'standalone'
	option name 'br-standalone'
	option type 'bridge'
	option ifname 'eth2 eth3'

config device 'empty_device'
	option name 'br-empty'
	option type 'bridge'
	list ports 'obsolete'
	option ifname 'also-obsolete'

config device 'unspecified_device'
	option name 'br-unspecified'
	option type 'bridge'
	list ports 'eth4'

config interface 'empty'
	option type 'bridge'
	list ifname ''

config interface 'unspecified'
	option type 'bridge'

config interface 'lan'
	option type 'bridge'
	list ifname 'eth0.1'
	list ifname '  eth0.2 '

config interface 'wifi'
	option type 'bridge'
EOF
run_migration
expect_value standalone.ports 'eth2 eth3'
expect_absent standalone.ifname
expect_absent empty_device.ports
expect_absent empty_device.ifname
expect_value empty.device br-empty
expect_absent empty.ifname
expect_absent empty.type
expect_value unspecified_device.ports eth4
expect_value unspecified.device br-unspecified
expect_absent unspecified.type
expect_value '@device[3].name' br-lan
expect_value '@device[3].ports' 'eth0.1 eth0.2'
expect_value lan.device br-lan
expect_absent lan.ifname
expect_value '@device[4].name' br-wifi
expect_absent '@device[4].ports'
expect_value wifi.device br-wifi
expect_absent wifi.type
expect_absent '@device[5]'
case_uci commit network
run_migration
expect_no_changes
echo 'PASS clean legacy, empty legacy, and wireless-only bridges migrate idempotently'

fixture duplicates <<'EOF'
config device
	option name 'br-lan'
	option type 'bridge'
	list ports 'eth0.1'

config device
	option name 'br-lan'
	list ports 'eth0.1'
	option type 'bridge'

config device
	option name 'br-lan'
	option type 'bridge'
	list ports 'eth0.1'

config bridge-vlan
	option device 'br-lan'
	option vlan '3'
	list ports 'eth0.1:t'

config interface 'lan'
	option proto 'static'
	option device 'br-lan'
	option ipaddr '192.168.3.1'
EOF
run_migration
expect_value '@device[0].name' br-lan
expect_value '@device[0].ports' eth0.1
expect_absent '@device[1]'
expect_value '@bridge-vlan[0].device' br-lan
expect_value '@bridge-vlan[0].ports' 'eth0.1:t'
expect_value lan.device br-lan
expect_value lan.ipaddr '192.168.3.1'
case_uci commit network
run_migration
expect_no_changes
echo 'PASS three historical br-lan copies deduplicate without affecting LAN or bridge VLAN'

fixture duplicates_with_legacy <<'EOF'
config device
	option name 'br-lan'
	option type 'bridge'
	list ports 'eth0.1'
	option stp '1'

config device 'managed_bridge'
	option name 'br-lan'
	option type 'bridge'
	list ports 'eth0.1'
	option stp '1'

config interface 'lan'
	option type 'bridge'
	option ifname 'eth0.1 eth0.2'
EOF
run_migration
expect_value managed_bridge.name br-lan
expect_value managed_bridge.ports 'eth0.1 eth0.2'
expect_value managed_bridge.stp 1
expect_absent '@device[1]'
expect_value lan.device br-lan
expect_absent lan.type
expect_absent lan.ifname
case_uci commit network
run_migration
expect_no_changes
echo 'PASS identical anonymous copy is removed before migrating legacy ports into the named bridge'

fixture modern <<'EOF'
config device 'existing'
	option name 'br-lan'
	option type 'bridge'
	list ports 'eth0.1'
	option stp '1'

config device 'duplicate'
	option name 'br-lan'
	option type 'bridge'
	list ports 'eth0.2'

config device 'explicit_empty'
	option name 'br-wifi'
	option type 'bridge'
	list ports ''
	option ifname 'eth0.2'

config interface 'lan'
	option device 'br-lan'
	option proto 'static'

config interface 'wan'
	option device 'eth0.2'
	option proto 'dhcp'
EOF
run_migration
expect_no_changes
echo 'PASS modern config and differing historical definitions are not rewritten'

fixture conflicts <<'EOF'
config device 'not_a_bridge'
	option name 'br-lan'
	option type '8021q'
	option ifname 'eth0'
	option vid '2'

config interface 'lan'
	option type 'bridge'
	option ifname 'eth0.1 eth0.2'

config device 'first'
	option name 'br-guest'
	option type 'bridge'
	list ports 'eth1'

config device 'second'
	option name 'br-guest'
	option type 'bridge'
	list ports 'eth2'

config interface 'guest'
	option type 'bridge'
	option ifname 'eth3'

config interface 'custom'
	option type 'bridge'
	option ifname 'eth0.2'
	option device 'br-custom-name'
EOF
run_migration
expect_no_changes
echo 'PASS conflicting device definitions and explicit mismatched bindings are preserved'

fixture option_conflicts <<'EOF'
config device
	option name 'br-lan'
	option type 'bridge'
	list ports 'eth0.1'

config device
	option name 'br-lan'
	option type 'bridge'
	list ports 'eth0.1'
	option stp '1'

config device
	option name 'br-guest'
	option type 'bridge'
	list ports 'eth0.2'

config device
	option name 'br-guest'
	option type 'bridge'
	option ports 'eth0.2'

config device 'first'
	option name 'br-iot'
	option type 'bridge'
	list ports 'eth0.3'

config device 'second'
	option name 'br-iot'
	option type 'bridge'
	list ports 'eth0.3'
EOF
run_migration
expect_no_changes
echo 'PASS extra options, option/list type conflicts and distinct named sections are preserved'
