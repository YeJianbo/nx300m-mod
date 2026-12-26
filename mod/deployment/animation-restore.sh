#!/bin/sh
# Suppress connection notices first. Only the dial animation needs live view.
set -u
root=${NX300M_MOD_ROOT:-/mnt/mmc/nx300m-mod}
data=${NX300M_MOD_SOURCE_ROOT:-$root}
case $root:$data in /*:/*) ;; *) exit 64 ;; esac
if [ -n "${NX300M_MOD_SOURCE_ID:-}" ]; then
    [ "$(stat -c '%d:%i' "$data" 2>/dev/null)" = "$NX300M_MOD_SOURCE_ID" ] || exit 69
fi
pref=$data/.state/fw-animation
helper=$root/bin/settings_animation.arm
[ -f "$helper" ] && [ ! -L "$helper" ] && [ -x "$helper" ] || exit 69
# Read-only state check keyed by the live camera process (pid/starttime are
# included in the helper's state answer). Repeated wake/service entry skips
# the mutating helper when the current process already matches the target;
# a rebuilt camera process reports stock state and is restored again.
state_matches() {
    _sm_target=$1
    if [ "$_sm_target" = lens-quiet ]; then
        _sm_out=$("$helper" lens-state 2>/dev/null) || return 1
        [ "$_sm_out" = quiet ]
        return $?
    fi
    _sm_out=$("$helper" state 2>/dev/null) || return 1
    set -- $_sm_out
    [ "$#" -eq 5 ] || return 1
    case $1:$2:$3:$4 in *[!0-9:]*|'') return 1 ;; esac
    case $5 in quiet|stock|unknown) ;; *) return 1 ;; esac
    [ "$3" = "$_sm_target" ]
}
# Only retry transient busy/startup refusal. Never launch a second transaction
# while a recovery worker can still own the helper's process-wide lock.
restore_ui() {
    _ru_action=$1
    i=0
    while [ "$i" -lt 5 ]; do
        [ ! -e "$data/DISABLED" ] && [ ! -e "$root/DISABLED" ] || return 69
        if [ -n "${NX300M_MOD_SOURCE_ID:-}" ]; then
            [ "$(stat -c '%d:%i' "$data" 2>/dev/null)" = "$NX300M_MOD_SOURCE_ID" ] || return 69
        fi
        if [ "$_ru_action" != lens-quiet ]; then
            [ -f "$pref" ] && [ ! -L "$pref" ] && IFS= read -r current < "$pref" && [ "$current" = "$mode" ] || return 0
        fi
        if state_matches "$_ru_action"; then return 0; fi
        if "$helper" "$_ru_action"; then
            [ "$_ru_action" = lens-quiet ] || return 0
            state_matches lens-quiet && return 0
            rc=69
        else
            rc=$?
        fi
        [ "$rc" = 4 ] || [ "$rc" = 69 ] || return "$rc"
        i=$((i+1)); sleep 1
    done
    return 69
}
notice_rc=0
restore_ui lens-quiet || notice_rc=$?
printf 'LENS_NOTICE exit=%s\n' "$notice_rc"
[ "$notice_rc" != 5 ] || exit 5
mode=
if [ -f "$pref" ] && [ ! -L "$pref" ]; then
    IFS= read -r mode < "$pref" || exit 64
    case $mode in 0|1|2) ;; *) exit 64 ;; esac
fi
[ -n "$mode" ] || exit "$notice_rc"
# Leave the first stock dial draw and the initial LUT restore alone. A user
# changing the setting during this wait owns the newer choice.
if [ -n "${NX300M_MFW_RAM_BASE:-}" ]; then
    i=0
    while [ -f "$NX300M_MFW_RAM_BASE/state/boot-restore.active" ] ||
          ! "$root/bin/lut_engine.arm" liveview-ready >/dev/null 2>&1; do
        [ "$i" -lt 30 ] || exit 69
        i=$((i+1)); sleep 1
    done
fi
restore_ui "$mode" || exit $?
exit "$notice_rc"
