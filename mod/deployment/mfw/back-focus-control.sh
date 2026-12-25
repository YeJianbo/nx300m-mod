#!/bin/sh
# Back-button AF (K02) control over the pure-MFW RAM blob.
# Usage:
#   back-focus-control.sh <status|read|enable|press|release|disable|remove>
#
# The owner is bin/back_focus_ram.arm: a ptrace installer that maps the
# back-focus blob into the already-running stock app (no restart, no
# persistent preload, no firmware writes). The blob hooks only
# libecore's internal main-loop iterate entry and subscribes a stock
# Ecore timer; it never touches the Ecore select slot, so the
# shutter-safe/settings select chains keep working as installed.
# Requests ride the blob /var/run protocol; every stock effect is a
# queued CMessageAdapter message handled on the capture thread.
# press/release are separate invocations (a tap when paired by the
# caller); the blob auto-releases a press whose key source goes
# silent for 30 s, and disable keeps its cleanup obligation until
# the stock 3A state has actually left S0Focusing.
#
# Blob response line (16 fields):
#   id result enabled phase saved press_saved hold state cafproxy
#   lens mf sent last_send_rc data11d release_intent start_unresolved
# Loader status line (18 fields): same with id/result 0, unknown
# snapshot fields reported as -1/-999, plus installed and pid.
# Field parsing below is positional and inline (no helper function
# overwriting $@, no eval): after `set -- $line`, $4 is phase,
# $17 is installed.
set -eu
set -f
command=${1:-}
case "$command" in
    status|read|enable|press|release|disable|remove) ;;
    *) echo "usage: back-focus-control.sh <status|read|enable|press|release|disable|remove>" >&2; exit 64 ;;
esac
root=${NX300M_MOD_ROOT:-$(dirname "$0")}
root=$(CDPATH= cd -P -- "$root" 2>/dev/null && pwd) || {
    echo "back-focus RAM root is unavailable" >&2; exit 69; }
helper=$root/bin/back_focus_ram.arm
prefix=nx300m-back-focus
rund=/var/run

[ -f "$helper" ] && [ ! -L "$helper" ] && [ -x "$helper" ] || {
    echo "back-focus RAM helper is not installed" >&2; exit 69; }

# Validate an 18-field loader status line already split into $@.
# Sets installed_flag ($17) and phase_value ($4); exits 70 on bad shape.
check_status_line() {
    [ "$#" -eq 18 ] || { echo "back-focus status format invalid: $# fields" >&2; exit 70; }
    [ "${2:-}" = "0" ] || { echo "back-focus status result invalid: ${2:-}" >&2; exit 70; }
    case "${4:-}" in 0|1|2|3|5|6|7) ;; *) echo "back-focus status phase invalid: ${4:-}" >&2; exit 70 ;; esac
    case "${17:-}" in 0|1) ;; *) echo "back-focus status installed invalid: ${17:-}" >&2; exit 70 ;; esac
}
# Print loader status line; sets installed_flag/phase_value for caller
# only when used via a subshell-free path (see call sites using `set --`).
loader_status() {
    "$helper" status 9>&-
}
ensure_installed() {
    line=$(loader_status) || exit 69
    set -- $line
    check_status_line "$@"
    [ "${17:-}" = "1" ] && return 0
    ram_try=0
    while :; do
        "$helper" install >/dev/null 9>&- && break
        rc=$?
        [ "$rc" = 4 ] || exit "$rc"
        ram_try=$((ram_try + 1))
        [ "$ram_try" -lt 5 ] || exit "$rc"
        sleep 0.2
    done
    line=$(loader_status) || exit 69
    set -- $line
    check_status_line "$@"
    [ "${17:-}" = "1" ] || {
        echo "back-focus RAM install did not stick" >&2; exit 70; }
}
# Installed check without installing. Prints loader line; returns 0
# when installed, 1 when not. Caller inspects $@ after `set -- $line`.
probe_installed() {
    line=$(loader_status) || exit 69
    set -- $line
    check_status_line "$@"
    [ "${17:-}" = "1" ]
}

send_request() {
    # $1 = operation; prints the validated response line
    req_op=$1
    exec 9> "$rund/$prefix.lock"
    lock_attempt=0
    while ! flock -n 9; do
        lock_attempt=$((lock_attempt + 1))
        [ "$lock_attempt" -lt 40 ] || { echo "back-focus control is busy" >&2; exit 75; }
        sleep 0.05
    done
    now=$(date +%s)
    id=$(( (now + $$) % 2147483646 + 1 ))
    expires=$((now + 6))
    printf '%s %s %s 0\n' "$id" "$expires" "$req_op" > "$rund/$prefix-request.tmp"
    mv "$rund/$prefix-request.tmp" "$rund/$prefix-request"
    attempt=0
    while [ "$attempt" -lt 180 ]; do
        if [ -f "$rund/$prefix-response" ]; then
            resp=$(cat "$rund/$prefix-response")
            set -- $resp
            if [ "${1:-}" = "$id" ]; then
                [ "$#" -eq 16 ] || { echo "back-focus response format invalid: $# fields" >&2; exit 70; }
                [ "${2:-}" = 0 ] || { printf '%s\n' "$resp" >&2; echo "back-focus blob returned ${2:-invalid}" >&2; exit 1; }
                case "${4:-}" in 0|1|2|3|5|6|7) ;; *) echo "back-focus response phase invalid: ${4:-}" >&2; exit 70 ;; esac
                printf '%s\n' "$resp"
                return 0
            fi
        fi
        sleep 0.05
        attempt=$((attempt + 1))
    done
    echo "back-focus response timed out" >&2
    exit 124
}

wait_phase() {
    # $1 = limit in 0.1 s tries, $2 = release|disable success condition.
    # Hoist both into named variables FIRST: the loop body runs
    # `set -- $line`, which would otherwise overwrite $@ ($2 became
    # the status result field 0 and the loop exited at once).
    limit=$1
    cond=$2
    tries=0
    phase=-99
    while [ "$tries" -lt "$limit" ]; do
        line=$(loader_status) || exit 69
        set -- $line
        check_status_line "$@"
        phase=${4:-}
        # Success means really stopped and cleaned: release needs the
        # settled ON phase with no release intent and nothing
        # unresolved (phase 5 FAILED with unresolved=1 is NOT success);
        # disable needs OFF with enabled=0 and no intent/unresolved.
        case "$cond" in
            enable)
                # Settled ON only counts with the live hold read back
                # from the loader: when enable itself queued the
                # LockOn (saved -1/0) the AF bit must be set; when the
                # user lock pre-existed (saved 1/2) any known hold is
                # the preserved takeover state.
                [ "$phase" = "1" ] && [ "${15:-}" = "0" ] && [ "${16:-}" = "0" ] && {
                    case "${7:-}" in -1|0|1|2) ;; *) false ;; esac && {
                    case "${5:-}" in
                        1|2) printf '%s\n' "$line"; return 0 ;;
                        *) case "${7:-}" in 1|2) printf '%s\n' "$line"; return 0 ;; esac ;;
                    esac; }; } ;;
            release)
                [ "$phase" = "1" ] && [ "${15:-}" = "0" ] && [ "${16:-}" = "0" ] && {
                    printf '%s\n' "$line"; return 0; } ;;
            disable)
                [ "$phase" = "0" ] && [ "${3:-}" = "0" ] && [ "${15:-}" = "0" ] && [ "${16:-}" = "0" ] && {
                    printf '%s\n' "$line"; return 0; } ;;
        esac
        sleep 0.1
        tries=$((tries + 1))
    done
    echo "back-focus phase ${phase:-} did not settle (cond=$cond)" >&2
    printf '%s\n' "$line" >&2
    exit 124
}

case "$command" in
    status)
        line=$(loader_status) || exit 69
        set -- $line
        check_status_line "$@"
        printf '%s\n' "$line"
        ;;
    remove)
        ram_try=0
        while :; do
            "$helper" remove >/dev/null 9>&- && break
            rc=$?
            [ "$rc" = 4 ] || exit "$rc"
            ram_try=$((ram_try + 1))
            [ "$ram_try" -lt 5 ] || exit "$rc"
            sleep 0.2
        done
        line=$(loader_status) || exit 69
        set -- $line
        check_status_line "$@"
        printf '%s\n' "$line"
        ;;
    read)
        if ! probe_installed; then
            printf '%s\n' "$line"
            echo "back-focus blob is not installed" >&2
            exit 69
        fi
        send_request 0
        ;;
    enable)
        ensure_installed
        send_request 1 >/dev/null
        wait_phase 50 enable
        ;;
    press)
        ensure_installed
        send_request 2
        ;;
    release)
        if ! probe_installed; then
            printf '%s\n' "$line"
            echo "back-focus blob is not installed" >&2
            exit 69
        fi
        send_request 3 >/dev/null
        wait_phase 30 release
        ;;
    disable)
        if ! probe_installed; then
            # Already off: nothing was ever installed, do not install
            # just to close. The loader line is the readback.
            printf '%s\n' "$line"
            exit 0
        fi
        send_request 4 >/dev/null
        wait_phase 50 disable
        ;;
esac
