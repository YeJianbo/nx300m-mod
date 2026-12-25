#!/bin/sh
. "${NX300M_MOD_ROOT:-${NX_MOD_ROOT:-/mnt/mmc/nx300m-mod}}/common.sh"
# Only this start invocation may confirm the pending replacement receipt; it
# must never be inherited by the supervisor's crash-restart path.
restart_pending=${NX300M_RESTART_PENDING:-0}
unset NX300M_RESTART_PENDING
operation_lock || fail 'another start/stop operation is still active'
clear_replacement_marker() {
    [ -e "$STATE/service-replacing" ] || return 0
    [ -f "$STATE/service-replacing" ] && [ ! -L "$STATE/service-replacing" ] || return 0
    rep_boot=
    IFS= read -r rep_boot < "$STATE/service-replacing" || :
    [ "$rep_boot" = "$BOOT_ID" ] || return 0
    rm -f "$STATE/service-replacing" || fn_note 'start: cannot clear replacement marker'
}
consume_restart_receipt() {
    [ "$restart_pending" = 1 ] || return 0
    receipts=$STATE/control-receipts
    [ -d "$receipts" ] && [ ! -L "$receipts" ] || return 0
    [ -f "$receipts/RESTART_SERVICE.pending-copy" ] &&
        [ -f "$receipts/RESTART_SERVICE.pending-id" ] || return 0
    if mv "$receipts/RESTART_SERVICE.pending-copy" "$receipts/RESTART_SERVICE.copy"; then
        mv "$receipts/RESTART_SERVICE.pending-id" "$receipts/RESTART_SERVICE.id" ||
            fn_note 'start: restart receipt id rename failed'
    else
        fn_note 'start: restart receipt copy rename failed'
    fi
}

# Mount notifications cover the whole namespace. Automatic reconciliation is
# idempotent and must not undo an explicit stop on an unrelated mount change.
if [ "${NX300M_AUTO_START:-0}" = 1 ] && [ -r "$STOP_REQUEST" ]; then
    manual_boot=
    IFS= read -r manual_boot < "$STOP_REQUEST" || :
    if [ "$manual_boot" = "$BOOT_ID" ]; then
        printf 'NX300M automatic start skipped: manually stopped this boot\n'
        exit 0
    fi
fi
if [ -e "$STOP_REQUEST" ]; then
    rm -f "$STOP_REQUEST" || fail 'cannot clear manual stop request'
fi

fn_note "start begin root=$ROOT auto=${NX300M_AUTO_START:-0}"
if record_alive; then
    # A record without phase=ready is an in-progress or failed start, not a
    # confirmed replacement; leave the receipt pending for the next attempt.
    running_phase=
    [ ! -r "$PHASE" ] || IFS= read -r running_phase < "$PHASE" || :
    if [ "$running_phase" = ready ]; then
        clear_replacement_marker
        consume_restart_receipt
    fi
    fn_note "start exit: already running pid=$REC_PID"
    printf 'NX300M remote already running pid=%s\n' "$REC_PID"
    exit 0
fi
# An obsolete record is metadata only. No process is signalled during recovery.
rm -f "$PIDFILE" "$PHASE" || fail 'cannot clear obsolete state'
[ -x "$REMOTE" ] || fail 'remote binary is missing or SD execution is unavailable'
if [ -s "$ROOT/.runtime-deferred.list" ] && [ ! -L "$ROOT/.runtime-deferred.list" ] &&
   [ ! -e "$ROOT/.runtime-assets-ready" ]; then
    [ -d "$ROOT/web_root" ] || fail 'deferred web resource directory is missing'
else
    [ -r "$ROOT/web_root/index.html" ] || fail 'web assets are missing'
fi
[ -r "$ROOT/service.sh" ] || fail 'service supervisor is missing'
exec 8>"$STATE/service.lock" || fail 'cannot open service lock'
lease_deadline=$(monotonic_cs) || fail 'monotonic clock unavailable'
lease_deadline=$((lease_deadline+400))
while ! flock -n 8; do
    lease_now=$(monotonic_cs) || fail 'monotonic clock unavailable'
    [ "$lease_now" -lt "$lease_deadline" ] || fail 'previous supervisor has not exited'
    sleep 0.05
done
exec 8>&-

export NX300M_MOD_ROOT="$ROOT" NX_MOD_ROOT="$ROOT" NX_STATE_DIR="$STATE"
/bin/sh "$ROOT/service.sh" </dev/null >>"$STATE/supervisor.log" 2>&1 8>&- 9>&- &
supervisor_pid=$!
started_deadline=$(monotonic_cs) || fail 'monotonic clock unavailable'
started_deadline=$((started_deadline+START_TIMEOUT*100))
while :; do
    if [ -r "$PHASE" ]; then
        IFS= read -r phase < "$PHASE" || phase=
        if [ "$phase" = ready ] && record_alive; then
            # The replacement is confirmed only after the new daemon is ready;
            # an interruption before this point leaves the request pending.
            clear_replacement_marker
            consume_restart_receipt
            fn_note "start: daemon ready pid=$REC_PID"
            printf 'NX300M remote HTTP ready pid=%s listen=%s\n' "$REC_PID" "${NX_REMOTE_LISTEN:-127.0.0.1:8781}"
            exit 0
        fi
        [ "$phase" != failed ] || fail "remote startup failed; see $LOG"
    fi
    kill -0 "$supervisor_pid" 2>/dev/null || fail "supervisor exited; see $STATE/supervisor.log"
    started_now=$(monotonic_cs) || fail 'monotonic clock unavailable'
    [ "$started_now" -lt "$started_deadline" ] || break
    sleep 0.05
done
fail "startup deadline reached; inspect $LOG and run stop.sh before retrying"
