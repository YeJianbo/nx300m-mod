#!/bin/sh
# Reapply the explicitly saved Auto ISO ceiling once per service
# start. With no saved preference nothing is installed and the stock
# ceiling is untouched; a saved value (including a stock 3200/6400)
# is replayed through the acknowledged control client, which picks
# the exposure preload bridge when loaded and the pure-MFW RAM blob
# otherwise.
set -u
root=${NX300M_MOD_ROOT:-/mnt/mmc/nx300m-mod}
data=${NX300M_MOD_SOURCE_ROOT:-$root}
case $root:$data in /*:/*) ;; *) exit 64 ;; esac
if [ -n "${NX300M_MOD_SOURCE_ID:-}" ]; then
    [ "$(stat -c '%d:%i' "$data" 2>/dev/null)" = "$NX300M_MOD_SOURCE_ID" ] || exit 69
fi
pref=$data/.state/fw-auto-iso-max
[ -f "$pref" ] && [ ! -L "$pref" ] || exit 0
control=$root/auto-iso-control.sh
[ -f "$control" ] && [ ! -L "$control" ] || exit 69
# Bounded wait for a live owner (the camera may still be starting).
# The preference is re-read before every attempt so a manual choice
# made during the wait wins over the value captured at entry. Admission
# failure (3) may already have stopped camera threads. Do not replay that
# transaction at the owner-discovery polling rate for a whole minute.
i=0
admissions=0
while [ "$i" -lt 120 ]; do
    [ -f "$pref" ] && [ ! -L "$pref" ] || exit 0
    IFS= read -r mode < "$pref" || exit 64
    case $mode in 3200|6400|12800|25600) ;; *) exit 64 ;; esac
    rc=0
    /bin/sh "$control" "$mode" >/dev/null || rc=$?
    case $rc in
        0) printf 'AUTO_ISO restored ceiling=%s\n' "$mode"; exit 0 ;;
        3)
            admissions=$((admissions+1))
            [ "$admissions" -lt 3 ] || exit 3
            sleep "$admissions" ;;
        69|75) sleep 0.5 ;;
        *) exit "$rc" ;;
    esac
    i=$((i + 1))
done
printf 'AUTO_ISO restore failed; bridge never became ready\n' >&2
exit 69
