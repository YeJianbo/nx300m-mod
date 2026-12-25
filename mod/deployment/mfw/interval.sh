#!/bin/sh
# I02 in-camera intervalometer + I03 B-gate timer (standalone, no phone).
#
# Duty cycle comes from the on-camera shutter helper (interval_shutter):
# S1 (Super_L) down -> AF wait -> S2 (Super_R) down -> S2 up -> S1 up.
# Delivery by XTest is logged as delivered, never as saved. A shot counts
# as saved only when the same valid photo path (JPEG/SRW, temp/hidden
# files excluded) is seen with the same positive integer size on two
# consecutive polls and the camera body is idle (status ok, ui=1, busy
# bit clear, not recording, preview ok, no key held).
# Before slot 1 the daemon waits (bounded, stoppable, screen lit)
# for a genuinely idle viewfinder with correct stock focus and no
# held key, because the MOD panel returns focus only after `start`
# succeeds; that wait never consumes slot 1. Slots then run on a
# fixed grid anchored at the first due time after readiness: a slot
# missed because the camera was busy is skipped and logged, never
# burst-caught-up.
# Card-full (df), low battery (Capacity digit, never a percent), unknown
# status, user stop, signals, and every error path release the synthetic
# shutter edges (S2 then S1) and the I01 power lease via cleanup traps.
#
# All relative timing (slot grid, settle window, readiness wait, lease
# renewals, bulb hold, bounded waits) runs on monotonic centiseconds
# from /proc/uptime. Wall epoch is kept only for outward status fields
# (next_due/updated), the lease expires= mirror, log timestamps and the
# pt tick, so a phone time sync between shots can neither skip/burst a
# slot, stall the grid, reap a lease early, nor shorten/extend a bulb.
#
# B-gate (I03): holding S1+S2 for a timed exposure cannot be confirmed on
# stock firmware from this tree (StopCapture semantics in Bulb unverified,
# docs/CAPTURE_TASKS.md). The `bulb` command therefore refuses on camera
# (exit 77, presses nothing) unless the structured evidence file
# $STATE/interval/bulb.verified passes bulb_evidence_ok,
# so no fake B-gate is exposed in menus. With NX_INTERVAL_MOCK=1 it runs
# fully against the mock helper for simulation. Held duration is measured
# and logged; cancel file / TERM / timeout all release S2 then S1.
# Only one bulb may run (flock claim); the cancel file names the live
# bulb session (pid:start:boot) and a cancel for a dead/foreign session
# never cancels a successor. The power lease must be acquired before
# pressing and renewed during the hold (renewal failure exits).
# A detached watcher bound to this bulb's exact identity is spawned and
# verified before any press; if this process dies without cleanup
# (SIGKILL included) the watcher retries this session's release-all
# (S2 then S1, bounded) and reports failure honestly, never touching
# another owner's keys or a successor's session records.
#
# Config file (key=value lines, written by the future menu/panel action):
#   interval=10        seconds between slots, integer >=1 (required)
#   count=30           total slots; 0 = until stop/card-full/low-battery
#   delay=0            seconds before the first slot
#   lcd=keep|off       keep (default) = panel light stays on; off =
#                      panel light only via helper lcd (never DP/power)
#                      and falls back to keep with a logged reason otherwise
#   af_wait_ms=350     S1 hold before S2
#   settle_timeout=30  seconds to confirm a shot file before "unconfirmed"
#   min_battery=1      stop before a shot when Capacity digit < this
#                      (digit semantics only; unknown digit never stops)
#   media_root=/mnt/mmc/DCIM
#   helper=<path>      default $ROOT/bin/interval_shutter.arm
#
# Commands: start <config> | stop | status | run <config> (internal)
#           bulb <seconds> | bulb-cancel
# State: $NX_INTERVAL_STATE (default $ROOT/.state/interval):
#   daemon.pid status.txt config interval.log bulb.verified(optional marker)
# Runtime: $NX_INTERVAL_RUNTIME (default /var/run/nx300m-interval, shared
# with interval_power.sh leases; stop-request stop flag lives there).
# Exit codes: 0 ok, 64 usage, 65 config rejected, 69 unavailable,
#             77 bulb not verified on this system.
set -u
umask 077

SELF=$0
case $SELF in /*) ;; *) SELF="$(pwd)/$SELF" ;; esac
ROOT=${NX300M_MOD_ROOT:-/mnt/mmc/nx300m-mod}
STATE=${NX_INTERVAL_STATE:-$ROOT/.state/interval}
RT=${NX_INTERVAL_RUNTIME:-/var/run/nx300m-interval}
POWER="$ROOT/mfw-interval-power.sh"
[ -f "$POWER" ] || POWER="$(dirname "$SELF")/interval_power.sh"
HELPER_DEFAULT="$ROOT/bin/interval_shutter.arm"
MEDIA_DEFAULT=/mnt/mmc/DCIM
BATTERY_FILE=${NX_INTERVAL_BATTERY_FILE:-/var/run/memory/Battery/Capacity}
MIN_FREE_KB=${NX_INTERVAL_MIN_FREE_KB:-16384}
export DISPLAY=${DISPLAY:-:0}

now_epoch() { date +%s; }
mono_cs() {
    # Centiseconds from /proc/uptime: immune to wall-clock sync jumps.
    # Degraded fallback (no /proc/uptime): epoch centiseconds so relative
    # deadlines still advance; only used where no monotonic source exists.
    _s= _f= _r=
    if IFS='. ' read -r _s _f _r < /proc/uptime 2>/dev/null; then
        case $_s in *[!0-9]*|'') ;; *)
            case $_f in *[!0-9]*) _f=0 ;; esac
            while [ "${#_f}" -gt 2 ]; do _f=${_f%?}; done
            while [ "${#_f}" -lt 2 ]; do _f=${_f}0; done
            # 1$_f-100 (not bare _f): a leading-zero fraction like 08
            # would be parsed as octal by ash/dash arithmetic.
            printf '%s\n' "$((_s * 100 + 1$_f - 100))"
            return
            ;;
        esac
    fi
    printf '%s\n' "$(( $(now_epoch) * 100 ))"
}
boot_id() {
    _b=
    IFS= read -r _b < /proc/sys/kernel/random/boot_id 2>/dev/null || _b=unknown
    printf '%s\n' "${_b:-unknown}"
}
proc_start() {
    [ -n "$1" ] && [ "$1" != 0 ] || return 0
    _line=
    IFS= read -r _line 2>/dev/null < "/proc/$1/stat" || return 0
    _rest=${_line##*) }
    set -- $_rest
    [ "$#" -ge 20 ] || return 0
    shift 19
    printf '%s\n' "$1"
}
mkdir -p "$STATE" "$RT" 2>/dev/null || exit 69
PIDFILE="$STATE/daemon.pid"
STATUSF="$STATE/status.txt"
LOGF="$STATE/interval.log"
log() {
    printf '%s %s\n' "$(date '+%Y-%m-%dT%H:%M:%S' 2>/dev/null || echo epoch-$(now_epoch))" "$*" >> "$LOGF" 2>/dev/null || :
}
state_write() {
    # Same exFAT-safe pattern as panel-actions.sh: unlink target before mv.
    _tmp="$STATUSF.tmp.$$"
    printf '%s\n' "$1" > "$_tmp" 2>/dev/null || return 1
    rm -f "$STATUSF" 2>/dev/null || :
    mv "$_tmp" "$STATUSF" 2>/dev/null || { rm -f "$_tmp"; return 1; }
}
daemon_identity_ok() {
    # $1=pid $2=start $3=boot ; true iff pidfile still describes a live us.
    [ -n "$1" ] && [ -n "$2" ] && [ "$3" = "$(boot_id)" ] || return 1
    kill -0 "$1" 2>/dev/null || return 1
    [ "$(proc_start "$1")" = "$2" ]
}
daemon_identity_state() {
    # $1=pid $2=start $3=boot. rc 0: verified live match. rc 1: provably
    # dead or replaced (no such process, different boot, or
    # different start ticks for a live pid). rc 2: a process appears alive
    # (kill -0 succeeds) but start/boot cannot currently be verified
    # (/proc read failed, empty/short stat, unreadable/unknown boot).
    # Takeover and watcher-exit decisions must treat rc 2 as "still
    # there": a transient /proc failure is not proof of death.
    _dis_pid=${1:-}
    _dis_start=${2:-}
    _dis_boot=${3:-}
    case $_dis_pid in ''|*[!0-9]*|0) return 1 ;; esac
    _dis_boot_bad=0
    _dis_curboot=
    if IFS= read -r _dis_curboot < /proc/sys/kernel/random/boot_id 2>/dev/null && [ -n "$_dis_curboot" ]; then
        if [ -n "$_dis_boot" ] && [ "$_dis_boot" != unknown ] && [ "$_dis_curboot" != unknown ] && [ "$_dis_curboot" != "$_dis_boot" ]; then
            return 1
        fi
        if [ -z "$_dis_boot" ] || [ "$_dis_boot" = unknown ] || [ "$_dis_curboot" = unknown ]; then
            _dis_boot_bad=1
        fi
    else
        _dis_boot_bad=1
    fi
    if ! kill -0 "$_dis_pid" 2>/dev/null; then
        [ -e "/proc/$_dis_pid/stat" ] && return 2
        return 1
    fi
    [ "$_dis_boot_bad" = 0 ] || return 2
    _dis_curstart=$(proc_start "$_dis_pid")
    [ -n "$_dis_curstart" ] || return 2
    [ -n "$_dis_start" ] || return 2
    [ "$_dis_curstart" = "$_dis_start" ]
}
read_pidfile() {
    _pid= _start= _boot=
    [ -f "$PIDFILE" ] || return 1
    while IFS='=' read -r _k _v; do
        case $_k in
            pid) _pid=$_v ;;
            start) _start=$_v ;;
            boot_id) _boot=$_v ;;
        esac
    done < "$PIDFILE"
    [ -n "$_pid" ] || return 1
    printf '%s %s %s\n' "$_pid" "$_start" "$_boot"
}
power_call() {
    # Sourced-free sibling call; NX_INTERVAL_NO_ARM carries the mock gate.
    /bin/sh "$POWER" "$@" >/dev/null 2>&1
}
battery_level() {
    # Stock Capacity record: exactly 17 bytes, digit at byte 16
    # (mod/metol/remote/status_values.h). Prints -1 when unknown.
    [ -f "$BATTERY_FILE" ] || { printf '%s\n' -1; return; }
    _size=$(wc -c < "$BATTERY_FILE" 2>/dev/null || echo 0)
    [ "$_size" = 17 ] || { printf '%s\n' -1; return; }
    _d=$(dd bs=1 skip=16 count=1 2>/dev/null < "$BATTERY_FILE" || echo -1)
    case $_d in [0-9]) printf '%s\n' "$_d" ;; *) printf '%s\n' -1 ;; esac
}
card_free_ok() {
    # $1 media root. Unknown (no df/line) is not treated as full.
    _avail=$(df -k "$1" 2>/dev/null | awk 'NR==2 {print $4}')
    case ${_avail:-} in *[!0-9]*|'') return 0 ;; esac
    [ "$_avail" -ge "$MIN_FREE_KB" ]
}
media_filter_photos() {
    # Valid still-photo file names from newline paths on stdin. Regular
    # files come from find; here drop hidden names and anything that is
    # not JPEG/RAW, so temp/partial files (.tmp/.part/other) never count.
    awk '
        {
            base = $0
            sub(/^.*\//, "", base)
            if (base == "" || base ~ /^\./) next
            low = tolower(base)
            if (low !~ /\.(jpg|jpeg|srw)$/) next
            print $0
        }'
}
media_is_photo_path() {
    # $1 path: same filename rule as media_filter_photos.
    _ipb=${1##*/}
    case $_ipb in ''|.*) return 1 ;; esac
    case $_ipb in
        *.[Jj][Pp][Gg]|*.[Jj][Pp][Ee][Gg]|*.[Ss][Rr][Ww]) return 0 ;;
    esac
    return 1
}
media_dir_photos() {
    # $1 directory: valid photo regular files directly inside it, in
    # find order (no recursion below the directory, no sort).
    [ -d "$1" ] || return 0
    find "$1" -maxdepth 1 -type f 2>/dev/null | media_filter_photos
}
media_capture_dir() {
    # $1 directory $2 output file: atomically capture the valid photo
    # paths directly in $1. Fails closed with nonzero on scan/filter/
    # write/mv failure so callers never treat a partial/empty baseline
    # as proof that files are new. Existing output is replaced only on
    # complete success.
    _cdir=$1
    _cout=$2
    _craw="$_cout.raw.$$"
    _ctmp="$_cout.tmp.$$"
    [ -d "$_cdir" ] || return 1
    [ -d "$_cout" ] && return 1
    rm -f "$_craw" "$_ctmp" 2>/dev/null || :
    if ! find "$_cdir" -maxdepth 1 -type f 2>/dev/null > "$_craw"; then
        rm -f "$_craw" "$_ctmp" 2>/dev/null || :
        return 1
    fi
    if ! media_filter_photos < "$_craw" > "$_ctmp"; then
        rm -f "$_craw" "$_ctmp" 2>/dev/null || :
        return 1
    fi
    rm -f "$_craw" 2>/dev/null || :
    [ -f "$_ctmp" ] || return 1
    if ! mv "$_ctmp" "$_cout" 2>/dev/null; then
        rm -f "$_ctmp" 2>/dev/null || :
        return 1
    fi
    return 0
}
media_subdirs() {
    # $1 media root: immediate subdirectories only (stock per-folder layout).
    # Uses a temp file rather than a pipeline so a failing find is not
    # mistaken for "no subdirectories".
    _msdir=$1
    [ -d "$_msdir" ] || return 0
    _mstmp="$RT/.media-subdirs.$$"
    rm -f "$_mstmp" 2>/dev/null || :
    if ! find "$_msdir" -maxdepth 1 -type d 2>/dev/null > "$_mstmp"; then
        rm -f "$_mstmp" 2>/dev/null || :
        return 1
    fi
    if ! awk -v root="$_msdir" '$0 != root' "$_mstmp"; then
        rm -f "$_mstmp" 2>/dev/null || :
        return 1
    fi
    rm -f "$_mstmp" 2>/dev/null || :
    return 0
}
media_dirs_capture() {
    # $1 media root $2 output: complete immediate dir list including root.
    # Only a successful find+rename publishes the file.
    _mdroot=$1
    _mdout=$2
    _mdraw="$_mdout.raw.$$"
    [ -d "$_mdroot" ] || return 1
    [ -d "$_mdout" ] && return 1
    rm -f "$_mdraw" 2>/dev/null || :
    if ! find "$_mdroot" -maxdepth 1 -type d 2>/dev/null > "$_mdraw"; then
        rm -f "$_mdraw" 2>/dev/null || :
        return 1
    fi
    [ -f "$_mdraw" ] || { rm -f "$_mdraw" 2>/dev/null || :; return 1; }
    if ! mv "$_mdraw" "$_mdout" 2>/dev/null; then
        rm -f "$_mdraw" 2>/dev/null || :
        return 1
    fi
    return 0
}
media_dir_known() {
    # $1 dir. rc 0: known existing folder; rc 1: list read OK and dir
    # definitely absent (new folder); rc 2: list unavailable/unreadable
    # (callers must treat the dir as existing and re-capture baseline).
    # Require a non-empty complete list containing the media root; a
    # failed/partial awk read can never be mistaken for "new".
    _mdk=$1
    [ "${_dirs_ok:-0}" = 1 ] || return 2
    [ -n "${D_MEDIA:-}" ] || return 2
    [ -s "$RT/dirs.txt" ] && [ -r "$RT/dirs.txt" ] || return 2
    _mdout=$(awk -v d="$_mdk" -v root="$D_MEDIA" '
        $0 == root { has_root = 1 }
        $0 == d { found = 1 }
        END {
            if (!has_root) exit 3
            print (found ? "known" : "new")
        }' "$RT/dirs.txt" 2>/dev/null)
    _krc=$?
    [ "$_krc" = 0 ] || return 2
    [ "$_mdout" = known ] && return 0
    [ "$_mdout" = new ] && return 1
    return 2
}
media_dir_sig() {
    # Cheap change signature for a directory: mtime/ctime/size. Empty on
    # stat failure so callers fall back to a bounded rescan, never a miss.
    stat -c '%y|%z|%s' "$1" 2>/dev/null || :
}
media_pick_dir() {
    # $1 media root -> current shooting directory. The stock firmware
    # keeps photos in per-folder dirs one level below DCIM; pick the most
    # recently modified subdir, or the root itself when it directly holds
    # photos (flat/mock roots). Never choose an empty subdir over root
    # direct photos when root is the flat layout.
    _pdr=$1
    [ -d "$_pdr" ] || { printf '%s\n' "$_pdr"; return 0; }
    _pdsubs=$(media_subdirs "$_pdr")
    if [ -z "$_pdsubs" ]; then
        printf '%s\n' "$_pdr"
        return 0
    fi
    _pdbest= _pdbest_m=-1
    if [ -n "$(media_dir_photos "$_pdr" | head -n 1)" ]; then
        _pdbest=$_pdr
        _pdbest_m=$(stat -c '%Y' "$_pdr" 2>/dev/null) || _pdbest_m=0
        case $_pdbest_m in ''|*[!0-9]*) _pdbest_m=0 ;; esac
    fi
    while IFS= read -r _pdsd; do
        [ -n "$_pdsd" ] || continue
        _pdm=$(stat -c '%Y' "$_pdsd" 2>/dev/null) || _pdm=0
        case $_pdm in ''|*[!0-9]*) _pdm=0 ;; esac
        _pdtake=0
        if [ -z "$_pdbest" ] || [ "$_pdm" -gt "$_pdbest_m" ]; then
            _pdtake=1
        elif [ "$_pdm" -eq "$_pdbest_m" ] && [ -n "$_pdbest" ] && \
             awk -v a="$_pdsd" -v b="$_pdbest" 'BEGIN { exit !(a > b) }'; then
            _pdtake=1
        fi
        if [ "$_pdtake" = 1 ]; then
            _pdbest=$_pdsd
            _pdbest_m=$_pdm
        fi
    done <<EOF
$_pdsubs
EOF
    [ -n "$_pdbest" ] || _pdbest=$_pdr
    printf '%s\n' "$_pdbest"
}
media_new_from() {
    # $1 baseline $2 current $3 output: paths in current not in baseline.
    awk 'FILENAME==ARGV[1] {seen[$0]=1; next} !($0 in seen) {print}' "$1" "$2" > "$3"
}

# ---------------- daemon (run) ----------------
D_STOP=0
D_HELD1=0
D_HELD2=0
D_HOLDER=
D_HELPER=
D_REASON=running
D_OK=0
D_SKIP=0
D_UNCONF=0
D_DONE=0
D_CHILD=
D_LAST_RENEW_CS=0
D_DUE_CS=
D_LCD_OWNER=
daemon_stop_pending() {
    # True when a stop was signalled (on_term) or requested via the
    # stop-request file. Checking the file here (not only D_STOP) is
    # what makes a stop that lands during a long pre-shot check
    # (helper status, battery/card scan, media snapshot) effective
    # before the next tap, including file-only stops delivered
    # while the daemon pid was not yet published or not TERM-able.
    [ "$D_STOP" = 1 ] && return 0
    if [ -e "$RT/stop-request" ]; then
        D_STOP=1
        D_REASON=stopped
        return 0
    fi
    return 1
}
on_term() {
    D_STOP=1
    D_REASON=stopped
    # Pair with a helper child in flight (tap): the helper's own signal
    # handling aborts its sequence and releases what it pressed.
    if [ -n "$D_CHILD" ]; then
        kill -TERM "$D_CHILD" 2>/dev/null || :
    fi
}
release_held() {
    # Guaranteed order S2 up, then S1 up; only edges this process
    # confirmed pressed (D_HELD, set after a down helper succeeded
    # or after an abnormal down/tap left this owner's exact ledger
    # entry at ":p" — a mere ":r" reservation is never released
    # here as if pressed). Bounded retry
    # (3 attempts/key): a failed release keeps D_HELD set, is
    # logged, and makes this function return 1 — a key is never
    # silently dropped from ownership. S1 is attempted only once
    # S2 is actually up (D_HELD2 cleared): while S2 is still held
    # S1 stays held for the same-owner retry, never out of order;
    # an S1-only hold releases normally. rc 3 (not-owned) is
    # terminal: retrying cannot transfer ownership, stop at once.
    _rel_rc=0
    if [ "$D_HELD2" = 1 ]; then
        _rel_try=0
        _rel_last=0
        while [ "$_rel_try" -lt 3 ]; do
            "$D_HELPER" up2 >/dev/null 2>&1
            _rel_last=$?
            [ "$_rel_last" = 0 ] && break
            [ "$_rel_last" = 3 ] && break
            log "release S2 attempt failed rc=$_rel_last; retrying"
            _rel_try=$((_rel_try + 1))
            [ "$_rel_try" -lt 3 ] && sleep 1 2>/dev/null || :
        done
        if [ "$_rel_last" = 0 ]; then
            D_HELD2=0
        else
            _rel_rc=1
            log "release S2 failed rc=$_rel_last; held retained for retry"
        fi
    fi
    if [ "$D_HELD2" = 1 ]; then
        log "release S1 held back behind unreleased S2; held retained for retry"
        return 1
    fi
    if [ "$D_HELD1" = 1 ]; then
        _rel_try=0
        _rel_last=0
        while [ "$_rel_try" -lt 3 ]; do
            "$D_HELPER" up1 >/dev/null 2>&1
            _rel_last=$?
            [ "$_rel_last" = 0 ] && break
            [ "$_rel_last" = 3 ] && break
            log "release S1 attempt failed rc=$_rel_last; retrying"
            _rel_try=$((_rel_try + 1))
            [ "$_rel_try" -lt 3 ] && sleep 1 2>/dev/null || :
        done
        if [ "$_rel_last" = 0 ]; then
            D_HELD1=0
        else
            _rel_rc=1
            log "release S1 failed rc=$_rel_last; held retained for retry"
        fi
    fi
    return "$_rel_rc"
}
read_own_ledger() {
    # $1 = exact owner token. Sets OWN_P1/OWN_P2 (ledger entries
    # "<owner>:p" or legacy bare "<owner>" = pressed) and
    # OWN_R1/OWN_R2 ("<owner>:r" reservations) for that owner only.
    # rc 0: reliably read (a missing ledger is empty). rc 1:
    # unreliable (unreadable/non-file/duplicate-key ledger) —
    # callers must not guess ownership from physical key state.
    OWN_P1=0; OWN_P2=0; OWN_R1=0; OWN_R2=0
    [ -n "${1:-}" ] || return 1
    _rol_owner=$1
    if [ "${NX_INTERVAL_MOCK:-0}" = 1 ] && [ -n "${NX_INTERVAL_MOCK_DIR:-}" ]; then
        _rol_file="$NX_INTERVAL_MOCK_DIR/keys.ledger"
    else
        _rol_file="$RT/keys.ledger"
    fi
    [ -e "$_rol_file" ] || return 0
    [ -f "$_rol_file" ] && [ -r "$_rol_file" ] || return 1
    _rol_seen1=0; _rol_seen2=0
    while IFS= read -r _rol_line || [ -n "$_rol_line" ]; do
        case $_rol_line in
            S1=*)
                [ "$_rol_seen1" = 0 ] || return 1
                _rol_seen1=1
                _rol_v=$(printf '%s' "${_rol_line#S1=}" | tr -d '\r')
                case $_rol_v in
                    "$_rol_owner:p"|"$_rol_owner") OWN_P1=1 ;;
                    "$_rol_owner:r") OWN_R1=1 ;;
                esac
                ;;
            S2=*)
                [ "$_rol_seen2" = 0 ] || return 1
                _rol_seen2=1
                _rol_v=$(printf '%s' "${_rol_line#S2=}" | tr -d '\r')
                case $_rol_v in
                    "$_rol_owner:p"|"$_rol_owner") OWN_P2=1 ;;
                    "$_rol_owner:r") OWN_R2=1 ;;
                esac
                ;;
        esac
    done < "$_rol_file" || return 1
    return 0
}
sync_held_from_ledger() {
    # $1 = exact owner token. Raise D_HELD for this owner's ":p"
    # entries (never lowers a flag this process already holds).
    # rc 1 iff the ledger could not be read reliably.
    read_own_ledger "$1" || return 1
    [ "$OWN_P1" = 1 ] && D_HELD1=1
    [ "$OWN_P2" = 1 ] && D_HELD2=1
    return 0
}
lcd_restore_bounded() {
    # Owner `lcd on` with bounded retries for transient failures
    # (rc 9 lock busy, 2 unavailable, 1 ioctl). rc 3 (not-owned)
    # is terminal: the ledger belongs to a successor or is gone,
    # so lighting is neither ours nor safe; report handled.
    _attempt=0
    _rc=2
    while [ "$_attempt" -lt 5 ]; do
        "$D_HELPER" lcd on >/dev/null 2>&1
        _rc=$?
        [ "$_rc" = 0 ] && return 0
        if [ "$_rc" = 3 ]; then
            log "lcd restore refused not-owned; superseded or ledger gone"
            return 0
        fi
        _attempt=$((_attempt + 1))
        [ "$_attempt" -lt 5 ] && sleep 1 2>/dev/null || :
    done
    return 1
}
lcd_recover_bounded() {
    # $1=helper. Bounded `lcd recover`: 0 lit/none, 3 live other
    # owner (terminal, never light theirs), otherwise last rc after
    # absorbing transient lock/device failures.
    _attempt=0
    _rc=2
    while [ "$_attempt" -lt 3 ]; do
        "$1" lcd recover >/dev/null 2>&1
        _rc=$?
        [ "$_rc" = 0 ] && return 0
        [ "$_rc" = 3 ] && return 3
        _attempt=$((_attempt + 1))
        [ "$_attempt" -lt 3 ] && sleep 1 2>/dev/null || :
    done
    return "$_rc"
}
read_lcd_watch_file() {
    _lwpid= _lwstart= _lwboot= _lwdpid= _lwdstart= _lwdboot=
    [ -f "$RT/lcd-watch.pid" ] || return 1
    while IFS='=' read -r _k _v; do
        case $_k in
            pid) _lwpid=$_v ;;
            start) _lwstart=$_v ;;
            boot_id) _lwboot=$_v ;;
            daemon_pid) _lwdpid=$_v ;;
            daemon_start) _lwdstart=$_v ;;
            daemon_boot) _lwdboot=$_v ;;
        esac
    done < "$RT/lcd-watch.pid"
    [ -n "$_lwpid" ] || return 1
}
lcd_watch_bound_to() {
    # $1..$3 = daemon pid/start/boot the pidfile must name.
    [ "$_lwdpid" = "$1" ] && [ "$_lwdstart" = "$2" ] && [ "$_lwdboot" = "$3" ]
}
lcd_watch_ready_for() {
    read_lcd_watch_file || return 1
    lcd_watch_bound_to "$1" "$2" "$3" || return 1
    daemon_identity_state "$_lwpid" "$_lwstart" "$_lwboot"
    [ "$?" != 1 ]
}
daemon_cleanup() {
    if [ -n "$D_CHILD" ]; then
        kill -TERM "$D_CHILD" 2>/dev/null || :
        D_CHILD=
    fi
    release_held || log "release_held failed; physical keys may remain held"
    if [ -n "$D_HOLDER" ]; then
        power_call release "$D_HOLDER" || :
    fi
    if [ "${D_LCD_EFFECTIVE:-keep}" = off ]; then
        # Actively wake the panel on every exit path (normal, cancel,
        # error, TERM). Bounded retries absorb transient serial-lock
        # / device-busy failures. If restore still fails the watcher
        # bound to us is retained as fallback: this daemon then
        # exits, the watcher sees our exact identity die, and its
        # recover lights the panel (ledger still names us). A
        # not-owned refusal means a successor owns the ledger (or it
        # is gone): never light theirs, and stop_lcd_watch leaves a
        # successor's watcher untouched.
        if lcd_restore_bounded; then
            stop_lcd_watch
        else
            log "lcd restore failed after bounded retries; watcher retained"
        fi
    fi
    _ids=$(read_pidfile 2>/dev/null || echo '')
    set -- $_ids
    if [ "${1:-}" = "$$" ]; then
        rm -f "$PIDFILE" "$RT/stop-request"
    fi
    log "exit reason=$D_REASON ok=$D_OK skipped=$D_SKIP unconfirmed=$D_UNCONF"
}
D_LCD_EFFECTIVE=keep
spawn_lcd_watch() {
    # Detached crash recovery bound to THIS daemon's exact identity
    # (pid+start+boot, recorded as daemon_* in the watch pidfile).
    # Ready (rc 0) means a live watcher names us; the caller darkens
    # the panel only then. A live watcher bound to a predecessor (or
    # a legacy pidfile without daemon_* fields) is stopped first so
    # it cannot light, delete, or outlive a fast restart.
    _ldpid=$$
    _ldstart=$(proc_start $$)
    _ldboot=$(boot_id)
    [ -n "$_ldstart" ] || return 1
    if lcd_watch_ready_for "$_ldpid" "$_ldstart" "$_ldboot"; then
        return 0
    fi
    if read_lcd_watch_file; then
        daemon_identity_state "$_lwpid" "$_lwstart" "$_lwboot"
        _lw_state=$?
        if [ "$_lw_state" = 0 ]; then
            kill -TERM "$_lwpid" 2>/dev/null || :
            _ldeadline=$(( $(mono_cs) + 300 ))
            while [ "$(mono_cs)" -lt "$_ldeadline" ]; do
                kill -0 "$_lwpid" 2>/dev/null || break
                sleep 1 2>/dev/null || sleep 1
            done
        elif [ "$_lw_state" = 2 ]; then
            # Predecessor watcher cannot be verified dead; do not
            # signal an unverified pid. Ours binds by pidfile fields
            # and its cleanup never deletes a successor's file, and
            # its recover refuses (rc 3) once we own the ledger.
            log "predecessor lcd-watch identity unverifiable pid=$_lwpid; spawning parallel watcher"
        fi
    fi
    if command -v setsid >/dev/null 2>&1; then
        setsid /bin/sh "$SELF" lcd-watch "$$" "$(proc_start $$)" "$(boot_id)" "$D_HELPER" </dev/null >>"$LOGF" 2>&1 8>&- &
    elif command -v nohup >/dev/null 2>&1; then
        nohup /bin/sh "$SELF" lcd-watch "$$" "$(proc_start $$)" "$(boot_id)" "$D_HELPER" </dev/null >>"$LOGF" 2>&1 8>&- &
    else
        /bin/sh "$SELF" lcd-watch "$$" "$(proc_start $$)" "$(boot_id)" "$D_HELPER" </dev/null >>"$LOGF" 2>&1 8>&- &
    fi
    _lchild=$!
    _ldeadline=$(( $(mono_cs) + 500 ))
    while [ "$(mono_cs)" -lt "$_ldeadline" ]; do
        if lcd_watch_ready_for "$_ldpid" "$_ldstart" "$_ldboot"; then
            return 0
        fi
        sleep 1 2>/dev/null || sleep 1
    done
    kill -TERM "$_lchild" 2>/dev/null || :
    return 1
}
stop_lcd_watch() {
    # Stop only a watcher bound to this daemon. A successor's
    # watcher (fast restart) and its pidfile stay untouched; a
    # stale pidfile naming us is removed even if already dead.
    _ldstart=$(proc_start $$)
    [ -n "$_ldstart" ] || return 0
    read_lcd_watch_file || return 0
    lcd_watch_bound_to "$$" "$_ldstart" "$(boot_id)" || return 0
    daemon_identity_state "$_lwpid" "$_lwstart" "$_lwboot"
    _sw_state=$?
    if [ "$_sw_state" = 0 ]; then
        kill -TERM "$_lwpid" 2>/dev/null || :
    fi
    # Keep the pidfile while the watcher is only unverifiable: it
    # remains the retained fallback and cleans up its own file.
    [ "$_sw_state" != 2 ] && rm -f "$RT/lcd-watch.pid"
    return 0
}
lcd_watch_cleanup_own() {
    # Remove the pidfile only if it still describes this watcher
    # bound to its daemon (_pid/_start/_boot); never delete a
    # successor watcher's file.
    read_lcd_watch_file || return 0
    [ "$_lwpid" = "$$" ] && [ "$_lwstart" = "$(proc_start $$)" ] &&
        [ "$_lwboot" = "$(boot_id)" ] || return 0
    lcd_watch_bound_to "$_pid" "$_start" "$_boot" || return 0
    rm -f "$RT/lcd-watch.pid"
}
lcd_watch() {
    _pid=$1 _start=$2 _boot=$3 _helper=$4
    trap 'lcd_watch_cleanup_own; exit 0' TERM INT
    # Call recover as this watcher, not as the daemon: inheriting
    # the daemon's NX_INTERVAL_LCD_OWNER token would make the
    # helper's self-check match the ledger while the daemon is
    # still alive (lighting its panel), instead of returning the
    # owner-alive verdict (rc 3) the watch/resume logic keys on.
    # The ledger owner's own stale check remains authoritative.
    export NX_INTERVAL_OWNER=$$
    unset NX_INTERVAL_LCD_OWNER
    {
        printf 'pid=%s\nstart=%s\nboot_id=%s\ndaemon_pid=%s\ndaemon_start=%s\ndaemon_boot=%s\n' "$$" "$(proc_start $$)" "$(boot_id)" "$_pid" "$_start" "$_boot"
    } > "$RT/lcd-watch.pid.tmp.$$" 2>/dev/null && mv "$RT/lcd-watch.pid.tmp.$$" "$RT/lcd-watch.pid" 2>/dev/null || :
    # No lifetime cap while our exact daemon lives: count=0 tasks
    # may run past any fixed bound with the panel still dark, and
    # expiring here would strand that dark panel. The watch phase
    # ends only when the daemon is provably dead/replaced (state
    # 1, SIGKILL included). State 2 (alive but start/boot currently
    # unreadable) keeps watching at a short poll: a transient /proc
    # failure must never strand the watcher in recover, where a
    # live owner answering rc 3 would make it exit and lose crash
    # recovery for a daemon that is still running.
    while :; do
        while :; do
            daemon_identity_state "$_pid" "$_start" "$_boot"
            _ds=$?
            [ "$_ds" = 1 ] && break
            if [ "$_ds" = 2 ]; then
                sleep 1 2>/dev/null || sleep 1
            else
                sleep 5 2>/dev/null || sleep 5
            fi
        done
        trap - TERM INT
        # Bounded quick retries absorb transient lock/device busy. On
        # continued failure keep polling as the retained fallback (the
        # ledger still names the dead daemon, so each recover rechecks
        # ownership); rc 3 means a live owner refuses: resume watching
        # while our daemon is not provably dead/replaced, and only
        # exit (never lighting a successor's panel) once it is.
        _attempt=0
        _lcd_resume=0
        while :; do
            if [ ! -x "$_helper" ]; then
                log "lcd-watch helper unavailable; ledger retained for later recover"
                break
            fi
            "$_helper" lcd recover >/dev/null 2>&1
            _rc=$?
            if [ "$_rc" = 0 ]; then
                log "lcd-watch recovered panel light after daemon exit"
                break
            fi
            if [ "$_rc" = 3 ]; then
                daemon_identity_state "$_pid" "$_start" "$_boot"
                _ds=$?
                if [ "$_ds" != 1 ]; then
                    log "lcd-watch recover refused owner-alive but daemon not provably dead; resuming watch"
                    _lcd_resume=1
                    trap 'lcd_watch_cleanup_own; exit 0' TERM INT
                else
                    log "lcd-watch recover refused owner-alive; successor owns panel"
                fi
                break
            fi
            _attempt=$((_attempt + 1))
            if [ "$_attempt" -le 6 ]; then
                log "lcd-watch recover failed rc=$_rc attempt=$_attempt; retrying"
                sleep 1 2>/dev/null || sleep 1
            else
                if [ "$_attempt" = 7 ]; then
                    log "lcd-watch recover still failing rc=$_rc; retaining fallback polling"
                fi
                sleep 5 2>/dev/null || sleep 5
            fi
        done
        [ "$_lcd_resume" = 1 ] || break
    done
    lcd_watch_cleanup_own
}
daemon_status() {
    # $1 phase. next_due/updated stay wall-epoch for existing readers;
    # next_due is re-derived from the monotonic due time at write time
    # (0 before any due is anchored, as before).
    _next_due=0
    if [ -n "${D_DUE_CS:-}" ]; then
        _remain_cs=$(( D_DUE_CS - $(mono_cs) ))
        [ "$_remain_cs" -gt 0 ] || _remain_cs=0
        _next_due=$(( $(now_epoch) + (_remain_cs + 99) / 100 ))
    fi
    state_write "phase=$1
reason=$D_REASON
pid=$$
ok=$D_OK
skipped=$D_SKIP
unconfirmed=$D_UNCONF
done_slots=$D_DONE
next_due=$_next_due
lcd_effective=${D_LCD_EFFECTIVE:-keep}
updated=$(now_epoch)"
}
wait_slices() {
    # Sleep until monotonic centiseconds $1 (or stop), renewing the
    # power lease each 15 s. Sets D_REASON=stopped and returns 1 on
    # stop request. A wall-clock jump changes neither the wake time
    # nor the renewal cadence, so it cannot burst-fire a slot.
    _until=$1
    while [ "$D_STOP" = 0 ]; do
        _now=$(mono_cs)
        if [ "$_now" -ge "$_until" ]; then
            [ -e "$RT/stop-request" ] && { D_STOP=1; break; }
            return 0
        fi
        [ -e "$RT/stop-request" ] && D_STOP=1
        [ "$D_STOP" = 0 ] || break
        _remain=$(( (_until - _now + 99) / 100 ))
        [ "$_remain" -gt 1 ] || _remain=1
        sleep 1 2>/dev/null || sleep 1
        _now=$(mono_cs)
        if [ $((_now - D_LAST_RENEW_CS)) -ge 1500 ] && [ -n "$D_HOLDER" ]; then
            power_call renew "$D_HOLDER" 60 $$ || :
            D_LAST_RENEW_CS=$_now
        fi
    done
    D_REASON=stopped
    return 1
}
helper_status() {
    # Prints helper status line; rc 0 iff ok=1 parsed.
    _out=$("$D_HELPER" status 2>/dev/null) || return 1
    case $_out in 'status ok=1'*) printf '%s\n' "$_out"; return 0 ;; esac
    return 1
}
status_is_idle() {
    # $1 full helper status line: camera body idle (ui=1, busy bit
    # clear, not recording, preview ok, no shutter key held). Any
    # missing/unknown token fails closed.
    case " $1 " in *' status ok=1 '*) ;; *) return 1 ;; esac
    case " $1 " in *' ui_state=1 '*) ;; *) return 1 ;; esac
    case " $1 " in *' busy_bit=0 '*) ;; *) return 1 ;; esac
    case " $1 " in *' recording=0 '*) ;; *) return 1 ;; esac
    case " $1 " in *' preview_ok=1 '*) ;; *) return 1 ;; esac
    case " $1 " in *' s1_held=0 '*) ;; *) return 1 ;; esac
    case " $1 " in *' s2_held=0 '*) ;; *) return 1 ;; esac
    return 0
}
run_daemon() {
    _cfgfile=$1
    KEY= VAL=
    D_INTERVAL= D_COUNT= D_DELAY= D_LCD= D_AF= D_SETTLE= D_MINBAT= D_MEDIA= D_HELPER=
    while IFS='=' read -r KEY VAL; do
        case $KEY in
            interval) D_INTERVAL=$VAL ;;
            count) D_COUNT=$VAL ;;
            delay) D_DELAY=$VAL ;;
            lcd) D_LCD=$VAL ;;
            af_wait_ms) D_AF=$VAL ;;
            settle_timeout) D_SETTLE=$VAL ;;
            min_battery) D_MINBAT=$VAL ;;
            media_root) D_MEDIA=$VAL ;;
            helper) D_HELPER=$VAL ;;
        esac
    done < "$_cfgfile"
    # Defaults and validation: reject, never guess silently.
    [ -n "${D_COUNT:-}" ] || D_COUNT=0
    [ -n "${D_DELAY:-}" ] || D_DELAY=0
    [ -n "${D_LCD:-}" ] || D_LCD=keep
    [ -n "${D_AF:-}" ] || D_AF=350
    [ -n "${D_SETTLE:-}" ] || D_SETTLE=30
    [ -n "${D_MINBAT:-}" ] || D_MINBAT=1
    [ -n "${D_MEDIA:-}" ] || D_MEDIA=$MEDIA_DEFAULT
    [ -n "${D_HELPER:-}" ] || D_HELPER=$HELPER_DEFAULT
    for _n in "$D_INTERVAL" "$D_COUNT" "$D_DELAY" "$D_AF" "$D_SETTLE" "$D_MINBAT"; do
        case $_n in *[!0-9]*|'') D_REASON=config-invalid; log "refused bad numeric config"; return 65 ;; esac
    done
    { [ "$D_INTERVAL" -ge 1 ] && [ "$D_INTERVAL" -le 86400 ] && \
      [ "$D_COUNT" -le 9999 ] && [ "$D_DELAY" -le 86400 ] && \
      [ "$D_AF" -le 10000 ] && [ "$D_SETTLE" -ge 1 ] && [ "$D_SETTLE" -le 600 ]; } \
      || { D_REASON=config-invalid; log "refused out-of-range config"; return 65; }
    case $D_LCD in keep|off) ;; *) D_REASON=config-invalid; return 65 ;; esac
    [ -x "$D_HELPER" ] || { D_REASON=helper-unavailable; log "helper not executable: $D_HELPER"; return 69; }
    # Second-instance refusal before we touch pidfile/lease: a live
    # daemon described by the pidfile (pid+start+boot) wins, always.
    # An incumbent that is alive but currently unverifiable (state
    # 2: /proc start/boot unreadable) also wins: never take over on
    # a transient read failure. Only a provably dead/replaced
    # incumbent (state 1) may be superseded.
    _ids=$(read_pidfile 2>/dev/null || echo '')
    set -- $_ids
    if [ -n "${1:-}" ] && [ "$1" != "$$" ]; then
        daemon_identity_state "$1" "${2:-}" "${3:-}"
        _inc_state=$?
        if [ "$_inc_state" != 1 ]; then
            D_REASON=second-instance
            log "refused second instance live_pid=$1 identity_state=$_inc_state"
            return 65
        fi
    fi
    # Helper ledger ownership: down/up/release-all only ever touch keys
    # this daemon pressed. Runtime dir locates ledger+lock files.
    export NX_INTERVAL_OWNER=$$
    export NX_INTERVAL_RUNTIME=$RT
    # LCD ownership is stricter than the key ledger: name this exact
    # daemon instance (pid:startticks:boot_id) so pid reuse after a
    # fast restart cannot make a successor look like the owner.
    D_LCD_OWNER=$$
    _dstart=$(proc_start $$)
    [ -n "$_dstart" ] && D_LCD_OWNER="$$:${_dstart}:$(boot_id)"
    export NX_INTERVAL_LCD_OWNER="$D_LCD_OWNER"

    D_HOLDER="interval-$$"
    trap on_term TERM INT
    trap daemon_cleanup EXIT
    # Deliberately do not clear stop-request here: cmd_start is the
    # sole clearing point (after proving no live/unverifiable
    # incumbent). A stop requested in the startup window before
    # this pid is published must survive into the post-publish
    # check below instead of being silently discarded.
    # Publish this daemon's exact identity BEFORE any lease, panel,
    # or key action. A failed write/rename must stop here: with no
    # -e, an unchecked publish would let this orphan keep renewing,
    # darkening, and shooting while `start` reported failure and
    # `stop` could not find it. mv into an existing directory
    # succeeds without publishing a file, so a directory target is
    # refused up front and the published file is re-read and
    # identity-checked before proceeding. On failure cancel the
    # traps first: nothing was acquired or pressed by us, so the
    # cleanup path must not run (no lease release for a holder we
    # never took), and no other session's pidfile is touched.
    _pub_start=$(proc_start $$)
    _pub_boot=$(boot_id)
    _pub_tmp="$PIDFILE.tmp.$$"
    _pub_ok=1
    [ -n "$_pub_start" ] || _pub_ok=0
    [ ! -d "$PIDFILE" ] || _pub_ok=0
    if [ "$_pub_ok" = 1 ]; then
        {
            printf 'pid=%s\nstart=%s\nboot_id=%s\n' "$$" "$_pub_start" "$_pub_boot"
        } > "$_pub_tmp" 2>/dev/null || _pub_ok=0
    fi
    if [ "$_pub_ok" = 1 ]; then
        mv "$_pub_tmp" "$PIDFILE" 2>/dev/null || _pub_ok=0
    fi
    if [ "$_pub_ok" = 1 ]; then
        _ids=$(read_pidfile 2>/dev/null || echo '')
        set -- $_ids
        daemon_identity_state "${1:-}" "${2:-}" "${3:-}"
        _pub_state=$?
        if [ "${1:-}" != "$$" ] || [ "$_pub_state" = 1 ]; then
            _pub_ok=0
        fi
    fi
    if [ "$_pub_ok" != 1 ]; then
        rm -f "$_pub_tmp" 2>/dev/null || :
        D_REASON=pidfile-unavailable
        log "refused pidfile publish failed; no lease/lcd/keys started"
        trap - EXIT TERM INT 2>/dev/null || :
        return 69
    fi

    # The pidfile above is published before any long wait so `start`
    # returns promptly; the panel then closes and returns focus to
    # stock. The readiness wait and the lcd=off activation below both
    # run only after that publication.
    D_LCD_EFFECTIVE=keep
    # Honor a stop that landed in the startup window (before
    # pidfile publication, or between cmd_start clearing a stale
    # stop and this daemon publishing): exit before lease, panel,
    # or any key action. Cleanup removes only our own pidfile.
    if daemon_stop_pending; then
        log "stop requested during startup; exiting before lease/lcd/keys"
        daemon_status finished
        return 0
    fi
    power_call acquire "$D_HOLDER" 60 $$ || log "power lease acquire failed"
    D_LAST_RENEW_CS=$(mono_cs)
    daemon_status waiting

    # First-shot readiness wait (bounded, stoppable): with delay=0 a
    # due slot firing while the MOD panel still holds focus would be
    # skipped by the slot gate and swallow shot 1. Poll the helper
    # until the viewfinder is genuinely idle (ui=1, busy clear, not
    # recording, preview ok), the stock window holds correct focus
    # (window_ok; a focused MOD panel counts as not ready), and no
    # shutter key is held. The panel light stays lit throughout and
    # the configured delay / slot grid anchor only after readiness,
    # so refocus latency never consumes slot 1. Later slots keep the
    # original busy-skip gate unchanged. The bound defaults to 30 s
    # (NX_INTERVAL_FIRST_READY_TIMEOUT_SEC overrides it for tests).
    _ready_timeout=${NX_INTERVAL_FIRST_READY_TIMEOUT_SEC:-30}
    case $_ready_timeout in *[!0-9]*|''|????*) _ready_timeout=30 ;; esac
    if [ "$_ready_timeout" -lt 1 ] || [ "$_ready_timeout" -gt 600 ]; then
        _ready_timeout=30
    fi
    _ready_deadline=$(( $(mono_cs) + _ready_timeout * 100 ))
    _ready=0
    _st=
    while [ "$D_STOP" = 0 ]; do
        [ -e "$RT/stop-request" ] && D_STOP=1
        [ "$D_STOP" = 0 ] || break
        _st=$(helper_status) || _st=
        # Same tokens as the per-slot gate below: any bad field means
        # not ready; otherwise ui_state=1 certifies the idle set.
        case $_st in
            *' busy_bit=1 '*|*' recording=1 '*|*' preview_ok=0 '*|*' window_ok=0 '*|*' s1_held=1 '*|*' s2_held=1')
                ;;
            *' ui_state=1 '*)
                _ready=1
                break ;;
        esac
        [ "$(mono_cs)" -lt "$_ready_deadline" ] || break
        sleep 1 2>/dev/null || sleep 1
        if [ $(( $(mono_cs) - D_LAST_RENEW_CS )) -ge 1500 ] && [ -n "$D_HOLDER" ]; then
            power_call renew "$D_HOLDER" 60 $$ || :
            D_LAST_RENEW_CS=$(mono_cs)
        fi
    done
    if daemon_stop_pending; then
        D_REASON=stopped
        log "first-shot wait stopped before ready"
        daemon_status finished
        return 0
    fi
    if [ "$_ready" != 1 ]; then
        D_REASON=viewfinder-timeout
        log "first-shot wait timeout after ${_ready_timeout}s status=${_st:-unavailable}"
        daemon_status failed
        return 0
    fi

    # Panel dark only after readiness: never during the wait above,
    # and a timeout/stop exit therefore never needs an lcd restore.
    if [ "$D_LCD" = off ]; then
        # Order is load-bearing: clear a dead predecessor (bounded
        # retries; a live other owner refuses), spawn and verify a
        # watcher bound to this daemon, only then probe/off. The
        # helper writes its ledger before darkening, so any failure
        # before or at off keeps the panel lit with the watcher
        # stopped (off failures roll the ledger back / leave it
        # recoverable). A live other owner also refuses `lcd off`.
        lcd_recover_bounded "$D_HELPER"
        _rec_rc=$?
        if [ "$_rec_rc" != 0 ]; then
            log "lcd_off_unavailable: predecessor recover rc=$_rec_rc; LCD stays on"
        elif spawn_lcd_watch; then
            _off_ok=0
            _attempt=0
            while [ "$_attempt" -lt 3 ]; do
                if "$D_HELPER" lcd probe >/dev/null 2>&1 &&
                   "$D_HELPER" lcd off >/dev/null 2>&1; then
                    _off_ok=1
                    break
                fi
                _attempt=$((_attempt + 1))
                [ "$_attempt" -lt 3 ] && sleep 1 2>/dev/null || :
            done
            if [ "$_off_ok" = 1 ]; then
                D_LCD_EFFECTIVE=off
            else
                log "lcd_off_unavailable: helper probe/off failed; LCD stays on"
                stop_lcd_watch
            fi
        else
            log "lcd_off_unavailable: lcd-watch not ready; LCD stays on"
        fi
    fi
    if daemon_stop_pending; then
        log "stop requested before first slot; exiting (cleanup restores panel/keys)"
        daemon_status finished
        return 0
    fi
    log "start interval=$D_INTERVAL count=$D_COUNT delay=$D_DELAY lcd=$D_LCD_EFFECTIVE media=$D_MEDIA"

    _slot_due=$(( $(mono_cs) + D_DELAY * 100 ))
    D_DUE_CS=$_slot_due
    _first_slot=1
    # Watch only the current shooting directory (one level below the
    # stock DCIM layout; the root itself for flat/mock media roots).
    # The unsorted baseline is maintained incrementally per shot; a
    # full recursive find+sort on every settle poll is avoided.
    _media_dir=$(media_pick_dir "$D_MEDIA")
    _media_sig=$(media_dir_sig "$_media_dir")
    _media_root_sig=$(media_dir_sig "$D_MEDIA")
    rm -f "$RT/dirs.txt" 2>/dev/null || :
    if media_dirs_capture "$D_MEDIA" "$RT/dirs.txt"; then
        _dirs_ok=1
    else
        _dirs_ok=0
    fi
    if media_capture_dir "$_media_dir" "$RT/before.txt"; then
        _media_base_ok=1
    else
        _media_base_ok=0
    fi
    while :; do
        if [ "$D_COUNT" != 0 ] && [ "$D_DONE" -ge "$D_COUNT" ]; then
            D_REASON=done
            break
        fi
        [ "$D_STOP" = 0 ] || break
        D_DUE_CS=$_slot_due
        daemon_status waiting
        wait_slices "$_slot_due" || break
        [ "$D_STOP" = 0 ] || break
        # Fixed grid, no catch-up: a slot whose due time passed by >=2 s
        # while the previous shot was still settling is skipped (the +2 s
        # tolerance covers the 1 s wait granularity; slot 1 is anchored
        # after the first-shot readiness wait and is never skipped for
        # lateness).
        _now=$(mono_cs)
        if [ "$_first_slot" = 0 ] && [ "$_now" -ge $((_slot_due + 200)) ]; then
            D_SKIP=$((D_SKIP + 1))
            D_DONE=$((D_DONE + 1))
            log "skip slot=$D_DONE reason=grid-overrun due_cs=$_slot_due now_cs=$_now"
            _slot_due=$((_slot_due + D_INTERVAL * 100))
            daemon_status waiting
            continue
        fi
        _first_slot=0
        # Fail-closed pre-shot gate: an unreadable status skips the slot
        # exactly like a busy one. Never tap on unknown state.
        _st=$(helper_status) || _st=
        daemon_stop_pending && break
        _skip_reason=
        if [ -z "$_st" ]; then
            _skip_reason=status-unavailable
        else
            case $_st in
                *' busy_bit=1 '*) _skip_reason=busy ;;
                *' recording=1 '*) _skip_reason=recording ;;
                *' preview_ok=0 '*) _skip_reason=context-preview ;;
                *' window_ok=0 '*) _skip_reason=context-window ;;
                *' s1_held=1 '*|*' s2_held=1') _skip_reason=key-held ;;
                *' ui_state=1 '*) ;;
                *) _skip_reason=ui-state ;;
            esac
        fi
        if [ -n "$_skip_reason" ]; then
            D_SKIP=$((D_SKIP + 1))
            log "skip slot=$((D_DONE + 1)) reason=$_skip_reason status=${_st:-unavailable}"
            D_DONE=$((D_DONE + 1))
            _slot_due=$((_slot_due + D_INTERVAL * 100))
            daemon_status waiting
            continue
        fi
        _lvl=$(battery_level)
        if [ "$_lvl" != -1 ] && [ "$_lvl" -lt "$D_MINBAT" ]; then
            D_REASON=low-battery
            log "stop reason=low-battery level=$_lvl min=$D_MINBAT"
            break
        fi
        if ! card_free_ok "$D_MEDIA"; then
            D_REASON=card-full
            log "stop reason=card-full media=$D_MEDIA free_kb_below=$MIN_FREE_KB"
            break
        fi

        # Refresh the watched-dir baseline only when the directory or
        # the media root signature actually changed since the last
        # scan (external writes / new stock folder), or when a previous
        # baseline capture failed. Normally the baseline was updated
        # incrementally after the previous shot, so the tap path pays
        # only one stat, never a directory scan.
        _media_refresh=0
        if [ "$D_MEDIA" != "$_media_dir" ]; then
            _rsig_pre=$(media_dir_sig "$D_MEDIA")
            if [ -z "$_media_root_sig" ] || [ "$_rsig_pre" != "$_media_root_sig" ]; then
                _newdir_pre=$(media_pick_dir "$D_MEDIA")
                if [ -n "$_newdir_pre" ] && [ "$_newdir_pre" != "$_media_dir" ]; then
                    _media_dir=$_newdir_pre
                    media_dir_known "$_newdir_pre"
                    _krc=$?
                    if [ "$_krc" = 1 ]; then
                        printf '%s\n' "$_newdir_pre" >> "$RT/dirs.txt" 2>/dev/null || _dirs_ok=0
                    fi
                    _media_refresh=1
                fi
                _media_root_sig=$_rsig_pre
            fi
        fi
        _pre_sig=$(media_dir_sig "$_media_dir")
        if [ -z "$_media_sig" ] || [ "$_media_sig" != "$_pre_sig" ]; then
            _media_refresh=1
        fi
        if [ "$_media_base_ok" != 1 ]; then
            _media_refresh=1
        fi
        if [ "$_media_refresh" = 1 ]; then
            _media_sig=$_pre_sig
            if media_capture_dir "$_media_dir" "$RT/before.txt"; then
                _media_base_ok=1
            else
                _media_base_ok=0
            fi
        fi
        if [ "$_media_base_ok" != 1 ]; then
            D_SKIP=$((D_SKIP + 1))
            log "skip slot=$((D_DONE + 1)) reason=media-baseline"
            D_DONE=$((D_DONE + 1))
            _slot_due=$((_slot_due + D_INTERVAL * 100))
            daemon_status waiting
            continue
        fi
        # Final pre-key gate: a stop/TERM that landed at any point
        # during helper_status, battery/card checks, or the baseline
        # check above (D_CHILD still empty, nothing pressed yet by this
        # slot) must prevent this tap entirely.
        daemon_stop_pending && break
        # Snapshot this owner's pressed ledger entries before the
        # tap: only an entry that newly appears at ":p" after an
        # abnormal tap exit is proven to belong to this tap. A
        # same-owner entry already present before the tap (e.g. an
        # earlier rejected hold) is never cleared by tap recovery.
        _tap_pre_ok=0; _tap_pre1=0; _tap_pre2=0
        if read_own_ledger "$$"; then
            _tap_pre_ok=1; _tap_pre1=$OWN_P1; _tap_pre2=$OWN_P2
        fi
        # Tight recheck between the snapshot and the tap launch:
        # the snapshot runs a tr subprocess, and a stop/TERM that
        # lands while it is in flight must still prevent this tap
        # (the earlier gate above remains as the pre-snapshot check).
        daemon_stop_pending && break
        # Background+wait so on_term can forward TERM to the helper
        # mid-sequence; the helper then aborts and pairs its releases.
        "$D_HELPER" tap "$D_AF" >/dev/null 2>&1 8>&- &
        D_CHILD=$!
        wait "$D_CHILD" 2>/dev/null
        _tap_rc=$?
        while kill -0 "$D_CHILD" 2>/dev/null; do
            wait "$D_CHILD" 2>/dev/null || break
        done
        D_CHILD=
        if [ "$_tap_rc" != 0 ]; then
            D_UNCONF=$((D_UNCONF + 1))
            log "tap not completed rc=$_tap_rc slot=$((D_DONE + 1)) stopped=$D_STOP"
            # Recover only this tap's proven leftover: entries that
            # were not already this owner's ":p" before the tap and
            # are now. release_held unwinds S2 then S1, bounded;
            # a key whose release still fails keeps its D_HELD flag
            # for the cleanup retry. Earlier same-owner holds and
            # other owners' entries are never touched here.
            if [ "$_tap_pre_ok" = 1 ]; then
                if read_own_ledger "$$"; then
                    _tap_new1=0; _tap_new2=0
                    if [ "$OWN_P1" = 1 ] && [ "$_tap_pre1" = 0 ]; then _tap_new1=1; fi
                    if [ "$OWN_P2" = 1 ] && [ "$_tap_pre2" = 0 ]; then _tap_new2=1; fi
                    if [ "$_tap_new1" = 1 ] || [ "$_tap_new2" = 1 ]; then
                        [ "$_tap_new2" = 1 ] && D_HELD2=1
                        [ "$_tap_new1" = 1 ] && D_HELD1=1
                        log "tap leftover pressed keys recovered owner=$$ s1=$_tap_new1 s2=$_tap_new2"
                        release_held || log "tap leftover release failed; held retained for cleanup retry"
                    fi
                else
                    log "tap failed rc=$_tap_rc; ledger unreadable after tap, leftover uncertain"
                fi
            else
                log "tap failed rc=$_tap_rc; ledger pre-tap state unverified, not releasing any same-owner hold"
            fi
            D_DONE=$((D_DONE + 1))
            _slot_due=$((_slot_due + D_INTERVAL * 100))
            daemon_status waiting
            continue
        fi
        # Confirm by the same valid photo path seen with the same
        # positive integer size on two consecutive idle polls. The
        # current shooting directory is watched by its cheap signature;
        # a changed directory is rescanned (one level, unsorted) and a
        # bounded baseline-difference rescan runs every 2 s even when
        # the signature is unchanged (exFAT directory mtime can have a
        # 2 s granularity). Touching an old file never makes it new:
        # membership is always judged against the captured baseline.
        # While a candidate is pending only its own size is re-read.
        _deadline=$(( $(mono_cs) + D_SETTLE * 100 ))
        _confirmed=0
        _cand_path=
        _cand_size=
        _need_scan=0
        _fallback_at=$(( $(mono_cs) + 200 ))
        _new_log_ok=0
        if printf '' > "$RT/new.txt" 2>/dev/null; then
            _new_log_ok=1
        fi
        while [ "$(mono_cs)" -lt "$_deadline" ] && [ "$D_STOP" = 0 ]; do
            sleep 1 2>/dev/null || sleep 1
            if [ $(( $(mono_cs) - D_LAST_RENEW_CS )) -ge 1500 ]; then
                power_call renew "$D_HOLDER" 60 $$ || :
                D_LAST_RENEW_CS=$(mono_cs)
            fi
            _st2=$(helper_status) || _st2=
            _body_idle=0
            status_is_idle "$_st2" && _body_idle=1
            _need_scan=0
            if [ -n "$_cand_path" ]; then
                if [ ! -f "$_cand_path" ] || ! media_is_photo_path "$_cand_path"; then
                    _cand_path=
                    _cand_size=
                    _need_scan=1
                else
                    _size=$(stat -c '%s' "$_cand_path" 2>/dev/null) || _size=
                    case $_size in ''|*[!0-9]*|0) _size= ;; esac
                    if [ -z "$_size" ]; then
                        # Read failed or zero length: never confirm; a
                        # later successful read starts a fresh window.
                        _cand_size=
                    elif [ "$_body_idle" = 1 ] && [ -n "$_cand_size" ] && \
                         [ "$_size" = "$_cand_size" ]; then
                        _confirmed=1
                        break
                    elif [ "$_body_idle" = 1 ]; then
                        _cand_size=$_size
                    else
                        _cand_size=
                    fi
                fi
            fi
            if [ "$_confirmed" = 0 ] && [ -z "$_cand_path" ]; then
                _scan_now=0
                if [ "$_need_scan" = 1 ]; then _scan_now=1; fi
                if [ "$D_MEDIA" != "$_media_dir" ]; then
                    _rsig=$(media_dir_sig "$D_MEDIA")
                    if [ -z "$_media_root_sig" ] || [ "$_rsig" != "$_media_root_sig" ]; then
                        _newdir=$(media_pick_dir "$D_MEDIA")
                        if [ -n "$_newdir" ] && [ "$_newdir" != "$_media_dir" ]; then
                            _media_dir=$_newdir
                            _media_sig=$(media_dir_sig "$_media_dir")
                            media_dir_known "$_newdir"
                            _krc=$?
                            if [ "$_krc" = 1 ]; then
                                # Brand-new folder: nothing in it predates the shot.
                                if printf '' > "$RT/before.txt" 2>/dev/null; then
                                    _media_base_ok=1
                                else
                                    _media_base_ok=0
                                fi
                                printf '%s\n' "$_newdir" >> "$RT/dirs.txt" 2>/dev/null || _dirs_ok=0
                            else
                                # Existing folder (or dir list unreadable):
                                # snapshot its old files as baseline first, so
                                # old photos can never be reported as this
                                # shot; only later additions can confirm.
                                if media_capture_dir "$_media_dir" "$RT/before.txt"; then
                                    _media_base_ok=1
                                else
                                    _media_base_ok=0
                                fi
                            fi
                            _scan_now=1
                        fi
                        _media_root_sig=$_rsig
                    fi
                fi
                _asig=$(media_dir_sig "$_media_dir")
                if [ -z "$_media_sig" ] || [ "$_asig" != "$_media_sig" ]; then
                    _scan_now=1
                fi
                if [ "$_scan_now" = 0 ] && [ "$(mono_cs)" -ge "$_fallback_at" ]; then
                    _scan_now=1
                    _fallback_at=$(( $(mono_cs) + 200 ))
                fi
                if [ "$_scan_now" = 1 ]; then
                    if [ "$_media_base_ok" != 1 ]; then
                        # Baseline unavailable: never confirm against an
                        # unknown/partial baseline. Re-establish it from the
                        # current listing (this can swallow this shot's file,
                        # leaving it honestly unconfirmed).
                        _media_sig=$(media_dir_sig "$_media_dir")
                        if media_capture_dir "$_media_dir" "$RT/before.txt"; then
                            _media_base_ok=1
                        fi
                    else
                        _asig=$(media_dir_sig "$_media_dir")
                        _media_sig=$_asig
                        if media_capture_dir "$_media_dir" "$RT/after.txt"; then
                            if media_new_from "$RT/before.txt" "$RT/after.txt" "$RT/new1.txt"; then
                                if [ -s "$RT/new1.txt" ]; then
                                    if [ "$_new_log_ok" = 1 ]; then
                                        cat "$RT/new1.txt" >> "$RT/new.txt" 2>/dev/null || _new_log_ok=0
                                    fi
                                    _cand_path=$(head -n 1 "$RT/new1.txt")
                                fi
                            fi
                        fi
                    fi
                fi
                if [ -n "$_cand_path" ]; then
                    if [ -f "$_cand_path" ] && media_is_photo_path "$_cand_path"; then
                        _size=$(stat -c '%s' "$_cand_path" 2>/dev/null) || _size=
                        case $_size in ''|*[!0-9]*|0) _size= ;; esac
                        if [ -n "$_size" ] && [ "$_body_idle" = 1 ]; then
                            _cand_size=$_size
                        fi
                    else
                        _cand_path=
                        _cand_size=
                    fi
                fi
            fi
        done
        # Keep the watched-dir baseline in step with everything this
        # shot added (unique, unsorted); any later directory change is
        # detected by the signature check before the next tap. A failed
        # truncate/append/update forces a fresh capture (or a safe skip)
        # before the next tap instead of trusting a partial baseline.
        if [ "$_new_log_ok" != 1 ]; then
            _media_base_ok=0
        elif [ -s "$RT/new.txt" ]; then
            if [ ! -f "$RT/before.txt" ] || [ ! -r "$RT/before.txt" ] || \
               ! awk '!seen[$0]++' "$RT/before.txt" "$RT/new.txt" > "$RT/before.tmp" 2>/dev/null || \
               [ ! -f "$RT/before.tmp" ] || \
               ! mv "$RT/before.tmp" "$RT/before.txt" 2>/dev/null; then
                _media_base_ok=0
                rm -f "$RT/before.tmp" 2>/dev/null || :
            fi
        fi
        if [ "$_confirmed" = 1 ]; then
            D_OK=$((D_OK + 1))
            log "shot slot=$((D_DONE + 1)) saved size=$_size"
        else
            D_UNCONF=$((D_UNCONF + 1))
            if [ "$D_STOP" != 0 ]; then
                D_REASON=stopped
                log "shot slot=$((D_DONE + 1)) unconfirmed stop-during-settle"
            else
                log "shot slot=$((D_DONE + 1)) unconfirmed timeout=${D_SETTLE}s"
            fi
        fi
        D_DONE=$((D_DONE + 1))
        _slot_due=$((_slot_due + D_INTERVAL * 100))
        daemon_status waiting
    done
    if [ "$D_STOP" != 0 ] && [ "$D_REASON" = running ]; then
        D_REASON=stopped
    fi
    daemon_status finished
    return 0
}

# ---------------- B-gate (bulb) ----------------
bulb_evidence_ok() {
    # Structured hardware evidence only: all three checklist lines, in a
    # regular non-symlink file. A lone marker name is never sufficient.
    _f="$STATE/bulb.verified"
    [ -f "$_f" ] && [ ! -L "$_f" ] || return 1
    grep -qx 'check_exposure=pass' "$_f" 2>/dev/null &&
    grep -qx 'check_cancel=pass' "$_f" 2>/dev/null &&
    grep -qx 'check_repeat=pass' "$_f" 2>/dev/null
}
bulb_status_available() {
    # Status must mirror bulb_run's shell gate exactly: a mock-named
    # helper needs NX_INTERVAL_MOCK=1 (evidence alone cannot unlock
    # it); a real-named helper needs structured evidence. An empty or
    # lone marker file therefore never reports available.
    _helper=${NX_INTERVAL_HELPER:-$HELPER_DEFAULT}
    case $_helper in
        *mock*) [ "${NX_INTERVAL_MOCK:-0}" = 1 ] ;;
        *) bulb_evidence_ok ;;
    esac
}
read_bulb_watch_file() {
    _bw_pid= _bw_start= _bw_boot= _bw_bpid= _bw_bstart= _bw_bboot= _bw_owner=
    [ -f "$RT/bulb-watch.pid" ] || return 1
    while IFS='=' read -r _k _v; do
        case $_k in
            pid) _bw_pid=$_v ;;
            start) _bw_start=$_v ;;
            boot_id) _bw_boot=$_v ;;
            bulb_pid) _bw_bpid=$_v ;;
            bulb_start) _bw_bstart=$_v ;;
            bulb_boot) _bw_bboot=$_v ;;
            owner) _bw_owner=$_v ;;
        esac
    done < "$RT/bulb-watch.pid"
    [ -n "$_bw_pid" ] || return 1
}
bulb_watch_bound_to() {
    # $1..$3 = bulb pid/start/boot the watch pidfile must name.
    [ "$_bw_bpid" = "$1" ] && [ "$_bw_bstart" = "$2" ] && [ "$_bw_bboot" = "$3" ]
}
bulb_watch_ready_for() {
    read_bulb_watch_file || return 1
    bulb_watch_bound_to "$1" "$2" "$3" || return 1
    daemon_identity_ok "$_bw_pid" "$_bw_start" "$_bw_boot"
}
read_bulb_session_file() {
    _bs_pid= _bs_start= _bs_boot= _bs_owner=
    [ -f "$RT/bulb-session.pid" ] || return 1
    while IFS='=' read -r _k _v; do
        case $_k in
            pid) _bs_pid=$_v ;;
            start) _bs_start=$_v ;;
            boot_id) _bs_boot=$_v ;;
            owner) _bs_owner=$_v ;;
        esac
    done < "$RT/bulb-session.pid"
    [ -n "$_bs_pid" ] || return 1
}
bulb_cancel_file_id() {
    _bc_file_id=
    [ -f "$RT/bulb-cancel" ] || return 1
    IFS= read -r _bc_file_id < "$RT/bulb-cancel" || return 1
    [ -n "$_bc_file_id" ]
}
bulb_cancel_requested() {
    # True only for THIS bulb's session cancel or a TERM/INT to us.
    # A cancel file naming another (e.g. dead predecessor) session is
    # ignored and logged once, never acted on and never deleted here.
    [ "${_bstop:-0}" = 1 ] && return 0
    bulb_cancel_file_id || return 1
    [ "$_bc_file_id" = "${_bowner:-}" ] && return 0
    if [ "${_bcancel_foreign_logged:-0}" != 1 ]; then
        _bcancel_foreign_logged=1
        log "bulb ignored cancel for a different session"
    fi
    return 1
}
bulb_session_remove_own() {
    # $1..$3 = bulb identity whose session file may be removed.
    read_bulb_session_file || return 0
    [ "$_bs_pid" = "$1" ] && [ "$_bs_start" = "$2" ] && [ "$_bs_boot" = "$3" ] || return 0
    rm -f "$RT/bulb-session.pid"
}
bulb_cancel_remove_own() {
    # $1 = identity string a cancel file may be removed for.
    bulb_cancel_file_id || return 0
    [ "$_bc_file_id" = "$1" ] || return 0
    rm -f "$RT/bulb-cancel"
}
bulb_watch_cleanup_own() {
    # Watcher process only: remove the watch pidfile only if it still
    # describes this watcher bound to its bulb (_pid/_start/_boot).
    read_bulb_watch_file || return 0
    [ "$_bw_pid" = "$$" ] && [ "$_bw_start" = "$(proc_start $$)" ] &&
        [ "$_bw_boot" = "$(boot_id)" ] || return 0
    bulb_watch_bound_to "$_pid" "$_start" "$_boot" || return 0
    rm -f "$RT/bulb-watch.pid"
}
spawn_bulb_watch() {
    # Detached crash recovery bound to THIS bulb's exact identity.
    # A watcher bound to a dead predecessor may still be recovering
    # it, so it is never killed here; ours binds by its arguments and
    # pidfile fields (its cleanup can never delete a successor file).
    if bulb_watch_ready_for "$_bself_pid" "$_bself_start" "$_bself_boot"; then
        return 0
    fi
    if command -v setsid >/dev/null 2>&1; then
        setsid /bin/sh "$SELF" bulb-watch "$_bself_pid" "$_bself_start" "$_bself_boot" "$D_HELPER" "$_bowner" </dev/null >>"$LOGF" 2>&1 8>&- &
    elif command -v nohup >/dev/null 2>&1; then
        nohup /bin/sh "$SELF" bulb-watch "$_bself_pid" "$_bself_start" "$_bself_boot" "$D_HELPER" "$_bowner" </dev/null >>"$LOGF" 2>&1 8>&- &
    else
        /bin/sh "$SELF" bulb-watch "$_bself_pid" "$_bself_start" "$_bself_boot" "$D_HELPER" "$_bowner" </dev/null >>"$LOGF" 2>&1 8>&- &
    fi
    _bchild=$!
    _bdeadline=$(( $(mono_cs) + 500 ))
    while [ "$(mono_cs)" -lt "$_bdeadline" ]; do
        if bulb_watch_ready_for "$_bself_pid" "$_bself_start" "$_bself_boot"; then
            return 0
        fi
        sleep 1 2>/dev/null || sleep 1
    done
    kill -TERM "$_bchild" 2>/dev/null || :
    return 1
}
stop_bulb_watch() {
    # Stop only a watcher bound to this bulb. A predecessor watcher's
    # recovery and a successor's watcher/file stay untouched.
    read_bulb_watch_file || return 0
    bulb_watch_bound_to "$_bself_pid" "$_bself_start" "$_bself_boot" || return 0
    _sw_pid=$_bw_pid _sw_start=$_bw_start _sw_boot=$_bw_boot
    if daemon_identity_ok "$_sw_pid" "$_sw_start" "$_sw_boot"; then
        kill -TERM "$_sw_pid" 2>/dev/null || :
        _sw_i=0
        while [ "$_sw_i" -lt 5 ] && daemon_identity_ok "$_sw_pid" "$_sw_start" "$_sw_boot"; do
            sleep 1 2>/dev/null || sleep 1
            _sw_i=$((_sw_i + 1))
        done
    fi
    if ! daemon_identity_ok "$_sw_pid" "$_sw_start" "$_sw_boot"; then
        read_bulb_watch_file || return 0
        bulb_watch_bound_to "$_bself_pid" "$_bself_start" "$_bself_boot" || return 0
        [ "$_bw_pid" = "$_sw_pid" ] && rm -f "$RT/bulb-watch.pid"
    fi
    return 0
}
bulb_watch() {
    _pid=$1 _start=$2 _boot=$3 _helper=$4 _owner=$5
    export NX_INTERVAL_OWNER=$_owner
    export NX_INTERVAL_RUNTIME=$RT
    trap 'bulb_watch_cleanup_own; exit 0' TERM INT
    {
        printf 'pid=%s\nstart=%s\nboot_id=%s\nbulb_pid=%s\nbulb_start=%s\nbulb_boot=%s\nowner=%s\n' "$$" "$(proc_start $$)" "$(boot_id)" "$_pid" "$_start" "$_boot" "$_owner"
    } > "$RT/bulb-watch.pid.tmp.$$" 2>/dev/null && mv "$RT/bulb-watch.pid.tmp.$$" "$RT/bulb-watch.pid" 2>/dev/null || :
    # No lifetime cap while our exact bulb lives (holds run to 1800 s).
    # This ends only when that bulb identity is gone, SIGKILL included.
    while daemon_identity_ok "$_pid" "$_start" "$_boot"; do
        sleep 1 2>/dev/null || sleep 1
    done
    trap - TERM INT
    # Bounded recovery with this session's owner token only: the
    # helper releases S2 then S1 only for ledger entries naming
    # $_owner, so another holder's keys and any successor session
    # are never released or cleared here. Exhaustion is logged as
    # an error and the ledger entry retained (fail-safe: a later
    # bulb refuses instead of pressing over an orphaned hold).
    _brc=69
    if [ ! -x "$_helper" ]; then
        log "bulb-watch recovery helper unavailable: $_helper"
    else
        _battempt=0
        while [ "$_battempt" -lt 10 ]; do
            "$_helper" release-all >/dev/null 2>&1
            _brc=$?
            [ "$_brc" = 0 ] && break
            log "bulb-watch recovery attempt failed rc=$_brc attempt=$((_battempt + 1)); retrying"
            _battempt=$((_battempt + 1))
            [ "$_battempt" -lt 10 ] && sleep 1 2>/dev/null || :
        done
    fi
    if [ "$_brc" = 0 ]; then
        log "bulb-watch recovered keys after bulb exit pid=$_pid"
    else
        log "bulb-watch recovery failed rc=$_brc after bounded retries; keys may remain held owner=$_owner"
    fi
    bulb_session_remove_own "$_pid" "$_start" "$_boot"
    bulb_cancel_remove_own "$_owner"
    bulb_watch_cleanup_own
}
cmd_bulb_cancel() {
    # Cancel only the live bulb session named by the session file.
    # No live session: touch nothing (a successor can never be
    # cancelled by a stale request, and vice versa).
    read_bulb_session_file || { printf 'bulb not running\n'; return 0; }
    if ! daemon_identity_ok "$_bs_pid" "$_bs_start" "$_bs_boot"; then
        printf 'bulb not running\n'
        return 0
    fi
    _bc_tmp="$RT/bulb-cancel.tmp.$$"
    printf '%s\n' "$_bs_pid:$_bs_start:$_bs_boot" > "$_bc_tmp" 2>/dev/null || { printf 'bulb cancel write failed\n' >&2; return 69; }
    mv "$_bc_tmp" "$RT/bulb-cancel" 2>/dev/null || { rm -f "$_bc_tmp"; printf 'bulb cancel write failed\n' >&2; return 69; }
    printf 'bulb cancel requested\n'
    return 0
}
bulb_run() {
    _secs=$1
    case $_secs in *[!0-9]*|'') return 64 ;; esac
    { [ "$_secs" -ge 1 ] && [ "$_secs" -le 1800 ]; } || return 64
    _helper=${NX_INTERVAL_HELPER:-$HELPER_DEFAULT}
    [ -x "$_helper" ] || { printf 'bulb helper unavailable\n' >&2; return 69; }
    # Two independent gates, both closed for the real helper this round:
    # (1) shell: simulation requires a mock-named helper AND
    #     NX_INTERVAL_MOCK=1 together; a real helper needs the structured
    #     evidence file. (2) helper binary: real-mode down1/down2 refuse
    #     rc 77 unless built with NX_INTERVAL_BULB_VERIFIED after the
    #     hardware checklist. Neither a card marker nor the mock env
    #     alone can bypass real key protection.
    _sim=0
    case $_helper in
        *mock*)
            if [ "${NX_INTERVAL_MOCK:-0}" = 1 ]; then
                _sim=1
            else
                # A mock binary without its simulation env must not be
                # unlocked by an evidence marker either.
                printf 'B door gate closed for mock helper without mock env\n' >&2
                log "bulb refused-mock-without-env secs=$_secs"
                return 77
            fi ;;
    esac
    if [ "$_sim" = 0 ] && ! bulb_evidence_ok; then
        printf 'B door not verified on this system; simulation only\n' >&2
        log "bulb refused-unverified secs=$_secs"
        return 77
    fi
    D_HELPER=$_helper
    D_HOLDER="bulb-$$"
    D_HELD1=0
    D_HELD2=0
    _bstop=0
    _bstart_cs=
    _bend_cs=
    _blease=0
    _bcleaned=0
    _block=0
    _bcancel_foreign_logged=0
    _bfail=0
    _buncertain=0
    # Single-bulb claim: the flock is held for the whole run (fd 8;
    # every detached child closes it) and the kernel releases it even
    # on SIGKILL, so an immediate re-shoot is never locked out by our
    # corpse. A second bulb refuses here, before lease or any press.
    command -v flock >/dev/null 2>&1 || { printf 'bulb lock unavailable (flock)\n' >&2; log "bulb refused flock unavailable secs=$_secs"; return 69; }
    exec 8>"$RT/bulb.lock" || { printf 'bulb lock unavailable\n' >&2; log "bulb refused lock open failed secs=$_secs"; return 69; }
    if ! flock -n 8; then
        exec 8>&-
        printf 'bulb already running\n' >&2
        log "bulb refused already-running secs=$_secs"
        return 65
    fi
    _block=1
    _bself_pid=$$
    _bself_start=$(proc_start $$)
    _bself_boot=$(boot_id)
    if [ -z "$_bself_start" ]; then
        printf 'bulb identity unavailable\n' >&2
        log "bulb refused identity unavailable secs=$_secs"
        exec 8>&-
        return 69
    fi
    # Helper ledger owner = this exact session identity. Extended
    # tokens are never stale-reclaimed by the helper, so a dead
    # session's pressed entries block successors until the watcher
    # has released them (never silently overwritten).
    _bowner="$_bself_pid:$_bself_start:$_bself_boot"
    export NX_INTERVAL_OWNER="$_bowner"
    export NX_INTERVAL_RUNTIME=$RT
    bulb_cleanup() {
        # Preserve the exit status that reached this EXIT trap:
        # trap commands alone never change it in sh, so the final
        # status is decided explicitly below — an original nonzero
        # (down/power/renew failure) is kept even if cleanup also
        # fails, a failed cleanup on an otherwise clean exit
        # (normal expiry/cancel) becomes nonzero.
        _bc_exit_rc=$?
        if [ "$_bcleaned" = 1 ]; then exit "$_bc_exit_rc"; fi
        _bcleaned=1
        trap - EXIT TERM INT 2>/dev/null || :
        release_held
        _bc_rel_rc=$?
        if [ "$_bc_rel_rc" != 0 ]; then
            log "bulb release failed rc=$_bc_rel_rc; physical keys may remain held"
            if [ "$_bc_exit_rc" = 0 ]; then _bc_exit_rc=1; fi
        fi
        if [ "$D_HELD1" = 0 ] && [ "$D_HELD2" = 0 ]; then
            # Nothing confirmed pressed remains. Clear any leftover
            # entry of this exact session without a spurious edge:
            # a pure ":r" reservation is revoked by release-all
            # with no release edge, and a ":p" that appeared here
            # (abnormal-down sync could not read it earlier) is
            # unwound S2 then S1 by the same bounded call. An
            # unreadable ledger is never reported as released:
            # mark uncertain so the watcher is retained below.
            if read_own_ledger "$_bowner"; then
                if [ "$OWN_P1" = 1 ] || [ "$OWN_P2" = 1 ] || [ "$OWN_R1" = 1 ] || [ "$OWN_R2" = 1 ]; then
                    _bc_try=0; _bc_last=2
                    while [ "$_bc_try" -lt 3 ]; do
                        "$D_HELPER" release-all >/dev/null 2>&1
                        _bc_last=$?
                        [ "$_bc_last" = 0 ] && break
                        [ "$_bc_last" = 3 ] && break
                        log "bulb ledger cleanup attempt failed rc=$_bc_last; retrying"
                        _bc_try=$((_bc_try + 1))
                        [ "$_bc_try" -lt 3 ] && sleep 1 2>/dev/null || :
                    done
                    if [ "$_bc_last" != 0 ]; then
                        _buncertain=1
                        log "bulb ledger cleanup failed rc=$_bc_last; held state uncertain"
                        if [ "$_bc_exit_rc" = 0 ]; then _bc_exit_rc=1; fi
                    fi
                fi
            else
                _buncertain=1
                log "bulb ledger unreadable at cleanup; held state uncertain"
                if [ "$_bc_exit_rc" = 0 ]; then _bc_exit_rc=1; fi
            fi
        fi
        _held_cs=0
        [ -n "${_bstart_cs:-}" ] && _held_cs=$(( $(mono_cs) - _bstart_cs ))
        if [ "$_blease" = 1 ]; then
            power_call release "$D_HOLDER" || :
        fi
        if [ "$D_HELD1" = 1 ] || [ "$D_HELD2" = 1 ] || [ "$_buncertain" = 1 ]; then
            # Bounded release failed with keys still held (or the
            # ledger state is uncertain): retain the watcher bound
            # to this exact session instead of stopping it. Once
            # this process exits, the watcher retries release-all
            # as the same owner (S2 then S1) and removes only this
            # session's records; if even that fails permanently the
            # ledger entries remain as the pending record, blocking
            # successor presses. Nothing here touches a successor's
            # watcher/session.
            log "bulb watcher retained for same-owner release retry held1=$D_HELD1 held2=$D_HELD2 uncertain=$_buncertain"
        else
            # Keys actually up (or nothing was ever confirmed held,
            # with any own reservation revoked above without an
            # edge): stop the watcher so recovery cannot re-send
            # release edges, and remove only this session's records.
            stop_bulb_watch
            bulb_session_remove_own "$_bself_pid" "$_bself_start" "$_bself_boot"
            bulb_cancel_remove_own "$_bowner"
        fi
        log "bulb exit held_cs=$_held_cs requested=${_secs}s"
        if [ "$_block" = 1 ]; then exec 8>&-; _block=0; fi
        exit "$_bc_exit_rc"
    }
    trap '_bstop=1' TERM INT
    trap bulb_cleanup EXIT
    {
        printf 'pid=%s\nstart=%s\nboot_id=%s\nowner=%s\n' "$_bself_pid" "$_bself_start" "$_bself_boot" "$_bowner"
    } > "$RT/bulb-session.pid.tmp.$$" 2>/dev/null && mv "$RT/bulb-session.pid.tmp.$$" "$RT/bulb-session.pid" 2>/dev/null || { log "bulb session publish failed"; return 69; }
    # Crash recovery must be proven live before we press anything:
    # if the watcher cannot be spawned/verified, refuse (no press).
    if ! spawn_bulb_watch; then
        printf 'bulb crash-recovery watcher unavailable\n' >&2
        log "bulb refused watcher unavailable secs=$_secs"
        return 69
    fi
    # Power protection must actually be held before pressing; a
    # failed acquire presses nothing (lease or watcher never faked).
    if ! power_call acquire "$D_HOLDER" 60 $$; then
        printf 'bulb power lease acquire failed\n' >&2
        log "bulb refused power-lease acquire failed secs=$_secs"
        return 69
    fi
    _blease=1
    if bulb_cancel_requested; then
        log "bulb cancelled before S1; nothing pressed"
        return 0
    fi
    "$D_HELPER" down1 >/dev/null 2>&1
    _drc=$?
    if [ "$_drc" != 0 ]; then
        # An abnormal helper exit can still have pressed S1 (the
        # edge landed and the ledger is at ":p" before the helper
        # died). Sync D_HELD from this session's exact ledger so
        # the EXIT trap unwinds S2 then S1 and retains the watcher
        # if that fails; a pure ":r" raises no flag and sends no
        # edge. The original nonzero rc is preserved either way.
        if ! sync_held_from_ledger "$_bowner"; then
            _buncertain=1
            log "bulb down1 abnormal rc=$_drc; ledger unreadable, held state uncertain"
        fi
        if [ "$_drc" = 77 ]; then
            printf 'bulb press gate closed in helper binary\n' >&2
            log "bulb helper gate closed at down1 secs=$_secs"
            return 77
        fi
        printf 'bulb S1 press failed rc=%s\n' "$_drc" >&2
        return "$_drc"
    fi
    D_HELD1=1
    # TERM/cancel that landed during S1 must not proceed to S2: the
    # EXIT trap pairs S1 up and S2 is never pressed.
    if bulb_cancel_requested; then
        log "bulb aborted after S1 before S2; S2 not pressed"
        return 0
    fi
    "$D_HELPER" down2 >/dev/null 2>&1
    _drc=$?
    if [ "$_drc" != 0 ]; then
        # Same abnormal-exit recovery as down1: a pressed S2 at
        # ":p" under this session must raise D_HELD2 so cleanup
        # releases S2 before S1 (never up1 alone past a held S2),
        # while a pure S2 ":r" sends no edge. Original rc kept.
        if ! sync_held_from_ledger "$_bowner"; then
            _buncertain=1
            log "bulb down2 abnormal rc=$_drc; ledger unreadable, held state uncertain"
        fi
        if [ "$_drc" = 77 ]; then
            printf 'bulb press gate closed in helper binary\n' >&2
            log "bulb helper gate closed at down2 secs=$_secs"
            return 77
        fi
        printf 'bulb S2 press failed rc=%s\n' "$_drc" >&2
        return "$_drc"
    fi
    D_HELD2=1
    # Exposure clock starts only now that S2 is confirmed down: press
    # latency before it can never shorten the timed hold, and a wall
    # jump can neither end it early nor extend it. Every exit from
    # here (expiry, cancel file, TERM/INT, error return) passes the
    # EXIT trap, which releases S2 then S1 via release_held.
    _bstart_cs=$(mono_cs)
    _bend_cs=$((_bstart_cs + _secs * 100))
    log "bulb hold start secs=$_secs"
    _last_renew_cs=$(mono_cs)
    while [ "$_bstop" = 0 ]; do
        _now_cs=$(mono_cs)
        [ "$_now_cs" -lt "$_bend_cs" ] || break
        bulb_cancel_requested && break
        _remain=$(( (_bend_cs - _now_cs + 99) / 100 ))
        state_write "phase=bulb-hold
reason=running
pid=$$
remaining=$_remain
updated=$(now_epoch)"
        sleep 1 2>/dev/null || sleep 1
        if [ $(( $(mono_cs) - _last_renew_cs )) -ge 1500 ]; then
            # Losing the power lease mid-hold exits promptly (keys
            # pair up via the EXIT trap) instead of holding unprotected.
            if ! power_call renew "$D_HOLDER" 60 $$; then
                _bfail=1
                log "bulb power lease renew failed; exiting hold"
                break
            fi
            _last_renew_cs=$(mono_cs)
        fi
    done
    if bulb_cancel_requested; then
        log "bulb cancelled by request"
    elif [ "$_bstop" = 1 ]; then
        log "bulb stopped by signal"
    fi
    return "$_bfail"
}

# ---------------- front-end commands ----------------
cmd_start() {
    _cfg=$1
    [ -f "$_cfg" ] || { printf 'config not found: %s\n' "$_cfg" >&2; exit 65; }
    # Serialize the check+spawn window: two racing starts must not both
    # pass the pidfile check (the daemon's own refusal is the backstop).
    exec 8>"$STATE/start.lock" || exit 69
    flock -x 8 || { exec 8>&-; exit 69; }
    _ids=$(read_pidfile 2>/dev/null || echo '')
    set -- $_ids
    if [ -n "${1:-}" ]; then
        daemon_identity_state "$1" "${2:-}" "${3:-}"
        _inc_state=$?
        if [ "$_inc_state" = 0 ]; then
            printf 'interval already running pid=%s\n' "$1"
            exec 8>&-
            return 0
        fi
        if [ "$_inc_state" = 2 ]; then
            # Alive but unverifiable (/proc start/boot unreadable):
            # treat as running. Do not delete its pidfile/stop file
            # and do not spawn a successor on a transient read.
            printf 'interval already running pid=%s\n' "$1"
            log "start refused incumbent identity unverifiable pid=$1; not taking over"
            exec 8>&-
            return 0
        fi
    fi
    # Only a provably dead/replaced incumbent (state 1) or no
    # pidfile reaches here: reclaim pidfile, stale stop, status.
    rm -f "$PIDFILE" "$RT/stop-request" "$STATUSF"
    cp "$_cfg" "$STATE/config" 2>/dev/null || { printf 'state not writable\n' >&2; exit 69; }
    # 8>&- on every launch: the start lock protects only this
    # parent's check+spawn window. The daemon (and anything it in
    # turn spawns) must not inherit fd 8, or it would hold start.lock
    # for its whole lifetime and a second `start` would block on
    # flock instead of seeing the live pidfile and returning.
    if command -v setsid >/dev/null 2>&1; then
        setsid /bin/sh "$SELF" run "$STATE/config" </dev/null >>"$LOGF" 2>&1 8>&- &
    elif command -v nohup >/dev/null 2>&1; then
        nohup /bin/sh "$SELF" run "$STATE/config" </dev/null >>"$LOGF" 2>&1 8>&- &
    else
        /bin/sh "$SELF" run "$STATE/config" </dev/null >>"$LOGF" 2>&1 8>&- &
    fi
    _deadline=$(( $(mono_cs) + 300 ))
    _started=0
    while [ "$(mono_cs)" -lt "$_deadline" ]; do
        # Mere pidfile existence is not success: it must name a live
        # daemon (pid+start+boot). A directory or foreign/stale file
        # at that path never counts.
        _ids=$(read_pidfile 2>/dev/null || echo '')
        set -- $_ids
        if [ -n "${1:-}" ]; then
            daemon_identity_state "$1" "${2:-}" "${3:-}"
            _started_state=$?
            if [ "$_started_state" != 1 ]; then
                _started=1
                break
            fi
        fi
        # A run that finishes inside the wait window already removed its
        # pidfile in cleanup; its finished status is the success signal.
        if [ "$(sed -n 's/^phase=//p' "$STATUSF" 2>/dev/null | head -1)" = finished ]; then
            _started=1
            break
        fi
        sleep 1 2>/dev/null || sleep 1
    done
    if [ "$_started" = 1 ]; then
        printf 'interval started\n'
        exec 8>&-
        return 0
    fi
    printf 'interval daemon did not start; see log\n' >&2
    exec 8>&-
    return 69
}
cmd_stop() {
    touch "$RT/stop-request" 2>/dev/null || :
    _ids=$(read_pidfile 2>/dev/null || echo '')
    set -- $_ids
    if [ -z "${1:-}" ]; then
        printf 'interval not running\n'
        return 0
    fi
    if daemon_identity_ok "$1" "${2:-}" "${3:-}"; then
        kill -TERM "$1" 2>/dev/null || :
        _deadline=$(( $(mono_cs) + 500 ))
        while [ "$(mono_cs)" -lt "$_deadline" ]; do
            kill -0 "$1" 2>/dev/null || break
            sleep 1 2>/dev/null || sleep 1
        done
    fi
    # Opportunistic bounded recovery: if the daemon died without
    # cleanup (or is still exiting), light the panel only when the
    # ledger owner is gone - the helper enforces that check.
    _helper=${NX_INTERVAL_HELPER:-$HELPER_DEFAULT}
    [ -x "$_helper" ] && lcd_recover_bounded "$_helper" || :
    printf 'interval stop requested\n'
}
cmd_status() {
    _ids=$(read_pidfile 2>/dev/null || echo '')
    set -- $_ids
    _alive=0
    if [ -n "${1:-}" ] && daemon_identity_ok "$1" "${2:-}" "${3:-}"; then
        _alive=1
    fi
    printf 'daemon_alive=%s\n' "$_alive"
    [ -f "$STATUSF" ] && cat "$STATUSF"
    /bin/sh "$POWER" status 2>/dev/null || printf 'power_leases=unknown\n'
    _helper=${NX_INTERVAL_HELPER:-$HELPER_DEFAULT}
    if [ "$_alive" = 0 ] && [ -x "$_helper" ]; then
        lcd_recover_bounded "$_helper" || :
    fi
    if [ -x "$_helper" ] && "$_helper" lcd probe >/dev/null 2>&1; then
        printf 'lcd_off_available=1\n'
    else
        printf 'lcd_off_available=0\n'
    fi
    if bulb_status_available; then
        printf 'bulb_available=1\n'
    else
        printf 'bulb_available=0\n'
    fi
}

case ${1:-} in
    start)
        [ "$#" -eq 2 ] || exit 64
        cmd_start "$2" ;;
    stop)
        [ "$#" -eq 1 ] || exit 64
        cmd_stop ;;
    status)
        [ "$#" -eq 1 ] || exit 64
        cmd_status ;;
    run)
        [ "$#" -eq 2 ] || exit 64
        run_daemon "$2" ;;
    lcd-watch)
        [ "$#" -eq 5 ] || exit 64
        lcd_watch "$2" "$3" "$4" "$5" ;;
    bulb-watch)
        [ "$#" -eq 6 ] || exit 64
        bulb_watch "$2" "$3" "$4" "$5" "$6" ;;
    bulb)
        [ "$#" -eq 2 ] || exit 64
        bulb_run "$2" ;;
    bulb-cancel)
        [ "$#" -eq 1 ] || exit 64
        cmd_bulb_cancel ;;
    *)
        printf 'usage: %s start <config>|stop|status|bulb <sec>|bulb-cancel\n' "$0" >&2
        exit 64 ;;
esac
