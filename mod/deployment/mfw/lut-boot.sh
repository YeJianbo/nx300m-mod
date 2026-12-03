#!/bin/sh
# One finite startup task, using the same validated Still/preview controls.
set -eu
PATH=/bin:/usr/bin:/sbin:/usr/sbin
export PATH
HERE=$(CDPATH= cd -P "$(dirname "$0")" && pwd -P)
source_root=${NX300M_MOD_SOURCE_ROOT:-/mnt/mmc/nx300m-mod}
fixture=${NX_SF_PROBE_FIXTURE:-0}
case $fixture:$source_root in 0:/mnt/mmc/nx300m-mod|1:/perf) ;; *) exit 1 ;; esac
source_id=$(stat -c '%d:%i' "$source_root") || exit 1
export NX300M_MOD_SOURCE_ROOT="$source_root" NX300M_MOD_SOURCE_ID="$source_id"
export NX300M_MOD_ROOT="$HERE" NX_MOD_ROOT="$HERE"
# The engine reads the dual-slot choice store plus the legacy files; this
# gate only decides whether there is any record to consider at all. A missing
# record means nothing to restore; validation happens inside the engine.
saved=
for candidate in "$source_root/.state/lut-choice.0" "$source_root/.state/lut-choice.1"                  "$source_root/.state/lut-choice" "$source_root/.state/lut-selection"; do
    if [ -f "$candidate" ] && [ ! -L "$candidate" ]; then saved=$candidate; break; fi
done
[ -n "$saved" ] || exit 0
case $(stat -f -c '%T' "$HERE") in tmpfs|ramfs) ;; *) exit 1 ;; esac
state=${NX_SERVICE_STATE_DIR:-${NX_STATE_DIR:-/tmp/nx300m-mfw/state}}
boot_diag=${NX_BOOT_DIAG:-1}
boot_serialize=${NX_BOOT_SERIALIZE:-1}
boot_milestone_sync=${NX_BOOT_MILESTONE_SYNC:-0}

# Revertible serialization helper (P0.2): background admission-prewarm yields
# cleanly while foreground boot restore owns the boot lock so single-CPU startup
# work is not starved. Set NX_BOOT_SERIALIZE=0 to revert to uncoordinated startup.
prewarm_yield_if_booting() {
    [ "$boot_serialize" != 0 ] || return 0
    yield_try=0
    while [ "$yield_try" -lt 150 ]; do
        if [ -L "$state/boot-restore.active" ] || [ ! -f "$state/boot-restore.active" ]; then
            return 0
        fi
        IFS= read -r boot_owner < "$state/boot-restore.active" 2>/dev/null || boot_owner=
        case $boot_owner in ''|*[!0-9]*) return 0 ;; esac
        if ! kill -0 "$boot_owner" 2>/dev/null; then
            return 0
        fi
        yield_try=$((yield_try+1))
        sleep 0.2 2>/dev/null || sleep 1
    done
}

# Admission-cache prewarm (2026-11-28): the smartfilter loader hashes the stock
# executable and eight stock libraries on its first transaction per camera
# process (1.7 s observed). When the saved preview preference is Off the boot
# restore below does not run, so the first manual preview paid that hash. One
# read-only `admission-prewarm` per boot warms the same /var/run cache in the
# background; preview-preference=1 boots already warm it through enable-s2. The marker is
# in RAM and a failed attempt removes it so the next wake retries.
# LUT loader admission prewarm (2026-11-29): the first LUT selection otherwise
# hashes the stock executable and three stock libraries inside its admission
# window (about 2.3 s). The dedicated read-only command stops before attach_all
# and only fills the /var/run cache, so it neither stops a thread nor writes a
# target slot. The camera process and its stock library mappings appear a little
# after wake; retry only that not-ready state, then leave the next wake to retry
# a real failure. The marker is RAM-only.
if [ "$fixture" = 0 ] && [ -x "$HERE/bin/lut_live_loader.arm" ] &&
   [ ! -e "$state/lut-admission-prewarmed" ]; then
    (
        # Both admission prewarms hash overlapping stock files. Serialize only
        # the actual hash work so they never compete on the single camera CPU;
        # each still waits for its own readiness independently.
        exec 8>"$state/admission-prewarm.lock"
        lut_prewarm_try=0
        while [ "$lut_prewarm_try" -lt 60 ]; do
            lut_camera=
            for process in /proc/[0-9]*; do
                IFS= read -r lut_comm 2>/dev/null < "$process/comm" || continue
                case $lut_comm in di-camera-app*) ;; *) continue ;; esac
                lut_exe=$(readlink "$process/exe" 2>/dev/null) || continue
                [ "$lut_exe" = /usr/bin/di-camera-app-nx300 ] || continue
                lut_camera=${process#/proc/}
                break
            done
            if [ -n "$lut_camera" ]; then
                prewarm_yield_if_booting
                flock 8
                # The foreground gate may have finished the same hash while
                # this worker waited for the lock; never hash twice.
                if [ -e "$state/lut-admission-prewarmed" ]; then
                    flock -u 8 || :
                    break
                fi
                lut_prewarm_rc=0
                nice -n 19 "$HERE/bin/lut_live_loader.arm" admission-prewarm \
                    --pid "$lut_camera" >/dev/null 2>&1 || lut_prewarm_rc=$?
                flock -u 8 || :
                if [ "$lut_prewarm_rc" -eq 0 ]; then
                    : > "$state/lut-admission-prewarmed" 2>/dev/null || :
                    break
                fi
                [ "$lut_prewarm_rc" -eq 75 ] || break
            fi
            lut_prewarm_try=$((lut_prewarm_try+1))
            sleep 1
        done
    ) &
fi
if [ "$fixture" = 0 ] && [ -x "$HERE/smartfilter-preview.sh" ] &&
   [ ! -e "$state/admission-prewarmed" ]; then
    preview_pref=0
    if [ -f "$source_root/.state/lut-preview" ] && [ ! -L "$source_root/.state/lut-preview" ]; then
        IFS= read -r preview_pref < "$source_root/.state/lut-preview" || preview_pref=0
    fi
    if [ "$preview_pref" != 1 ]; then
        (
            prewarm_yield_if_booting
            exec 8>"$state/admission-prewarm.lock"
            flock 8
            # Dedicated loader command: hashes the stock images and returns
            # before attach_all. Plain `status` stops every camera thread
            # under ptrace, which must never happen on a wake.
            if nice -n 19 /bin/sh "$HERE/smartfilter-preview.sh" admission-prewarm >/dev/null 2>&1; then
                : > "$state/admission-prewarmed" 2>/dev/null || :
            fi
            flock -u 8 || :
        ) &
    fi
fi
# Off-state fast path (2026-11-28): a deliberate Off choice with no engine or
# preview residency has nothing to restore. choice-status is a read-only read
# of the same unified store; without this gate every wake waited for camera
# readiness and ran a boot engine only to end at stock. Fixture runs keep the
# old path so the VM contracts are unchanged.
if [ "$fixture" = 0 ] && [ -x "$HERE/bin/lut_engine.arm" ]; then
    choice_line=$("$HERE/bin/lut_engine.arm" choice-status 2>/dev/null) || choice_line=
    case $choice_line in
        'CHOICE valid=1 recorded=1 off=1 '*)
            if [ ! -e /var/run/nx300m-lut-ram-hook ] && [ ! -e /var/run/nx300m-lut-hook ] &&
               [ ! -e /var/run/nx300m-preview-backend ]; then
                exit 0
            fi ;;
    esac
fi
exec 5>"$state/lut-boot.lock"
flock -n 5 || exit 0
boot_restore_clear() {
    [ ! -L "$state/boot-restore.active" ] && [ -f "$state/boot-restore.active" ] || return 0
    IFS= read -r active_owner < "$state/boot-restore.active" 2>/dev/null || active_owner=
    if [ "$active_owner" = "$$" ]; then
        rm -f "$state/boot-restore.active" 2>/dev/null || :
    fi
}
if [ "$boot_serialize" != 0 ] && [ ! -L "$state/boot-restore.active" ]; then
    printf '%s\n' "$$" > "$state/boot-restore.active.$$" 2>/dev/null &&
        mv -f "$state/boot-restore.active.$$" "$state/boot-restore.active" 2>/dev/null ||
        rm -f "$state/boot-restore.active.$$" 2>/dev/null || :
fi
boot_milestone_sync() {
    [ "$boot_milestone_sync" = 1 ] ||
        { [ -f "$source_root/BOOT_MILESTONE_SYNC" ] && [ ! -L "$source_root/BOOT_MILESTONE_SYNC" ]; } ||
        return 0
    sync 2>/dev/null || :
}
boot_status() {
    printf '%s\n' "$1" > "$state/lut-boot.status.$$"
    mv -f "$state/lut-boot.status.$$" "$state/lut-boot.status"
}
boot_note() {
    note="$(date -u '+%Y-%m-%dT%H:%M:%SZ') LUT_BOOT $*"
    printf '%s\n' "$note"
    # Bounded control-event evidence survives battery removal. No frame I/O.
    log=$source_root/logs/fn-key.log
    if [ -f "$log" ] && [ ! -L "$log" ]; then printf '%s\n' "$note" >> "$log" || :; fi
}
boot_diag_sample() {
    [ "$boot_diag" != 0 ] || return 0
    diag_tag=$1
    diag_proc=${2:-}
    diag_extra=${3:-}
    diag_state=- diag_wchan=- diag_syscall=- diag_vsrc=0 diag_udd=0
    if [ -n "$diag_proc" ] && [ -r "$diag_proc/stat" ]; then
        IFS= read -r diag_stat < "$diag_proc/stat" 2>/dev/null || diag_stat=
        diag_stat=${diag_stat##*)}
        set -- $diag_stat
        diag_state=${1:--}
        diag_wchan=$(cat "$diag_proc/wchan" 2>/dev/null) || diag_wchan=-
        [ -n "$diag_wchan" ] || diag_wchan=-
        IFS= read -r diag_sc < "$diag_proc/syscall" 2>/dev/null || diag_sc=
        set -- $diag_sc
        diag_syscall=${1:--}
        for tdir in "$diag_proc/task"/[0-9]*; do
            IFS= read -r tcomm 2>/dev/null < "$tdir/comm" || continue
            case $tcomm in
                videosrc) diag_vsrc=$((diag_vsrc+1)) ;;
                udd_intr_handle) diag_udd=$((diag_udd+1)) ;;
            esac
        done
    fi
    diag_line="$(date -u '+%Y-%m-%dT%H:%M:%SZ') tag=$diag_tag pid=${diag_proc##*/} state=$diag_state wchan=$diag_wchan syscall=$diag_syscall videosrc=$diag_vsrc udd=$diag_udd${diag_extra:+ $diag_extra}"
    diag_file=$state/lut-boot-diag.log
    if [ ! -L "$diag_file" ]; then
        diag_sz=$(stat -c %s "$diag_file" 2>/dev/null) || diag_sz=0
        case $diag_sz in ''|*[!0-9]*) diag_sz=0 ;; esac
        if [ "$diag_sz" -ge 32768 ]; then
            tail -c 16384 "$diag_file" 2>/dev/null | sed '1d' > "$diag_file.tmp.$$" 2>/dev/null &&
                mv -f "$diag_file.tmp.$$" "$diag_file" 2>/dev/null || rm -f "$diag_file.tmp.$$" 2>/dev/null || :
        fi
        printf '%s\n' "$diag_line" >> "$diag_file" 2>/dev/null || :
    fi
    boot_note "diag $diag_tag state=$diag_state wchan=$diag_wchan syscall=$diag_syscall v=$diag_vsrc u=$diag_udd${diag_extra:+ $diag_extra}"
}
boot_done=0
# Cold-boot idle gate (2026-12-03 card log): right after battery insertion the
# camera main thread stays `state=R syscall=running` while the stock UI scans
# the card and counts remaining shots. Hashing 8.4 MB and ptracing every thread
# inside that window turned the restore into a 7 s first-screen stall and made
# a user-opened panel miss its submit window. Wait, read-only and bounded, for
# the main thread to look idle before the heavy boot restore. This never
# blocks the stock UI (it only yields CPU) and falls through at the deadline.
# Revert with NX_BOOT_IDLE_WAIT=0.
boot_idle_wait() {
    [ "$fixture" = 0 ] || return 0
    [ "${NX_BOOT_IDLE_WAIT:-1}" != 0 ] || return 0
    idle_pid=$1
    idle_limit=${NX_BOOT_IDLE_WAIT_MS:-4000}
    idle_confirm=${NX_BOOT_IDLE_CONFIRM:-2}
    case $idle_limit in ''|*[!0-9]*) idle_limit=4000 ;; esac
    case $idle_confirm in ''|*[!0-9]*) idle_confirm=2 ;; esac
    [ "$idle_limit" -le 8000 ] || idle_limit=8000
    [ "$idle_confirm" -ge 1 ] || idle_confirm=1
    idle_waited=0
    idle_seen=0
    idle_state=-
    idle_syscall=-
    while [ "$idle_waited" -lt "$idle_limit" ]; do
        idle_stat=
        # /proc/<pid>/stat has no trailing newline, so `read` returns 1 after
        # filling the variable; keep the bytes it did read.
        IFS= read -r idle_stat 2>/dev/null < "/proc/$idle_pid/stat" || :
        idle_state=-
        if [ -n "$idle_stat" ]; then
            idle_stat=${idle_stat##*)}
            set -- $idle_stat
            idle_state=${1:--}
        fi
        idle_sc=
        IFS= read -r idle_sc 2>/dev/null < "/proc/$idle_pid/syscall" || :
        idle_syscall=-
        if [ -n "$idle_sc" ]; then
            set -- $idle_sc
            idle_syscall=${1:--}
        fi
        if [ "$idle_state" = R ] && [ "$idle_syscall" = running ]; then
            idle_seen=0
        else
            idle_seen=$((idle_seen+1))
        fi
        [ "$idle_seen" -ge "$idle_confirm" ] && break
        sleep 0.1 2>/dev/null || sleep 1
        idle_waited=$((idle_waited+100))
    done
    boot_note "idle-wait state=$idle_state syscall=$idle_syscall waited_ms=$idle_waited idle=$idle_seen"
}
# Foreground admission prewarm: once the main thread is idle, fill the shared
# /var/run cache under nice 19 so `lut_engine boot` hits cached file identity
# and its ptrace window covers only the slot write, not the 8.4 MB hash. The
# background prewarm uses the same lock, so the two never hash in parallel.
# Revert with NX_BOOT_PREWARM=0.
boot_prewarm_admission() {
    [ "$fixture" = 0 ] || return 0
    [ "${NX_BOOT_PREWARM:-1}" != 0 ] || return 0
    [ -x "$HERE/bin/lut_live_loader.arm" ] || return 0
    [ ! -e "$state/lut-admission-prewarmed" ] || return 0
    exec 8>"$state/admission-prewarm.lock" 2>/dev/null || return 0
    prewarm_lock=0
    prewarm_try=0
    while [ "$prewarm_try" -lt 30 ]; do
        if flock -n 8 2>/dev/null; then prewarm_lock=1; break; fi
        prewarm_try=$((prewarm_try+1))
        sleep 0.1 2>/dev/null || sleep 1
    done
    if [ "$prewarm_lock" = 1 ]; then
        # Re-check under the lock: the background worker may have finished
        # while this loop waited for it.
        if [ ! -e "$state/lut-admission-prewarmed" ]; then
            prewarm_at=$(date +%s)
            if nice -n 19 "$HERE/bin/lut_live_loader.arm" admission-prewarm \
                --pid "$1" >/dev/null 2>&1; then
                : > "$state/lut-admission-prewarmed" 2>/dev/null || :
                boot_note "prewarm admission elapsed_s=$(( $(date +%s) - prewarm_at ))"
            else
                boot_note "prewarm admission unavailable; boot hashes inline"
            fi
        fi
        flock -u 8 2>/dev/null || :
    else
        boot_note "prewarm lock busy; boot hashes inline"
    fi
    exec 8>&-
}
# SmartFilter admission prewarm for preview=1 boots. The background worker is
# deliberately skipped for preview=1, so enable-s2 must not pay the eight-image
# hash inside its own ptrace transaction. Called right before enable-s2: take
# the shared prewarm lock (bounded), reuse any marker, or finish the read-only
# warm-up here at nice 19. enable-s2 then hits the shared cache.
# Revert with NX_BOOT_PREWARM=0.
boot_wait_smartfilter_prewarm() {
    [ "$fixture" = 0 ] || return 0
    [ "${NX_BOOT_PREWARM:-1}" != 0 ] || return 0
    [ -x "$HERE/smartfilter-preview.sh" ] || return 0
    [ ! -e "$state/admission-prewarmed" ] || return 0
    exec 8>"$state/admission-prewarm.lock" 2>/dev/null || return 0
    prewarm_lock=0
    prewarm_try=0
    while [ "$prewarm_try" -lt 60 ]; do
        if flock -n 8 2>/dev/null; then prewarm_lock=1; break; fi
        prewarm_try=$((prewarm_try+1))
        sleep 0.1 2>/dev/null || sleep 1
    done
    if [ "$prewarm_lock" = 1 ]; then
        if [ ! -e "$state/admission-prewarmed" ]; then
            prewarm_sf_at=$(date +%s)
            if nice -n 19 /bin/sh "$HERE/smartfilter-preview.sh" admission-prewarm >/dev/null 2>&1; then
                : > "$state/admission-prewarmed" 2>/dev/null || :
                boot_note "prewarm smartfilter elapsed_s=$(( $(date +%s) - prewarm_sf_at ))"
            else
                boot_note "prewarm smartfilter unavailable; enable-s2 hashes inline"
            fi
        fi
        flock -u 8 2>/dev/null || :
    else
        boot_note "prewarm smartfilter lock busy; enable-s2 hashes inline"
    fi
    exec 8>&-
}
boot_exit() {
    rc=$?
    trap - EXIT
    boot_restore_clear || :
    if [ "$boot_done" != 1 ]; then
        boot_status failed || :
        boot_note "failed rc=$rc; preference retained" || :
        boot_milestone_sync || :
    fi
    exit "$rc"
}
trap boot_exit EXIT
boot_status restoring
boot_note 'begin'
boot_milestone_sync
# Library presence is a readiness gate, not proof of image processing. Only
# one admitted installation is attempted; unresolved loader errors are kept.
attempt=0
while [ "$attempt" -lt 30 ]; do
    camera=
    count=0
    for process in /proc/[0-9]*; do
        # comm is a cheap built-in read and Linux truncates it to 15 bytes.
        # It only narrows candidates; the executable remains the identity gate.
        IFS= read -r camera_comm 2>/dev/null < "$process/comm" || continue
        if [ "$fixture" = 1 ]; then
            [ "$camera_comm" = smartfilter_fix ] || continue
        else
            [ "$camera_comm" = di-camera-app-n ] || continue
        fi
        executable=$(readlink "$process/exe" 2>/dev/null) || continue
        if [ "$fixture" = 1 ]; then
            [ "$executable" = /mnt/mmc/bin/smartfilter_fixture.arm ] || continue
        else
            [ "$executable" = /usr/bin/di-camera-app-nx300 ] || continue
        fi
        count=$((count+1)); camera=$process
    done
    if [ "$count" = 1 ] && awk '
        index($0,"/libiq-fw-slpcam.so") { iq=1 }
        index($0,"/libudd.so.3.1") { udd=1 }
        END { exit !(iq && udd) }
    ' "$camera/maps"; then break; fi
    attempt=$((attempt+1)); sleep 1
done
[ "$attempt" -lt 30 ] || { printf 'LUT_BOOT camera readiness timeout\n' >&2; exit 1; }
boot_diag_sample pre-boot "$camera"
boot_idle_wait "${camera##*/}"
boot_prewarm_admission "${camera##*/}"
NX300M_LUT_SKIP_PREVIEW_SYNC=1 "$HERE/bin/lut_engine.arm" boot
boot_note 'Still restored'
boot_milestone_sync
boot_diag_sample post-boot "$camera"
preview=0
if [ -f "$source_root/.state/lut-preview" ] && [ ! -L "$source_root/.state/lut-preview" ]; then
    IFS= read -r preview < "$source_root/.state/lut-preview" || preview=0
fi
restored_preview=0
case $preview in
    1)
        # Wait for liveview readiness on cold boot before touching SmartFilter
        # admission: right after battery re-insertion the stock camera libraries
        # may appear in maps seconds before videosrc/udd are running liveview.
        if [ "$fixture" != 1 ] && [ ! -e /var/run/nx300m-preview-backend ] && [ -x "$HERE/bin/lut_engine.arm" ]; then
            lv_wait=0
            lv_rc=0
            while [ "$lv_wait" -lt 240 ]; do
                lv_rc=0
                "$HERE/bin/lut_engine.arm" liveview-ready >/dev/null 2>&1 || lv_rc=$?
                if [ "$lv_rc" = 0 ] || [ "$lv_rc" = 2 ] || [ -e /var/run/nx300m-preview-backend ]; then
                    break
                fi
                lv_wait=$((lv_wait+1))
                sleep 0.5 2>/dev/null || sleep 1
            done
            boot_diag_sample post-lv "$camera" "lv_wait=$lv_wait lv_rc=$lv_rc"
        fi
        if [ -f "$source_root/.state/lut-preview" ] && [ ! -L "$source_root/.state/lut-preview" ]; then
            IFS= read -r preview < "$source_root/.state/lut-preview" || preview=0
        fi
        if [ "$preview" = 1 ]; then
            # The engine leaves no RAM selection when the saved choice is LUT Off.
            # Keep the preference for the next look, or enable the restored look now.
            selection=/var/run/nx300m-lut-selection
            [ ! -L "$selection" ] || exit 1
            if [ -f "$selection" ]; then
                if [ -f /var/run/nx300m-preview-backend ]; then
                    IFS= read -r current_backend < /var/run/nx300m-preview-backend || current_backend=
                    [ "$current_backend" != smartfilter ] || restored_preview=1
                fi
                if [ "$restored_preview" != 1 ]; then
                    if [ "$fixture" = 1 ]; then
                        /bin/sh "$HERE/smartfilter-preview.sh" enable-s2
                        restored_preview=1
                    else
                        boot_wait_smartfilter_prewarm
                        boot_try=0
                        while [ "$boot_try" -lt 3 ]; do
                            boot_rc=0
                            /bin/sh "$HERE/smartfilter-preview.sh" enable-s2 || boot_rc=$?
                            if [ "$boot_rc" -eq 0 ]; then
                                restored_preview=1
                                break
                            fi
                            if [ -e /var/run/nx300m-preview-backend ]; then
                                IFS= read -r current_backend < /var/run/nx300m-preview-backend || current_backend=
                                if [ "$current_backend" = smartfilter ]; then
                                    restored_preview=1
                                    break
                                fi
                            fi
                            # Never retry past an uncertain tracer guard; only
                            # transient lock/playback races (rc=6 lock busy, rc=75 mode switch) retry.
                            [ ! -e /tmp/nx300m-smartfilter-preview.uncertain ] || exit "$boot_rc"
                            if [ "$boot_rc" -ne 6 ] && [ "$boot_rc" -ne 75 ]; then
                                exit "$boot_rc"
                            fi
                            boot_try=$((boot_try+1))
                            [ "$boot_try" -lt 3 ] || exit "$boot_rc"
                            sleep 1
                            if [ -x "$HERE/bin/lut_engine.arm" ]; then
                                wait_retry=0
                                while [ "$wait_retry" -lt 60 ]; do
                                    lv_rc=0
                                    "$HERE/bin/lut_engine.arm" liveview-ready >/dev/null 2>&1 || lv_rc=$?
                                    [ "$lv_rc" != 0 ] && [ "$lv_rc" != 2 ] || break
                                    wait_retry=$((wait_retry+1))
                                    sleep 0.5 2>/dev/null || sleep 1
                                done
                            fi
                        done
                    fi
                fi
            fi
        fi ;;
    0) : ;;
    *) printf 'LUT_BOOT invalid preview preference; Still retained\n' >&2; exit 1 ;;
esac
boot_restore_clear
boot_status ready
boot_done=1
boot_note "restored preview=$restored_preview (control acknowledged; frames not measured)"
boot_milestone_sync
