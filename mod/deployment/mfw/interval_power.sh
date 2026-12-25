#!/bin/sh
# I01 - temporary sleep-prevention leases over the stock power-timer path.
#
# Real path (verified in-tree, see runtime/settings_runtime_blob.c and
# docs/RUNTIME_CONTROL_INTERFACES.md): the settings_runtime --power-only
# Ecore wrapper polls /var/run/nx300m-settings-request.
# "pt 1 <tick> <expires_boottime> <camera_pid> <camera_start>\n" calls
# stock UI_Set_Power_Timer(true), stopping Ecore timers 0x28/0x29/0x2c;
# "pt 0 <tick>\n" restores stock timers. The blob deduplicates by content
# (every write carries a fresh tick), accepts a renewal only when it names
# its own live camera process (pid + /proc starttime) and an unexpired
# CLOCK_BOOTTIME deadline (capped at 45 s), and keeps its own watchdog so a
# crashed holder cannot pin power forever or hand a stale request to a new
# consumer process.
# This script NEVER writes vconf pwrmgr directly (that path hung cameras).
#
# Lease protocol (handover for nxui / remote / panel-actions integration):
#   One file per holder: $RT/power-<holder>.lease with lines
#     holder=<name> pid=<pid|0> boot_id=<id> expires=<epoch>
#     expires_mono=<mono-cs> start=<procstart|->  (expiry judged by mono
#     when present; legacy epoch-only leases still accepted)
#   holder: [a-z0-9_-]{1,32}. pid>0 leases die with their owner (pid reuse is
#   fenced by the /proc/<pid>/stat starttime). pid=0 leases are trusted
#   until expiry only (short-lived commands). A lease is valid iff boot_id
#   matches, owner alive (pid>0), and expires > now; reconcile() reaps
#   invalid leases. reconcile() writes "pt 1" while >=1 valid lease exists
#   and writes "pt 0" only when this manager was the one that turned it on
#   ($RT/power-state), so the panel's own pt writes are never blindly reset;
#   integration must replace nxui's blind "pt 0" on exit with a reconcile()
#   call (or a panel-* lease) - see mod/metol/interval_integration.md.
#
# Keeper: panel-actions' keepawake-on is a one-time
#   acquire panel-ui 1800 0
# after which the panel closes and nobody renews. acquire therefore
# spawns one detached keeper per holder (setsid/nohup, stdio to
# /dev/null, lock fds closed in the child). The keeper calls
# reconcile() every 5 s - a fresh pt tick each time, well inside the
# blob's 45 s watchdog - for exactly as long as the holder's lease
# file stays valid, and exits (final reconcile restores pt 0 when it
# was the last holder) once the lease is released, expires on its
# monotonic deadline, or its pid>0 owner dies. The keeper NEVER
# rewrites the lease file: expiry/release stay authoritative, so the
# panel-ui lease keeps its original ttl (1800 s) with no infinite
# extension. One keeper per holder is enforced by a per-holder flock
# (keeper.lock, fd 9 held for the keeper's life) plus a short
# keeper-exit flock (fd 8) serialising the keeper's exit decision
# against ensure_keeper's check+spawn, so a fast off/on neither
# duplicates keepers nor resurrects a released lease. release()
# signals the keeper (identity-checked pidfile) so off is immediate.
#
# Commands:
#   acquire <holder> <ttl_sec> [pid]   renew <holder> <ttl_sec> [pid]
#   release <holder>                   reconcile
#   status                             hold <holder> <seconds>  (foreground)
#   lcd-off-available                  (exit 0 iff a real LCD-off hook exists)
#   keeper <holder>                    (internal: detached loop spawned by acquire)
#
# Environment overrides (camera defaults in brackets):
#   NX_INTERVAL_RUNTIME   [/var/run/nx300m-interval]
#   NX_POWER_REQUEST      [/var/run/nx300m-settings-request]
#   NX_INTERVAL_BOOTSTRAP [/var/run/nx300m-settings-bootstrap]
#   NX300M_MOD_ROOT       [/mnt/mmc/nx300m-mod]
#   NX_INTERVAL_NO_ARM=1  skip settings_runtime arming (mock/offline tests)
# Exit codes: 0 ok, 64 usage, 69 refused (bad holder/loader), 1 failure.
set -u

RT=${NX_INTERVAL_RUNTIME:-/var/run/nx300m-interval}
REQUEST=${NX_POWER_REQUEST:-/var/run/nx300m-settings-request}
BOOTSTRAP=${NX_INTERVAL_BOOTSTRAP:-/var/run/nx300m-settings-bootstrap}
ROOT=${NX300M_MOD_ROOT:-/mnt/mmc/nx300m-mod}
# Per-process pt tick sequence: pt_write is only called directly (never
# in a subshell), so this keeps every tick distinct in this process even
# for back-to-back writes inside the same centisecond and epoch second.
_PT_SEQ=0
# Absolute path to this script, for spawning the detached keeper.
SELF=$0
case $SELF in
    /*) ;;
    */*) SELF="$(pwd)/$SELF" ;;
    *)
        _sc=$(command -v "$SELF" 2>/dev/null || :)
        case $_sc in /*) SELF=$_sc ;; *) SELF="$(pwd)/$SELF" ;; esac
        ;;
esac
umask 077

now_epoch() { date +%s; }
mono_cs() {
    # Centiseconds from /proc/uptime: immune to wall-clock sync jumps.
    # Degraded fallback (no /proc/uptime): epoch centiseconds so relative
    # deadlines still advance; only used where no monotonic source exists.
    _mc_s= _mc_f= _mc_r=
    if IFS='. ' read -r _mc_s _mc_f _mc_r < /proc/uptime 2>/dev/null; then
        case $_mc_s in *[!0-9]*|'') ;; *)
            case $_mc_f in *[!0-9]*) _mc_f=0 ;; esac
            while [ "${#_mc_f}" -gt 2 ]; do _mc_f=${_mc_f%?}; done
            while [ "${#_mc_f}" -lt 2 ]; do _mc_f=${_mc_f}0; done
            # 1$_mc_f-100 (not bare _mc_f): a leading-zero fraction like 08
            # would be parsed as octal by ash/dash arithmetic.
            printf '%s\n' "$((_mc_s * 100 + 1$_mc_f - 100))"
            return
            ;;
        esac
    fi
    printf '%s\n' "$(( $(now_epoch) * 100 ))"
}
mono_s() { printf '%s\n' "$(( $(mono_cs) / 100 ))"; }
boot_id() {
    _bi_b=
    IFS= read -r _bi_b < /proc/sys/kernel/random/boot_id 2>/dev/null || _bi_b=unknown
    printf '%s\n' "${_bi_b:-unknown}"
}
proc_start() {
    # Field 22 of /proc/<pid>/stat (after comm). Empty when unavailable.
    # Parses by stripping words instead of `set --`, so no caller state
    # (positional parameters included) is ever touched.
    [ -n "${1:-}" ] && [ "$1" != 0 ] || return 0
    case $1 in *[!0-9]*) return 0 ;; esac
    _ps_line=
    IFS= read -r _ps_line 2>/dev/null < "/proc/$1/stat" || return 0
    _ps_rest=${_ps_line##*) }
    _ps_i=0
    while [ "$_ps_i" -lt 19 ]; do
        case $_ps_rest in
            *' '*) _ps_rest=${_ps_rest#* } ;;
            *) return 0 ;;
        esac
        _ps_i=$((_ps_i + 1))
    done
    printf '%s\n' "${_ps_rest%% *}"
}
norm_num() {
    # Strip leading zeros so shell arithmetic never reads octal ("010")
    # or rejects "08". Non-numeric input passes through unchanged.
    _nn_v=${1:-}
    case $_nn_v in
        *[!0-9]*|'') printf '%s\n' "$_nn_v"; return ;;
    esac
    while :; do
        case $_nn_v in
            0?*) _nn_v=${_nn_v#0} ;;
            *) break ;;
        esac
    done
    printf '%s\n' "$_nn_v"
}
valid_holder() {
    case ${1:-} in ''|*[!a-z0-9_-]*) return 1 ;; esac
    [ "${#1}" -le 32 ]
}
mkdir -p "$RT" 2>/dev/null || exit 69

lcd_off_hook() {
    if [ -n "${NX_INTERVAL_LCD_OFF_HOOK:-}" ]; then
        printf '%s\n' "$NX_INTERVAL_LCD_OFF_HOOK"
    else
        printf '%s\n' "$ROOT/bin/interval_lcd_off.sh"
    fi
}
find_power_loader() {
    # Sets _ta_loader (the intended shared output for try_arm_loader).
    _ta_loader=
    for _fl_cand in "${NX_INTERVAL_LOADER:-}" \
        ${NX300M_MFW_RAM_BASE:+$NX300M_MFW_RAM_BASE/runtime/bin/settings_runtime.arm} \
        "$ROOT/bin/settings_runtime.arm"; do
        if [ -n "$_fl_cand" ] && [ -x "$_fl_cand" ] && [ ! -L "$_fl_cand" ]; then
            _ta_loader=$_fl_cand
            break
        fi
    done
}
consumer_fingerprint() {
    # $1 = pid. Prints "<startticks>|<exe>" for that pid (both empty
    # when absent): pid + starttime + exe identity of one consumer
    # process instance, as the loader's own admission checks it.
    _cf_pid=${1:-}
    _cf_start=$(proc_start "$_cf_pid")
    _cf_exe=$(readlink "/proc/$_cf_pid/exe" 2>/dev/null || :)
    printf '%s|%s\n' "$_cf_start" "$_cf_exe"
}
arm_mark_verified() {
    # $1 = mono sec, $2 = consumer pid. Callers pass a pid only when a
    # region=1 status answer named it; an empty pid writes unusable
    # cache that verified_cache_ok always rejects.
    _av_fp=$(consumer_fingerprint "${2:-}")
    {
        printf 'mono=%s\n' "${1:-0}"
        printf 'pid=%s\n' "${2:-}"
        printf 'fingerprint=%s\n' "$_av_fp"
    } > "$RT/arm-verified" 2>/dev/null || :
}
verified_cache_ok() {
    # $1 = now (mono sec). rc 0 only with a present, well-formed,
    # nonzero, unexpired (<60 s) cache whose bound consumer identity
    # (pid + fingerprint) still matches the live process and whose
    # BOOTSTRAP marker still exists. A missing/garbage/legacy cache
    # is never "verified at time 0": in the first 60 s after boot
    # that would otherwise pass unverified.
    _vc_now=${1:-0}
    _vc_mono= _vc_pid= _vc_fp=
    _vc_have_fp=0
    [ -f "$RT/arm-verified" ] && [ ! -L "$RT/arm-verified" ] || return 1
    while IFS='=' read -r _vc_k _vc_v; do
        case $_vc_k in
            mono) _vc_mono=$_vc_v ;;
            pid) _vc_pid=$_vc_v ;;
            fingerprint) _vc_fp=$_vc_v; _vc_have_fp=1 ;;
        esac
    done < "$RT/arm-verified"
    [ "$_vc_have_fp" = 1 ] || return 1
    # An empty fingerprint ("|", pid absent at verification time)
    # binds nothing: it would trivially re-match forever. Require
    # both identity parts present and a real separator.
    _vc_fstart=${_vc_fp%%|*}
    _vc_fexe=${_vc_fp#*|}
    [ -n "$_vc_fstart" ] && [ -n "$_vc_fexe" ] && [ "$_vc_fstart" != "$_vc_fp" ] || return 1
    case $_vc_mono in *[!0-9]*|'') return 1 ;; esac
    _vc_mono=$(norm_num "$_vc_mono")
    [ "$_vc_mono" != 0 ] || return 1
    case $_vc_pid in *[!0-9]*|'') return 1 ;; esac
    _vc_pid=$(norm_num "$_vc_pid")
    [ "$_vc_pid" != 0 ] || return 1
    [ "$_vc_mono" -le "$_vc_now" ] || return 1
    [ $((_vc_now - _vc_mono)) -lt 60 ] || return 1
    [ -e "$BOOTSTRAP" ] || return 1
    [ "$(consumer_fingerprint "$_vc_pid")" = "$_vc_fp" ]
}
loader_status_tri() {
    # $1 = loader. Sets _ls_state: 0 = region=1 proven, 1 = explicit
    # region=0 (a parseable status answer naming no live install),
    # 2 = inconclusive (error/timeout/unparseable). Sets _ls_pid from
    # a parseable answer. BusyBox timeout is `-t SECS' (camera), GNU
    # timeout is `SECS'; the GNU form is tried only when the BusyBox
    # form was refused outright (rc 125-127), never after a genuine
    # timeout (124). The function itself always returns 0.
    _ls_loader=${1:-}
    _ls_state=2
    _ls_pid=
    _ls_out=$(timeout -t 2 "$_ls_loader" status 2>/dev/null)
    _ls_rc=$?
    if [ "$_ls_rc" = 125 ] || [ "$_ls_rc" = 126 ] || [ "$_ls_rc" = 127 ]; then
        _ls_out=$(timeout 2 "$_ls_loader" status 2>/dev/null)
        _ls_rc=$?
    fi
    [ "$_ls_rc" = 0 ] || return 0
    set -- $_ls_out
    [ "$#" -ge 2 ] || return 0
    case $1 in *[!0-9]*) return 0 ;; esac
    case $2 in *[!0-9]*) return 0 ;; esac
    _ls_pid=$1
    if [ "$2" = 1 ]; then
        _ls_state=0
    else
        _ls_state=1
    fi
    return 0
}
try_arm_loader() {
    # Consumer-install contract (runtime/settings_runtime.c): the real
    # loader is a one-shot ptrace installer, not a daemon. It scans
    # /proc for exactly one /usr/bin/di-camera-app-nx300, installs the
    # blob there (its select wrapper then polls REQUEST inside that
    # stock process and writes BOOTSTRAP on first use), and exits 0
    # only when the install - or an already-installed region found in
    # the live chain - is verified. `status' is the read-only query
    # for the same region proof. nxui's own arm is fire-and-forget
    # because the panel must not block, but this script's acquire is
    # already synchronous (nxui service_power_lease waitpids it and
    # checks its exit code), so a pt write may only report success
    # with consumer evidence, bounded to a short poll - never the
    # installer's own 20 s supervision deadline:
    #   E1 NX_INTERVAL_NO_ARM=1 (mock consumer, unchanged)
    #   E2 identity-bound verified cache <60 s old (see
    #      verified_cache_ok; missing/bad/legacy cache never passes)
    #   E3 `<loader> status' region=1 right now, naming the consumer
    #      pid bound into the cache. An explicit region=0 answer is
    #      a definitive no. There is deliberately NO historical
    #      installer-record fallback: a past exit 0 is unbound to
    #      any current consumer and must never outvote a current
    #      status answer (or its absence). A slow installer that
    #      finishes after our poll is picked up by the next call's
    #      E3 status readback, without a second install.
    #   E4 a spawn we just made: recorded exit 0 within a 2 s poll
    #      AND the immediate status recheck explicitly region=1.
    #      Exit 0 alone is never the readback success: the stock
    #      process may exit between install completion and recheck
    #      (its scan then fails 69), and 69/timeout/unparseable
    #      rechecks must fail, not borrow the installer's code.
    #      The BOOTSTRAP marker text/mtime alone NEVER counts.
    # No evidence (loader missing, installer refused, stock app not
    # found) returns 1 so reconcile/acquire/hold fail instead of
    # writing pt requests nobody consumes. Spawn attempts are
    # throttled to 30 s; a missing arm-last means never attempted and
    # is tried immediately, including in the first 30 s after boot.
    _ta_consumer_pid=
    [ "${NX_INTERVAL_NO_ARM:-0}" = 1 ] && return 0
    _ta_now=$(mono_s)
    if verified_cache_ok "$_ta_now"; then
        _ta_consumer_pid=${_vc_pid:-}
        return 0
    fi
    find_power_loader
    if [ -n "$_ta_loader" ]; then
        loader_status_tri "$_ta_loader"
        if [ "$_ls_state" = 0 ]; then
            _ta_consumer_pid=${_ls_pid:-}
            [ -n "$_ls_pid" ] && arm_mark_verified "$_ta_now" "$_ls_pid"
            return 0
        fi
    fi
    [ -n "$_ta_loader" ] || return 1
    _ta_last=0
    _ta_have_last=0
    if [ -f "$RT/arm-last" ] && IFS= read -r _ta_last < "$RT/arm-last"; then
        _ta_have_last=1
    fi
    case $_ta_last in *[!0-9]*|'') _ta_last=0; _ta_have_last=0 ;; esac
    _ta_last=$(norm_num "$_ta_last")
    # A stored value ahead of monotonic time is a pre-monotonic (epoch)
    # leftover from the same boot; treat it as stale, never as future.
    if [ "$_ta_last" -gt "$_ta_now" ]; then
        _ta_last=0
        _ta_have_last=0
    fi
    if [ "$_ta_have_last" = 1 ] && [ $((_ta_now - _ta_last)) -lt 30 ]; then
        return 1
    fi
    printf '%s\n' "$_ta_now" > "$RT/arm-last" 2>/dev/null || :
    _ta_rcf="$RT/arm-rc"
    rm -f "$_ta_rcf"
    # Detached wrapper records the installer's exit code for the poll
    # below. 7>&- 8>&- 9>&-: this shell may hold the reconcile lock
    # (fd 7, from reconcile), the keeper claim (fd 9) or the
    # keeper-exit lock (fd 8); none may be inherited by a process that
    # outlives this call.
    if command -v setsid >/dev/null 2>&1; then
        setsid /bin/sh -c '"$0" --power-only 1 </dev/null >/dev/null 2>&1; _rc=$?; read _a _b < /proc/uptime 2>/dev/null || _a=$(date +%s 2>/dev/null || echo 0); printf "%s %s\n" "$_rc" "${_a%%.*}" >"$1"' "$_ta_loader" "$_ta_rcf" </dev/null >/dev/null 2>&1 7>&- 8>&- 9>&- &
    elif command -v nohup >/dev/null 2>&1; then
        nohup /bin/sh -c '"$0" --power-only 1 </dev/null >/dev/null 2>&1; _rc=$?; read _a _b < /proc/uptime 2>/dev/null || _a=$(date +%s 2>/dev/null || echo 0); printf "%s %s\n" "$_rc" "${_a%%.*}" >"$1"' "$_ta_loader" "$_ta_rcf" </dev/null >/dev/null 2>&1 7>&- 8>&- 9>&- &
    else
        /bin/sh -c '"$0" --power-only 1 </dev/null >/dev/null 2>&1; _rc=$?; read _a _b < /proc/uptime 2>/dev/null || _a=$(date +%s 2>/dev/null || echo 0); printf "%s %s\n" "$_rc" "${_a%%.*}" >"$1"' "$_ta_loader" "$_ta_rcf" </dev/null >/dev/null 2>&1 7>&- 8>&- 9>&- &
    fi
    _ta_i=0
    while [ "$_ta_i" -lt 20 ]; do
        if [ -f "$_ta_rcf" ]; then
            _ta_rc=$(cat "$_ta_rcf" 2>/dev/null || :)
            set -- $_ta_rc
            case ${1:-} in
                0)
                    # Installer exit 0 only earns a recheck: success
                    # requires the CURRENT status answer region=1.
                    # Explicit region=0, inconclusive (69/timeout/
                    # unparseable) all fail - the exit code must not
                    # stand in for a readback it cannot provide.
                    loader_status_tri "$_ta_loader"
                    if [ "$_ls_state" != 0 ]; then
                        return 1
                    fi
                    _ta_consumer_pid=${_ls_pid:-}
                    [ -n "$_ls_pid" ] && arm_mark_verified "$_ta_now" "$_ls_pid"
                    return 0
                    ;;
                *[!0-9]*|'') ;;
                *)
                    return 1
                    ;;
            esac
        fi
        sleep 0.1 2>/dev/null || sleep 1
        _ta_i=$((_ta_i + 1))
    done
    loader_status_tri "$_ta_loader"
    if [ "$_ls_state" = 0 ]; then
        _ta_consumer_pid=${_ls_pid:-}
        [ -n "$_ls_pid" ] && arm_mark_verified "$_ta_now" "$_ls_pid"
        return 0
    fi
    return 1
}
pt_write() {
    # $1 = 0|1. Unique tick forces the blob content-change detection:
    # epoch + pid + per-process sequence + uptime seconds stay distinct even
    # for same-second repeat writes, and a wall-clock jump cannot make a tick
    # repeat (seq/uptime still advance). A pt 1 request also carries the
    # absolute CLOCK_BOOTTIME deadline and the consumer camera's pid/starttime
    # identity so a residual request can never be accepted by a new process.
    _PT_SEQ=$((_PT_SEQ + 1))
    _pw_uptime=
    IFS= read -r _pw_uptime < /proc/uptime 2>/dev/null || _pw_uptime=
    _pw_up=${_pw_uptime%% *}
    _pw_up=${_pw_up%%.*}
    case $_pw_up in ''|*[!0-9]*) _pw_up= ;; esac
    [ -z "$_pw_up" ] || _pw_up=$(norm_num "$_pw_up")
    _pw_tick="$(now_epoch).$$.$_PT_SEQ.${_pw_up:-0}"
    _pw_line=
    if [ "$1" = 1 ]; then
        # No monotonic source means no safe absolute deadline: fail instead
        # of writing an unbound or wall-clock-based lease.
        [ -n "$_pw_up" ] || return 1
        _pw_exp=$((_pw_up + 45))
        _pw_cpid=${_ta_consumer_pid:-}
        _pw_cstart=
        case $_pw_cpid in ''|*[!0-9]*|0) _pw_cpid= ;; *) _pw_cstart=$(proc_start "$_pw_cpid") ;; esac
        case $_pw_cstart in ''|*[!0-9]*|0) _pw_cpid= _pw_cstart= ;; esac
        if [ -n "$_pw_cpid" ] && [ -n "$_pw_cstart" ]; then
            _pw_line="pt 1 $_pw_tick $_pw_exp $_pw_cpid $_pw_cstart"
        elif [ "${NX_INTERVAL_NO_ARM:-0}" = 1 ]; then
            # Offline mock consumer (E1) has no camera identity; a real blob
            # rejects pid 0, so this unbound request can never arm a device.
            _pw_line="pt 1 $_pw_tick $_pw_exp 0 0"
        else
            # Never publish an unverified identity: reconcile/acquire must
            # report failure instead of claiming protection nobody applies.
            return 1
        fi
    else
        _pw_line="pt 0 $_pw_tick"
    fi
    _pw_tmp="$REQUEST.tmp.$$"
    # mv onto a directory would "succeed" by moving the temp file INTO
    # it without ever updating REQUEST - refuse that as the failure it is.
    if [ -d "$REQUEST" ] && [ ! -L "$REQUEST" ]; then
        return 1
    fi
    if printf '%s\n' "$_pw_line" > "$_pw_tmp" 2>/dev/null; then
        mv "$_pw_tmp" "$REQUEST" 2>/dev/null || { rm -f "$_pw_tmp"; return 1; }
        [ -f "$REQUEST" ] || return 1
        return 0
    fi
    return 1
}
lease_valid() {
    # $1 = lease file. Prints nothing; rc 0 iff valid right now.
    # All variables are _lv_-prefixed: callers (reconcile loops, hold,
    # keeper) keep their own state in disjoint names, so validating one
    # holder can never overwrite another holder's name/pid in a caller.
    _lv_f=${1:-}
    [ -f "$_lv_f" ] && [ ! -L "$_lv_f" ] || return 1
    _lv_holder= _lv_pid= _lv_boot= _lv_exp= _lv_expm= _lv_start=
    while IFS='=' read -r _lv_k _lv_v; do
        case $_lv_k in
            holder) _lv_holder=$_lv_v ;;
            pid) _lv_pid=$_lv_v ;;
            boot_id) _lv_boot=$_lv_v ;;
            expires) _lv_exp=$_lv_v ;;
            expires_mono) _lv_expm=$_lv_v ;;
            start) _lv_start=$_lv_v ;;
        esac
    done < "$_lv_f"
    _lv_pid=$(norm_num "$_lv_pid")
    case $_lv_exp in *[!0-9]*|'') return 1 ;; esac
    [ "$_lv_boot" = "$(boot_id)" ] || return 1
    case ${_lv_pid:-} in *[!0-9]*|'') return 1 ;; esac
    if [ "$_lv_pid" != 0 ]; then
        kill -0 "$_lv_pid" 2>/dev/null || return 1
        _lv_now_start=$(proc_start "$_lv_pid")
        if [ -n "$_lv_start" ] && [ "$_lv_start" != - ] && [ -n "$_lv_now_start" ]; then
            [ "$_lv_now_start" = "$_lv_start" ] || return 1
        fi
    fi
    # Expiry is judged on the monotonic field when the writer provided
    # one, so a wall-clock jump can neither reap a live lease early nor
    # pin it an hour long. Legacy epoch-only leases keep epoch expiry.
    if [ -n "${_lv_expm:-}" ] && [ "$_lv_expm" != - ]; then
        case $_lv_expm in *[!0-9]*|'') return 1 ;; esac
        [ "$_lv_expm" -gt "$(mono_cs)" ] || return 1
    else
        [ "$_lv_exp" -gt "$(now_epoch)" ] || return 1
    fi
    return 0
}
reconcile() {
    # Serialize concurrent holders; flock is a stock BusyBox applet here.
    # A failed pt_write is a failure (rc 1) with power-state left
    # untouched so the next reconcile retries; never fake success.
    _re_lock="$RT/power.lock"
    _re_fd=
    if command -v flock >/dev/null 2>&1; then
        _re_fd=7
        eval "exec $_re_fd>\"$_re_lock\"" 2>/dev/null || _re_fd=
        if [ -n "${_re_fd:-}" ]; then
            flock 7 2>/dev/null || :
        fi
    fi
    _re_any=0
    for _re_f in "$RT"/power-*.lease; do
        [ -e "$_re_f" ] || continue
        if lease_valid "$_re_f"; then
            _re_any=1
        else
            rm -f "$_re_f"
        fi
    done
    _re_state=off
    [ -f "$RT/power-state" ] && IFS= read -r _re_state < "$RT/power-state" || _re_state=off
    if [ "$_re_any" = 1 ]; then
        if ! try_arm_loader; then
            # No evidenced consumer: writing pt 1 would report
            # protection nobody applies. Fail so callers (acquire /
            # hold / nxui's leased flag) never claim a fake success;
            # the keeper retries on its next tick.
            _re_rc=1
        elif pt_write 1; then
            printf 'on\n' > "$RT/power-state" 2>/dev/null || :
            _re_rc=0
        else
            _re_rc=1
        fi
    elif [ "$_re_state" = on ]; then
        # Only we turn it off, and only if we turned it on.
        if pt_write 0; then
            printf 'off\n' > "$RT/power-state" 2>/dev/null || :
            _re_rc=0
        else
            _re_rc=1
        fi
    else
        _re_rc=0
    fi
    [ -n "${_re_fd:-}" ] && eval "exec ${_re_fd}>&-" 2>/dev/null || :
    return $_re_rc
}
write_lease() {
    _wl_holder=${1:-} _wl_ttl=${2:-} _wl_pid=${3:-0}
    valid_holder "$_wl_holder" || return 64
    case $_wl_ttl in *[!0-9]*|'') return 64 ;; esac
    _wl_ttl=$(norm_num "$_wl_ttl")
    [ "$_wl_ttl" -ge 5 ] && [ "$_wl_ttl" -le 86400 ] || return 64
    case $_wl_pid in *[!0-9]*|'') return 64 ;; esac
    _wl_pid=$(norm_num "$_wl_pid")
    _wl_start=-
    [ "$_wl_pid" != 0 ] && _wl_start=$(proc_start "$_wl_pid")
    [ -n "$_wl_start" ] || _wl_start=-
    _wl_exp=$(( $(now_epoch) + _wl_ttl ))
    _wl_expm=$(( $(mono_cs) + _wl_ttl * 100 ))
    _wl_target="$RT/power-$_wl_holder.lease"
    if [ -d "$_wl_target" ] && [ ! -L "$_wl_target" ]; then
        return 1
    fi
    _wl_tmp="$_wl_target.tmp.$$"
    {
        printf 'holder=%s\npid=%s\nboot_id=%s\nexpires=%s\nexpires_mono=%s\nstart=%s\n' \
            "$_wl_holder" "$_wl_pid" "$(boot_id)" "$_wl_exp" "$_wl_expm" "$_wl_start"
    } > "$_wl_tmp" 2>/dev/null || return 1
    mv "$_wl_tmp" "$_wl_target" || { rm -f "$_wl_tmp"; return 1; }
    [ -f "$_wl_target" ] || return 1
    return 0
}
read_keeper_pidfile() {
    # $1 = holder. Sets _kpf_pid/_kpf_start/_kpf_boot (the intended
    # interface: callers copy them into their own prefixed names at once).
    _kpf_pid= _kpf_start= _kpf_boot=
    _kpf_file="$RT/power-${1:-}.keeper.pid"
    [ -f "$_kpf_file" ] && [ ! -L "$_kpf_file" ] || return 1
    while IFS='=' read -r _kpf_k _kpf_v; do
        case $_kpf_k in
            pid) _kpf_pid=$_kpf_v ;;
            start) _kpf_start=$_kpf_v ;;
            boot_id) _kpf_boot=$_kpf_v ;;
        esac
    done < "$_kpf_file"
    return 0
}
keeper_alive() {
    # $1 = holder. rc 0 iff the pidfile describes a live keeper of this
    # boot (pid + /proc starttime fence against pid reuse, as leases).
    _ka_holder=${1:-}
    read_keeper_pidfile "$_ka_holder" || return 1
    _ka_pid=$(norm_num "$_kpf_pid") _ka_start=$_kpf_start _ka_boot=$_kpf_boot
    [ "$_ka_boot" = "$(boot_id)" ] || return 1
    case $_ka_pid in *[!0-9]*|''|0) return 1 ;; esac
    kill -0 "$_ka_pid" 2>/dev/null || return 1
    if [ -n "$_ka_start" ] && [ "$_ka_start" != - ]; then
        _ka_now=$(proc_start "$_ka_pid")
        if [ -n "$_ka_now" ]; then
            [ "$_ka_now" = "$_ka_start" ] || return 1
        fi
    fi
    return 0
}
keeper_pid() {
    # $1 = holder. Prints the live keeper pid (identity already checked).
    if keeper_alive "${1:-}"; then
        printf '%s\n' "$_ka_pid"
        return 0
    fi
    return 1
}
keeper_remove_own() {
    # $1 = holder. Removes the keeper pidfile only if it still names
    # this process - a successor keeper's pidfile is never deleted.
    _krm_holder=${1:-}
    read_keeper_pidfile "$_krm_holder" || return 0
    _krm_pid=$(norm_num "$_kpf_pid") _krm_start=$_kpf_start
    [ "$_krm_pid" = "$$" ] || return 0
    if [ -n "$_krm_start" ] && [ "$_krm_start" != - ]; then
        _krm_now=$(proc_start "$$")
        if [ -n "$_krm_now" ] && [ "$_krm_now" != "$_krm_start" ]; then
            return 0
        fi
    fi
    rm -f "$RT/power-$_krm_holder.keeper.pid"
    return 0
}
keeper_release_claim() {
    # Releases the cmd_keeper claim held in _kp_locked (flock fd 9) /
    # _kp_claim_owned (mkdir dir). Shared keeper state by design.
    if [ "${_kp_locked:-0}" = 1 ]; then
        flock -u 9 2>/dev/null || :
        exec 9>&-
        _kp_locked=0
    fi
    if [ "${_kp_claim_owned:-0}" = 1 ]; then
        rmdir "$_kp_claim" 2>/dev/null || :
        _kp_claim_owned=0
    fi
    return 0
}
lease_gen() {
    # $1 = lease file. Prints "pid|start|expires_mono" identifying one
    # lease generation. Empty when the file is missing/unreadable.
    _lg_f=${1:-}
    _lg_pid= _lg_start= _lg_expm=
    if [ -f "$_lg_f" ] && [ ! -L "$_lg_f" ]; then
        while IFS='=' read -r _lg_k _lg_v; do
            case $_lg_k in
                pid) _lg_pid=$_lg_v ;;
                start) _lg_start=$_lg_v ;;
                expires_mono) _lg_expm=$_lg_v ;;
            esac
        done < "$_lg_f"
    fi
    printf '%s|%s|%s\n' "$_lg_pid" "$_lg_start" "$_lg_expm"
}
ensure_keeper() {
    # $1 = holder. Ensures exactly one detached keeper is running for a
    # currently-valid lease. rc 0 also when no valid lease exists (the
    # dead-owner acquire contract: reconcile already reaped it and there
    # is nothing to keep). rc 1 only when a valid lease has no keeper.
    _ek_holder=${1:-}
    valid_holder "$_ek_holder" || return 64
    lease_valid "$RT/power-$_ek_holder.lease" || return 0
    # The keeper-exit flock (fd 8) serialises this check+spawn against a
    # keeper's exit decision: either the keeper is seen alive and its
    # exit re-check then finds the (possibly new) lease and continues,
    # or it is already gone and a fresh keeper is spawned below.
    _ek_lockf="$RT/power-$_ek_holder.keeper-exit.lock"
    _ek_locked=0
    if command -v flock >/dev/null 2>&1; then
        if eval "exec 8>\"$_ek_lockf\"" 2>/dev/null; then
            flock 8 2>/dev/null || :
            _ek_locked=1
        fi
    fi
    if keeper_alive "$_ek_holder"; then
        [ "$_ek_locked" = 1 ] && exec 8>&-
        return 0
    fi
    rm -f "$RT/power-$_ek_holder.keeper.pid"
    # Detached: own session (setsid where available), stdio to /dev/null
    # so no panel pipe is inherited, and 7>&- 8>&- 9>&- so neither the
    # reconcile lock, this exit lock, nor any keeper claim lock is held
    # by the child through an inherited duplicate fd.
    if command -v setsid >/dev/null 2>&1; then
        setsid /bin/sh "$SELF" keeper "$_ek_holder" </dev/null >/dev/null 2>&1 7>&- 8>&- 9>&- &
    elif command -v nohup >/dev/null 2>&1; then
        nohup /bin/sh "$SELF" keeper "$_ek_holder" </dev/null >/dev/null 2>&1 7>&- 8>&- 9>&- &
    else
        /bin/sh "$SELF" keeper "$_ek_holder" </dev/null >/dev/null 2>&1 7>&- 8>&- 9>&- &
    fi
    _ek_rc=1
    _ek_i=0
    while [ "$_ek_i" -lt 30 ]; do
        if keeper_alive "$_ek_holder"; then
            _ek_rc=0
            break
        fi
        sleep 0.1 8>&- 2>/dev/null || sleep 1 8>&-
        _ek_i=$((_ek_i + 1))
    done
    [ "$_ek_locked" = 1 ] && exec 8>&-
    return $_ek_rc
}
cmd_keeper() {
    # Foreground loop run by the detached keeper process. Claims the
    # per-holder keeper lock, publishes its identity, then reconciles
    # (fresh pt tick) every 5 s while its holder's lease stays valid.
    # Sleeps in 0.2 s slices (lock fds closed for sleep, so a killed
    # keeper cannot strand its claim lock inside a sleeping child),
    # checks lease existence every slice and fully re-validates the
    # lease on the monotonic clock once a second.
    _kp_holder=${1:-}
    valid_holder "$_kp_holder" || return 64
    _kp_pidf="$RT/power-$_kp_holder.keeper.pid"
    _kp_lockf="$RT/power-$_kp_holder.keeper.lock"
    _kp_exitf="$RT/power-$_kp_holder.keeper-exit.lock"
    _kp_claim="$RT/power-$_kp_holder.keeper.d"
    _kp_claim_owned=0
    _kp_locked=0
    if command -v flock >/dev/null 2>&1; then
        eval "exec 9>\"$_kp_lockf\"" 2>/dev/null || return 1
        flock -n 9 2>/dev/null || return 0
        _kp_locked=1
    else
        if ! mkdir "$_kp_claim" 2>/dev/null; then
            keeper_alive "$_kp_holder" && return 0
            rmdir "$_kp_claim" 2>/dev/null || return 0
            mkdir "$_kp_claim" 2>/dev/null || return 0
        fi
        _kp_claim_owned=1
    fi
    _kp_tmp="$_kp_pidf.tmp.$$"
    if ! { printf 'pid=%s\nstart=%s\nboot_id=%s\nholder=%s\n' \
            "$$" "$(proc_start $$)" "$(boot_id)" "$_kp_holder"; } > "$_kp_tmp" 2>/dev/null; then
        keeper_release_claim
        return 1
    fi
    if ! mv "$_kp_tmp" "$_kp_pidf" 2>/dev/null; then
        rm -f "$_kp_tmp"
        keeper_release_claim
        return 1
    fi
    if [ ! -f "$_kp_pidf" ]; then
        keeper_release_claim
        return 1
    fi
    _kp_gen=$(lease_gen "$RT/power-$_kp_holder.lease")
    _kp_stop=0
    trap '_kp_stop=1' TERM INT
    while [ "$_kp_stop" = 0 ]; do
        reconcile || :
        _kp_gone=0
        if [ "$_kp_stop" = 0 ]; then
            _kp_i=0
            while [ "$_kp_i" -lt 25 ] && [ "$_kp_stop" = 0 ]; do
                sleep 0.2 9>&- 8>&- 2>/dev/null || sleep 1 9>&- 8>&-
                _kp_i=$((_kp_i + 1))
                if [ $((_kp_i % 5)) = 0 ]; then
                    lease_valid "$RT/power-$_kp_holder.lease" || { _kp_gone=1; break; }
                    _kp_gen=$(lease_gen "$RT/power-$_kp_holder.lease")
                else
                    [ -e "$RT/power-$_kp_holder.lease" ] || { _kp_gone=1; break; }
                fi
            done
        fi
        [ "$_kp_stop" = 0 ] && [ "$_kp_gone" = 0 ] && continue
        # Exit decision under the keeper-exit flock: a lease reacquired
        # (fast off/on) or renewed while this keeper was deciding is
        # re-read here, under the same lock ensure_keeper spawns under,
        # so this keeper either keeps serving the new lease or removes
        # its pidfile and releases its claim BEFORE ensure_keeper can
        # spawn a successor (which then claims flock 9 cleanly).
        _kp_xlocked=0
        if command -v flock >/dev/null 2>&1; then
            if eval "exec 8>\"$_kp_exitf\"" 2>/dev/null; then
                flock 8 2>/dev/null || :
                _kp_xlocked=1
            fi
        fi
        # A TERM from an old release must not kill this keeper when a
        # NEW lease generation is now in place (re-acquire/renew after
        # that release removed the old lease): generation identity is
        # refreshed on every full validation above, and a trapped TERM
        # runs before any post-TERM refresh could update it. Same
        # generation + TERM still honours the TERM (manual stop).
        if lease_valid "$RT/power-$_kp_holder.lease"; then
            _kp_curgen=$(lease_gen "$RT/power-$_kp_holder.lease")
            if [ "$_kp_stop" = 0 ] || { [ -n "$_kp_curgen" ] && [ "$_kp_curgen" != "$_kp_gen" ]; }; then
                _kp_gen=$_kp_curgen
                _kp_stop=0
                [ "$_kp_xlocked" = 1 ] && exec 8>&-
                continue
            fi
        fi
        keeper_remove_own "$_kp_holder"
        keeper_release_claim
        [ "$_kp_xlocked" = 1 ] && exec 8>&-
        break
    done
    trap - TERM INT
    # Last holder out restores the stock timers (reconcile re-scans, so
    # a lease reacquired in the meantime is honoured, never clobbered).
    reconcile || :
    return 0
}
cmd_acquire() {
    _ca_holder=${1:-} _ca_ttl=${2:-} _ca_pid=${3:-$$}
    case $_ca_pid in *[!0-9]*|'') return 64 ;; esac
    _ca_pid=$(norm_num "$_ca_pid")
    write_lease "$_ca_holder" "$_ca_ttl" "$_ca_pid"
    _ca_rc=$?
    [ "$_ca_rc" = 0 ] || return "$_ca_rc"
    if ! reconcile; then
        # pt channel unreachable: roll the lease back rather than leave
        # a phantom lease that reports protection it cannot deliver.
        rm -f "$RT/power-$_ca_holder.lease"
        reconcile >/dev/null 2>&1 || :
        return 1
    fi
    if ! ensure_keeper "$_ca_holder"; then
        if lease_valid "$RT/power-$_ca_holder.lease"; then
            rm -f "$RT/power-$_ca_holder.lease"
            reconcile >/dev/null 2>&1 || :
        fi
        return 1
    fi
    return 0
}
cmd_release() {
    _cr_holder=${1:-}
    valid_holder "$_cr_holder" || return 64
    rm -f "$RT/power-$_cr_holder.lease"
    reconcile
    _cr_rc=$?
    # Stop this holder's keeper (identity-checked pidfile pid) and wait
    # briefly for its exit so off/expiry leave no keeper residue. The
    # keeper also notices the missing lease within a second on its own;
    # the signal just makes release deterministic. Other holders'
    # keepers are untouched.
    _cr_kpid=$(keeper_pid "$_cr_holder" 2>/dev/null || :)
    if [ -n "$_cr_kpid" ]; then
        # Decide under the keeper-exit lock (fd 8, the same lock
        # ensure_keeper spawns under): if a valid lease exists NOW, it
        # was re-acquired while this release was in flight, so the
        # keeper must not be TERMed at all. Otherwise TERM it (single
        # process only - signalling the keeper's group makes its sleep
        # slice die by signal too, which dash handles with a ~1 s job
        # wait; a plain TERM is trapped as soon as the current 0.2 s
        # slice ends). The keeper's exit decision additionally honours
        # a generation change, covering a re-acquire that lands after
        # this lock is dropped.
        _cr_locked=0
        if command -v flock >/dev/null 2>&1; then
            _cr_lockf="$RT/power-$_cr_holder.keeper-exit.lock"
            if eval "exec 8>\"$_cr_lockf\"" 2>/dev/null; then
                flock 8 2>/dev/null || :
                _cr_locked=1
            fi
        fi
        if lease_valid "$RT/power-$_cr_holder.lease"; then
            _cr_kpid=
        else
            _cr_kpid=$(keeper_pid "$_cr_holder" 2>/dev/null || :)
            [ -n "$_cr_kpid" ] && kill -TERM "$_cr_kpid" 2>/dev/null || :
        fi
        [ "$_cr_locked" = 1 ] && exec 8>&-
        if [ -n "$_cr_kpid" ]; then
            _cr_i=0
            while [ "$_cr_i" -lt 30 ] && keeper_alive "$_cr_holder" && ! lease_valid "$RT/power-$_cr_holder.lease"; do
                sleep 0.1 2>/dev/null || sleep 1
                _cr_i=$((_cr_i + 1))
            done
        fi
    fi
    # Remove a stale keeper pidfile left by a SIGKILLed keeper, under
    # the same keeper-exit flock ensure_keeper spawns under, so a
    # successor's fresh pidfile can never be deleted here.
    if command -v flock >/dev/null 2>&1; then
        _cr_lockf="$RT/power-$_cr_holder.keeper-exit.lock"
        if eval "exec 8>\"$_cr_lockf\"" 2>/dev/null; then
            flock 8 2>/dev/null || :
            keeper_alive "$_cr_holder" || rm -f "$RT/power-$_cr_holder.keeper.pid"
            exec 8>&-
        fi
    fi
    return "$_cr_rc"
}
cmd_status() {
    _cs_any=off
    _cs_holders=
    for _cs_f in "$RT"/power-*.lease; do
        [ -e "$_cs_f" ] || continue
        if lease_valid "$_cs_f"; then
            _cs_any=on
            _cs_h=${_cs_f##*/power-}
            _cs_holders="$_cs_holders ${_cs_h%.lease}"
        else
            rm -f "$_cs_f"
        fi
    done
    _cs_state=off
    [ -f "$RT/power-state" ] && IFS= read -r _cs_state < "$RT/power-state" || _cs_state=off
    printf 'power_leases=%s holders=%s pt_state=%s bootstrap=%s\n' \
        "$_cs_any" "${_cs_holders# }" "$_cs_state" \
        "$([ -e "$BOOTSTRAP" ] && echo present || echo absent)"
}
_hd_cleanup() {
    [ "${_hd_cleaned:-0}" = 1 ] && return 0
    _hd_cleaned=1
    trap - EXIT TERM INT 2>/dev/null || :
    if [ "${_hd_held:-0}" = 1 ]; then
        cmd_release "${_hd_holder:-}" >/dev/null 2>&1 || :
    fi
    return 0
}
cmd_hold() {
    # Foreground hold for shell callers: lease taken with our own pid,
    # then write_lease + reconcile at least every 15 s (blob watchdog
    # is 45 s) in 1 s monotonic slices, released on TERM/INT/EXIT
    # without exception. The end deadline is monotonic and fixed at
    # entry, so renewals can never extend the hold past <seconds>, and
    # every variable is _hd_-prefixed so lease_valid/reconcile/write_
    # lease can never redirect a renewal or the release onto another
    # holder. A failed pt_write fails the hold (rc 1), never fake-ok.
    _hd_holder=${1:-} _hd_secs_raw=${2:-}
    valid_holder "$_hd_holder" || return 64
    case $_hd_secs_raw in *[!0-9]*|'') return 64 ;; esac
    _hd_secs=$(norm_num "$_hd_secs_raw")
    _hd_stop=0 _hd_held=0 _hd_cleaned=0 _hd_fail=0
    trap '_hd_stop=1' TERM INT
    trap '_hd_cleanup' EXIT
    if ! cmd_acquire "$_hd_holder" 60 "$$"; then
        trap - EXIT TERM INT
        _hd_cleaned=1
        return 1
    fi
    _hd_held=1
    _hd_end=$(( $(mono_cs) + _hd_secs * 100 ))
    _hd_last=$(mono_cs)
    while [ "$_hd_stop" = 0 ]; do
        _hd_now=$(mono_cs)
        [ "$_hd_now" -lt "$_hd_end" ] || break
        sleep 1 2>/dev/null || sleep 1
        [ "$_hd_stop" = 0 ] || break
        _hd_now=$(mono_cs)
        [ "$_hd_now" -lt "$_hd_end" ] || break
        if [ $((_hd_now - _hd_last)) -ge 1500 ]; then
            write_lease "$_hd_holder" 60 "$$" || { _hd_fail=1; break; }
            reconcile || { _hd_fail=1; break; }
            _hd_last=$(mono_cs)
        fi
    done
    trap - EXIT TERM INT
    _hd_cleaned=1
    cmd_release "$_hd_holder"
    _hd_rc=$?
    [ "$_hd_fail" = 0 ] || return 1
    return "$_hd_rc"
}

case ${1:-} in
    acquire)
        [ "$#" -ge 3 ] && [ "$#" -le 4 ] || exit 64
        cmd_acquire "$2" "$3" "${4:-}" ;;
    renew)
        [ "$#" -ge 3 ] && [ "$#" -le 4 ] || exit 64
        cmd_acquire "$2" "$3" "${4:-}" ;;
    release)
        [ "$#" -eq 2 ] || exit 64
        cmd_release "$2" ;;
    reconcile)
        [ "$#" -eq 1 ] || exit 64
        reconcile ;;
    status)
        [ "$#" -eq 1 ] || exit 64
        cmd_status ;;
    hold)
        [ "$#" -eq 3 ] || exit 64
        cmd_hold "$2" "$3" ;;
    keeper)
        [ "$#" -eq 2 ] || exit 64
        cmd_keeper "$2" ;;
    lcd-off-available)
        _hook=$(lcd_off_hook)
        [ -f "$_hook" ] && [ ! -L "$_hook" ] && [ -x "$_hook" ] ;;
    *)
        printf 'usage: %s acquire|renew|release|reconcile|status|hold|lcd-off-available ...\n' "$0" >&2
        exit 64 ;;
esac
