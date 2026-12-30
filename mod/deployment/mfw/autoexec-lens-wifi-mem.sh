#!/bin/sh
# Bounded Wi-Fi admission check. No color module or stock app restart.
#
# Wake-path cost control (2026-11-28):
# - The 2-byte patch lives in the camera process memory. A RAM suspend keeps
#   the process (same pid and starttime), so a sentinel keyed by both in
#   /tmp is enough to skip the whole worker: zero /proc/<pid>/mem reads and
#   zero card writes on an ordinary wake.
# - Without a sentinel the worker does one read-only `status` first and only
#   runs `apply` when the two bytes are still stock. `status`/`apply` already
#   report the final bytes and verification, so the old before/action/after
#   triple is gone.
# - Keep automatic diagnostics in RAM. Explicit requests retain card receipts.
PATH=/bin:/usr/bin:/sbin:/usr/sbin
export PATH
root=/mnt/mmc/nx300m-lens-debug
[ -d "$root" ] && [ ! -e "$root/DISABLED" ] || exit 0
umask 077
ram_tmp=$(CDPATH= cd -P /tmp && pwd -P) || exit 0
awk -v path="$ram_tmp" '
    $2=="/" || path==$2 || index(path,$2 "/")==1 {
        if(length($2)>best) {best=length($2); type=$3; options=$4}
    }
    END {exit !(type=="tmpfs" && options !~ /(^|,)noexec(,|$)/ && options ~ /(^|,)rw(,|$)/)}
' /proc/mounts || exit 0
base=$ram_tmp/nx300m-lens-wifi-mem
[ ! -L "$base" ] || exit 0
mkdir -p "$base" || exit 0
source_id=$(stat -c '%d:%i' "$root") || exit 0

# Identify the stock camera exactly as the tool does, but read only /proc
# metadata (comm, exe, stat). starttime is field 22 of /proc/<pid>/stat.
camera_pid=
for process in /proc/[0-9]*; do
    IFS= read -r camera_comm 2>/dev/null < "$process/comm" || continue
    [ "$camera_comm" = di-camera-app-n ] || continue
    executable=$(readlink "$process/exe" 2>/dev/null) || continue
    [ "$executable" = /usr/bin/di-camera-app-nx300 ] || continue
    camera_pid=${process##*/}
done
camera_start=
if [ -n "$camera_pid" ] && [ -r "/proc/$camera_pid/stat" ]; then
    IFS= read -r camera_stat < "/proc/$camera_pid/stat" || camera_stat=
    camera_fields=${camera_stat##*) }
    set -- $camera_fields
    [ "$#" -ge 20 ] && [ -n "${20:-}" ] && camera_start=${20}
fi
sentinel=$base/applied.${camera_pid:-none}.${camera_start:-none}
# A request is one-shot user intent and must win over an idempotent skip.
if [ -n "$camera_pid" ] && [ -n "$camera_start" ] && [ -e "$sentinel" ] && [ ! -r "$root/WIFI_MEM_REQUEST" ]; then
    exit 0
fi
for command in nice timeout cp cmp chmod stat awk mkdir rm sed; do
    command -v "$command" >/dev/null 2>&1 || exit 0
done
unset LD_PRELOAD LD_AUDIT LD_LIBRARY_PATH
worker='
    root=$1; base=$2; source_id=$3; run_id=$4; camera_pid=$5; camera_start=$6; log_root=$7
    for path in /proc/self/fd/*; do
        fd=${path##*/}
        case $fd in ""|*[!0-9]*|0|1|2) continue ;; esac
        eval "exec $fd>&-"
    done
    cd / || exit 1
    [ ! -L "$base" ] || exit 1
    # Serialize workers by fixed run id on a lock file; this invocation gets
    # its own working directory so a previous attempt (including a failed one
    # whose directory still exists) can never block a new restore.
    _lock_owned=0
    _lockdir=
    if command -v flock >/dev/null 2>&1; then
        eval "exec 9>\"$base/$run_id.lock\"" 2>/dev/null || exit 1
        flock 9 2>/dev/null || exit 1
    else
        _lockdir=$base/$run_id.lock.d
        mkdir "$_lockdir" 2>/dev/null || exit 0
        _lock_owned=1
    fi
    ram=
    _attempt=0
    while [ "$_attempt" -lt 20 ]; do
        if [ "$_attempt" = 0 ]; then _cand=$base/$run_id.$$; else _cand=$base/$run_id.$$.$_attempt; fi
        [ ! -L "$_cand" ] || exit 1
        if mkdir "$_cand" 2>/dev/null; then ram=$_cand; break; fi
        _attempt=$((_attempt + 1))
    done
    [ -n "$ram" ] || exit 1
    # Invalidate any complete marker from an earlier attempt with this fixed
    # run id before this attempt can overwrite the shared log directory.
    if [ "$(stat -c "%d:%i" "$root" 2>/dev/null)" = "$source_id" ] &&
       [ ! -L "$log_root/logs" ] && [ ! -L "$log_root/logs/$run_id" ]; then
        rm -f "$log_root/logs/$run_id/complete.txt" 2>/dev/null || :
    fi
    keep_log=0
    finish() {
        result=$?
        trap - 0
        printf "worker_exit=%s\n" "$result" >> "$ram/session.txt"
        if [ "$keep_log" -eq 1 ] || [ "$result" -ne 0 ]; then
            if [ "$(stat -c "%d:%i" "$root" 2>/dev/null)" = "$source_id" ] &&
               [ ! -L "$log_root/logs" ] && [ ! -L "$log_root/logs/$run_id" ] &&
               mkdir -p "$log_root/logs/$run_id"; then
                _log_rc=0
                destination=$log_root/logs/$run_id
                rm -f "$destination/complete.txt" 2>/dev/null || :
                for path in "$ram"/*.txt "$ram"/*.json "$ram"/*.log; do
                    [ -f "$path" ] || continue
                    target=$destination/${path##*/}
                    if [ -L "$target" ]; then _log_rc=1; break; fi
                    if ! { cp "$path" "$target" && cmp -s "$path" "$target"; }; then
                        _log_rc=1; break
                    fi
                done
                if [ "$_log_rc" = 0 ] && [ ! -L "$destination/complete.txt" ]; then
                    printf "worker_exit=%s\n" "$result" > "$destination/complete.txt"
                    printf "entry_version=wifi-mem-3\nstage=logged result=%s\n" "$result" > "$log_root/wifi-mem-entry.log" 2>/dev/null || :
                else
                    [ "$result" = 0 ] && result=1
                fi
            elif [ "$result" = 0 ]; then
                result=1
            fi
        fi
        rm -f "$ram"/* 2>/dev/null || :
        rmdir "$ram" 2>/dev/null || :
        if [ "$_lock_owned" = 1 ]; then rmdir "$_lockdir" 2>/dev/null || :; fi
        exit "$result"
    }
    trap finish 0
    exec >> "$ram/worker.log" 2>&1
    printf "run_id=%s\n" "$run_id" > "$ram/session.txt"
    cp "$root/manual-lens-wifi-mem.arm" "$ram/tool.arm" || exit 1
    cmp -s "$root/manual-lens-wifi-mem.arm" "$ram/tool.arm" || exit 1
    chmod 700 "$ram/tool.arm" || exit 1
    after_bytes() {
        sed -n "s/.*\"after\":\[\([0-9]*\),\([0-9]*\)\].*/\1 \2/p" "$1" | tail -n 1
    }
    action=status
    action_source=default
    request_seen=0
    if [ -r "$root/WIFI_MEM_REQUEST" ]; then
        request=
        IFS= read -r request < "$root/WIFI_MEM_REQUEST" || :
        case $request in
            "$run_id apply") action=apply ;;
            "$run_id restore") action=restore ;;
            *) printf "failure=request_mismatch\n" >> "$ram/session.txt"; exit 1 ;;
        esac
        action_source=request
        request_seen=1
        # Requests are one-shot. Only the explicit boot profile may reapply.
        [ "$(stat -c "%d:%i" "$root" 2>/dev/null)" = "$source_id" ] || exit 1
        rm "$root/WIFI_MEM_REQUEST" || exit 1
    else
        profile=
        if [ -r "$root/WIFI_MEM_PROFILE" ]; then
            IFS= read -r profile < "$root/WIFI_MEM_PROFILE" || :
            case $profile in
                manual-lens-wifi) action=apply; action_source=boot_profile ;;
                stock|"") : ;;
                *) printf "failure=unknown_boot_profile\n" >> "$ram/session.txt"; exit 1 ;;
            esac
        fi
        if [ "$action" = apply ]; then
            # Single read-only check: the tool reports the current bytes.
            timeout -t 8 "$ram/tool.arm" status > "$ram/status.json" 2> "$ram/status.stderr.txt"
            status_rc=$?
            printf "status_exit=%s\n" "$status_rc" >> "$ram/session.txt"
            state=unknown
            if [ "$status_rc" -eq 0 ]; then
                set -- $(after_bytes "$ram/status.json")
                if [ "$#" -eq 2 ]; then
                    if [ "$1" = 154 ] && [ "$2" = 234 ]; then state=applied; fi
                    if [ "$1" = 10 ] && [ "$2" = 10 ]; then state=stock; fi
                fi
            fi
            case $state in
                applied)
                    printf "result=already-applied\n" >> "$ram/session.txt"
                    printf "applied\n" > "$base/applied.${camera_pid}.${camera_start}"
                    exit 0 ;;
                stock) : ;;
                *) # status failed or returned an unknown pair: let apply preflight decide.
                   printf "state=unknown; trying apply\n" >> "$ram/session.txt" ;;
            esac
        fi
    fi
    printf "action=%s\naction_source=%s\n" "$action" "$action_source" >> "$ram/session.txt"
    timeout -t 8 "$ram/tool.arm" "$action" > "$ram/action.json" 2> "$ram/action.stderr.txt"
    result=$?
    printf "action_exit=%s\n" "$result" >> "$ram/session.txt"
    if [ "$result" -eq 0 ]; then
        set -- $(after_bytes "$ram/action.json")
        if [ "$action" = status ]; then
            # Read-only probe confirmed; do not create a card log for it.
            exit 0
        fi
        if [ "$#" -eq 2 ] && { { [ "$action" = apply ] && [ "$1" = 154 ] && [ "$2" = 234 ]; } ||
                             { [ "$action" = restore ] && [ "$1" = 10 ] && [ "$2" = 10 ]; } }; then
            keep_log=1
            if [ "$action" = apply ]; then
                printf "applied\n" > "$base/applied.${camera_pid}.${camera_start}"
            elif [ "$action" = restore ]; then
                rm -f "$base"/applied.* 2>/dev/null || :
            fi
            exit 0
        fi
        printf "failure=final_bytes_mismatch\n" >> "$ram/session.txt"
        exit 1
    fi
    exit "$result"
'
run_id=
IFS= read -r run_id < "$root/WIFI_MEM_RUN_ID" || :
case $run_id in ''|*[!0-9A-Za-z-]*) exit 0 ;; esac
[ "${#run_id}" -le 64 ] || exit 0
log_root=$base
[ ! -r "$root/WIFI_MEM_REQUEST" ] || log_root=$root
# Invalidate the previous attempt's completion marker before handing off to
# the asynchronous worker, so an observer of this fixed run id never reads a
# stale result as the new attempt's outcome.
if [ "$(stat -c '%d:%i' "$root" 2>/dev/null)" = "$source_id" ] &&
   [ ! -L "$log_root/logs" ] && [ ! -L "$log_root/logs/$run_id" ]; then
    rm -f "$log_root/logs/$run_id/complete.txt" 2>/dev/null || :
fi
nice -n 19 /bin/sh -c "$worker" sh "$root" "$base" "$source_id" "$run_id" "$camera_pid" "$camera_start" "$log_root" </dev/null >/dev/null 2>&1 &
exit 0
