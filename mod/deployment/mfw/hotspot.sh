#!/bin/sh
# MOD independent Wi-Fi hotspot control (2026-11-11).
#
# Reuses the camera's own driver loading, hostapd and udhcpd from the stock
# 1.15 wlan.sh toolchain, but as a small owner-checked control instead of the
# script's broad killall-based lifecycle. The phone then joins the SSID and
# reaches the existing HTTP service on 8781.
#
# Design rules (task docs/OVERNIGHT_2026-11-11-wireless-telnet.md):
#  - default off; no boot-time scanning, polling or auto-restore
#  - states: off / starting:<stage> / on / stopping / failed:<stage>
#  - only processes and resources this feature created are stopped; PID
#    identity is checked via /proc/<pid>/exe before any signal
#  - if an unknown program already owns the radio (RVF or anything else),
#    report the conflict and leave it alone
#  - no config is written to the original firmware; runtime configs live in
#    a private /var/run directory; the password is never logged
#  - concurrent requests serialize on a flock: a second start is refused,
#    a stop waits for the in-flight start and then tears everything down
#
# Isolated tests drive this exact script inside a private mount/PID/NET
# namespace with bind-mounted stub binaries; there is no fixture mode here.
#
# Usage: hotspot.sh start|stop|status|state|ssid [name|reset]|password [on|off|status]|credentials|band [2g|5g|5g_ht40]|config [2g|5g|5g_ht40]|probe-5g
set -u
PATH=/bin:/usr/bin:/sbin:/usr/sbin
export PATH
umask 077
fail() { printf 'MOD hotspot: %s\n' "$*" >&2; exit 1; }

command=${1:-status}
[ "$#" -le 2 ] || fail 'unexpected arguments'
case $command in
    start|stop|status|state|ssid|password|credentials|band|config|probe-5g) ;;
    *) fail 'use start, stop, status, state, ssid, password, credentials, band, config or probe-5g' ;;
esac

ROOT=${NX300M_MOD_ROOT:-/mnt/mmc/nx300m-mod}
# The script may run from the verified RAM copy while its seed and SSID must
# survive a cold boot: keep persistent state on the SD data root when the
# service published one, and fall back to ROOT for isolated tests.
DATA_ROOT=${NX300M_MOD_SOURCE_ROOT:-$ROOT}
# The runtime directory is fixed in production; NX_HOTSPOT_RUN lets the
# config-only diagnostics and offline tests generate a private hostapd.conf
# without touching a live AP.
RUN=${NX_HOTSPOT_RUN:-/var/run/nx300m-hotspot}
RUNDIR=$RUN/runtime
STATE_FILE=$RUN/state
OWNER_FILE=$RUN/owner
ADDRESS_FILE=$RUN/address
SSID_FILE=$RUN/ssid
SECURITY_FILE=$RUN/security
LOCK_FILE=$RUN/lock
# wlan0 unless the harness stubs a different interface.
INTERFACE=${NX_HOTSPOT_INTERFACE:-wlan0}
AP_ADDRESS=${NX_HOTSPOT_ADDRESS:-192.168.0.1}
AP_NETMASK=255.255.255.0
NET_PREFIX=${NX_HOTSPOT_PREFIX:-192.168.0}
# Persisted band preference. 2g keeps the original behaviour byte for byte;
# 5g/5g_ht40 are experimental and fall back to 2g when hostapd or the driver
# rejects the mode. NX_HOTSPOT_BAND overrides one run without changing the
# stored value (used by probes and the offline tests).
BAND_FILE=$DATA_ROOT/.state/hotspot-band
BAND_ACTIVE_FILE=$RUN/band-active
# Per-device identity and AP security preference. The generated default is
# persisted separately from the optional user override, so "reset" can always
# return to this camera's own name instead of a shared constant. The open flag
# is 0 (WPA2, default) or 1 (open AP); it is independent of the HTTP Basic
# authentication switch in .state/remote-auth.enabled.
SSID_PREF_FILE=$DATA_ROOT/.state/hotspot-ssid
SSID_DEFAULT_FILE=$DATA_ROOT/.state/hotspot-ssid-default
PASSWORD_MODE_FILE=$DATA_ROOT/.state/hotspot-open

# The stock wlan.sh generation path. We do NOT call wlan.sh directly: its
# clean_* helpers kill every hostapd/udhcpd on the system by name. The module
# arguments mirror driver_load() with the camera's default regdom (00).
HOSTAPD=${NX_HOTSPOT_HOSTAPD:-/usr/sbin/hostapd}
UDHCPD=${NX_HOTSPOT_UDHCPD:-/usr/sbin/udhcpd}
DRIVER1=/lib/modules/cfg80211.ko
DRIVER2=/lib/modules/ath6kl_sdio.ko

password_from_config() {
    # A generated key keeps the first version simple and auditable: 16 hex
    # chars from 8 random bytes, seeded once and stored 0600 next to the
    # other MOD state on the SD card.
    state_dir=$DATA_ROOT/.state
    mkdir -p "$state_dir" 2>/dev/null || :
    seed_file=$state_dir/hotspot-seed
    if [ ! -s "$seed_file" ]; then
        # od+tr only; no randomness daemon dependency on the camera.
        umask 077
        od -An -N8 -tx1 /dev/urandom 2>/dev/null | tr -d ' \n' > "$seed_file" || :
        chmod 600 "$seed_file" 2>/dev/null || :
    fi
    if [ -s "$seed_file" ]; then
        cat "$seed_file"; return
    fi
    # Deterministic fallback when /dev/urandom is unavailable.
    printf '%s' "$DATA_ROOT$(date +%s)" | cksum | tr -d ' ' | cut -c1-16
}

current_ssid() {
    if [ -s "$SSID_FILE" ]; then
        ssid_value=$(read_pref_line "$SSID_FILE") && valid_ssid "$ssid_value" && \
            { printf '%s' "$ssid_value"; return; }
    fi
    ssid_value=$(read_pref_line "$SSID_PREF_FILE") && valid_ssid "$ssid_value" && \
        { printf '%s' "$ssid_value"; return; }
    ssid_value=$(read_pref_line "$SSID_DEFAULT_FILE") && valid_ssid "$ssid_value" && \
        { printf '%s' "$ssid_value"; return; }
    # Persist the generated name before it is reported, so a camera whose MAC
    # is not visible yet keeps one stable identity instead of a new random
    # suffix on every query.
    ensure_default_ssid
}

# --- SSID / security preference -------------------------------------------
# The stock name was derived from the directory basename, so every camera that
# installed into the same folder advertised the same SSID. The default is now a
# persisted per-device suffix taken from the WLAN MAC; custom names and reset
# go through the same exFAT-safe write path as the band preference.
valid_ssid() {
    case $1 in
        ''|' '*|*' ') return 1 ;;
    esac
    [ "${#1}" -le 32 ] || return 1
    case $1 in *\\*) return 1 ;; esac
    [ -z "$(printf '%s' "$1" | tr -d '\040-\176')" ] || return 1
    return 0
}
read_pref_line() {  # <path>
    [ -s "$1" ] || return 1
    pref_line=
    IFS= read -r pref_line < "$1" || return 1
    pref_line=$(printf '%s' "$pref_line" | tr -d '\r') || return 1
    [ -n "$pref_line" ] || return 1
    printf '%s' "$pref_line"
}
write_pref_line() {  # <path> <value>
    pref_path=$1
    pref_value=$2
    pref_dir=${pref_path%/*}
    mkdir -p "$pref_dir" 2>/dev/null || return 1
    pref_tmp=$pref_path.tmp.$$
    # Same exFAT rule as write_band(): drop the old dirent before rename so a
    # replacement cannot leave a duplicate directory entry.
    printf '%s\n' "$pref_value" > "$pref_tmp" 2>/dev/null || { rm -f "$pref_tmp"; return 1; }
    chmod 600 "$pref_tmp" 2>/dev/null || :
    rm -f "$pref_path" 2>/dev/null || :
    mv "$pref_tmp" "$pref_path" 2>/dev/null || { rm -f "$pref_tmp"; return 1; }
    return 0
}
ssid_suffix_from_mac() {  # <address-file>
    [ -r "$1" ] || return 1
    mac_value=$(cat "$1" 2>/dev/null) || return 1
    mac_value=$(printf '%s' "$mac_value" | tr -d ':-' | tr -d '\r\n') || return 1
    case $mac_value in
        ''|*[!0-9A-Fa-f]*) return 1 ;;
    esac
    [ "${#mac_value}" -eq 12 ] || return 1
    case $mac_value in 000000000000) return 1 ;; esac
    mac_suffix=$(printf '%s' "$mac_value" | cut -c9-12 | tr 'a-f' 'A-F') || return 1
    case $mac_suffix in
        [0-9A-F][0-9A-F][0-9A-F][0-9A-F]) printf '%s' "$mac_suffix" ;;
        *) return 1 ;;
    esac
}
mac_ssid_suffix() {
    # Prefer the radio's own address. The wlan0 sysfs node only exists after
    # the driver is loaded; eth0/other interfaces still give a stable name for
    # a status query that runs before the first hotspot start.
    for named_if in "$INTERFACE" wlan0 eth0; do
        suffix=$(ssid_suffix_from_mac "/sys/class/net/$named_if/address") && \
            { printf '%s' "$suffix"; return 0; }
    done
    for address_path in /sys/class/net/*/address; do
        [ -e "$address_path" ] || continue
        suffix=$(ssid_suffix_from_mac "$address_path") && \
            { printf '%s' "$suffix"; return 0; }
    done
    return 1
}
fallback_ssid_suffix() {
    # No usable MAC: a random suffix still keeps two cameras apart.
    suffix=$(od -An -N2 -tx2 /dev/urandom 2>/dev/null | tr -d ' \n' | tr 'a-f' 'A-F')
    case $suffix in
        [0-9A-F][0-9A-F][0-9A-F][0-9A-F]) printf '%s' "$suffix"; return 0 ;;
    esac
    crc=$(printf '%s:%s' "$DATA_ROOT" "$(date +%s)" | cksum 2>/dev/null | awk '{print $1}')
    case $crc in ''|*[!0-9]*) crc=0 ;; esac
    suffix=$(printf '%04x' "$((crc % 65536))" 2>/dev/null | tr 'a-f' 'A-F')
    case $suffix in
        [0-9A-F][0-9A-F][0-9A-F][0-9A-F]) printf '%s' "$suffix" ;;
        *) printf '0000' ;;
    esac
}
default_ssid_name() {
    default_suffix=$(mac_ssid_suffix) || default_suffix=$(fallback_ssid_suffix)
    printf 'NX300M-%s' "$default_suffix"
}
ensure_default_ssid() {
    ssid_default=$(read_pref_line "$SSID_DEFAULT_FILE") && valid_ssid "$ssid_default" || \
        ssid_default=
    # A default persisted before the radio existed can carry a fallback suffix,
    # and an SD card moved to another camera still holds the old name. The
    # camera's own MAC is authoritative once it is visible; only the generated
    # default is rewritten here, never the user's custom override.
    if ssid_suffix=$(mac_ssid_suffix); then
        ssid_preferred=$(printf 'NX300M-%s' "$ssid_suffix")
        if [ "$ssid_default" != "$ssid_preferred" ]; then
            write_pref_line "$SSID_DEFAULT_FILE" "$ssid_preferred" || :
            ssid_default=$ssid_preferred
        fi
    elif [ -z "$ssid_default" ]; then
        ssid_default=$(default_ssid_name)
        write_pref_line "$SSID_DEFAULT_FILE" "$ssid_default" || :
    fi
    printf '%s' "$ssid_default"
}
password_enabled() {
    open_value=$(read_pref_line "$PASSWORD_MODE_FILE") || open_value=0
    case $open_value in
        1|on|open|yes) return 1 ;;
    esac
    return 0
}
configured_security() {
    if password_enabled; then printf 'wpa2'; else printf 'open'; fi
}
running_config_security() {
    running_conf_file=$RUNDIR/hostapd.conf
    [ -f "$running_conf_file" ] && [ ! -L "$running_conf_file" ] || return 1
    running_conf_ssid=0 running_conf_auth=0 running_conf_wpa=
    while IFS= read -r running_conf_line || [ -n "$running_conf_line" ]; do
        case $running_conf_line in
            ssid=?*) running_conf_ssid=1 ;;
            auth_algs=1) running_conf_auth=1 ;;
            wpa=2)
                [ -z "$running_conf_wpa" ] || [ "$running_conf_wpa" = 2 ] || return 1
                running_conf_wpa=2 ;;
            wpa=*) return 1 ;;
        esac
    done < "$running_conf_file"
    [ "$running_conf_ssid" -eq 1 ] && [ "$running_conf_auth" -eq 1 ] || return 1
    if [ "$running_conf_wpa" = 2 ]; then printf 'wpa2'; else printf 'open'; fi
}
current_security() {
    security_value=$(read_pref_line "$SECURITY_FILE") || security_value=
    case $security_value in
        wpa2|open) printf '%s' "$security_value"; return ;;
    esac
    if [ "$(read_state)" = on ]; then
        security_value=$(running_config_security) && { printf '%s' "$security_value"; return; }
        printf 'unknown'
        return
    fi
    configured_security
}
write_password_mode() {  # <on|off>
    case $1 in
        on) write_pref_line "$PASSWORD_MODE_FILE" 0 ;;
        off) write_pref_line "$PASSWORD_MODE_FILE" 1 ;;
        *) return 1 ;;
    esac
}
ssid_command() {  # [name|reset]
    case ${1:-} in
        '')
            ssid_value=$(current_ssid)
            if [ -s "$SSID_FILE" ]; then ssid_source=runtime
            elif [ -s "$SSID_PREF_FILE" ]; then ssid_source=custom
            elif [ -s "$SSID_DEFAULT_FILE" ]; then ssid_source=default
            else ssid_source=generated
            fi
            printf 'HOTSPOT_SSID ssid=%s source=%s\n' "$ssid_value" "$ssid_source"
            return 0 ;;
        reset)
            # Drop both the override and the cached generated name: reset means
            # "this camera's own default again", regenerated from the MAC.
            rm -f "$SSID_PREF_FILE" "$SSID_DEFAULT_FILE" 2>/dev/null || :
            ssid_value=$(ensure_default_ssid)
            printf 'HOTSPOT_SSID ssid=%s source=default reset=1\n' "$ssid_value" ;;
        *)
            valid_ssid "$1" || fail 'SSID must be 1-32 printable ASCII characters without surrounding spaces or backslashes'
            write_pref_line "$SSID_PREF_FILE" "$1" || fail 'cannot save hotspot SSID'
            printf 'HOTSPOT_SSID ssid=%s source=custom\n' "$1" ;;
    esac
    if [ "$(read_state)" = on ]; then
        printf 'HOTSPOT_SSID_DETAIL restart=1\n'
    fi
    return 0
}
password_command() {  # [on|off|status]
    case ${1:-status} in
        on)  write_password_mode on  || fail 'cannot save hotspot password mode' ;;
        off) write_password_mode off || fail 'cannot save hotspot password mode' ;;
        status) ;;
        *) fail 'use password on, password off or password status' ;;
    esac
    if password_enabled; then
        printf 'HOTSPOT_PASSWORD mode=on open=0\n'
    else
        printf 'HOTSPOT_PASSWORD mode=off open=1\n'
    fi
    if [ "$(read_state)" = on ]; then
        printf 'HOTSPOT_PASSWORD_DETAIL restart=1\n'
    fi
    return 0
}
config_command() {  # [2g|5g|5g_ht40]
    # Diagnostic/test path: generate the exact hostapd.conf for a band without
    # starting or stopping the radio. If an AP is already up (or a start/stop
    # is in flight), write a preview file instead of replacing the config the
    # live hostapd may reload.
    config_path=$RUNDIR/hostapd.conf
    case $(read_state) in
        off|failed:*) ;;
        *) config_path=$RUNDIR/hostapd.conf.preview ;;
    esac
    config_band=${1:-$(configured_band)}
    valid_band "$config_band" || fail 'use config 2g, config 5g or config 5g_ht40'
    config_ssid=
    if [ -s "$SSID_PREF_FILE" ]; then
        config_ssid=$(read_pref_line "$SSID_PREF_FILE") || config_ssid=
        valid_ssid "$config_ssid" || config_ssid=
    fi
    if [ -n "$config_ssid" ]; then
        config_name=$config_ssid
    else
        config_name=$(ensure_default_ssid)
    fi
    config_security=$(configured_security)
    config_password=
    if [ "$config_security" = wpa2 ]; then
        config_password=$(password_from_config)
    fi
    mkdir -p "$RUNDIR" 2>/dev/null || fail 'cannot create runtime dir'
    write_hostapd_conf "$config_band" "$config_name" "$config_password" "$config_security" \
        "$config_path" || fail 'cannot write hostapd.conf'
    printf 'HOTSPOT_CONFIG band=%s security=%s ssid=%s path=%s\n' \
        "$config_band" "$config_security" "$config_name" "$config_path"
    return 0
}

# --- band selection --------------------------------------------------------
valid_band() {
    case $1 in 2g|5g|5g_ht40) return 0 ;; esac
    return 1
}
configured_band() {
    band=${NX_HOTSPOT_BAND:-}
    if [ -z "$band" ] && [ -s "$BAND_FILE" ]; then
        IFS= read -r band < "$BAND_FILE" || band=
    fi
    valid_band "$band" || band=2g
    printf '%s' "$band"
}
write_band() {  # <mode>
    valid_band "$1" || return 1
    mkdir -p "$DATA_ROOT/.state" 2>/dev/null || return 1
    band_tmp=$BAND_FILE.tmp.$$
    # The camera's exFAT driver corrupts the directory when rename() replaces
    # an existing file, so drop the old dirent first (same rule as .state
    # preference writes in panel-actions.sh).
    printf '%s\n' "$1" > "$band_tmp" 2>/dev/null || { rm -f "$band_tmp"; return 1; }
    chmod 600 "$band_tmp" 2>/dev/null || :
    rm -f "$BAND_FILE" 2>/dev/null || :
    mv "$band_tmp" "$BAND_FILE" 2>/dev/null || { rm -f "$band_tmp"; return 1; }
    return 0
}
read_active_band() {
    if [ -s "$BAND_ACTIVE_FILE" ]; then
        IFS= read -r value < "$BAND_ACTIVE_FILE" || value=
        printf '%s' "$value"
    fi
}
report_band_detail() {
    band_active=$(read_active_band)
    case $band_active in
        2g-fallback)
            printf 'HOTSPOT_DETAIL band=2g requested=%s fallback=1\n' "$(configured_band)" ;;
        '') ;;
        *)
            printf 'HOTSPOT_DETAIL band=%s\n' "$band_active" ;;
    esac
}

# --- state helpers ---------------------------------------------------------
write_state() {  # state [stage]
    mkdir -p "$RUN" 2>/dev/null || :
    printf '%s\n' "${1}${2:+:$2}" > "$STATE_FILE.tmp" && mv -f "$STATE_FILE.tmp" "$STATE_FILE" 2>/dev/null || :
}
read_state() {
    [ -r "$STATE_FILE" ] || { printf 'off\n'; return; }
    IFS= read -r value < "$STATE_FILE" || value=off
    printf '%s\n' "$value"
}
write_owner() {  # kind pid  -- upsert one line per kind, keep the other
    [ -n "${2:-}" ] || return 1
    case $1 in hostapd|udhcpd) ;; *) return 1 ;; esac
    { [ ! -r "$OWNER_FILE" ] || grep -v "^$1 " "$OWNER_FILE" 2>/dev/null; \
      printf '%s %s\n' "$1" "$2"; } > "$OWNER_FILE.tmp" && \
      mv -f "$OWNER_FILE.tmp" "$OWNER_FILE"
}
# owner_pid <kind>: print the recorded pid only while it is still ours, i.e.
# /proc/<pid>/exe still resolves to that kind's binary. A recycled PID whose
# exe now points somewhere else is NOT ours to signal.
pid_matches_exe() {  # <pid> <expected-exe>
    [ -n "${1:-}" ] && [ -d "/proc/$1" ] || return 1
    actual_exe=$(readlink "/proc/$1/exe" 2>/dev/null) || return 1
    [ "$actual_exe" != "$2" ] || return 0
    canon_exe=$(readlink -f "$2" 2>/dev/null) || canon_exe=
    [ -n "$canon_exe" ] && [ "$actual_exe" = "$canon_exe" ] || return 1
    cmd=$(tr '\0' ' ' < "/proc/$1/cmdline" 2>/dev/null) || return 1
    argv0=${cmd%% *}
    [ "${argv0##*/}" = "${2##*/}" ]
}
owner_pid() {  # kind expected-exe
    [ -r "$OWNER_FILE" ] || return 1
    pid=$(awk -v k="$1" '$1==k {print $2}' "$OWNER_FILE" 2>/dev/null)
    case $pid in ''|*[!0-9]*) return 1 ;; esac
    pid_matches_exe "$pid" "$2" || return 1
    printf '%s' "$pid"
}
interface_exists() {
    [ -d "/sys/class/net/$INTERFACE" ]
}
interface_address() {
    ip -4 addr show dev "$INTERFACE" 2>/dev/null | awk '/inet / {sub(/\/.*/,"",$2); print $2; exit}'
}
has_our_ip() {
    [ "$(interface_address)" = "$AP_ADDRESS" ]
}
address_added_by_us() {
    [ -f "$RUNDIR/address-added" ]
}

# --- started-daemon tracking -----------------------------------------------
# A daemon started by this run must be reclaimable even when it never writes
# (or delays writing) its PID file, and a PID recycled into another program
# must never be signalled. Identification is by executable identity (resolving
# busybox symlinks such as /usr/sbin/udhcpd -> /bin/busybox via argv0) PLUS
# the exact private configuration path of this runtime dir.
pid_is_exe() {  # <pid> <exe>
    pid_matches_exe "$1" "$2"
}
config_cmdline_pid() {  # <exe> <config-path>
    for pid_dir in /proc/[0-9]*; do
        scan_pid=${pid_dir#/proc/}
        pid_matches_exe "$scan_pid" "$1" || continue
        cmd=$(tr '\0' ' ' < "$pid_dir/cmdline" 2>/dev/null)
        case " $cmd " in *" $2 "*) printf '%s' "$scan_pid"; return 0 ;; esac
    done
    return 1
}
wait_tracked_pid() {  # <exe> <pidfile> <config-path> <attempts>
    waited=0
    while [ "$waited" -lt "$4" ]; do
        pid=$(cat "$2" 2>/dev/null) || pid=
        case $pid in ''|*[!0-9]*) pid= ;; esac
        if pid_is_exe "$pid" "$1"; then printf '%s' "$pid"; return 0; fi
        pid=$(config_cmdline_pid "$1" "$3" 2>/dev/null) || pid=
        if [ -n "$pid" ]; then printf '%s' "$pid"; return 0; fi
        sleep 0.1
        waited=$((waited+1))
    done
    return 1
}

# --- conflict detection ---------------------------------------------------
# The radio may already be in use by the stock RVF or another service. We
# detect: an interface with a foreign address, or a running wpa_supplicant /
# hostapd / udhcpd that we do not own. In those cases the start is refused
# and the situation is reported; nothing is killed.
foreign_radio_user() {
    if interface_exists; then
        address=$(interface_address)
        if [ -n "$address" ] && [ "$address" != "$AP_ADDRESS" ]; then
            printf 'interface %s already has address %s' "$INTERFACE" "$address"
            return 0
        fi
    fi
    ap_pid=$(owner_pid hostapd "$HOSTAPD" 2>/dev/null) || ap_pid=
    dh_pid=$(owner_pid udhcpd "$UDHCPD" 2>/dev/null) || dh_pid=
    # A daemon carrying OUR private config path is ours even when its owner
    # record was lost or tampered (same identity rule as the start path).
    [ -n "$ap_pid" ] || ap_pid=$(config_cmdline_pid "$HOSTAPD" "$RUNDIR/hostapd.conf" 2>/dev/null) || ap_pid=
    [ -n "$dh_pid" ] || dh_pid=$(config_cmdline_pid "$UDHCPD" "$RUNDIR/dhcpd.conf" 2>/dev/null) || dh_pid=
    for name in hostapd udhcpd wpa_supplicant p2p_supplicant; do
        for pid_dir in /proc/[0-9]*; do
            scan_pid=${pid_dir#/proc/}
            exe=$(readlink "$pid_dir/exe" 2>/dev/null) || continue
            base=${exe##*/}
            if [ "$base" != "$name" ] && [ "$base" = busybox ]; then
                cmd=$(tr '\0' ' ' < "$pid_dir/cmdline" 2>/dev/null) || continue
                argv0=${cmd%% *}
                base=${argv0##*/}
            fi
            [ "$base" = "$name" ] || continue
            # Our own recorded owners are fine; anything else owns the radio.
            case $name:$scan_pid in
                hostapd:"$ap_pid"|udhcpd:"$dh_pid") continue ;;
            esac
            printf '%s (pid %s)' "$base" "$scan_pid"
            return 0
        done
    done
    return 1
}

# --- stop ------------------------------------------------------------------
stop_service() {
    # Stop in reverse start order. Only recorded owners are signalled, each
    # verified by /proc exe identity immediately before the signal. The
    # address is withdrawn only if we set it; the driver stays loaded either
    # way (unloading ath6kl_sdio would take the radio from other subsystems).
    write_state stopping
    stopped=
    for victim in udhcpd hostapd; do
        case $victim in
            udhcpd) exe=$UDHCPD ;;
            hostapd) exe=$HOSTAPD ;;
        esac
        pid=$(owner_pid "$victim" "$exe") || pid=
        [ -n "$pid" ] || continue
        if kill -TERM "$pid" 2>/dev/null; then
            stopped="$stopped $victim"
            waited=0
            while [ -d "/proc/$pid" ] && [ "$waited" -lt 20 ]; do
                sleep 0.1
                waited=$((waited+1))
            done
            # The KILL decision needs the same identity the TERM got: the
            # process can exit and its slot be taken (or its image replaced)
            # during the wait, so /proc/<pid> alone never justifies KILL.
            if [ -d "/proc/$pid" ] && pid_is_exe "$pid" "$exe"; then
                kill -KILL "$pid" 2>/dev/null || :
            fi
        fi
    done
    # Fallback sweep: a daemon whose owner record was lost or tampered is
    # still reclaimable by the same identity the start path uses (exe plus
    # our private config path). Foreign instances carry other configs and
    # never match, so they stay untouched. Runs under the runtime flock, so
    # no concurrent start can be spawning daemons with this config right now.
    for daemon in hostapd udhcpd; do
        case $daemon in
            hostapd) exe=$HOSTAPD; conf=$RUNDIR/hostapd.conf ;;
            udhcpd)  exe=$UDHCPD;  conf=$RUNDIR/dhcpd.conf ;;
        esac
        [ -f "$conf" ] || continue
        pid=$(config_cmdline_pid "$exe" "$conf" 2>/dev/null) || pid=
        [ -n "$pid" ] || continue
        if kill -TERM "$pid" 2>/dev/null; then
            stopped="$stopped $daemon"
            waited=0
            while [ -d "/proc/$pid" ] && [ "$waited" -lt 20 ]; do
                sleep 0.1
                waited=$((waited+1))
            done
            # Same identity rule as above: exe plus our private config path,
            # re-verified immediately before the KILL.
            if [ -d "/proc/$pid" ] && \
               [ "$(config_cmdline_pid "$exe" "$conf" 2>/dev/null)" = "$pid" ]; then
                kill -KILL "$pid" 2>/dev/null || :
            fi
        fi
    done
    # DHCP lease file and PID files belong to this feature only.
    rm -f "$RUNDIR/udhcpd.pid" "$RUNDIR/dhcpd.leases" \
          "$RUNDIR/hostapd.pid" "$RUNDIR/hostapd.conf" \
          "$RUNDIR/hostapd.conf.preview" "$RUNDIR/dhcpd.conf" 2>/dev/null || :
    if address_added_by_us && has_our_ip; then
        ip addr del "$AP_ADDRESS/$AP_NETMASK" dev "$INTERFACE" 2>/dev/null && \
            stopped="$stopped address" || :
    fi
    rm -f "$RUNDIR/address-added" "$OWNER_FILE" "$SSID_FILE" "$ADDRESS_FILE" \
          "$SECURITY_FILE" "$BAND_ACTIVE_FILE" 2>/dev/null || :
    write_state off
    printf '%s\n' "${stopped# }"
}

# --- status ----------------------------------------------------------------
report_status() {
    state=$(read_state)
    ssid=$(current_ssid)
    security=$(current_security)
    address=$(interface_address)
    # A state file saying "on" is only believed while both recorded workers
    # are still alive and the interface carries our address. Anything else is
    # reported (and persisted) as a concrete failure so the menu shows it and
    # a start can retry; the query itself stays on-demand and bounded.
    if [ "$state" = on ]; then
        ap_alive=$(owner_pid hostapd "$HOSTAPD" 2>/dev/null) || ap_alive=
        dh_alive=$(owner_pid udhcpd "$UDHCPD" 2>/dev/null) || dh_alive=
        missing=
        [ -n "$ap_alive" ] || missing=hostapd
        [ -n "$dh_alive" ] || missing="${missing:+$missing }udhcpd"
        if [ -n "$missing" ]; then
            state="failed:worker-dead:$missing"
            write_state "failed" "worker-dead:$missing"
        elif ! has_our_ip; then
            state="failed:address-lost"
            write_state "failed" "address-lost"
        elif ! interface_exists; then
            state="failed:no-interface"
            write_state "failed" "no-interface"
        fi
    fi
    printf 'HOTSPOT state=%s interface=%s address=%s ssid=%s\n' \
        "$state" "$INTERFACE" "${address:-none}" "$ssid"
    case $state in
        on|starting:*)
            printf 'HOTSPOT_DETAIL ssid=%s\n' "$ssid"
            printf 'HOTSPOT_DETAIL security=%s\n' "$security"
            printf 'HOTSPOT_DETAIL listen=%s:8781\n' "$AP_ADDRESS"
            report_band_detail
            ;;
    esac
    if [ "$command" = credentials ] && [ "$state" = on ]; then
        # Printed for the UI only; never written to a log file by this script.
        # An open AP prints an empty password plus security=open so the UI can
        # clear a previously displayed secret instead of showing a stale one.
        credential_password=
        [ "$security" != wpa2 ] || credential_password=$(password_from_config)
        printf 'HOTSPOT_CREDENTIALS ssid=%s password=%s security=%s\n' \
            "$ssid" "$credential_password" "$security"
    fi
    case $state in
        off|on|starting:*|stopping) return 0 ;;
        *) return 1 ;;
    esac
}

# --- hostapd generation ----------------------------------------------------
write_hostapd_conf() {  # <mode> <ssid> <password> <security> [output]
    conf_mode=$1
    conf_ssid=$2
    conf_password=$3
    conf_security=$4
    conf_output=${5:-$RUNDIR/hostapd.conf}
    country=${NX_HOTSPOT_COUNTRY:-CN}
    case $country in
        [A-Za-z][A-Za-z]) ;;
        *) country=CN ;;
    esac
    channel=${NX_HOTSPOT_5G_CHANNEL:-149}
    case $channel in
        ''|*[!0-9]*) channel=149 ;;
    esac
    {
        printf 'logger_stdout=-1\n'
        printf 'logger_stdout_level=2\n'
        printf 'ctrl_interface=%s/hostapd\n' "$RUNDIR"
        printf 'interface=%s\n' "$INTERFACE"
        printf 'driver=nl80211\n'
        case $conf_mode in
            5g|5g_ht40)
                # Match the stock softap profile: country_code without
                # ieee80211d. The latter makes hostapd push a regulatory domain
                # through nl80211, which ath6kl has not been verified to accept;
                # a rejected set_country would abort hostapd before the AP is up.
                printf 'country_code=%s\n' "$country"
                printf 'hw_mode=a\n'
                printf 'ieee80211n=1\n'
                printf 'wmm_enabled=1\n'
                if [ "$conf_mode" = 5g_ht40 ]; then
                    # 149 is the primary channel; 153 is its legal HT40+ pair.
                    printf 'ht_capab=[HT40+][SHORT-GI-20][SHORT-GI-40]\n'
                else
                    printf 'ht_capab=[SHORT-GI-20]\n'
                fi
                printf 'channel=%s\n' "$channel"
                ;;
            *)
                printf 'hw_mode=g\n'
                printf 'ieee80211n=1\n'
                # WMM is required for the 802.11n TX aggregation path; the
                # stock profile enables it implicitly, but an explicit line
                # removes any hostapd-default ambiguity.
                printf 'wmm_enabled=1\n'
                printf 'ht_capab=[SHORT-GI-20]\n'
                # Channel 6 avoids the channel 1 the stock softap profile uses,
                # so a coexisting stock profile (if RVF ever starts one) keeps
                # its plan.
                printf 'channel=6\n'
                ;;
        esac
        printf 'ssid=%s\n' "$conf_ssid"
        printf 'auth_algs=1\n'
        if [ "$conf_security" = open ]; then
            # An open AP must not carry any WPA line: hostapd treats a present
            # wpa= together with an empty passphrase as a configuration error.
            :
        else
            printf 'wpa=2\n'
            printf 'wpa_passphrase=%s\n' "$conf_password"
            printf 'wpa_key_mgmt=WPA-PSK\n'
            printf 'rsn_pairwise=CCMP\n'
        fi
    } > "$conf_output" || return 1
    chmod 600 "$conf_output" 2>/dev/null || :
    return 0
}
start_hostapd() {  # <mode> <ssid> <password> <security>
    write_hostapd_conf "$1" "$2" "$3" "$4" || return 1
    # The daemons are spawned from a subshell that closes the lock fd first:
    # they outlive this script and must not keep the hotspot lock held (a
    # later stop would block forever on our own workers).
    ( exec 9>&-
      "$HOSTAPD" "$RUNDIR/hostapd.conf" -B -P "$RUNDIR/hostapd.pid" 2>>"$RUNDIR/start.log" ) || return 1
    # Wait a bounded time for the PID file; fall back to the config-path
    # identity scan when it is missing or delayed, and verify the recorded
    # PID still points at our hostapd binary (a recycled PID is refused).
    ap_pid=$(wait_tracked_pid "$HOSTAPD" "$RUNDIR/hostapd.pid" "$RUNDIR/hostapd.conf" 30) || return 1
    write_owner hostapd "$ap_pid" || return 1
    return 0
}
reap_hostapd() {
    # Reclaim only the failed hostapd instance and its private config. The
    # address, the driver and the lock stay untouched: the 2.4 GHz retry
    # reuses all three.
    reap_pid=$(owner_pid hostapd "$HOSTAPD" 2>/dev/null) || reap_pid=
    if [ -z "$reap_pid" ]; then
        reap_pid=$(config_cmdline_pid "$HOSTAPD" "$RUNDIR/hostapd.conf" 2>/dev/null) || reap_pid=
    fi
    if [ -n "$reap_pid" ]; then
        kill -TERM "$reap_pid" 2>/dev/null || :
        waited=0
        while [ -d "/proc/$reap_pid" ] && [ "$waited" -lt 20 ]; do
            sleep 0.1
            waited=$((waited+1))
        done
        if [ -d "/proc/$reap_pid" ] && pid_is_exe "$reap_pid" "$HOSTAPD"; then
            kill -KILL "$reap_pid" 2>/dev/null || :
        fi
    fi
    rm -f "$RUNDIR/hostapd.pid" "$RUNDIR/hostapd.conf" 2>/dev/null || :
    if [ -r "$OWNER_FILE" ]; then
        awk '$1!="hostapd"' "$OWNER_FILE" > "$OWNER_FILE.tmp" 2>/dev/null || : > "$OWNER_FILE.tmp"
        mv -f "$OWNER_FILE.tmp" "$OWNER_FILE" 2>/dev/null || rm -f "$OWNER_FILE.tmp"
    fi
}

# --- 5 GHz hardware probe --------------------------------------------------
probe_5g() {
    # The caller already rejected extra arguments; positional parameters still
    # hold the subcommand here, so this function takes none.
    # Read-only: never takes the runtime lock and never touches the radio.
    if ! interface_exists; then
        printf 'PROBE_5G supported=unknown bands=none ht40=unknown status=driver-unloaded\n'
        return 0
    fi
    iw_bin=$(command -v iw 2>/dev/null) || iw_bin=
    if [ -n "$iw_bin" ]; then
        listing=
        info=$("$iw_bin" dev "$INTERFACE" info 2>/dev/null) || info=
        phy=$(printf '%s\n' "$info" | awk '/wiphy/ {print $2; exit}')
        case $phy in ''|*[!0-9]*) phy= ;; esac
        if [ -n "$phy" ]; then
            listing=$("$iw_bin" phy "phy$phy" info 2>/dev/null) || listing=
        fi
        [ -n "$listing" ] || listing=$("$iw_bin" list 2>/dev/null) || listing=
        if [ -z "$listing" ]; then
            printf 'PROBE_5G supported=unknown bands=none ht40=unknown status=iw-empty\n'
            return 0
        fi
        # Frequencies are printed as "* 5180 MHz [36] (17.0 dBm)"; HT40 is a
        # band capability ("HT20/HT40" and the [HT40+]/[HT40-] flags). A 5G
        # channel only counts inside a band that also advertises HT40.
        summary=$(printf '%s\n' "$listing" | awk '
            /^[ \t]*Band [0-9]+:/ { if (fiveg && htband) ht40=1; fiveg=0; htband=0 }
            /HT40/ { htband=1 }
            /^[ \t]*\* [0-9]+ MHz \[[0-9]+\]/ {
                if (/disabled|no IR|radar detection|passive scanning/) next
                line=$0
                sub(/^[^[]*\[/, "", line); sub(/\].*/, "", line)
                freq=$0; sub(/^[^0-9]*/, "", freq); sub(/[ \t].*/, "", freq)
                if (freq+0>=5180 && freq+0<=5825) {
                    fiveg=1
                    if (channels != "") channels = channels ","
                    channels = channels line
                }
            }
            END {
                if (fiveg && htband) ht40=1
                supported = channels != "" ? "yes" : "no"
                if (channels == "") channels = "none"
                ht = ht40 ? "yes" : "no"
                print supported, channels, ht
            }')
        supported=${summary%% *}
        rest=${summary#* }
        channels=${rest%% *}
        ht40=${rest#* }
        printf 'PROBE_5G supported=%s bands=%s ht40=%s\n' "$supported" "$channels" "$ht40"
        return 0
    fi
    iwlist_bin=$(command -v iwlist 2>/dev/null) || iwlist_bin=
    if [ -n "$iwlist_bin" ]; then
        listing=$("$iwlist_bin" "$INTERFACE" freq 2>/dev/null) || listing=
        channels=$(printf '%s\n' "$listing" | awk '
            /Channel[ \t]+[0-9]+[ \t]*:/ && /5\./ {
                channel=$2; gsub(/[^0-9]/, "", channel)
                if (channel != "") {
                    if (out != "") out = out ","
                    out = out channel
                }
            }
            END { print out != "" ? out : "none" }')
        if [ "$channels" != none ]; then
            printf 'PROBE_5G supported=yes bands=%s ht40=unknown\n' "$channels"
        else
            printf 'PROBE_5G supported=no bands=none ht40=unknown\n'
        fi
        return 0
    fi
    printf 'PROBE_5G supported=unknown bands=none ht40=unknown status=no-tool\n'
}

# --- start -----------------------------------------------------------------
start_service() {
    current=$(read_state)
    case $current in
        starting:*|stopping)
            fail "another request is in progress ($current)" ;;
    esac
    # Regardless of the recorded state, anything still alive from a previous
    # run is torn down first: state=on with dead workers or a lost address,
    # and failed:<stage> states written by the status query. Only recorded
    # owners are signalled; foreign processes and addresses stay untouched.
    ap_alive=$(owner_pid hostapd "$HOSTAPD" 2>/dev/null) || ap_alive=
    dh_alive=$(owner_pid udhcpd "$UDHCPD" 2>/dev/null) || dh_alive=
    if [ "$current" = on ] && [ -n "$ap_alive" ] && [ -n "$dh_alive" ] && has_our_ip; then
        printf 'HOTSPOT_START already=on ssid=%s\n' "$(current_ssid)"
        printf 'HOTSPOT_DETAIL ssid=%s\n' "$(current_ssid)"
        printf 'HOTSPOT_DETAIL listen=%s:8781\n' "$AP_ADDRESS"
        report_band_detail
        return 0
    fi
    stop_service >/dev/null
    # Missing pieces are reported, never guessed.
    [ -x "$HOSTAPD" ] || { write_state failed no-hostapd; fail "hostapd missing: $HOSTAPD"; }
    [ -x "$UDHCPD" ] || { write_state failed no-udhcpd; fail "udhcpd missing: $UDHCPD"; }
    [ -f "$DRIVER1" ] && [ -f "$DRIVER2" ] || { write_state failed no-driver; fail "Wi-Fi driver modules missing"; }

    conflict=$(foreign_radio_user) && { write_state failed "conflict:$conflict"; fail "radio already in use: $conflict"; }

    mkdir -p "$RUN" "$RUNDIR" || { write_state failed runtime-dir; fail 'cannot create runtime dir'; }
    chmod 700 "$RUNDIR" 2>/dev/null || :
    # One writer at a time. A second start is refused outright; a stop that
    # arrives while we hold the lock waits and then tears down our result.
    exec 9>>"$LOCK_FILE" || { write_state failed lock; fail 'cannot open lock file'; }
    flock -n 9 || { write_state failed busy; fail 'another request is running'; }

    write_state starting load-driver
    if ! grep -q ath6kl_sdio /proc/modules 2>/dev/null; then
        insmod "$DRIVER1" cfg80211_emerg_printk=0 2>>"$RUNDIR/start.log" || {
            write_state failed load-driver; fail "cfg80211 load failed"; }
        insmod "$DRIVER2" ath6kl_emerg_printk=0 2>>"$RUNDIR/start.log" || {
            write_state failed load-driver; fail "ath6kl_sdio load failed"; }
        # The stock script waits for the interface to appear.
        waited=0
        while ! interface_exists && [ "$waited" -lt 100 ]; do
            sleep 0.1; waited=$((waited+1))
        done
    fi
    interface_exists || { write_state failed no-interface; fail "interface $INTERFACE did not appear"; }

    write_state starting link-up
    ip link set "$INTERFACE" up 2>>"$RUNDIR/start.log" || {
        write_state failed link-up; fail "cannot bring $INTERFACE up"; }
    # Throughput bring-up matches the stock wlan.sh: power save off and a deep
    # TX queue. Both are best-effort; a missing tool or an unsupported ioctl
    # must never keep the AP from starting.
    if command -v iwconfig >/dev/null 2>&1; then
        iwconfig "$INTERFACE" power off 2>>"$RUNDIR/start.log" || :
    fi
    # nl80211 path used by the ath6kl driver; best-effort like the stock
    # iwconfig call, but this is the knob newer kernels actually honor.
    if command -v iw >/dev/null 2>&1; then
        iw dev "$INTERFACE" set power_save off 2>>"$RUNDIR/start.log" || :
    fi
    txqueue_done=0
    if command -v ifconfig >/dev/null 2>&1; then
        ifconfig "$INTERFACE" txqueuelen 10000 2>>"$RUNDIR/start.log" && \
            txqueue_done=1 || :
    fi
    if [ "$txqueue_done" -eq 0 ] && command -v ip >/dev/null 2>&1; then
        ip link set "$INTERFACE" txqueuelen 10000 2>>"$RUNDIR/start.log" || :
    fi

    write_state starting address
    if ! has_our_ip; then
        ip addr add "$AP_ADDRESS/$AP_NETMASK" dev "$INTERFACE" 2>>"$RUNDIR/start.log" || {
            write_state failed address; fail "cannot set $AP_ADDRESS on $INTERFACE"; }
        : > "$RUNDIR/address-added"
    fi

    write_state starting hostapd
    custom_ssid=
    if [ -s "$SSID_PREF_FILE" ]; then
        custom_ssid=$(read_pref_line "$SSID_PREF_FILE") || custom_ssid=
        valid_ssid "$custom_ssid" || custom_ssid=
    fi
    if [ -n "$custom_ssid" ]; then
        ssid=$custom_ssid
    else
        # Persist the per-device default before hostapd uses it, so a later
        # status/SSID command cannot silently choose a different suffix.
        ssid=$(ensure_default_ssid)
    fi
    printf '%s\n' "$ssid" > "$SSID_FILE.tmp" && mv -f "$SSID_FILE.tmp" "$SSID_FILE"
    security=$(configured_security)
    password=
    if [ "$security" = wpa2 ]; then
        password=$(password_from_config)
        if [ "${#password}" -lt 8 ]; then
            stop_service >/dev/null
            write_state failed password-length
            fail "generated password too short (${#password}); regenerate .state/hotspot-seed"
        fi
    fi
    printf '%s\n' "$security" > "$SECURITY_FILE" || {
        stop_service >/dev/null
        write_state failed runtime-dir
        fail 'cannot write runtime security marker'
    }
    requested_band=$(configured_band)
    if start_hostapd "$requested_band" "$ssid" "$password" "$security"; then
        active_band=$requested_band
    else
        if [ "$requested_band" != 2g ]; then
            # The card's bdata/radio may reject 5 GHz even though the driver
            # exports the code paths. Leave the driver and address in place and
            # retry once on the stock 2.4 GHz profile; only this failed
            # hostapd instance and its private config are reclaimed.
            printf 'hostapd mode=%s start failed reason=exit-or-pid-timeout; falling back to 2g\n' \
                "$requested_band" >> "$RUNDIR/start.log"
            reap_hostapd
            if start_hostapd 2g "$ssid" "$password" "$security"; then
                active_band=2g-fallback
            else
                stop_service >/dev/null
                write_state failed hostapd
                fail "hostapd failed to start (see RAM start.log)"
            fi
        else
            stop_service >/dev/null
            write_state failed hostapd
            fail "hostapd failed to start (see RAM start.log)"
        fi
    fi
    printf '%s\n' "$active_band" > "$BAND_ACTIVE_FILE.tmp.$$" 2>/dev/null && \
        mv -f "$BAND_ACTIVE_FILE.tmp.$$" "$BAND_ACTIVE_FILE" 2>/dev/null || \
        rm -f "$BAND_ACTIVE_FILE.tmp.$$" 2>/dev/null || :

    write_state starting udhcpd
    {
        printf 'start %s\n' "$NET_PREFIX.30"
        printf 'end %s\n' "$NET_PREFIX.40"
        printf 'interface %s\n' "$INTERFACE"
        printf 'max_leases 10\n'
        printf 'option subnet %s\n' "$AP_NETMASK"
        printf 'option router %s\n' "$AP_ADDRESS"
        printf 'option dns 0.0.0.0\n'
        printf 'pidfile %s/udhcpd.pid\n' "$RUNDIR"
        printf 'lease_file %s/dhcpd.leases\n' "$RUNDIR"
    } > "$RUNDIR/dhcpd.conf"
    chmod 600 "$RUNDIR/dhcpd.conf"
    touch "$RUNDIR/dhcpd.leases"
    ( exec 9>&-
      "$UDHCPD" "$RUNDIR/dhcpd.conf" 2>>"$RUNDIR/start.log" ) || {
        # hostapd is already ours: stop exactly what we started.
        stop_service >/dev/null
        write_state failed udhcpd
        fail "udhcpd failed to start (see RAM start.log)"; }
    ud_pid=$(wait_tracked_pid "$UDHCPD" "$RUNDIR/udhcpd.pid" "$RUNDIR/dhcpd.conf" 30) || {
        stop_service >/dev/null
        write_state failed udhcpd-pid
        fail "udhcpd pid missing after start"; }
    write_owner udhcpd "$ud_pid"

    printf '%s\n' "$AP_ADDRESS" > "$ADDRESS_FILE.tmp" && mv -f "$ADDRESS_FILE.tmp" "$ADDRESS_FILE"
    write_state on
    printf 'HOTSPOT_START ssid=%s address=%s\n' "$ssid" "$AP_ADDRESS"
    printf 'HOTSPOT_DETAIL ssid=%s\n' "$ssid"
    printf 'HOTSPOT_DETAIL listen=%s:8781\n' "$AP_ADDRESS"
    report_band_detail
    return 0
}

case $command in
    start)   start_service ;;
    ssid)     ssid_command "${2:-}" ;;
    password) password_command "${2:-status}" ;;
    config)   config_command "${2:-}" ;;
    band)
        if [ "$#" -eq 1 ]; then
            printf 'HOTSPOT_BAND band=%s\n' "$(configured_band)"
        else
            valid_band "$2" || fail 'use band 2g, band 5g or band 5g_ht40'
            write_band "$2" || fail 'cannot save hotspot band'
            printf 'HOTSPOT_BAND band=%s\n' "$2"
        fi ;;
    probe-5g)
        [ "$#" -eq 1 ] || fail 'probe-5g takes no arguments'
        probe_5g ;;
    stop)
        # Closing the hotspot also closes the Telnet service that rode on it;
        # a Telnet on some other network is untouched (owner check).
        if [ -x "$ROOT/telnet_toggle.sh" ] && [ ! -L "$ROOT/telnet_toggle.sh" ]; then
            /bin/sh "$ROOT/telnet_toggle.sh" disable >/dev/null 2>&1 || :
        fi
        mkdir -p "$RUN" 2>/dev/null || :
        exec 9>>"$LOCK_FILE" || fail 'cannot open lock file'
        # A stop waits for any in-flight start to finish, then tears the
        # whole thing down; the request itself cannot be left half-started.
        flock 9 || fail 'cannot acquire hotspot lock'
        printf 'HOTSPOT_STOP removed=%s\n' "$(stop_service)" ;;
    status|state|credentials) report_status ;;
esac
