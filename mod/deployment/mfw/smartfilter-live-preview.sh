#!/bin/sh
# Explicit continuous S2 controls; the probe-only wrapper remains separate.
set -eu
set -f
umask 077
PATH=/bin:/usr/bin:/sbin:/usr/sbin
export PATH
fail() { printf 'SmartFilter preview: %s\n' "$*" >&2; exit 1; }
command=${1:-status}
boot_restore=0
[ "$#" -le 1 ] || fail 'unexpected arguments'
case $command in
    capabilities) printf 'continuous-s2\n'; exit 0 ;;
    boot-enable) boot_restore=1; command=enable-s2 ;;
    panel-session|panel-enable|panel-pause|lut-off|browse-ram) ;;
    probe-once|test-identity) command=probe-once ;;
    enable-s2|enable-s2-stock|test-monochrome|test-monochrome-timing|sync|sync-ram|texture-sync|stock|status|stop|restore|diag-export|pause|admission-prewarm) ;;
    *) fail 'use enable-s2, sync, texture-sync, stock, status, stop, restore, diag-export or probe-once' ;;
esac
panel_scope=
panel_owner=/var/run/nx300m-panel-preview-owner
case $command in
    panel-session)
        NX300M_SF_PANEL_LEASE=$$
        export NX300M_SF_PANEL_LEASE
        rc=0
        /bin/sh "$0" panel-enable </dev/null || rc=$?
        if [ "$rc" -eq 0 ]; then
            # EOF also handles an abrupt UI exit.
            IFS= read -r unused || :
        fi
        for attempt in 1 2 3; do
            /bin/sh "$0" panel-pause </dev/null && exit "$rc"
            [ "$attempt" = 3 ] || sleep 1
        done
        # Keep the lease record: the next panel-session uses it under the
        # preview lock to finish this restore before taking over.
        fail '面板预览未恢复' ;;
    panel-enable|panel-pause)
        case ${NX300M_SF_PANEL_LEASE:-} in ''|*[!0-9]*) fail 'panel preview lease required' ;; esac
        if [ "$command" = panel-enable ]; then panel_scope=start; command=enable-s2
        else panel_scope=stop; command=pause
        fi ;;
esac
# Native sync fast path: one ARM process owns the source/backend/selection
# checks, reusable RAM job, table copy, camera identity and loader watchdog.
# It must run before the generic id/uname/stat/cat checks: those cost more than
# the hot transaction itself on the camera. Native revalidates every security
# property (root, tmpfs, owners, modes, marker contents, exact source pair);
# if its binary is absent the complete shell path below remains authoritative.
case $0 in
    /*) sync_here=${0%/*}; [ -n "$sync_here" ] || sync_here=/ ;;
    */*) sync_here=$PWD/${0%/*} ;;
    *) sync_here=$PWD ;;
esac
if [ "$command" = sync ] &&
   [ -f "$sync_here/bin/smartfilter_probe_launcher.arm" ] &&
   [ ! -L "$sync_here/bin/smartfilter_probe_launcher.arm" ] &&
   [ -x "$sync_here/bin/smartfilter_probe_launcher.arm" ] &&
   [ -f "$sync_here/bin/ram_asset_verify.arm" ] &&
   [ ! -L "$sync_here/bin/ram_asset_verify.arm" ] &&
   [ -x "$sync_here/bin/ram_asset_verify.arm" ]; then
    unset LD_PRELOAD LD_AUDIT LD_LIBRARY_PATH ENV BASH_ENV
    # The loader snapshots .state/texture-<look> through this root; export the
    # same value passed as argv so it survives launcher -> loader exec.
    NX300M_MOD_SOURCE_ROOT="${NX300M_MOD_SOURCE_ROOT:-/mnt/mmc/nx300m-mod}"
    export NX300M_MOD_SOURCE_ROOT
    exec "$sync_here/bin/smartfilter_probe_launcher.arm" --sync \
        "$sync_here" /tmp/nx300m-sf-job.sync \
        "${NX300M_MOD_SOURCE_ROOT:-/mnt/mmc/nx300m-mod}" \
        "${NX300M_MOD_SOURCE_ID:-}" \
        "${NX_STATE_DIR:-/tmp/nx300m-mfw/state}" \
        /tmp/nx300m-smartfilter-preview.uncertain \
        "${NX_SF_PROBE_FIXTURE:-0}"
fi
# HUD sync-ram fast path: the resident preview is already valid and the engine
# composed this table in RAM. The launcher repeats every check below natively
# (RAM asset ownership/length/look/selection, source identity, media and
# preview serialization, guard, fps preference) and reuses one private job, so
# the per-step shell forks and the mktemp copy of four control assets vanish.
# Diagnostic marker layouts keep the shell path authoritative.
if [ "$command" = sync-ram ] &&
   [ -f "$sync_here/bin/smartfilter_probe_launcher.arm" ] &&
   [ ! -L "$sync_here/bin/smartfilter_probe_launcher.arm" ] &&
   [ -x "$sync_here/bin/smartfilter_probe_launcher.arm" ] &&
   [ -f "$sync_here/bin/ram_asset_verify.arm" ] &&
   [ ! -L "$sync_here/bin/ram_asset_verify.arm" ] &&
   [ -x "$sync_here/bin/ram_asset_verify.arm" ] &&
   [ ! -e "$sync_here/IPCS_OPEN_DIAGNOSTIC" ] &&
   [ ! -L "$sync_here/IPCS_OPEN_DIAGNOSTIC" ] &&
   [ ! -e "$sync_here/IPCS_SESSION_PREVIEW" ] &&
   [ ! -L "$sync_here/IPCS_SESSION_PREVIEW" ]; then
    unset LD_PRELOAD LD_AUDIT LD_LIBRARY_PATH ENV BASH_ENV
    NX300M_MOD_SOURCE_ROOT="${NX300M_MOD_SOURCE_ROOT:-/mnt/mmc/nx300m-mod}"
    export NX300M_MOD_SOURCE_ROOT
    exec "$sync_here/bin/smartfilter_probe_launcher.arm" --sync-ram \
        "$sync_here" /tmp/nx300m-sf-job.syncram \
        "${NX300M_MOD_SOURCE_ROOT:-/mnt/mmc/nx300m-mod}" \
        "${NX300M_MOD_SOURCE_ID:-}" \
        "${NX_STATE_DIR:-/tmp/nx300m-mfw/state}" \
        /tmp/nx300m-smartfilter-preview.uncertain \
        "${NX_SF_PROBE_FIXTURE:-0}"
fi
uid=$(id -u)
[ "$uid" = 0 ] || fail 'root required'
[ "$(uname -m)" = armv7l ] || fail 'native ARMv7 required'
unset LD_PRELOAD LD_AUDIT LD_LIBRARY_PATH ENV BASH_ENV
# Per-control-event stage timing (identity/job/table/launcher/output) so card
# logs can attribute sync wait. One /proc/uptime read per stage via redirect;
# printf is a builtin, so this never forks.
sf_stage() {
    IFS=' ' read -r sf_uptime sf_rest < /proc/uptime
    printf 'SF_STAGE script=%s stage=%s uptime=%s\n' "${0##*/}" "$1" "$sf_uptime" >&2
}
sf_stage preamble
case $0 in */*) here_dir=${0%/*};; *) here_dir=.;; esac
HERE=$(CDPATH= cd -P "$here_dir" && pwd -P)
case $HERE in *[!A-Za-z0-9_./-]*) fail 'unsupported runtime path' ;; esac
open_diagnostic=0
if [ -e "$HERE/IPCS_OPEN_DIAGNOSTIC" ]; then
    [ -f "$HERE/IPCS_OPEN_DIAGNOSTIC" ] && [ ! -L "$HERE/IPCS_OPEN_DIAGNOSTIC" ] || fail 'invalid IPCS diagnostic marker'
    [ "$(cat "$HERE/IPCS_OPEN_DIAGNOSTIC")" = 1 ] || fail 'invalid IPCS diagnostic version'
    open_diagnostic=1
fi
session_preview=0
if [ -e "$HERE/IPCS_SESSION_PREVIEW" ]; then
    [ "$open_diagnostic" = 1 ] && [ -f "$HERE/IPCS_SESSION_PREVIEW" ] &&
        [ ! -L "$HERE/IPCS_SESSION_PREVIEW" ] && [ "$(cat "$HERE/IPCS_SESSION_PREVIEW")" = 1 ] || fail 'invalid Session preview marker'
    session_preview=1
fi
source_root=${NX300M_MOD_SOURCE_ROOT:-/mnt/mmc/nx300m-mod}
# Export the identity-verified root for the loader's texture lookup; the
# value is rechecked against source_id below before any loader run.
export NX300M_MOD_SOURCE_ROOT="$source_root"
source_id=${NX300M_MOD_SOURCE_ID:-}
state=${NX_STATE_DIR:-/tmp/nx300m-mfw/state}
fixture=${NX_SF_PROBE_FIXTURE:-0}
case $fixture:$source_root in
    0:/mnt/mmc/nx300m-mod|1:/perf) ;;
    *) fail 'fixture requires explicit NX_SF_PROBE_FIXTURE=1 and source=/perf; production rejects fixture mode' ;;
esac
case $source_id in ''|*[!0-9:]*|:*|*:|*:*:*) fail 'verified source identity is required from RAM staging' ;; esac
case $state in /*) ;; *) fail 'state directory must be absolute' ;; esac
[ ! -L "$state" ] && [ -d "$state" ] || fail 'RAM state directory unavailable'
filesystems=$(stat -f -c '%T' "$HERE" "$state") || fail 'cannot inspect runtime filesystems'
set -- $filesystems
[ "$#" -eq 2 ] || fail 'incomplete runtime filesystems'
for filesystem do
    case $filesystem in tmpfs|ramfs) ;; *) fail 'runtime and state must be RAM backed' ;; esac
done
guard=/tmp/nx300m-smartfilter-preview.uncertain
backend=/var/run/nx300m-preview-backend
if [ -e "$guard" ] || [ -L "$guard" ]; then
    case $open_diagnostic:$command in 1:restore|1:stop) ;; *) fail '上次操作未解决；保留 RAM 现场，禁止重武装' ;; esac
fi
backend_value() {
    [ ! -L "$backend" ] || fail 'backend marker is a symbolic link'
    value=
    if [ -e "$backend" ]; then
        [ -f "$backend" ] && [ "$(stat -c '%u' "$backend")" = "$uid" ] || fail 'invalid backend marker'
        IFS= read -r value < "$backend" || fail 'invalid backend marker'
    fi
}
backend_value
if [ "$command" = texture-sync ] && [ -n "$value" ] && [ "$value" != smartfilter ]; then
    fail 'another preview backend is selected'
fi
panel_owns_preview() {
    [ -f "$panel_owner" ] && [ ! -L "$panel_owner" ] &&
        IFS= read -r owned_by < "$panel_owner" && [ "$owned_by" = "${NX300M_SF_PANEL_LEASE:-}" ]
}
panel_owner_exited() {
    [ -f "$panel_owner" ] && [ ! -L "$panel_owner" ] || return 1
    IFS= read -r panel_old_owner < "$panel_owner" 2>/dev/null || return 1
    case $panel_old_owner in ''|*[!0-9]*) return 1 ;; esac
    [ "$panel_old_owner" -gt 1 ] || return 1
    kill -0 "$panel_old_owner" 2>/dev/null || return 0
    panel_owner_stat=
    IFS= read -r panel_owner_stat 2>/dev/null < "/proc/$panel_old_owner/stat" || return 1
    case ${panel_owner_stat##*) } in Z*) return 0 ;; esac
    return 1
}
clear_stale_panel_owner() {
    panel_owner_exited || return 0
    rm -f "$panel_owner" 2>/dev/null || :
}
# Caller holds the preview lock. A failed panel exit leaves its lease record
# and possibly a still-active panel preview. Finish that panel-pause with the
# recorded lease before another owner may enable anything; never touch a live
# panel lease or a preview without this stale panel record as evidence.
panel_reclaim_stale() {
    [ -f "$panel_owner" ] && [ ! -L "$panel_owner" ] || return 0
    panel_owner_exited || return 0
    IFS= read -r panel_old_lease < "$panel_owner" 2>/dev/null || return 1
    case $panel_old_lease in ''|*[!0-9]*) return 1 ;; esac
    [ "$panel_old_lease" -gt 1 ] || return 1
    NX300M_SF_PANEL_LEASE=$panel_old_lease NX300M_SF_PANEL_LOCK_HELD=1 \
        /bin/sh "$0" panel-pause </dev/null >/dev/null 5>&- 6>&- || return 1
    return 0
}
[ "$panel_scope" != stop ] || panel_owns_preview || exit 0
# Pause is often called when preview is already stopped (for example the LUT
# engine's disable path after a previous pause, or a repeated panel toggle).
# Starting the identity scan, private job and loader would ptrace-stop every
# camera thread for a no-op (about 235 ms). Serialize this decision with enable
# through the same preview lock, then return without touching the target. A
# backend marker or unresolved guard still takes the full stop path.
if [ "$command" = pause ] && [ "$panel_scope" != stop ] && [ -z "$value" ] &&
   [ ! -e "$guard" ] && [ ! -L "$guard" ]; then
    [ ! -L /tmp/nx300m-smartfilter-preview.lock ] || fail 'preview lock is a symbolic link'
    exec 9>/tmp/nx300m-smartfilter-preview.lock
    flock -n 9 || fail 'another preview operation is running'
    backend_value
    if [ -z "$value" ] && [ ! -e "$guard" ] && [ ! -L "$guard" ]; then
        clear_stale_panel_owner
        printf 'LUT_PREVIEW_PAUSED already=1\n'
        exit 0
    fi
    flock -u 9 || :
    exec 9>&-
fi
if [ "$command" = sync ] || [ "$command" = sync-ram ]; then
    [ "$value" = smartfilter ] || fail 'continuous S2 is not enabled; sync does not enable it'
fi
expected_diag_log=$source_root/logs/fn-key.log
[ "$fixture" != 1 ] || expected_diag_log=/perf/fn-key.log
identity_launcher=$HERE/bin/smartfilter_probe_launcher.arm
# The read-only scanner is independent of the session ABI. Diagnostic assets
# are staged as 0400 and become executable only in the private job below.
[ -f "$identity_launcher" ] && [ ! -L "$identity_launcher" ] && [ -x "$identity_launcher" ] || fail 'camera identity scanner unavailable'
set -- --camera-identity
[ "$fixture" != 1 ] || set -- "$@" --fixture
camera_identity=$("$identity_launcher" "$@") || fail 'expected one live original camera process'
set -- $camera_identity
[ "$#" -eq 2 ] || fail 'camera identity unavailable'
camera_pid=$1
camera_start=$2
sf_stage identity
job=$(mktemp -d /tmp/nx300m-sf-job.XXXXXX) || fail 'cannot allocate private RAM job'
job_keep=0
fd6_open=0
fd9_open=0
cleanup_job() {
    if [ "${job_keep:-0}" = 0 ] && [ -n "${job:-}" ]; then
        case $job in
            /tmp/nx300m-sf-job.*)
                if [ -d "$job" ] && [ ! -L "$job" ]; then rm -rf "$job" || :; fi ;;
        esac
    fi
    if [ "${fd6_open:-0}" = 1 ]; then
        flock -u 6 2>/dev/null || :
        exec 6>&-
        fd6_open=0
    fi
    if [ "${fd9_open:-0}" = 1 ]; then
        flock -u 9 2>/dev/null || :
        exec 9>&-
        fd9_open=0
    fi
}
trap 'cleanup_job' EXIT
# The native copy verifier checks this private destination's RAM filesystem
# before it creates any executable; no second stat process is needed here.
copy_tool=$HERE/bin/ram_asset_verify.arm
[ -f "$copy_tool" ] && [ ! -L "$copy_tool" ] && [ -x "$copy_tool" ] || fail 'RAM asset copy verifier unavailable'
set -- --copy "$HERE" "$job"
for pair in bin/smartfilter_probe_launcher.arm:launcher bin/smartfilter_loader.arm:loader.arm lib/smartfilter_ram.bin:blob.bin smartfilter-probe-collector.sh:collector.sh; do
    resource=${pair%:*}; destination=${pair#*:}
    if [ "$open_diagnostic" = 1 ]; then
        case $resource in bin/*|lib/*) resource=ipcs-diagnostic/$resource ;; esac
    fi
    permission=500
    [ "$destination" != blob.bin ] || permission=400
    set -- "$@" "$permission" any "$resource" "$destination"
done
# Staging and /tmp are separate mounts on the camera. One finite native copy
# preserves private job ownership, byte readback and modes across EXDEV,
# without starting cp/cmp/chmod separately for every resource.
"$copy_tool" "$@" || fail "private RAM batch copy differs ($job)"
sf_stage job-ready
if [ "$command" = probe-once ]; then
    nonce=$(od -An -N16 -tx1 /dev/urandom | tr -d ' \n')
    [ "${#nonce}" -eq 32 ] || fail 'cannot obtain probe nonce'
    job_keep=1
    "$job/launcher" --launch "$job" "$nonce" "$source_root" "$source_id" "$state" "$camera_pid" "$camera_start" || fail "collector not acknowledged; no retry; RAM=$job"
    printf '单帧探针已受理，不表示处理或存卡成功；RAM=%s/result\n' "$job"
    exit 0
fi
# Continuous controls read selection/table only while holding their own lease.
# Caller-owned leases are not assumed, and no engine selection lock is taken.
[ ! -L "$state/media-io.lock" ] || fail 'media lock is a symbolic link'
exec 6>"$state/media-io.lock"
fd6_open=1
flock -s -n 6 || fail 'media access is paused or draining'
[ ! -e "$state/media-paused" ] || fail 'media access is paused'
[ ! -L "$source_root" ] && [ -d "$source_root" ] &&
    [ "$(stat -c '%d:%i' "$source_root")" = "$source_id" ] || fail 'source identity changed'
# LUT liveview fps cap (control-stage input only; never read on a frame path).
# Old cards without the preference keep 30 fps; any value outside the verified
# 30/45/60 enum falls back to 30 here, and the loader re-validates strictly.
fps_limit=30
fps_pref=$source_root/.state/lut-fps
[ ! -L "$fps_pref" ] || fail 'LUT fps preference is a symbolic link'
if [ -e "$fps_pref" ]; then
    [ -f "$fps_pref" ] || fail 'invalid LUT fps preference'
    # Same grammar as the settings UI (nxui_feature_pages.h): the whole file
    # is exactly one enum value followed by a single LF — 3 bytes. Anything
    # else (trailing text, leading spaces, a missing newline, extra lines)
    # falls back to 30 here, and the loader re-validates strictly.
    fps_value=
    if IFS= read -r fps_value < "$fps_pref" && [ "$(wc -c < "$fps_pref")" -eq 3 ]; then
        case $fps_value in
            30|45|60) fps_limit=$fps_value ;;
        esac
    fi
fi
# Before the preview lock: the engine owns the selection lock, and its normal
# sync callback acquires the preview lock in that order. Do not recurse here.
if [ "$command" = enable-s2 ] && [ -z "$panel_scope" ]; then
    if [ -f "$source_root/.state/lut-panel-preview" ] &&
       IFS= read -r panel_only < "$source_root/.state/lut-panel-preview" &&
       [ "$panel_only" = 1 ]; then fail '已启用仅面板内预览'; fi
    if [ "$boot_restore" = 1 ]; then
        # Boot already staged Still. Serialize the final selection read and
        # preview publication with disable, in engine -> preview lock order.
        exec 8</var/run/nx300m-lut-engine.lock
        flock -s -n 8 || exit 6
    else
        engine=$HERE/bin/lut_engine.arm
        [ -f "$engine" ] && [ ! -L "$engine" ] && [ -x "$engine" ] || fail 'LUT selection backend unavailable'
        activate_rc=0
        NX300M_LUT_SKIP_PREVIEW_SYNC=1 "$engine" activate || activate_rc=$?
        case $activate_rc in
            0) ;;
            6|75) exit "$activate_rc" ;;
            *) fail 'selected photo LUT could not be activated' ;;
        esac
    fi
fi
if [ "${NX300M_SF_PANEL_LOCK_HELD:-0}" = 1 ]; then
    # Reclaim child inherits the caller's locked preview descriptor.
    fd9_open=0
else
    [ ! -L /tmp/nx300m-smartfilter-preview.lock ] || fail 'preview lock is a symbolic link'
    exec 9>/tmp/nx300m-smartfilter-preview.lock
    if [ "$command" = lut-off ]; then
        # A prewarm or panel update can still own the preview lock. Give it a
        # bounded chance to drain after the engine has committed Off.
        attempts=0
        while ! flock -n 9; do
            [ "$attempts" -lt 100 ] || fail 'another preview operation is running'
            attempts=$((attempts+1))
            sleep 0.1
        done
    elif ! flock -n 9; then
        # The boot owner retries a busy preview lock only before admission.
        if [ "$command" = enable-s2 ] && [ -z "$panel_scope" ] &&
           [ ! -e "$guard" ] && [ ! -L "$guard" ]; then
            printf 'SmartFilter preview: another preview operation is running\n' >&2
            exit 6
        fi
        fail 'another preview operation is running'
    fi
    fd9_open=1
fi
if [ "$boot_restore" = 1 ]; then
    pref=$source_root/.state/lut-preview
    [ -f "$pref" ] && [ ! -L "$pref" ] &&
        IFS= read -r preview < "$pref" && [ "$preview" = 1 ] || exit 0
fi
if [ -e "$guard" ] || [ -L "$guard" ]; then
    case $open_diagnostic:$command in 1:restore|1:stop|1:pause) ;; *) fail 'previous operation is unresolved' ;; esac
fi
backend_value
selection=/var/run/nx300m-lut-selection
if [ "$command" = lut-off ]; then
    case $value in ''|smartfilter) ;; *) fail 'another preview backend is selected' ;; esac
    # The still-only profile has a resident state file but no preview marker.
    # Only skip the loader when neither exists, under the preview lock.
    resident=/var/run/nx300m-smartfilter-$camera_pid.state
    if [ -z "$value" ] && [ ! -e "$resident" ] && [ ! -L "$resident" ]; then
        printf 'LUT_PREVIEW_PAUSED already=1\n'
        exit 0
    fi
fi
if [ "$command" = enable-s2 ] || [ "$command" = texture-sync ]; then
    [ ! -L "$selection" ] || fail 'selection is a symbolic link'
    if [ ! -e "$selection" ]; then
        case $boot_restore:$command in
            1:enable-s2|0:texture-sync) exit 0 ;;
            *) fail '请先应用 LUT' ;;
        esac
    fi
fi
case $panel_scope in
    start)
        panel_reclaim_stale || fail '旧面板预览恢复失败'
        backend_value
        [ -z "$value" ] && [ ! -e "$panel_owner" ] && [ ! -L "$panel_owner" ] ||
            fail '已有取景预览'
        # Own partial startup too, so this session can restore on failure.
        (set -C; printf '%s\n' "$NX300M_SF_PANEL_LEASE" > "$panel_owner") ||
            fail 'cannot register panel preview' ;;
    stop) panel_owns_preview || exit 0 ;;
    *)
        case $command in
            enable-s2|enable-s2-stock|test-monochrome|test-monochrome-timing|stock)
                panel_reclaim_stale || fail '旧面板预览恢复失败'
                backend_value
                [ ! -e "$panel_owner" ] && [ ! -L "$panel_owner" ] || fail '面板预览正在使用' ;;
        esac ;;
esac
if [ "$command" = sync ]; then
    [ "$value" = smartfilter ] || fail 'continuous S2 was stopped before sync'
fi
operation=$command
# Both user stop and engine-side pause drain the same native preview session;
# only the preference write differs (handled in the preference case below).
[ "$command" != stop ] || operation=restore
[ "$command" != pause ] || operation=restore
[ "$command" != texture-sync ] || operation=texture
[ "$open_diagnostic:$command" != 1:diag-export ] || operation=open-export
table=
look=
strength=100
case $command in
    enable-s2|test-monochrome|test-monochrome-timing|enable-s2-stock|stock|sync)
        [ ! -e "/var/run/nx300m-ipcm-preview-$camera_pid.state" ] || fail 'restore IPCM and restart camera before changing backend'
        [ -z "$value" ] || [ "$value" = smartfilter ] || fail 'another preview backend is selected'
        operation=stock ;;
esac
case $command in
    test-monochrome|test-monochrome-timing)
        table=$HERE/preview-tests/monochrome.d4lut
        look=monochrome
        operation=apply ;;
    enable-s2|sync)
        selection=/var/run/nx300m-lut-selection
        [ ! -L "$selection" ] || fail 'selection is a symbolic link'
        if [ -e "$selection" ]; then
            [ -f "$selection" ] && [ "$(stat -c '%u' "$selection")" = "$uid" ] || fail 'invalid current selection'
            read -r generation selected strength extra < "$selection" || fail 'invalid current selection'
            [ -z "${extra:-}" ] || fail 'unexpected selection fields'
            case $generation in ''|*[!0-9]*) fail 'invalid generation' ;; esac
            case $selected in "$source_root"/looks/*/table.d4lut) ;; *) fail 'selection belongs to another source' ;; esac
            look=${selected#"$source_root"/looks/}; look=${look%/table.d4lut}
            case $look in ''|*[!a-z0-9_-]*) fail 'invalid look ID' ;; esac
            [ "${#look}" -le 63 ] || fail 'look ID too long'
            case $strength in ''|*[!0-9]*) fail 'strength must be 0..100' ;; esac
            [ "${#strength}" -le 3 ] && [ "$strength" -le 100 ] || fail 'strength must be 0..100'
            [ ! -L "$source_root/looks" ] && [ ! -L "$source_root/looks/$look" ] || fail 'look directory is a symbolic link'
            table=$selected
            operation=apply
            # An already-installed, enabled preview takes the stop-free hot
            # path: same values are confirmed without touching the target, and
            # a table change is published to the resident mailbox for the safe
            # frame boundary. Anything else falls back to the full transaction
            # inside the loader, so first install and recovery stay guarded.
            [ "$command" != sync ] || operation=hot-apply
        else
            # Off can remove the selection before it gets the preview lock.
            [ "$boot_restore" = 1 ] && exit 0
            fail '请先应用 LUT'
        fi ;;
    texture-sync)
        # Still-texture sync has no table argument: the loader keeps the
        # resident preview profile/table/strength and snapshots
        # .state/texture-<look> for the current selection itself.
        selection=/var/run/nx300m-lut-selection
        [ ! -L "$selection" ] || fail 'selection is a symbolic link'
        if [ -e "$selection" ]; then
            [ -f "$selection" ] && [ "$(stat -c '%u' "$selection")" = "$uid" ] || fail 'invalid current selection'
            read -r generation selected strength extra < "$selection" || fail 'invalid current selection'
            [ -z "${extra:-}" ] || fail 'unexpected selection fields'
            case $generation in ''|*[!0-9]*) fail 'invalid generation' ;; esac
            case $selected in "$source_root"/looks/*/table.d4lut) ;; *) fail 'selection belongs to another source' ;; esac
            look=${selected#"$source_root"/looks/}; look=${look%/table.d4lut}
            case $look in ''|*[!a-z0-9_-]*) fail 'invalid look ID' ;; esac
            [ "${#look}" -le 63 ] || fail 'look ID too long'
            case $strength in ''|*[!0-9]*) fail 'strength must be 0..100' ;; esac
            [ "${#strength}" -le 3 ] && [ "$strength" -le 100 ] || fail 'strength must be 0..100'
            [ ! -L "$source_root/looks" ] && [ ! -L "$source_root/looks/$look" ] || fail 'look directory is a symbolic link'
        else exit 0
        fi
        ;;
    sync-ram|browse-ram)
        # HUD live preview: the engine composed this table in RAM. It must not
        # exist on the card, and the look ID is published separately because a
        # /var/run table path carries no <source>/looks/<look> shape.
        ram_table=/var/run/nx300m-lut-preview-table.d4lut
        ram_look=/var/run/nx300m-lut-preview-look
        for ram_asset in "$ram_table" "$ram_look"; do
            [ -f "$ram_asset" ] && [ ! -L "$ram_asset" ] || fail 'HUD preview asset missing or linked'
        done
        # One stat for owner and size instead of two: this branch runs on every
        # viewfinder step and each stat is a fork on the camera. Both values are
        # still checked exactly.
        ram_meta=$(stat -c '%u:%s' "$ram_table") || fail 'cannot inspect HUD preview table'
        case $ram_meta in
            "$uid":4380) ;;
            "$uid":*) fail 'HUD preview table size is invalid' ;;
            *) fail 'HUD preview asset has a foreign owner' ;;
        esac
        [ "$(stat -c '%u' "$ram_look")" = "$uid" ] || fail 'HUD preview asset has a foreign owner'
        IFS= read -r look < "$ram_look" || fail 'invalid HUD preview look'
        case $look in ''|*[!a-z0-9_-]*) fail 'invalid HUD preview look' ;; esac
        [ "${#look}" -le 63 ] || fail 'HUD preview look too long'
        [ "$(wc -l < "$ram_look")" -eq 1 ] || fail 'invalid HUD preview look'
        strength=
        selection=/var/run/nx300m-lut-preview-selection
        [ -f "$selection" ] && [ ! -L "$selection" ] || fail 'invalid current selection'
        read -r generation selected strength extra < "$selection" || fail 'invalid current selection'
        [ -z "${extra:-}" ] || fail 'unexpected selection fields'
        [ "$selected" = "$ram_table" ] || fail 'HUD preview selection does not point at the RAM table'
        case $strength in ''|*[!0-9]*) fail 'strength must be 0..100' ;; esac
        [ "${#strength}" -le 3 ] && [ "$strength" -le 100 ] || fail 'strength must be 0..100'
        table=$ram_table
        operation=hot-apply
        if [ "$command" = browse-ram ]; then
            # Cold start from stock. Only the HUD table is live until OK.
            [ "${NX300M_LUT_ENGINE_OWNS_LOCK:-}" = 1 ] && [ -z "$value" ] &&
                [ ! -e /var/run/nx300m-lut-selection ] && [ ! -e "$panel_owner" ] &&
                [ ! -e "/var/run/nx300m-ipcm-preview-$camera_pid.state" ] &&
                IFS= read -r wanted < "$source_root/.state/lut-preview" &&
                [ "$wanted" = 1 ] || fail 'HUD preview no longer requested'
            operation=apply
        fi
        ;;
esac
if [ -n "$table" ]; then
    [ -f "$table" ] && [ ! -L "$table" ] || fail 'compiled LUT table is missing or linked; preview was not updated'
    before=$(stat -c '%d:%i:%s:%Y' "$table") || fail 'cannot inspect LUT table'
    if [ "$command" = sync-ram ] || [ "$command" = browse-ram ]; then
        # The HUD composed this table in /var/run and already checked owner,
        # type, 4380-byte size and the selection pointing at it. Copying those
        # same bytes into the job dir cost one extra process and one 4380-byte
        # memcpy per viewfinder step. The loader reads and validates the file
        # itself (open + fstat + table_valid), so hand it the original path and
        # keep the identity re-read below to prove nothing changed meanwhile.
        table_path=$table
        after=$(stat -c '%d:%i:%s:%Y' "$table") || fail 'cannot re-inspect LUT table'
        [ "$before" = "$after" ] || fail 'RAM table changed while preparing LUT'
        sf_stage table-ready
    elif [ "$table" = "$job/table.d4lut" ]; then
        table_path=$table
        sf_stage table-ready
    else
        table_root=$source_root
        case $command in
            test-monochrome|test-monochrome-timing) table_root=$HERE ;;
        esac
        "$copy_tool" --copy "$table_root" "$job" 400 4380 "${table#"$table_root"/}" table.d4lut || fail 'RAM table copy differs or LUT size is invalid'
        copied_identity=$(stat -c '%d:%i:%s:%Y' "$table" "$source_root") || fail 'cannot inspect copied LUT source'
        set -- $copied_identity
        [ "$#" -eq 2 ] || fail 'incomplete copied LUT identity'
        copied_source_id=${2%:*}; copied_source_id=${copied_source_id%:*}
        [ "$1" = "$before" ] && [ "$copied_source_id" = "$source_id" ] || fail 'source changed while copying LUT'
        table_path=$job/table.d4lut
        sf_stage table-ready
    fi
fi
set -- "$operation" --pid "$camera_pid" --blob "$job/blob.bin"
case $command in
    enable-s2|test-monochrome|enable-s2-stock|stock|sync|sync-ram|browse-ram) set -- "$@" --s2 --fps-limit "$fps_limit" --timing 0 ;;
    test-monochrome-timing) set -- "$@" --s2 --fps-limit "$fps_limit" --timing 1 ;;
    texture-sync) set -- "$@" --s2 ;;
    restore) set -- "$@" --keep-timing ;;
esac
[ "$command" != sync-ram ] || set -- "$@" --mailbox-only
if [ "$open_diagnostic" = 1 ]; then
    case $command in
        test-monochrome-timing) set -- "$@" --session 0 --calltrace 1 ;;
        enable-s2|test-monochrome|enable-s2-stock|stock|sync|sync-ram|browse-ram|texture-sync) set -- "$@" --session "$session_preview" --calltrace 0 ;;
    esac
fi
if [ -n "$table" ]; then
    set -- "$@" --table "$table_path" --look "$look" --strength "$strength"
elif [ "$command" = texture-sync ]; then
    set -- "$@" --look "$look"
fi
[ "$fixture" != 1 ] || set -- "$@" --fixture
if [ "$command" = diag-export ] &&
   [ "${NX_FN_KEY_LOG:-}" = /tmp/nx300m-mfw/state/logs/fn-key.log ]; then
    NX_FN_KEY_LOG=$source_root/logs/fn-key.log
fi
if [ "$command" = diag-export ] && [ -n "${NX_FN_KEY_LOG:-}" ]; then
    [ "$NX_FN_KEY_LOG" = "$expected_diag_log" ] || fail 'diagnostic log belongs to another source'
    set -- "$@" --diag-log "$NX_FN_KEY_LOG"
elif [ "$command" = restore ] && [ -n "${NX_FN_KEY_LOG:-}" ] && [ "$NX_FN_KEY_LOG" != /tmp/nx300m-mfw/state/logs/fn-key.log ]; then
    if [ "$NX_FN_KEY_LOG" = "$expected_diag_log" ]; then
        set -- "$@" --diag-log "$NX_FN_KEY_LOG"
    else
        printf '诊断日志目标不属于当前来源；继续软停，诊断仅保留 RAM。\n' >&2
    fi
fi
rc=0
"$job/launcher" --run 30 "$job/control.json" "$job/control.stderr" "$guard" "$job/loader.arm" "$@" || rc=$?
sf_stage launcher
# Include the native admission/stop-window timings on successful controls too.
# They were previously stranded in a private RAM job, hiding the cause of a
# slow switch after power-off. This is control-event output, never frame I/O.
[ ! -f "$job/control.stderr" ] || while IFS= read -r line; do
    case $line in 'Control admission:'*|'Target stop window:'*|'Pause attempt:'*|'Control attempts:'*|'Hot transaction:'*|'LUT_OFF_UNINSTALL '*) printf '%s\n' "$line" >&2 ;; esac
done < "$job/control.stderr"
[ ! -f "$job/control.json" ] || while IFS= read -r line; do printf '%s\n' "$line"; done < "$job/control.json"
if [ "$command" = sync-ram ]; then
    case $rc in 75|76) exit "$rc" ;; esac
fi
if [ "$rc" -eq 76 ]; then
    # The latest full request is published and armed; consumption defers while
    # a capture or topology operation holds the frame boundary. This is an
    # honest pending, not a failure: the selection is saved and stays the
    # authority, and the next control supersedes the armed request.
    pending_generation=$(sed -n 's/^.*"generation":\([0-9]*\).*$/\1/p' "$job/control.json" | head -n 1)
    printf 'LUT_PREVIEW_BUSY_PENDING generation=%s\n' "${pending_generation:-0}"
    printf 'LUT 已保存；拍摄或场景切换结束后自动生效（generation=%s）。\n' "${pending_generation:-0}"
    # The engine's inline and deferred sync calls own the pending record for
    # the saved selection: converting this to exit 0 there was recorded as a
    # synced preview that never happened (2026-11-19 acceptance A2/A3). Pass
    # the honest 76 through only to the engine; ordinary controls keep the
    # original success exit for the BUSY_PENDING panel message.
    [ "${NX300M_SF_ENGINE_SYNC:-}" != 1 ] && [ -z "$panel_scope" ] || exit 76
    exit 0
fi
if [ "$rc" -ne 0 ]; then
    job_keep=1
    # The loader's stderr contains the actual rejection. Preserve it before
    # the user powers down; the menu output is bounded and RAM is transient.
    {
        printf 'NX_PREVIEW_FAILURE command=%s rc=%s pid=%s start=%s ram=%s\n' "$command" "$rc" "$camera_pid" "$camera_start" "$job"
        [ ! -f "$job/control.stderr" ] || cat "$job/control.stderr"
        [ ! -f "$job/control.json" ] || cat "$job/control.json"
        printf 'NX_PREVIEW_FAILURE_END\n'
    } > "$job/failure.log"
    cat "$job/failure.log" >&2
    if [ "${NX_FN_KEY_LOG:-}" = "$expected_diag_log" ] && [ ! -L "$expected_diag_log" ]; then
        if cat "$job/failure.log" >> "$expected_diag_log"; then
            printf '完整失败原因已保存到相机卡 logs/fn-key.log。\n' >&2
        else
            printf '失败原因仅保留 RAM=%s/failure.log。\n' "$job" >&2
        fi
    fi
    if [ "$command" = enable-s2 ] && [ ! -e "$guard" ] && [ ! -L "$guard" ]; then
        case $rc in 6|75) exit "$rc" ;; esac
    fi
    if [ "$command" = enable-s2-stock ] && [ ! -e "$guard" ] && [ ! -L "$guard" ]; then
        # Same transient window, other entry: the stock S2 path used to fold its
        # rc 6/75 into 1, which made the boot/panel retry dead code for it. The
        # guard check still blocks any retry past an uncertain tracer state.
        case $rc in 6|75) exit "$rc" ;; esac
    fi
    fail "操作失败或超时 rc=$rc；未自动重试，RAM=$job"
fi
sf_stage output
if [ "$open_diagnostic:$command" = 1:restore ]; then
    # Stop is already committed. A failed export must not undo it or prevent
    # the menu from reopening; retain both outputs in the private RAM job.
    set -- open-export --pid "$camera_pid" --blob "$job/blob.bin"
    [ "$fixture" != 1 ] || set -- "$@" --fixture
    if [ "${NX_FN_KEY_LOG:-}" = "$expected_diag_log" ]; then set -- "$@" --diag-log "$NX_FN_KEY_LOG"; fi
    export_rc=0
    "$job/launcher" --run 30 "$job/open.json" "$job/open.stderr" "$guard" "$job/loader.arm" "$@" || export_rc=$?
    [ ! -f "$job/open.json" ] || cat "$job/open.json"
    if [ "$export_rc" != 0 ] && [ -f "$job/open.stderr" ]; then
        cat "$job/open.stderr" >&2
        if [ "${NX_FN_KEY_LOG:-}" = "$expected_diag_log" ] && [ ! -L "$expected_diag_log" ]; then
            cat "$job/open.stderr" >> "$expected_diag_log" 2>/dev/null || :
        fi
    fi
    if [ "$export_rc" != 0 ]; then printf 'IPCS Open 诊断未能保存 rc=%s；预览已软停，RAM=%s。\n' "$export_rc" "$job"; fi
fi
case $command in
    enable-s2|test-monochrome|test-monochrome-timing|browse-ram)
        marker=$(mktemp /var/run/nx300m-preview-backend.XXXXXX) || fail 'cannot publish backend'
        printf 'smartfilter\n' > "$marker"
        mv -f "$marker" "$backend"
        printf '连续 S2 LUT 请求已提交；请返回取景确认画面，不代表已处理帧。\n' ;;
    restore)
        [ "$value" != smartfilter ] || rm -f "$backend"
        clear_stale_panel_owner
        printf 'LUT 预览已软停。\n'
        if grep -q '"command":"restore-timing".*"persisted":true' "$job/control.json"; then
            printf '本次采样已保存到相机卡 logs/fn-key.log。\n'
        elif grep -q '"command":"restore-timing".*"snapshot_created":true' "$job/control.json"; then
            printf '本次采样仅保留 RAM 快照，尚未写入相机卡。\n'
        elif grep -q '"command":"restore-timing".*"status":"no_data"' "$job/control.json"; then
            printf '本次没有可保存的计时样本。\n'
        else
            printf '本次采样未能保存；预览保持关闭，错误详情在 RAM=%s/control.json。\n' "$job"
        fi ;;
    stop)
        [ "$value" != smartfilter ] || rm -f "$backend"
        clear_stale_panel_owner
        printf '取景预览已关闭；照片 LUT 保留。\n' ;;
    pause|lut-off)
        # Runtime suspension requested by the LUT engine (LUT Off), not a
        # user preview change: stop the hardware path but keep the saved
        # preference untouched so re-applying a LUT restores it.
        [ "$value" != smartfilter ] || rm -f "$backend"
        [ "$panel_scope" != stop ] || rm -f "$panel_owner"
        printf '预览已随 LUT 关闭暂停；预览偏好保留。\n' ;;
    stock|enable-s2-stock) printf 'S2 原样请求已提交；没有应用非零 LUT。\n' ;;
esac
case $command in
    enable-s2) preference=1 ;;
    stop|restore) preference=0 ;;
    *) preference= ;;
esac
if [ -n "$preference" ] && [ -z "$panel_scope" ] && [ "$boot_restore" = 0 ]; then
    "$HERE/bin/lut_engine.arm" save-preview "$preference" ||
        printf 'PERSIST-WARNING 预览已切换，但开机偏好未保存。\n' >&2
fi
if [ "$open_diagnostic:$command" = 1:test-monochrome-timing ]; then
    # Publish the backend before transferring the wrapper's preview lease.
    # The observer waits for a committed call after the menu returns.
    observer=$HERE/ipcs-kdd-collector.sh
    if [ -f "$observer" ] && [ ! -L "$observer" ]; then
        cp "$observer" "$job/collector.next" && cmp -s "$observer" "$job/collector.next" &&
            chmod 500 "$job/collector.next" && mv -f "$job/collector.next" "$job/collector.sh" || fail 'KDD collector copy differs'
        nonce=$(od -An -N16 -tx1 /dev/urandom | tr -d ' \n')
        token=$(sed -n 's/^.*"token":"\([0-9:]*\)".*$/\1/p' "$job/control.json")
        [ -n "$token" ] || fail 'KDD observation requires the committed preview identity'
        printf '%s\n' "$token" > "$job/kdd.expect"
        flock -u 9
        if [ "${#nonce}" = 32 ]; then
            job_keep=1
            "$job/launcher" --launch "$job" "$nonce" "$source_root" "$source_id" "$state" "$camera_pid" "$camera_start" ||
                printf 'KDD 短采样未启动；原 Open 诊断仍然有效。\n' >&2
        fi
    fi
fi
