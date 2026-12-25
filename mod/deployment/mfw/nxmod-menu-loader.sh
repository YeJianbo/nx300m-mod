#!/bin/sh
# Pure-RAM NXMOD menu registration. The loader attaches to the running stock
# camera and patches only its Settings table/handler; nothing on the firmware
# partition is read or written. It is safe to run more than once.
set -eu
set -f
umask 077
. "${NX300M_MOD_ROOT:-/mnt/mmc/nx300m-mod}/common.sh"
loader=$ROOT/bin/settings_runtime.arm
log=$STATE/nxmod-menu-loader.log
status=$STATE/nxmod-menu-status

[ ! -e "$ROOT/DISABLED" ] || exit 0
[ ! -e "${NX300M_MOD_SOURCE_ROOT:-$ROOT}/DISABLED" ] || exit 0
rm -f "$status" 2>/dev/null || :
[ -x "$loader" ] || { fn_note 'nxmod menu loader: settings runtime missing'; exit 69; }

camera_ready() {
    # The script keeps set -f for the rest of its path handling; this read-only
    # scan needs /proc/[0-9]* expansion, so restore noglob on every return.
    set +f
    for process in /proc/[0-9]*; do
        IFS= read -r comm 2>/dev/null < "$process/comm" || continue
        [ "$comm" = di-camera-app-n ] || continue
        executable=$(readlink "$process/exe" 2>/dev/null) || continue
        case $executable in
            /usr/bin/di-camera-app-nx300|*/usr/bin/di-camera-app-nx300) set -f; return 0 ;;
        esac
    done
    set -f
    return 1
}

# The MFW entry can run before the camera has created its window. Wait a
# bounded time; never hold the boot chain open beyond this loop.
attempt=0
while ! camera_ready; do
    attempt=$((attempt + 1))
    [ "$attempt" -lt 40 ] || {
        printf 'not-ready attempts=%s\n' "$attempt" > "$status" 2>/dev/null || :
        fn_note 'nxmod menu loader: camera not ready'
        exit 69
    }
    sleep 0.5 2>/dev/null || sleep 1
done

rc=0
: > "$log"
# Explicit menu entry only. The ordinary --power-only/full installs must not
# be reused as an implicit menu write.
"$loader" --menu-install >> "$log" 2>&1 || rc=$?
status_rc=0
status_line=$("$loader" --menu-status 2>> "$log") || status_rc=$?
printf '%s\n' "$status_line" >> "$log"
case $status_line in
    pid=*" start="*" menu=1")
        printf '%s\n' "$status_line" > "$status" 2>/dev/null || :
        fn_note "nxmod menu loader: stock Settings row ready ($status_line)"
        exit 0
        ;;
esac
printf 'failed install_rc=%s status_rc=%s %s\n' "$rc" "$status_rc" "$status_line" > "$status" 2>/dev/null || :
fn_note "nxmod menu loader: failed install_rc=$rc status_rc=$status_rc; stock Settings remains usable"
[ "$rc" -ne 0 ] && exit "$rc"
exit 1
