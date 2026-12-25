#!/bin/sh
# Reapply the explicitly saved high-ISO NR level once per service start.
# The preference file is the user's saved intent; the level counts as
# restored only when high-iso-nr-control.sh acknowledges it with an
# exact readback (bridge or RAM helper, never a marker alone). A manual
# choice made during the wait wins: the preference is re-read before
# every attempt. No preference file means nothing to restore (silent).
set -u
root=${NX300M_MOD_ROOT:-/mnt/mmc/nx300m-mod}
data=${NX300M_MOD_SOURCE_ROOT:-$root}
case $root:$data in /*:/*) ;; *) exit 64 ;; esac
if [ -n "${NX300M_MOD_SOURCE_ID:-}" ]; then
    [ "$(stat -c '%d:%i' "$data" 2>/dev/null)" = "$NX300M_MOD_SOURCE_ID" ] || exit 69
fi
pref=$data/.state/fw-highiso-nr
[ -f "$pref" ] && [ ! -L "$pref" ] || exit 0
control=$root/high-iso-nr-control.sh
[ -f "$control" ] && [ ! -L "$control" ] || exit 69
export NX300M_MOD_ROOT=$root
# Bounded wait for a live owner (bridge preload or RAM helper install
# in the already-running app; pure MFW never restarts the stock app).
# Only not-ready exits are retried (69 no owner yet, 75 bridge busy,
# 3 RAM admission while the app is still coming up);
# a readback mismatch or other refusal is final.
i=0
while [ "$i" -lt 120 ]; do
    [ -f "$pref" ] && [ ! -L "$pref" ] || exit 0
    IFS= read -r mode < "$pref" || exit 64
    case $mode in 0|1|2) ;; *) exit 64 ;; esac
    /bin/sh "$control" "$mode" >/dev/null 2>&1 && printf 'HIGH_ISO_NR restored level=%s\n' "$mode" && exit 0
    rc=$?
    [ "$rc" = 69 ] || [ "$rc" = 75 ] || [ "$rc" = 3 ] || exit "$rc"
    i=$((i + 1)); sleep 0.5
done
printf 'HIGH_ISO_NR restore failed; no live owner became ready\n' >&2
exit 69
