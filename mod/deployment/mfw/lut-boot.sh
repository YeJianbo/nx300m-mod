#!/bin/sh
# One finite startup task, using the same validated Still/preview controls.
set -eu
PATH=/bin:/usr/bin:/sbin:/usr/sbin
export PATH
HERE=$(CDPATH= cd -P "$(dirname "$0")" && pwd -P)
source_root=${NX300M_MOD_SOURCE_ROOT:-/mnt/mmc/nx300m-mod}
fixture=${NX_SF_PROBE_FIXTURE:-0}
case $fixture:$source_root in 0:/mnt/mmc/nx300m-mod|1:/perf) ;; *) exit 1 ;; esac
state=${NX_SERVICE_STATE_DIR:-${NX_STATE_DIR:-/tmp/nx300m-mfw/state}}
# A RAM task can outlive the card it started on. Check the kernel's
# mount table before touching the card; dev:ino can repeat after remount.
boot_mount() {
    if [ "$fixture" = 1 ]; then printf 'fixture\n'; return; fi
    awk '$5=="/mnt/mmc" { id=$1; rw=($6 ~ /(^|,)rw(,|$)/) }
         END { if (!id || !rw) exit 1; print id }' /proc/self/mountinfo
}
boot_mount_id=$(boot_mount) || { printf 'LUT_BOOT no writable SD mount\n' >&2; exit 75; }
[ ! -e "$state/media-paused" ] || { printf 'LUT_BOOT media paused\n' >&2; exit 75; }
source_id=$(stat -c '%d:%i' "$source_root") || exit 1
[ "${NX300M_MOD_SOURCE_ID:-$source_id}" = "$source_id" ] ||
    { printf 'LUT_BOOT staged SD source changed\n' >&2; exit 75; }
boot_same_card() {
    [ ! -e "$state/media-paused" ] &&
        [ "$(boot_mount)" = "$boot_mount_id" ] &&
        [ "$(stat -c '%d:%i' "$source_root")" = "$source_id" ]
}
boot_media_check() {
    # Still and preview may each have spent seconds waiting. A camera
    # that was idle on entry can now be blocked in the kernel.
    if [ "$fixture" = 0 ] && [ "${1:-}" != before-idle ]; then
        camera_wait=0
        while :; do
            camera_stat=
            IFS= read -r camera_stat 2>/dev/null < "$camera/stat" || :
            camera_state=${camera_stat##*) }
            camera_state=${camera_state%% *}
            case $camera_state in
                S|R) break ;;
                D|t|T)
                    # SD scans and another control's short stop can straddle
                    # prewarm. Only proceed once the camera is running again.
                    if [ "$camera_wait" -lt 8 ]; then
                        camera_wait=$((camera_wait+1))
                        sleep 0.1 2>/dev/null || sleep 1
                        continue
                    fi ;;
            esac
            printf 'LUT_BOOT camera unavailable or blocked; stopping restore\n' >&2
            exit 75
        done
    fi
    boot_same_card && return 0
    boot_card_lost=1
    printf 'LUT_BOOT media unavailable or changed; stopping restore\n' >&2
    exit 75
}
boot_card_lost=0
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
boot_diag=${NX_BOOT_DIAG:-1}
boot_serialize=${NX_BOOT_SERIALIZE:-1}
boot_milestone_sync=${NX_BOOT_MILESTONE_SYNC:-0}

# Preview prewarm also takes the SmartFilter control lock. Run it only
# after Still restoration below, so it cannot reject the first LUT install.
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
exec 4>"$state/lut-boot-task.lock"
flock -n 4 || exit 0
exec 5>"$state/lut-boot.lock"
flock -n 5 || exit 0
boot_lock_held=1
boot_lock_release() {
    [ "${boot_lock_held:-0}" = 1 ] || return 0
    flock -u 5 2>/dev/null || :
    exec 5>&-
    boot_lock_held=0
}
boot_lock_acquire() {
    [ "${boot_lock_held:-0}" = 1 ] && return 0
    exec 5>"$state/lut-boot.lock" || exit 1
    flock 5 || exit 1
    boot_lock_held=1
}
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
    [ "$boot_card_lost" = 0 ] || return 0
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
    [ "$boot_card_lost" = 0 ] || return 0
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
# blocks the stock UI. A runnable thread may continue at the deadline;
# a thread still blocked in uninterruptible sleep must not be attached.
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
        if [ "$idle_state" = D ] || { [ "$idle_state" = R ] && [ "$idle_syscall" = running ]; }; then
            idle_seen=0
        else
            idle_seen=$((idle_seen+1))
        fi
        [ "$idle_seen" -ge "$idle_confirm" ] && break
        sleep 0.1 2>/dev/null || sleep 1
        idle_waited=$((idle_waited+100))
    done
    if [ "$idle_state" = D ]; then
        boot_card_lost=1
        printf 'LUT_BOOT camera blocked in D state after %s ms; stopping restore\n' "$idle_waited" >&2
        return 75
    fi
    boot_note "idle-wait state=$idle_state syscall=$idle_syscall waited_ms=$idle_waited idle=$idle_seen"
}
# Foreground admission prewarm: once the main thread is idle, fill the shared
# /var/run cache below camera priority so `lut_engine boot` hits cached file identity
# and its ptrace window covers only the slot write, not the 8.4 MB hash. The
# background prewarm uses the same lock, so the two never hash in parallel.
# Revert with NX_BOOT_PREWARM=0.
boot_prewarm_admission() {
    [ "$fixture" = 0 ] || return 0
    [ "${NX_BOOT_PREWARM:-1}" != 0 ] || return 0
    [ -x "$HERE/bin/lut_live_loader.arm" ] || return 0
    [ ! -e "$state/lut-admission-prewarmed" ] || return 0
    { exec 8>"$state/admission-prewarm.lock"; } 2>/dev/null || return 0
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
            if nice -n 5 "$HERE/bin/lut_live_loader.arm" admission-prewarm \
                --pid "$1" 4>&- 5>&- >/dev/null 2>&1; then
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
    { exec 8>"$state/admission-prewarm.lock"; } 2>/dev/null || return 0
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
            if nice -n 5 /bin/sh "$HERE/smartfilter-preview.sh" admission-prewarm 4>&- 5>&- >/dev/null 2>&1; then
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
    [ -z "${boot_lv_pid:-}" ] || kill -TERM "$boot_lv_pid" 2>/dev/null || :
    boot_restore_clear || :
    if [ "$boot_done" != 1 ]; then
        boot_status failed || :
        # RAM logs vanish on power-off. Only report to the original live mount.
        if [ "$boot_card_lost" = 0 ] && boot_same_card; then
            boot_note "failed stage=$boot_phase rc=$rc camera_wait=${camera_wait:-0} camera_state=${camera_state:--}; preference retained" || :
        else
            printf 'LUT_BOOT failed stage=%s rc=%s; preference retained\n' "$boot_phase" "$rc"
        fi
    fi
    exit "$rc"
}
boot_phase=camera
trap boot_exit EXIT
boot_status restoring
boot_note 'begin'
boot_milestone_sync
# Library presence is a readiness gate, not proof of image processing.
set -- wait-camera
[ "$fixture" != 1 ] || set -- "$@" --fixture
camera_pid=$("$HERE/bin/lut_live_loader.arm" "$@" 4>&- 5>&-) || {
    printf 'LUT_BOOT camera readiness failed or timed out\n' >&2
    exit 1
}
case $camera_pid in ''|0|1|*[!0-9]*) exit 1 ;; esac
camera=/proc/$camera_pid
boot_media_check before-idle
boot_diag_sample pre-boot "$camera"
boot_idle_wait "${camera##*/}"
boot_phase=still
boot_media_check
boot_prewarm_admission "${camera##*/}"
boot_media_check
still_rc=0
NX300M_LUT_SKIP_PREVIEW_SYNC=1 "$HERE/bin/lut_engine.arm" boot 4>&- 5>&- || still_rc=$?
if [ "$still_rc" -eq 75 ] || [ "$still_rc" -eq 3 ]; then
    sleep 1
    boot_media_check
    # A concurrent menu install can briefly own the camera threads. Exit 3
    # also covers permanent failures: require a fresh, successful read-only
    # admission with stable, untraced threads and both original slots.
    if [ "$still_rc" -eq 3 ]; then
        guard=/tmp/nx300m-smartfilter-preview.uncertain
        [ ! -e "$guard" ] && [ ! -L "$guard" ] || exit 3
        status_json=$("$HERE/bin/lut_live_loader.arm" status --pid "${camera##*/}" 4>&- 5>&-) || exit 3
        case $status_json in
            *'"rw_slots_original":true,"ram_hooks_installed":false,'*) ;;
            *) exit 3 ;;
        esac
        unset status_json
    fi
    boot_media_check
    boot_note "Still retry once rc=$still_rc"
    still_rc=0
    NX300M_LUT_SKIP_PREVIEW_SYNC=1 "$HERE/bin/lut_engine.arm" boot 4>&- 5>&- || still_rc=$?
fi
[ "$still_rc" -eq 0 ] || exit "$still_rc"
boot_media_check
boot_note 'Still restored'
boot_phase=liveview
boot_milestone_sync
boot_diag_sample post-boot "$camera"
# Off keeps the preference for the next look, but clears the RAM selection.
# Neither waking nor a late retry should turn that into an identity session.
boot_preview_wanted() {
    preview=0
    pref=$source_root/.state/lut-preview
    [ ! -L /var/run/nx300m-lut-selection ] || exit 1
    if [ -f /var/run/nx300m-lut-selection ] && [ -f "$pref" ] && [ ! -L "$pref" ]; then
        IFS= read -r preview < "$pref" || preview=0
    fi
    [ "$preview" = 1 ]
}
# Wait for liveview readiness, but stop promptly when the user records a
# cancellation (preference off or selection cleared) or another owner already
# published a backend. The bounded engine waiter runs in the background so
# those files can be observed without holding the commit lock.
boot_liveview_wait_cancel=0
boot_wait_liveview() {
    boot_liveview_wait_cancel=0
    "$HERE/bin/lut_engine.arm" wait-liveview 120000 4>&- 5>&- >/dev/null 2>&1 &
    boot_lv_pid=$!
    while :; do
        kill -0 "$boot_lv_pid" 2>/dev/null || break
        boot_lv_stat=
        if IFS= read -r boot_lv_stat 2>/dev/null < "/proc/$boot_lv_pid/stat"; then
            case ${boot_lv_stat##*) } in Z*) break ;; esac
        else
            break
        fi
        if ! boot_preview_wanted || [ -e /var/run/nx300m-preview-backend ]; then
            boot_liveview_wait_cancel=1
            kill -TERM "$boot_lv_pid" 2>/dev/null || :
            break
        fi
        sleep 0.5 2>/dev/null || sleep 1
    done
    boot_lv_rc=0
    wait "$boot_lv_pid" 2>/dev/null || boot_lv_rc=$?
    boot_lv_pid=
    [ "$boot_liveview_wait_cancel" = 0 ] || return 0
    return "$boot_lv_rc"
}
boot_preview_wanted || :
restored_preview=0
case $preview in
    1)
        # Wait for liveview readiness on cold boot before touching SmartFilter
        # admission: right after battery re-insertion the stock camera libraries
        # may appear in maps seconds before videosrc/udd are running liveview.
        if [ "$fixture" != 1 ] && [ ! -e /var/run/nx300m-preview-backend ] && [ -x "$HERE/bin/lut_engine.arm" ]; then
            # The bounded liveview wait touches neither the card nor the
            # preview; release the commit lock so panel controls can run and
            # record cancellation while playback lasts. Reacquire before any
            # decision or enable below and re-read the intent under it.
            boot_lock_release
            lv_wait=0
            lv_rc=0
            # One bounded process repeats the same read-only judgement every
            # 500 ms. An engine without this control returns 2 immediately, so
            # the per-sample loop below keeps the old contract for it.
            if boot_preview_wanted; then
                boot_wait_liveview || lv_rc=$?
                case $lv_rc in
                    0) : ;;
                    3) lv_wait=240 ;;
                    129|130|143)
                        # A stop delivered to the wait child is a stop for the
                        # boot task, not a reason to replay 240 samples.
                        exit "$lv_rc" ;;
                    *)
                        lv_rc=0
                        while [ "$lv_wait" -lt 240 ]; do
                            if ! boot_preview_wanted || [ -e /var/run/nx300m-preview-backend ]; then
                                lv_wait=0
                                break
                            fi
                            lv_rc=0
                            "$HERE/bin/lut_engine.arm" liveview-ready 4>&- 5>&- >/dev/null 2>&1 || lv_rc=$?
                            if [ "$lv_rc" = 0 ] || [ -e /var/run/nx300m-preview-backend ]; then
                                break
                            fi
                            [ "$lv_rc" = 3 ] || exit "$lv_rc"
                            lv_wait=$((lv_wait+1))
                            sleep 0.5 2>/dev/null || sleep 1
                        done ;;
                esac
            fi
            boot_lock_acquire
            boot_media_check
            boot_diag_sample post-lv "$camera" "lv_wait=$lv_wait lv_rc=$lv_rc"
            if [ "$lv_wait" -ge 240 ] && boot_preview_wanted; then
                boot_note 'liveview not ready; skipping preview'
                exit 75
            fi
        fi
        if boot_preview_wanted; then
            if [ -f /var/run/nx300m-preview-backend ]; then
                IFS= read -r current_backend < /var/run/nx300m-preview-backend || current_backend=
                if [ "$current_backend" = smartfilter ]; then
                    # A snapshot can retain the backend but not the current
                    # table. Boot staged Still with preview sync suppressed.
                    if [ -f /var/run/nx300m-lut-selection ] &&
                       [ ! -e /var/run/nx300m-panel-preview-owner ]; then
                        NX300M_LUT_SKIP_PREVIEW_SYNC=0 "$HERE/bin/lut_engine.arm" sync-preview 4>&- 5>&-
                        boot_note 'resident preview sync requested'
                    fi
                    restored_preview=1
                fi
            fi
            if [ "$restored_preview" != 1 ]; then
                if [ "$fixture" = 1 ]; then
                    /bin/sh "$HERE/smartfilter-preview.sh" boot-enable 4>&- 5>&-
                    restored_preview=1
                else
                    boot_phase=preview-prewarm
                    boot_wait_smartfilter_prewarm
                    boot_try=0
                    while [ "$boot_try" -lt 3 ]; do
                        boot_phase=preview-check
                        boot_media_check
                        # A user can turn preview off during prewarm/retry.
                        boot_preview_wanted || break
                        boot_rc=0
                        boot_phase=enable-s2
                        /bin/sh "$HERE/smartfilter-preview.sh" boot-enable 4>&- 5>&- || boot_rc=$?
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
                        boot_preview_wanted || break
                        if [ -x "$HERE/bin/lut_engine.arm" ]; then
                            wait_retry=0
                            while [ "$wait_retry" -lt 60 ]; do
                                [ -f /var/run/nx300m-lut-selection ] || break
                                lv_rc=0
                                "$HERE/bin/lut_engine.arm" liveview-ready 4>&- 5>&- >/dev/null 2>&1 || lv_rc=$?
                                [ "$lv_rc" != 0 ] || break
                                [ "$lv_rc" = 3 ] || exit "$lv_rc"
                                wait_retry=$((wait_retry+1))
                                sleep 0.5 2>/dev/null || sleep 1
                            done
                            boot_media_check
                            [ "$wait_retry" -lt 60 ] || exit 75
                        fi
                    done
                fi
            fi
        fi ;;
    0) : ;;
    *) printf 'LUT_BOOT invalid preview preference; Still retained\n' >&2; exit 1 ;;
esac
boot_phase=finish
boot_media_check
if [ "$restored_preview" = 1 ]; then
    boot_preview_wanted && [ -f /var/run/nx300m-preview-backend ] &&
        IFS= read -r current_backend < /var/run/nx300m-preview-backend &&
        [ "$current_backend" = smartfilter ] || restored_preview=0
fi
boot_restore_clear
boot_status ready
boot_done=1
boot_note "restored preview=$restored_preview (control acknowledged; frames not measured)"
boot_milestone_sync
