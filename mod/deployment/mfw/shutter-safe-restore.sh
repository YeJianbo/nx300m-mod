#!/bin/sh
# Reapply the explicitly saved safe-shutter selection once per service
# start. The bridge itself powers on off; a saved value (including an
# explicit 0) is replayed through the acknowledged control client.
set -u
root=${NX300M_MOD_ROOT:-/mnt/mmc/nx300m-mod}
data=${NX300M_MOD_SOURCE_ROOT:-$root}
case $root:$data in /*:/*) ;; *) exit 64 ;; esac
if [ -n "${NX300M_MOD_SOURCE_ID:-}" ]; then
    [ "$(stat -c '%d:%i' "$data" 2>/dev/null)" = "$NX300M_MOD_SOURCE_ID" ] || exit 69
fi
pref=$data/.state/fw-shutter-safe
[ -f "$pref" ] && [ ! -L "$pref" ] || exit 0
control=$root/shutter-safe-control.sh
[ -f "$control" ] && [ ! -L "$control" ] || exit 69
# Bounded wait for a live owner (the camera may still be starting).
# The preference is re-read before every attempt so a manual choice
# made during the wait wins over the value captured at entry. Only
# the not-ready exits (69 bridge absent, 3 RAM admission while the
# app is still coming up, 75 bridge busy) are retried; a real refusal
# is final and the bounded loop still ends after about a minute.
i=0
while [ "$i" -lt 120 ]; do
    [ -f "$pref" ] && [ ! -L "$pref" ] || exit 0
    IFS= read -r mode < "$pref" || exit 64
    case $mode in 0|1|2|3|4|5) ;; *) exit 64 ;; esac
    /bin/sh "$control" "$mode" >/dev/null 2>&1 && printf 'SHUTTER_SAFE restored selection=%s\n' "$mode" && exit 0
    rc=$?
    [ "$rc" = 69 ] || [ "$rc" = 3 ] || [ "$rc" = 75 ] || exit "$rc"
    i=$((i + 1)); sleep 0.5
done
printf 'SHUTTER_SAFE restore failed; bridge never became ready\n' >&2
exit 69
