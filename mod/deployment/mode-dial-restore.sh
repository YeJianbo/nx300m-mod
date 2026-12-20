#!/bin/sh
# Finite X11-only restore; no exposure API, camera restart or firmware writes.
set -u
root=${NX300M_MOD_ROOT:-/mnt/mmc/nx300m-mod}
data=${NX300M_MOD_SOURCE_ROOT:-$root}
case $root:$data in /*:/*) ;; *) exit 64 ;; esac
if [ -n "${NX300M_MOD_SOURCE_ID:-}" ]; then
    [ "$(stat -c '%d:%i' "$data" 2>/dev/null)" = "$NX300M_MOD_SOURCE_ID" ] || exit 69
fi
helper=$root/bin/mode_dial_x11.arm
[ -f "$helper" ] && [ ! -L "$helper" ] && [ -x "$helper" ] || exit 69
boot=0
pref=$data/.state/dial-boot
if [ -f "$pref" ] && [ ! -L "$pref" ]; then
    IFS= read -r boot < "$pref" || exit 64
fi
case $boot in
    0) pref=$data/.state/fw-mode-lock
       [ -f "$pref" ] && [ ! -L "$pref" ] || exit 0
       IFS= read -r value < "$pref" || exit 64
       case $value in 0) request=off ;; 1) request=on ;; *) exit 64 ;; esac ;;
    1) request=off ;;
    2) request=on ;;
    *) exit 64 ;;
esac
# A preview backend marker alone does not mean the stock dial was read.
if [ -n "${NX_DIAL_BOOT_OWNER:-}" ]; then
    pending=$NX_STATE_DIR/dial-boot.pending
    i=0
    until "$root/bin/lut_engine.arm" liveview-ready >/dev/null 2>&1; do
        [ -f "$pending" ] && [ "$i" -lt 30 ] || exit 0
        i=$((i+1)); sleep 1
    done
    exec 8>"$NX_STATE_DIR/dial-boot.lock"
    flock -x 8 || exit 69
    [ -f "$pending" ] && IFS= read -r owner < "$pending" && [ "$owner" = "$NX_DIAL_BOOT_OWNER" ] || exit 0
    rm -f "$pending" || exit 69
fi
i=0
while [ "$i" -lt 5 ]; do
    if actual=$("$helper" "$request"); then
        printf 'MODE_DIAL_X11 restored request=%s actual=%s\n' "$request" "$actual"
        exit 0
    fi
    i=$((i+1)); sleep 0.2
done
printf 'MODE_DIAL_X11 restore failed; camera and AE unchanged\n' >&2
exit 69
