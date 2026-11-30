#!/bin/sh
# Explicit LUT UI only; no key listener, service start or camera launch.
set -eu
set -f
umask 077
IFS=' ' read -r NX_PANEL_SCRIPT_UPTIME ignored < /proc/uptime
export NX_PANEL_SCRIPT_UPTIME
panel_stage() {
    IFS=' ' read -r stage_uptime ignored < /proc/uptime
    printf 'PANEL_STAGE pid=%s name=%s uptime=%s\n' "$$" "$1" "$stage_uptime" >&2
}
panel_stage script-entry
PATH=/bin:/usr/bin:/sbin:/usr/sbin
export PATH
# Control-path journal shared with lut-load.sh and lut_engine; see the note
# in lut-load.sh. Panel stderr redirection depends on the launcher, so entry
# failures also land in the canonical RAM journal.
LUT_JOURNAL=/var/run/nx300m-lut-journal.log
journal() {
    up=0; read -r up rest </proc/uptime 2>/dev/null || up=0
    printf '%s %s\n' "${up:-0}" "$*" >>"$LUT_JOURNAL" 2>/dev/null || :
}
journal_cap() {
    size=$(stat -c %s "$LUT_JOURNAL" 2>/dev/null) || return 0
    [ "$size" -le 32768 ] || {
        tail -c 16384 "$LUT_JOURNAL" >"$LUT_JOURNAL.trim" 2>/dev/null || return 0
        cat "$LUT_JOURNAL.trim" >"$LUT_JOURNAL" 2>/dev/null || :
        rm -f "$LUT_JOURNAL.trim"
    }
    return 0
}
journal_cap
journal "panel begin pid=$$ args=$*"
fail() { journal "PANEL-FAIL $*"; printf 'NX300M LUT panel: %s\n' "$*" >&2; exit 1; }
# The tag names a second lock file: keep it a fixed whitelist so an
# environment variable can never compose an unexpected lock path.
case ${NXUI_LOCK_TAG:-} in
    ""|-flash) ;;
    *) fail 'unsupported NXUI_LOCK_TAG' ;;
esac
force_dry=0
lifetime=
while [ "$#" -gt 0 ]; do
    case $1 in
        --dry-run) force_dry=1 ;;
        --lifetime-ms)
            [ "$#" -ge 2 ] || fail 'lifetime needs a value'
            case $2 in ''|*[!0-9]*) fail 'lifetime must be milliseconds' ;; esac
            lifetime=$2; shift ;;
        *) fail 'expected --dry-run or --lifetime-ms' ;;
    esac
    shift
done
case $0 in */*) here_dir=${0%/*};; *) here_dir=.;; esac
HERE=$(CDPATH= cd -P "$here_dir" && pwd -P)
SOURCE=${NX300M_MOD_SOURCE_ROOT:-$HERE}
ROOT=$(CDPATH= cd -P "$SOURCE" && pwd -P) || fail 'LUT data directory unavailable'
case $ROOT in *[!A-Za-z0-9_./-]*) fail 'unsupported LUT data path' ;; esac
[ "${#ROOT}" -le 160 ] || fail 'LUT data root exceeds 160 bytes'
source_id=$(stat -c '%d:%i' "$ROOT") || fail 'cannot inspect LUT source identity'
if [ "${NX300M_MOD_SOURCE_ROOT+x}${NX300M_MOD_SOURCE_ID+x}" != '' ]; then
    [ -n "${NX300M_MOD_SOURCE_ROOT:-}" ] && [ -n "${NX300M_MOD_SOURCE_ID:-}" ] || fail 'source root and identity must be provided together'
    [ "$ROOT" = "$SOURCE" ] && [ "$source_id" = "$NX300M_MOD_SOURCE_ID" ] || fail 'LUT source identity changed'
fi
# A staged service may call this script from its verified RAM asset directory.
CODE=$HERE
for asset in bin/nxui.arm bin/lut_engine.arm; do
    [ -s "$CODE/$asset" ] && [ ! -L "$CODE/$asset" ] || fail "panel asset unavailable: $asset"
done
[ -s "$ROOT/looks.txt" ] || fail 'LUT catalogue unavailable'
stock_font=/usr/share/fonts/SDIC_GP_US_20120720.ttf
[ -s "$stock_font" ] || fail 'original firmware font unavailable'
panel_stage resources
ram_tmp=$(CDPATH= cd -P /tmp && pwd -P) || fail '/tmp unavailable'
awk -v path="$ram_tmp" '
    $2=="/" || path==$2 || index(path,$2 "/")==1 {
        if (length($2)>best) {best=length($2); type=$3; options=$4}
    }
    END {exit !(type=="tmpfs" && options ~ /(^|,)rw(,|$)/ && options !~ /(^|,)noexec(,|$)/)}
' /proc/mounts || fail '/tmp must resolve to writable executable tmpfs'
# The cycle flash runs with NXUI_LOCK_TAG=-flash so it never blocks the real
# panel a user may open while the flash is still on screen.
exec 8>"$ram_tmp/nx300m-panel-launch${NXUI_LOCK_TAG:-}.lock"
flock -n 8 || fail 'a native panel is already open'
# Startup sweep, executed only while this process holds the panel launch lock:
# a live panel inherits the locked fd across exec, so acquiring it proves no
# other untagged panel is running and existing runtime directories are stale.
# Only the whitelisted prefix, only plain directories (symlinks never match),
# only older than ten minutes; younger crash leftovers wait for a later sweep.
# Two guards close the tagged-launcher blind spot: a cycle-flash launcher (its
# own -flash lock) skips sweeping entirely, and the untagged launcher first
# try-locks the flash lock the same way the launcher itself holds it (exec
# opened fd + fd-form flock — the file argument form uses fcntl and does not
# interoperate with it). A live tagged panel still holds that lock, so the
# sweep is skipped for this run instead of pulling its runtime directory away.
if [ -z "${NXUI_LOCK_TAG:-}" ]; then
    exec 9>"$ram_tmp/nx300m-panel-launch-flash.lock"
    if flock -n 9; then
        sweep_stamp=$ram_tmp/nx300m-panel-sweep.stamp
        sweep_due=1
        if [ -f "$sweep_stamp" ] && [ ! -L "$sweep_stamp" ]; then
            sweep_last=
            IFS= read -r sweep_last < "$sweep_stamp" || :
            case $sweep_last in
                ''|*[!0-9]*) sweep_last=0 ;;
            esac
            IFS=' ' read -r sweep_uptime _ < /proc/uptime || sweep_uptime=0
            sweep_now=${sweep_uptime%.*}
            case $sweep_now in
                ''|*[!0-9]*) sweep_now=0 ;;
            esac
            if [ "$sweep_now" -ge "$sweep_last" ] &&
               [ $((sweep_now-sweep_last)) -lt 600 ]; then
                sweep_due=0
            fi
        fi
        if [ "$sweep_due" = 1 ]; then
            find "$ram_tmp" -maxdepth 1 -type d -name 'nx300m-lut-panel.*' -mmin +10 \
                -exec rm -rf '{}' \; 2>/dev/null || :
            IFS=' ' read -r sweep_uptime _ < /proc/uptime || sweep_uptime=0
            printf '%s\n' "${sweep_uptime%.*}" > "$sweep_stamp" 2>/dev/null || :
        fi
        flock -u 9 2>/dev/null || :
    else
        journal "panel sweep skipped: cycle-flash launcher alive"
    fi
    exec 9>&-
fi
runtime=$(mktemp -d "$ram_tmp/nx300m-lut-panel.XXXXXX") || fail 'cannot allocate RAM panel directory'
ram_assets=0
if [ -n "${NX300M_MFW_RAM_BASE:-}" ] && [ "$CODE" = "$NX300M_MFW_RAM_BASE/runtime" ]; then
    case $(stat -f -c '%T' "$CODE") in tmpfs|ramfs) ram_assets=1 ;; esac
fi
for asset in nxui.arm lut_engine.arm; do
    # Staged generations are published read-only and replaced by rename, never
    # edited in place. A private hard link pins the same inode across service
    # replacement, without copying and rereading the executable on every open.
    if [ "$ram_assets" = 1 ] && [ -x "$CODE/bin/$asset" ] && ln "$CODE/bin/$asset" "$runtime/$asset"; then
        :
    else
        cp "$CODE/bin/$asset" "$runtime/$asset" && cmp -s "$CODE/bin/$asset" "$runtime/$asset" || fail "RAM copy differs: $asset"
        chmod 500 "$runtime/$asset"
    fi
done
panel_stage pinned
export DISPLAY=${DISPLAY:-:0}
export NX300M_MOD_ROOT="$ROOT" NX300M_MOD_SOURCE_ROOT="$ROOT" NX300M_MOD_SOURCE_ID="$source_id"
export NX_STATE_DIR="$runtime"
unset LD_PRELOAD LD_AUDIT LD_LIBRARY_PATH
# The engine admits/loads the adapter on Apply. Merely opening the list must
# not pause the camera or synchronize preview before the first UI frame.
# Default is live: a user who managed to launch the LUT panel must be able to
# operate it. Only an explicit --dry-run (lut-cycle.sh's probe) stays dry, and
# NX_LUT_PANEL_DRY=1 forces dry for a caller that must never touch the camera.
if [ "$force_dry" -eq 0 ] && [ "${NX_LUT_PANEL_DRY:-0}" != 1 ]; then
    set -- --live
else
    set -- --dry-run
fi
[ "$(stat -c '%d:%i' "$ROOT")" = "$source_id" ] || fail 'LUT source changed during panel preparation'
printf 'panel_runtime=%s\nlut_data_root=%s\n' "$runtime" "$ROOT"
cd "$runtime"
set -- "$@" --lut --root "$ROOT" --recipes "$ROOT/looks.txt" \
    --engine "$runtime/lut_engine.arm" --font-file "$stock_font"
[ -z "$lifetime" ] || set -- "$@" --lifetime-ms "$lifetime"
IFS=' ' read -r NX_PANEL_PREP_UPTIME ignored < /proc/uptime
export NX_PANEL_PREP_UPTIME
panel_stage exec
exec "$runtime/nxui.arm" "$@"
