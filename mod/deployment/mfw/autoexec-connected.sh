#!/bin/sh
# Keep lens admission and NXConnect services in the same MFW boot entry.
PATH=/bin:/usr/bin:/sbin:/usr/sbin
export PATH
[ "$#" -eq 0 ] || exit 1
service=/mnt/mmc/nx300m-mod
lens=/mnt/mmc/nx300m-lens-debug
[ ! -e "$service/DISABLED" ] || exit 0
unset LD_PRELOAD LD_AUDIT LD_LIBRARY_PATH
# Wi-Fi may not have an address at boot. The daemon listens on all interfaces
# and refreshes discovery as the stock Remote Viewfinder brings Wi-Fi up.
export NX_REMOTE_LISTEN=0.0.0.0:8781
export NX_REMOTE_CUSTOM_KEY=0 NX_REMOTE_PANEL_SHORTCUT=1
# Physical entry for the panel and zero-UI look cycling. The Custom button
# carries the mod gestures (tap = next look, hold = panel); Fn stays stock.
export NX_REMOTE_PANEL_KEY=custom
# Keep panel and service descriptors off the removable volume during suspend.
# Explicit boot diagnostics still need to survive a power cycle.
if [ "${NX_BOOT_MILESTONE_SYNC:-0}" = 1 ] ||
   { [ -f "$service/BOOT_MILESTONE_SYNC" ] && [ ! -L "$service/BOOT_MILESTONE_SYNC" ]; }; then
    log_dir=$service/logs
else
    log_dir=/tmp/nx300m-mfw/state/logs
    [ ! -L /tmp/nx300m-mfw ] && [ ! -L /tmp/nx300m-mfw/state ] || exit 1
fi
[ ! -L "$log_dir" ] && [ ! -L "$log_dir/fn-key.log" ] && [ ! -L "$log_dir/fn-key.log.rotating" ] || exit 1
(umask 077; mkdir -p "$log_dir") || exit 1
export NX_FN_KEY_LOG="$log_dir/fn-key.log"
# Boot-time rotation (P2-4 v2): the card log previously grew without bound
# (1.5 MB in one session). At boot the log is quiescent — the daemon, helper
# and every other writer start after this point — so cap it here: over
# 1048576 bytes keeps the newest 262144 bytes.
#
# The camera's exFAT driver corrupts the directory when rename() replaces an
# existing file: 763 duplicate FN-KEY.LOG entries and cross-linked clusters
# accumulated from the old `mv temp log` form, and every later append in that
# directory failed silently. Never rename over an existing dirent on the card:
# write the tail to a temp name, unlink the old log, then rename the temp.
# A failed rename leaves only the temp file; the next boot treats the missing
# log as empty and starts a fresh one.
boot_log_size=$(stat -c %s "$NX_FN_KEY_LOG" 2>/dev/null) || boot_log_size=0
case $boot_log_size in ''|*[!0-9]*) boot_log_size=0 ;; esac
if [ "$boot_log_size" -ge 1048576 ]; then
    if tail -c 262144 "$NX_FN_KEY_LOG" 2>/dev/null | sed '1d' > "$NX_FN_KEY_LOG.rotating" &&
        [ -s "$NX_FN_KEY_LOG.rotating" ] &&
        rm -f "$NX_FN_KEY_LOG" 2>/dev/null &&
        mv "$NX_FN_KEY_LOG.rotating" "$NX_FN_KEY_LOG" 2>/dev/null; then
        :
    else
        rm -f "$NX_FN_KEY_LOG.rotating" 2>/dev/null || :
    fi
fi
milestone_sync() {
    [ "${NX_BOOT_MILESTONE_SYNC:-0}" = 1 ] ||
        { [ -f "$service/BOOT_MILESTONE_SYNC" ] && [ ! -L "$service/BOOT_MILESTONE_SYNC" ]; } ||
        return 0
    sync 2>/dev/null || :
}
printf '%s autoexec start panel=%s menu=%s\n' \
    "$(date -u '+%Y-%m-%dT%H:%M:%SZ')" "${NX_REMOTE_PANEL_SHORTCUT:-0}" "${NX_REMOTE_MENU_KEY:-0}" \
    >>"$NX_FN_KEY_LOG" 2>/dev/null || :
milestone_sync
# The auto-start preference is read here, before the Wi-Fi worker and before
# the RAM service entry. Disabled auto-start must still install the stock-menu
# request path, but must not start Wi-Fi, remote, LUT or hotspot by accident.
self_start=1
pref=$service/.state/nxmod-autostart
if [ -f "$pref" ] && [ ! -L "$pref" ]; then
    IFS= read -r self_start < "$pref" || self_start=1
fi
case $self_start in 0|1) ;; *) self_start=1 ;; esac
# The separate menu path is not enabled by default. Ignore 0 unless the
# explicit candidate marker is present; otherwise a normal boot would skip
# Wi-Fi and the full service with no menu entry to recover from.
menu_candidate=0
[ "${NXMOD_MENU_CANDIDATE:-0}" = 1 ] && menu_candidate=1
if [ -f "$service/MENU_CANDIDATE" ] && [ ! -L "$service/MENU_CANDIDATE" ]; then
    menu_candidate=1
fi
if [ "$self_start" = 0 ] && [ "$menu_candidate" = 0 ]; then
    printf '%s autoexec ignore autostart=0: menu candidate disabled\n' \
        "$(date -u '+%Y-%m-%dT%H:%M:%SZ')" \
        >>"$NX_FN_KEY_LOG" 2>/dev/null || :
    self_start=1
fi
if [ "$self_start" = 0 ] && [ "$menu_candidate" = 1 ] && [ "${NXMOD_ONDEMAND:-0}" != 1 ]; then
    export NXMOD_MENU_ONLY=1
    service_exit=1
    if [ -r "$service/mfw-service-entry.sh" ]; then
        NX300M_MOD_ROOT="$service" NX_MOD_ROOT="$service" \
            /bin/sh "$service/mfw-service-entry.sh"
        service_exit=$?
    fi
    printf '%s autoexec menu-only wifi=skipped service=%s\n' \
        "$(date -u '+%Y-%m-%dT%H:%M:%SZ')" "$service_exit" \
        >>"$NX_FN_KEY_LOG" 2>/dev/null || :
    milestone_sync
    exit "$service_exit"
fi
wifi_exit=0
if [ -r "$lens/autoexec-wifi.sh" ]; then
    /bin/sh "$lens/autoexec-wifi.sh" || wifi_exit=$?
else
    wifi_exit=1
fi
# Both original bootstraps return after launching a low-priority worker. A
# missing camera process in the Wi-Fi tool must not prevent HTTP startup.
service_exit=1
if [ -r "$service/mfw-service-entry.sh" ]; then
    NX300M_MOD_ROOT="$service" NX_MOD_ROOT="$service" \
        /bin/sh "$service/mfw-service-entry.sh"
    service_exit=$?
fi
# The conjunction is the exit code: an external reviewer correctly noted the
# trailing log line used to swallow it. Log first, then propagate the status.
wifi_service_rc=0
[ "$wifi_exit" -eq 0 ] && [ "$service_exit" -eq 0 ] || wifi_service_rc=1
printf '%s autoexec exit wifi=%s service=%s rc=%s\n' \
    "$(date -u '+%Y-%m-%dT%H:%M:%SZ')" "$wifi_exit" "$service_exit" "$wifi_service_rc" \
    >>"$NX_FN_KEY_LOG" 2>/dev/null || :
milestone_sync
exit "$wifi_service_rc"
