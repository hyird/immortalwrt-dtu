# Managed IPv4 failover for IT692, IT694 and ECM30.

dtu_mwan3_modem_device() {
	case "$(board_name)" in
		tastek,it692) printf '%s\n' eth1 ;;
		tastek,it694|ebyte,ecm30) printf '%s\n' usb0 ;;
		*) return 1 ;;
	esac
}

dtu_mwan3_ipv4() {
	local IFS=. octet
	case "$1" in *[!0-9.]*|.*|*.|*..*|0.0.0.0) return 1 ;; esac
	set -- $1
	[ "$#" = 4 ] || return 1
	for octet; do
		case "$octet" in 0?*) return 1 ;; esac
		[ "${#octet}" -le 3 ] && [ "$octet" -le 255 ] || return 1
	done
}

dtu_mwan3_main_table() {
	case "$1" in ''|0|main|254) return 0 ;; *) return 1 ;; esac
}

dtu_mwan3_collect_route() {
	local iface target netmask gateway type table disabled source
	config_get iface "$1" interface
	config_get target "$1" target
	config_get netmask "$1" netmask
	config_get gateway "$1" gateway
	config_get type "$1" type
	config_get table "$1" table
	config_get source "$1" source
	config_get_bool disabled "$1" disabled 0
	case "$iface" in ''|*[!A-Za-z0-9_]*) return 0 ;; esac
	case "$type" in ''|unicast) ;; *) return 0 ;; esac
	case "$target:$netmask" in
		0.0.0.0/0:*|0.0.0.0:0|0.0.0.0:0.0.0.0|:0|:0.0.0.0) ;;
		*) return 0 ;;
	esac
	[ "$disabled" = 0 ] && [ -z "$source" ] && dtu_mwan3_main_table "$table" &&
		{ [ -z "$gateway" ] || [ "$gateway" = 0.0.0.0 ] || dtu_mwan3_ipv4 "$gateway"; } ||
		return 0
	append routes "$iface=$1"
}

dtu_mwan3_bridge_ports() {
	local bridge="$1" port
	shift
	for port; do
		port="${port%%:*}"
		append ports "$port"
		case "$port" in "$modem"|"$modem".*) append modem_bridges "$bridge" ;; esac
	done
}

dtu_mwan3_collect_device() {
	local type name members parent
	config_get type "$1" type
	config_get name "$1" name
	case "$type" in
		bridge)
			config_get members "$1" ports
			[ -n "$members" ] || config_get members "$1" ifname
			append bridges "$name"
			dtu_mwan3_bridge_ports "$name" $members
			;;
		8021q|8021ad|macvlan|ipvlan)
			config_get parent "$1" ifname
			if [ "$parent" = "$modem" ]; then append modem_children "$name"; fi
			;;
	esac
}

dtu_mwan3_collect_legacy_bridge() {
	local type members
	config_get type "$1" type
	[ "$type" = bridge ] || return 0
	config_get members "$1" ports
	[ -n "$members" ] || config_get members "$1" ifname
	append bridges "br-$1"
	dtu_mwan3_bridge_ports "br-$1" $members
}

dtu_mwan3_collect_bridge_vlan() {
	local bridge members
	config_get bridge "$1" device
	[ -n "$bridge" ] && list_contains bridges "$bridge" || return 0
	config_get members "$1" ports
	dtu_mwan3_bridge_ports "$bridge" $members
}

dtu_mwan3_collect_candidate() {
	local iface="$1" device parent type proto auto defaultroute disabled table
	local ipv4 addrs addr= gateway ppp_opts atmdev vpi vci order=3
	config_get_bool auto "$iface" auto 1
	config_get_bool defaultroute "$iface" defaultroute 1
	config_get_bool disabled "$iface" disabled 0
	config_get_bool ipv4 "$iface" ipv4 1
	config_get table "$iface" ip4table
	[ "$auto:$defaultroute:$disabled:$ipv4" = 1:1:0:1 ] &&
		dtu_mwan3_main_table "$table" || return 0

	config_get proto "$iface" proto
	config_get type "$iface" type
	config_get device "$iface" device
	[ -n "$device" ] || config_get device "$iface" ifname
	case "$device" in @*) return 0 ;; esac
	case "$proto" in
		dhcp) ;;
		ppp|pppoe|pppoa)
			config_get ppp_opts "$iface" pppd_options
			case " $ppp_opts " in *" noip "*|*" -ip "*) return 0 ;; esac
			if [ "$proto" = pppoa ] && [ -z "$device" ]; then
				config_get atmdev "$iface" atmdev 0
				config_get vpi "$iface" vpi 0
				config_get vci "$iface" vci 35
				device="atm.$atmdev.$vpi.$vci"
			fi
			;;
		static)
			config_get addrs "$iface" ipaddr
			for addr in $addrs; do
				dtu_mwan3_ipv4 "${addr%%/*}" && break
			done
			dtu_mwan3_ipv4 "${addr%%/*}" || return 0
			config_get gateway "$iface" gateway
			if ! dtu_mwan3_ipv4 "$gateway"; then
				case " $routes " in *" $iface="*) ;; *) return 0 ;; esac
			fi
			;;
		*) return 0 ;;
	esac

	[ "$type" != bridge ] || device="br-$iface"
	case "$proto:$device" in
		ppp:/dev/*) case "${device#/dev/}" in ''|*[!A-Za-z0-9_.-]*) return 0 ;; esac ;;
		*) case "$device" in ''|lo|*[!A-Za-z0-9_.-]*) return 0 ;; esac ;;
	esac
	parent="${device%.*}"
	if list_contains ports "$device" || list_contains modem_bridges "$device" ||
		list_contains modem_bridges "$parent" || list_contains modem_children "$device"; then return 0; fi
	case "$device" in "$modem".*) return 0 ;; esac
	if [ "$device" = "$modem" ]; then
		order=1
		[ "$iface" != wwan_4g ] || order=0
	elif [ "$iface" = wwan_4g ]; then
		# This reserved logical binding cannot stand in for an absent modem.
		return 0
	elif [ "$proto" = dhcp ] || [ "$proto" = static ]; then
		if list_contains bridges "$device" || list_contains bridges "$parent"; then
			order=4
		elif [ "$iface" = wan ]; then
			order=2
		fi
	elif [ "$iface" = wan ]; then
		order=2
	fi
	append candidates "$order $iface $device" "$N"
}

dtu_mwan3_network_plan() (
	local modem="$1" bridges= ports= modem_bridges= modem_children= routes= candidates=
	local order iface device used= metric value route role
	set -f
	# Never use /var/state or ubus carrier/lease data to choose trackers.
	LOAD_STATE= CONFIG_APPEND= NO_CALLBACK=1 config_load network || return 1
	config_foreach dtu_mwan3_collect_device device
	config_foreach dtu_mwan3_collect_legacy_bridge interface
	config_foreach dtu_mwan3_collect_bridge_vlan bridge-vlan
	config_foreach dtu_mwan3_collect_route route
	config_foreach dtu_mwan3_collect_candidate interface
	candidates="$(printf '%s\n' "$candidates" | LC_ALL=C sort)" || return 1
	while read -r order iface device; do
		[ -n "$iface" ] || continue
		list_contains used "$device" && continue
		append used "$device"
		case "$order" in 0|1) role=modem ;; 4) role=bridge ;; *) role=wired ;; esac
		printf '%s %s %s\n' "$role" "$iface" "$device"
		config_get value "$iface" metric
		dtu_mwan3_metric "$value" || metric=
		printf 'metric %s %s %s %s\n' "$iface" "$iface" "$role" "$metric"
		for route in $routes; do
			[ "${route%%=*}" = "$iface" ] || continue
			config_get value "${route#*=}" metric
			[ -n "$value" ] || continue
			dtu_mwan3_metric "$value" || metric=
			printf 'metric %s %s %s %s\n' "$iface" "${route#*=}" "$role" "$metric"
		done
	done <<EOF
$candidates
EOF
)

dtu_mwan3_metric() {
	case "$1" in ''|*[!0-9]*) return 1 ;; esac
	# Normalize before arithmetic so e.g. 010 and 10 reserve the same metric.
	metric="${1#"${1%%[!0]*}"}"
	metric="${metric:-0}"
	[ "$metric" -le 4294967295 ] 2>/dev/null
}

dtu_mwan3_reserve_metric() {
	case " $reserved " in
		*" $1=$2 "*) return 0 ;;
		*" $1="*) return 1 ;;
		*) append reserved "$1=$2" ;;
	esac
}

dtu_mwan3_metrics() {
	local reserved= kept= row iface section role original metric step
	# First reserve every saved noncolliding metric, including explicit
	# defaults in route sections, before assigning any automatic metrics.
	while read -r row iface section role original; do
		[ "$row" = metric ] || continue
		if dtu_mwan3_metric "$original" && dtu_mwan3_reserve_metric "$metric" "$iface"; then
			append kept "$section"
		fi
	done <<EOF
$1
EOF
	while read -r row iface section role original; do
		[ "$row" = metric ] || continue
		list_contains kept "$section" && continue
		if ! dtu_mwan3_metric "$original"; then
			case "$role" in modem) metric=10 ;; *) metric=20 ;; esac
		fi
		step=1
		while ! dtu_mwan3_reserve_metric "$metric" "$iface"; do
			[ "$metric" != 4294967295 ] || step=-1
			metric=$((metric + step))
		done
		append dtu_mwan3_metric_changes "$section $metric" "$N"
	done <<EOF
$1
EOF
}

dtu_mwan3_probe_targets() {
	printf "\tlist track_ip '223.5.5.5'\n\tlist track_ip '223.6.6.6'\n"
}

dtu_mwan3_tracker() {
	cat <<EOF
config interface '$1'
	option dtu_managed '1'
	option enabled '1'
	option family 'ipv4'
	option initial_state 'offline'
	option track_method 'ping'
$(dtu_mwan3_probe_targets)
	option reliability '1'
	option count '1'
	option timeout '2'
	option interval '5'
	option failure_interval '3'
	option recovery_interval '3'
	option down '3'
	option up '2'
EOF
}

dtu_mwan3_option_is() {
	local value
	config_get value "$1" "$2"
	[ "$value" = "$3" ]
}

dtu_mwan3_section_is() {
	list_contains CONFIG_SECTIONS "$1" && dtu_mwan3_option_is "$1" TYPE "$2"
}

dtu_mwan3_policy_is() {
	local policy="$1" members="$2" length
	set -- $members
	config_get length "$policy" use_member_LENGTH 0
	dtu_mwan3_section_is "$policy" policy &&
		dtu_mwan3_option_is "$policy" use_member "$members" && [ "$length" = "$#" ] &&
		dtu_mwan3_option_is "$policy" last_resort unreachable &&
		dtu_mwan3_option_is "$policy" dtu_require_online 1
}

dtu_mwan3_member_is() {
	dtu_mwan3_section_is "$1" member &&
		dtu_mwan3_option_is "$1" interface "$2" &&
		dtu_mwan3_option_is "$1" metric "$3" &&
		dtu_mwan3_option_is "$1" weight 1
}

dtu_mwan3_tracker_is() {
	dtu_mwan3_section_is "$1" interface &&
		dtu_mwan3_option_is "$1" enabled "$2" &&
		dtu_mwan3_option_is "$1" family ipv4
}

dtu_mwan3_legacy() {
	local wired="$1" member=wan wan=0 lan=0
	case "$wired" in
		wan) wan=1 ;;
		lan) lan=1; member=lan ;;
		none) ;;
		*) return 1 ;;
	esac
	dtu_mwan3_section_is globals globals &&
		dtu_mwan3_tracker_is wan "$wan" && dtu_mwan3_tracker_is lan "$lan" &&
		dtu_mwan3_tracker_is wwan_4g 1 &&
		dtu_mwan3_member_is dtu_4g_m1 wwan_4g 1 && dtu_mwan3_member_is dtu_4g_m2 wwan_4g 2 &&
		dtu_mwan3_member_is dtu_wired_m1 "$member" 1 && dtu_mwan3_member_is dtu_wired_m2 "$member" 2 &&
		dtu_mwan3_policy_is dtu_4g_first 'dtu_4g_m1 dtu_wired_m2' &&
		dtu_mwan3_policy_is dtu_wired_first 'dtu_wired_m1 dtu_4g_m2' || return 1
	owned_trackers='wwan_4g wan lan'
	owned_members='dtu_4g_m1 dtu_4g_m2 dtu_wired_m1 dtu_wired_m2'
}

# Each wired egress uses one uniquely ranked member in both policies. Only
# the modem needs two members, one above and one below the entire wired set.
dtu_mwan3_graph() {
	local modem_iface="$1" iface member rank=2
	graph= first= fallback=
	if [ -n "$modem_iface" ]; then
		graph="dtu_4g_m1 $modem_iface 1"
		first=dtu_4g_m1
	fi
	for iface in $2; do
		member="dtu_m_$iface"
		append graph "$member $iface $rank" "$N"
		append first "$member"
		append fallback "$member"
		rank=$((rank + 1))
	done
	if [ -n "$modem_iface" ]; then
		append graph "dtu_4g_m2 $modem_iface $rank" "$N"
		append fallback dtu_4g_m2
	fi
}

dtu_mwan3_current_graph() {
	local members member iface modem_iface= wired= metric
	dtu_mwan3_section_is globals globals &&
		dtu_mwan3_option_is dtu_4g_first dtu_managed 1 &&
		dtu_mwan3_option_is dtu_wired_first dtu_managed 1 || return 1
	config_get members dtu_4g_first use_member
	for member in $members; do
		case "$member" in
			dtu_4g_m1)
				config_get modem_iface "$member" interface
				case "$modem_iface" in ''|*[!A-Za-z0-9_]*) return 1 ;; esac
				;;
			dtu_m_*)
				iface="${member#dtu_m_}"
				case "$iface" in ''|*[!A-Za-z0-9_]*) return 1 ;; esac
				list_contains wired "$iface" && return 1
				append wired "$iface"
				;;
			*) return 1 ;;
		esac
	done
	list_contains wired "$modem_iface" && return 1
	dtu_mwan3_graph "$modem_iface" "$wired"
	dtu_mwan3_policy_is dtu_4g_first "$first" &&
		dtu_mwan3_policy_is dtu_wired_first "$fallback" || return 1
	while read -r member iface metric; do
		[ -n "$member" ] || continue
		dtu_mwan3_member_is "$member" "$iface" "$metric" &&
			dtu_mwan3_option_is "$member" dtu_managed 1 &&
			dtu_mwan3_tracker_is "$iface" 1 &&
			dtu_mwan3_option_is "$iface" dtu_managed 1 || return 1
		append owned_members "$member"
	done <<EOF
$graph
EOF
	owned_trackers="$wired"
	[ -z "$modem_iface" ] || append owned_trackers "$modem_iface"
}

dtu_mwan3_check_custom() {
	local section type value member wanted="$owned_trackers $owned_members"
	append wanted 'globals dtu_4g_first dtu_wired_first'
	for section in $CONFIG_SECTIONS; do
		list_contains wanted "$section" && continue
		dtu_mwan3_option_is "$section" dtu_managed 1 && return 1
		config_get type "$section" TYPE
		case "$type" in
			member)
				config_get value "$section" interface
				list_contains owned_trackers "$value" && return 1
				;;
			policy)
				config_get value "$section" use_member
				for member in $value; do
					list_contains owned_members "$member" && return 1
				done
				;;
		esac
	done
	return 0
}

dtu_mwan3_render_trackers() {
	local section
	for section in $desired_trackers; do
		if ! list_contains owned_trackers "$section"; then
			dtu_mwan3_tracker "$section"
			continue
		fi
		[ "$mode" = legacy ] || list_contains probe_upgrades "$section" || continue
		printf "config interface '%s'\n" "$section"
		if [ "$mode" = legacy ]; then
			printf "\toption dtu_managed '1'\n\toption enabled '1'\n"
		fi
		if list_contains probe_replacements "$section"; then
			dtu_mwan3_probe_targets
		fi
		if list_contains probe_upgrades "$section"; then
			printf "\toption reliability '1'\n"
		fi
	done
}

dtu_mwan3_render() {
	local member iface metric
	if [ "$mode" = stock ]; then
		cat <<'EOF'
config globals 'globals'
	option mmx_mask '0x3F00'
	option dtu_managed '1'

config rule 'default_rule_v4'
	option dest_ip '0.0.0.0/0'
	option use_policy 'dtu_4g_first'
	option family 'ipv4'
EOF
	elif [ "$mode" = legacy ]; then
		printf "config globals 'globals'\n\toption dtu_managed '1'\n"
	fi
	dtu_mwan3_render_trackers
	while read -r member iface metric; do
		[ -n "$member" ] || continue
		printf "config member '%s'\n\toption dtu_managed '1'\n\toption interface '%s'\n\toption metric '%s'\n\toption weight '1'\n" \
			"$member" "$iface" "$metric"
	done <<EOF
$graph
EOF
	printf "config policy 'dtu_4g_first'\n\toption dtu_managed '1'\n\toption last_resort 'unreachable'\n\toption dtu_require_online '1'\n"
	for member in $first; do printf "\tlist use_member '%s'\n" "$member"; done
	printf "config policy 'dtu_wired_first'\n\toption dtu_managed '1'\n\toption last_resort 'unreachable'\n\toption dtu_require_online '1'\n"
	for member in $fallback; do printf "\tlist use_member '%s'\n" "$member"; done
}

dtu_mwan3_plan_config() {
	local mode="$1" legacy="$2" plan="$3"
	local owned_trackers= owned_members= desired_trackers= desired_members=
	local probe_upgrades= probe_replacements= target_count targets reliability method
	local graph first fallback old_graph= old_first old_fallback modem_iface= wired= row iface device member unused
	if [ "$mode" != stock ]; then
		LOAD_STATE= CONFIG_APPEND= NO_CALLBACK=1 config_load mwan3 || return 1
		if [ "$mode" = legacy ]; then
			dtu_mwan3_legacy "$legacy" && dtu_mwan3_check_custom || return 0
		else
			dtu_mwan3_current_graph && dtu_mwan3_check_custom || return 1
			old_graph="$graph"
		fi
	fi

	while read -r row iface device unused; do
		case "$row" in
			modem) modem_iface="$iface" ;;
			wired|bridge) append wired "$iface" ;;
		esac
		[ "$row" != bridge ] || append dtu_mwan3_bridges "$device"
	done <<EOF
$plan
EOF
	dtu_mwan3_graph "$modem_iface" "$wired"
	desired_trackers="$wired"
	[ -z "$modem_iface" ] || append desired_trackers "$modem_iface"
	for iface in $desired_trackers; do
		list_contains owned_trackers "$iface" || continue
		config_get target_count "$iface" track_ip_LENGTH 0
		[ "$target_count" -gt 0 ] || continue
		config_get reliability "$iface" reliability
		[ "$reliability" != 1 ] || continue
		append probe_upgrades "$iface"
		# Replace the old default as a unit without changing custom targets or methods.
		[ "$reliability" = 2 ] || continue
		config_get targets "$iface" track_ip
		[ "$targets" = '1.1.1.1 9.9.9.9 208.67.222.222' ] || continue
		config_get method "$iface" track_method ping
		[ "$method" = ping ] || continue
		append probe_replacements "$iface"
		append dtu_mwan3_delete "$iface.track_ip"
	done
	if [ "$mode" = managed ] && [ "$graph" = "$old_graph" ]; then
		if [ -n "$probe_upgrades" ]; then
			dtu_mwan3_import="$(dtu_mwan3_render_trackers)" || return 1
		fi
		dtu_mwan3_mode="$mode"
		dtu_mwan3_metrics "$plan"
		return $?
	fi
	while read -r member unused; do
		[ -z "$member" ] || append desired_members "$member"
	done <<EOF
$graph
EOF
	# Names of generated sections share UCI's single package namespace.
	for iface in $desired_trackers; do
		case "$iface" in globals|default_rule_v4|dtu_4g_first|dtu_wired_first) return 1 ;; esac
		list_contains desired_members "$iface" && return 1
	done
	if [ "$mode" != stock ]; then
		for iface in $desired_trackers; do
			if list_contains CONFIG_SECTIONS "$iface" && ! list_contains owned_trackers "$iface"; then
				return 1
			fi
		done
		for member in $desired_members; do
			if list_contains CONFIG_SECTIONS "$member" && ! list_contains owned_members "$member"; then
				return 1
			fi
		done
		for iface in $owned_trackers; do
			list_contains desired_trackers "$iface" || append dtu_mwan3_delete "$iface"
		done
		for member in $owned_members; do
			list_contains desired_members "$member" || append dtu_mwan3_delete "$member"
		done
		config_get old_first dtu_4g_first use_member
		config_get old_fallback dtu_wired_first use_member
		[ -z "$old_first" ] || append dtu_mwan3_delete dtu_4g_first.use_member
		[ -z "$old_fallback" ] || append dtu_mwan3_delete dtu_wired_first.use_member
		[ "$mode" != legacy ] || append dtu_mwan3_delete globals.dtu_wired
	fi
	dtu_mwan3_import="$(dtu_mwan3_render)" || return 1
	dtu_mwan3_mode="$mode"
	dtu_mwan3_metrics "$plan"
}

dtu_mwan3_write_metrics() (
	local pending section metric
	[ -n "$dtu_mwan3_metric_changes" ] || return 0
	pending="$(mktemp -d /tmp/dtu-mwan3.XXXXXX)" || return 1
	trap 'rm -rf "$pending"' EXIT
	while read -r section metric; do
		uci -q -t "$pending" set "network.$section.metric=$metric" || return 1
	done <<EOF
$dtu_mwan3_metric_changes
EOF
	uci -q -t "$pending" commit network
)

dtu_mwan3_write_config() (
	local pending key
	[ -n "$dtu_mwan3_import" ] || return 0
	if [ "$dtu_mwan3_mode" = stock ]; then
		printf '%s\n' "$dtu_mwan3_import" | uci -q import mwan3
		return $?
	fi
	pending="$(mktemp -d /tmp/dtu-mwan3.XXXXXX)" || return 1
	trap 'rm -rf "$pending"' EXIT
	for key in $dtu_mwan3_delete; do
		uci -q -t "$pending" delete "mwan3.$key" || return 1
	done
	printf '%s\n' "$dtu_mwan3_import" | uci -q -t "$pending" -m import mwan3 &&
		uci -q -t "$pending" commit mwan3
)

dtu_mwan3_network_prepare() {
	local modem mode=managed legacy= checksum plan pending
	dtu_mwan3_mode= dtu_mwan3_bridges= dtu_mwan3_import= dtu_mwan3_delete= dtu_mwan3_metric_changes=
	modem="$(dtu_mwan3_modem_device)" || return 0
	[ -x /etc/init.d/mwan3 ] || return 0
	if [ "$(uci -q get mwan3.globals.dtu_managed)" != 1 ]; then
		[ "${1:-}" = enroll ] || return 0
		legacy="$(uci -q get mwan3.globals.dtu_wired)"
		case "$legacy" in
			wan|lan|none) mode=legacy ;;
			*)
				# The pinned stock config, not an administrator's policy.
				checksum="$(uci -q export mwan3 | sha256sum)"
				[ "${checksum%% *}" = 6b31c9351c70bedc362cb2e9a61eaf4f7a72337d4ba91ac4fb5ec89d43fe77c1 ] || return 0
				mode=stock
				;;
		esac
	fi
	plan="$(dtu_mwan3_network_plan "$modem")" &&
		dtu_mwan3_plan_config "$mode" "$legacy" "$plan" || return 1
	if [ -n "$dtu_mwan3_import$dtu_mwan3_metric_changes" ]; then
		# A private delta must not accidentally commit someone else's staged
		# changes or leave those changes shadowing the generated configuration.
		pending="$(uci -q changes network)" && [ -z "$pending" ] &&
			pending="$(uci -q changes mwan3)" && [ -z "$pending" ] || return 1
	fi
	dtu_mwan3_write_metrics
}

dtu_mwan3_enroll() {
	dtu_mwan3_network_prepare enroll && dtu_mwan3_write_config
}

dtu_mwan3_lan_nat() {
	local bridges="$1" tables bridge current digest exists=0
	tables="$(nft list tables ip)" || return 1
	if printf '%s\n' "$tables" | grep -qx 'table ip dtu_mwan3'; then
		exists=1
		[ -n "$bridges" ] || { nft delete table ip dtu_mwan3; return $?; }
	elif [ -z "$bridges" ]; then
		return 0
	fi
	digest="$(printf '1:%s\n' "$bridges" | sha256sum)" || return 1
	digest="${digest%% *}"
	if [ "$exists" = 1 ] && [ "${2:-}" != restore ]; then
		current="$(nft list table ip dtu_mwan3)" || return 1
		case "$current" in *"comment \"DTU bridges: $digest\""*) return 0 ;; esac
	fi

	# OUTPUT policy routing can leave the wrong source on a packet steered
	# to a routed bridge. Never translate forwarded traffic or alter fw4.
	{
		[ "$exists" = 0 ] || printf 'delete table ip dtu_mwan3\n'
		printf 'table ip dtu_mwan3 {\n\tcomment "DTU bridges: %s"\n' "$digest"
		printf '\tchain postrouting {\n\t\ttype nat hook postrouting priority srcnat + 1; policy accept;\n'
		for bridge in $bridges; do
			printf '\t\tmeta iif 0 oifname "%s" ct direction original fib saddr . oif type != local masquerade\n' "$bridge"
		done
		printf '\t}\n}\n'
	} | nft -f -
}

dtu_mwan3_network_restore() {
	local modem plan row iface device unused bridges=
	modem="$(dtu_mwan3_modem_device)" || return 0
	[ "$(uci -q get mwan3.globals.dtu_managed)" = 1 ] || return 0
	plan="$(dtu_mwan3_network_plan "$modem")" || return 1
	while read -r row iface device unused; do
		[ "$row" = bridge ] || continue
		if [ "$(uci -q get "mwan3.$iface")" = interface ] &&
			[ "$(uci -q get "mwan3.$iface.dtu_managed")" = 1 ] &&
			[ "$(uci -q get "mwan3.$iface.enabled")" = 1 ]; then
			append bridges "$device"
		fi
	done <<EOF
$plan
EOF
	dtu_mwan3_lan_nat "$bridges" restore
}

dtu_mwan3_network_apply() {
	[ -n "$dtu_mwan3_mode" ] || return 0
	dtu_mwan3_lan_nat "$dtu_mwan3_bridges" && dtu_mwan3_write_config || return 1
	[ "${1:-}" != defer ] && { [ -n "$dtu_mwan3_import" ] || [ -n "$dtu_mwan3_metric_changes" ]; } ||
		return 0
	if /etc/init.d/mwan3 running; then
		# Do not let mwan3 procd_lock reuse netifd's inherited lock descriptor.
		/etc/init.d/mwan3 reload 1000>&-
	fi
}
