#!/bin/sh
. "${NX300M_MOD_ROOT:-${NX_MOD_ROOT:-/mnt/mmc/nx300m-mod}}/common.sh"
replacement_active() {
    [ -f "$STATE/service-replacing" ] && [ ! -L "$STATE/service-replacing" ] || return 1
    rep_boot=
    IFS= read -r rep_boot < "$STATE/service-replacing" || :
    [ "$rep_boot" = "$BOOT_ID" ]
}
exec 8>"$STATE/service.lock" || exit 1
flock -n 8 || exit 1
stopping=0
restarts=0
ready_at=0
if [ -r "$STATE/supervisor.restarts" ]; then
    IFS= read -r restarts < "$STATE/supervisor.restarts" || restarts=0
fi
case $restarts in ''|*[!0-9]*) restarts=0 ;; esac
fn_note "supervisor begin root=$ROOT restarts=$restarts"
root_identity=$(stat -c '%d:%i' "$ROOT") || exit 1
# Capture the precise file before fork, so a root rename during exec does not
# prevent identifying the child that actually loaded this inode.
OWN_EXE_ID=$(stat -L -c '%d:%i' "$REMOTE") || exit 1
OWN_PID=0; OWN_START=0
cleanup() {
    trap - EXIT HUP INT TERM
    if [ "$OWN_PID" -gt 1 ]; then
        if ! stop_identity "$OWN_PID" "$OWN_START" "$BOOT_ID" "$REMOTE" "$OWN_EXE_ID"; then
            printf 'NX300M: owned remote did not stop after TERM pid=%s\n' "$OWN_PID" >&2
            return 1
        fi
        # A child with an unrecognised executable must not be signalled or waited
        # on indefinitely. Normally it has exited or stop_identity reaped it.
        if process_start "$OWN_PID" >/dev/null 2>&1; then
            printf 'NX300M: child identity changed; PID record retained pid=%s\n' "$OWN_PID" >&2
            return 1
        fi
        wait "$OWN_PID" 2>/dev/null || :
        remove_own_record
    fi
}
trap cleanup EXIT
trap 'stopping=1' HUP INT TERM
printf 'starting\n' > "$PHASE" || exit 1
export DISPLAY=${DISPLAY:-:0}
fn_note "supervisor: spawning daemon exe=$REMOTE display=${DISPLAY:-:0}"
NX_REMOTE_READY_FILE="$PHASE" "$REMOTE" --listen "${NX_REMOTE_LISTEN:-127.0.0.1:8781}" \
    --web-root "$ROOT/web_root" --media-root "${NX_MEDIA_ROOT:-/mnt/mmc/DCIM}" \
    --quickshare-binary "$QUICKSHARE" </dev/null >"$LOG" 2>&1 8>&- 9>&- &
OWN_PID=$!
fn_note "supervisor: daemon forked pid=$OWN_PID"
identity_deadline=$(monotonic_cs) || exit 1
identity_deadline=$((identity_deadline+START_TIMEOUT*100))
while :; do
    [ "$stopping" -eq 0 ] || break
    OWN_START=$(process_start "$OWN_PID") || break
    if identity_alive "$OWN_PID" "$OWN_START" "$BOOT_ID" "$REMOTE" "$OWN_EXE_ID"; then
        printf '%s\n%s\n%s\n%s\n%s\n' "$OWN_PID" "$OWN_START" "$BOOT_ID" "$REMOTE" "$OWN_EXE_ID" > "$PIDFILE.tmp" || exit 1
        mv "$PIDFILE.tmp" "$PIDFILE" || exit 1
        break
    fi
    identity_now=$(monotonic_cs) || exit 1
    [ "$identity_now" -lt "$identity_deadline" ] || break
    sleep 0.05
done
if [ "$stopping" -ne 0 ]; then
    fn_note "supervisor: stop requested during startup pid=$OWN_PID"
    exit 0
fi
if [ -z "$OWN_EXE_ID" ] || ! identity_alive "$OWN_PID" "$OWN_START" "$BOOT_ID" "$REMOTE" "$OWN_EXE_ID"; then
    fn_note "supervisor: daemon died before identity record pid=$OWN_PID"
    printf 'failed\n' > "$PHASE"
    exit 1
fi
ready_deadline=$(monotonic_cs) || exit 1
ready_check=$ready_deadline
ready_deadline=$((ready_deadline+START_TIMEOUT*100))
while kill -0 "$OWN_PID" 2>/dev/null; do
    [ "$stopping" -eq 0 ] || break
    phase=
    IFS= read -r phase < "$PHASE" || :
    if [ "$phase" = ready ]; then
        root_present && identity_alive "$OWN_PID" "$OWN_START" "$BOOT_ID" "$REMOTE" "$OWN_EXE_ID" || break
        ready_at=$(monotonic_cs) || ready_at=0
        fn_note "supervisor: daemon ready pid=$OWN_PID"
        break
    fi
    ready_now=$(monotonic_cs) || exit 1
    if [ "$ready_now" -ge "$ready_deadline" ]; then
        fn_note "supervisor: daemon not ready within ${START_TIMEOUT}s pid=$OWN_PID"
        printf 'failed\n' > "$PHASE"
        exit 1
    fi
    # Poll the RAM notification quickly; expensive root/executable checks stay
    # at one-second intervals and run again before readiness is accepted.
    if [ "$ready_now" -ge "$ready_check" ]; then
        root_present && identity_alive "$OWN_PID" "$OWN_START" "$BOOT_ID" "$REMOTE" "$OWN_EXE_ID" || break
        ready_check=$((ready_now+100))
    fi
    sleep 0.05
done
while [ "$stopping" -eq 0 ] &&
      identity_alive "$OWN_PID" "$OWN_START" "$BOOT_ID" "$REMOTE" "$OWN_EXE_ID"; do
    if ! root_present; then
        fn_note "supervisor: runtime root changed; stopping daemon pid=$OWN_PID"
        break
    fi
    sleep 1
done
# The daemon is the only process that serves the panel and HTTP API. If it
# exits without a stop request and the verified runtime root is still present,
# re-enter the normal start path instead of leaving the camera without a
# service until the next power cycle. start.sh reaps the stale PID record and
# re-acquires the service lock after fd 8 is closed below.
# A start that never reached ready must fail instead of falling into the
# crash-restart path: start.sh may already have timed out and released
# operation.lock, so a re-exec would start the service behind its back.
if [ "$stopping" -eq 0 ] && [ "$ready_at" -eq 0 ] && [ ! -e "$STOP_REQUEST" ] &&
   ! replacement_active; then
    fn_note "supervisor: daemon exited before ready pid=$OWN_PID"
    printf 'failed\n' > "$PHASE"
    exit 1
fi
if [ "$stopping" -eq 0 ] && root_present && [ ! -e "$STOP_REQUEST" ] &&
   ! replacement_active &&
   ! identity_alive "$OWN_PID" "$OWN_START" "$BOOT_ID" "$REMOTE" "$OWN_EXE_ID"; then
    now=$(monotonic_cs) || now=0
    if [ "$ready_at" -gt 0 ] && [ "$now" -gt $((ready_at+30000)) ]; then
        restarts=0
    fi
    if [ "$restarts" -lt 5 ]; then
        restarts=$((restarts+1))
        printf '%s\n' "$restarts" > "$STATE/supervisor.restarts" 2>/dev/null || :
        fn_note "supervisor: daemon exited unexpectedly pid=$OWN_PID; restart $restarts/5"
        exec 8>&-
        exec /bin/sh "$ROOT/start.sh"
    fi
    fn_note "supervisor: daemon exited; restart limit reached pid=$OWN_PID"
fi
fn_note "supervisor exit root_present=$(root_present && echo yes || echo no) stop_request=$([ -e "$STOP_REQUEST" ] && echo yes || echo no) stopping=$stopping pid=$OWN_PID restarts=$restarts"
