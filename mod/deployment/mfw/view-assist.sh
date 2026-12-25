#!/bin/sh
# View-assist overlay control (V01-V05): start/stop/sync the resident
# view_assist.arm daemon from the saved .state/view-* preferences.
# A preference is the user's intent; this script is the only thing that
# turns intent into a running process, and it runs before the panel's
# media lease lock is taken (RAM state only, like body-status).
set -u
. "${NX300M_MOD_ROOT:-/mnt/mmc/nx300m-mod}/common.sh"
action=${1:-sync}
case $action in sync|start|stop|status) ;; *) exit 64 ;; esac
BIN=$ROOT/bin/view_assist.arm
PIDFILE=$STATE/view-assist.pid
LOG=$STATE/view-assist.log
DATA=${NX300M_MOD_SOURCE_ROOT:-$ROOT}
case $DATA in /*) ;; *) fail 'source root must be absolute' ;; esac
exec 8>"$STATE/view-assist.lock" || fail 'cannot open view-assist lock'
flock -x 8 || fail 'cannot acquire view-assist lock'

read_pref() {
    value=0
    if [ -f "$DATA/.state/$1" ] && [ ! -L "$DATA/.state/$1" ]; then
        IFS= read -r value < "$DATA/.state/$1" || value=0
    fi
    case $value in 0|1|2) ;; *) value=0 ;; esac
    printf '%s\n' "$value"
}
any_on() {
    for name in view-grid view-mask view-zebra view-hist view-center view-pip view-ghost; do
        [ "$(read_pref "$name")" != 0 ] && return 0
    done
    return 1
}
running_pid() {
    [ -f "$PIDFILE" ] && [ ! -L "$PIDFILE" ] || return 1
    pid=
    IFS= read -r pid < "$PIDFILE" || return 1
    case $pid in ''|*[!0-9]*) return 1 ;; esac
    [ "$(readlink "/proc/$pid/exe" 2>/dev/null)" = "$BIN" ] || return 1
    printf '%s\n' "$pid"
}
stop_daemon() {
    pid=$(running_pid) || { rm -f "$PIDFILE"; return 0; }
    kill -TERM "$pid" 2>/dev/null || :
    deadline=$(monotonic_cs); deadline=$((deadline+200))
    while [ "$(readlink "/proc/$pid/exe" 2>/dev/null)" = "$BIN" ]; do
        [ "$(monotonic_cs)" -lt "$deadline" ] || break
        sleep 0.05
    done
    rm -f "$PIDFILE"
}
start_daemon() {
    [ -f "$BIN" ] && [ ! -L "$BIN" ] && [ -x "$BIN" ] || fail '取景叠层程序不可用'
    # Fully detached fds: the panel waits on its child pipes, so the daemon
    # must not inherit stdout/stderr (or any lock fd) from this script.
    setsid "$BIN" "$DATA" </dev/null >>"$LOG" 2>&1 8>&- &
    printf '%s\n' "$!" > "$PIDFILE" || fail '取景叠层状态写入失败'
    printf '取景辅助已启动\n'
}
case $action in
    stop)
        stop_daemon
        printf '取景辅助已关闭\n' ;;
    status)
        printf '网格：%s\n' "$(read_pref view-grid)"
        printf '遮幅：%s\n' "$(read_pref view-mask)"
        printf '斑马纹：%s\n' "$(read_pref view-zebra)"
        printf '直方图：%s\n' "$(read_pref view-hist)"
        printf '中心读数：%s\n' "$(read_pref view-center)"
        printf '画中画：%s\n' "$(read_pref view-pip)"
        printf '鬼影：%s\n' "$(read_pref view-ghost)"
        if pid=$(running_pid); then printf '进程：运行中 (PID %s)\n' "$pid";
        else printf '进程：未运行\n'; fi ;;
    start|sync)
        if [ -f "$ROOT/VIEW_ASSIST_DISABLED" ]; then
            stop_daemon
            printf '取景辅助已停用\n'
            exit 0
        fi
        if ! any_on; then
            stop_daemon
            printf '取景辅助已关闭（全部关闭）\n'
            exit 0
        fi
        if pid=$(running_pid); then
            # The daemon re-reads preferences on change; a sync while it is
            # alive is a no-op, never a second copy.
            printf '取景辅助已同步\n'
        else
            rm -f "$PIDFILE"
            start_daemon
        fi ;;
esac
