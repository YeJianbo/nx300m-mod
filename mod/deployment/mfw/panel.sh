#!/bin/sh
# Independent MFW UI: no recipe engine or in-process camera bridge.
set -eu
set -f
umask 077
IFS=' ' read -r NX_PANEL_SCRIPT_UPTIME ignored < /proc/uptime
export NX_PANEL_SCRIPT_UPTIME
printf 'PANEL_SCRIPT trigger_ms=%s fork_ms=%s script_uptime=%s pid=%s\n' \
    "${NX_PANEL_TRIGGER_MS:-unknown}" "${NX_PANEL_FORK_MS:-unknown}" "$NX_PANEL_SCRIPT_UPTIME" "$$" >&2
panel_stage() {
    IFS=' ' read -r stage_uptime ignored < /proc/uptime
    printf 'PANEL_STAGE pid=%s name=%s uptime=%s\n' "$$" "$1" "$stage_uptime" >&2
}
fail() { printf 'NX300M panel: %s\n' "$*" >&2; exit 1; }
# The physical wireless key (mode 1) opens the phone-connection guide directly.
# The stock NXMOD request opens the system-settings page. Both are explicit
# single arguments; a stray word cannot change the panel.
ui_mode=
case $# in
    0) ;;
    1) case $1 in connection|settings) ui_mode=$1 ;; *) fail 'unsupported panel argument' ;; esac ;;
    *) fail 'this panel takes no arguments' ;;
esac
configured_root=${NX300M_MOD_ROOT:-${NX_MOD_ROOT:-/mnt/mmc/nx300m-mod}}
ROOT=$(CDPATH= cd -P "$configured_root" && pwd -P) || exit 1
if [ -n "${NX300M_MFW_RAM_BASE:-}" ]; then
    STATE=${NX_STATE_DIR:-$NX300M_MFW_RAM_BASE/state}
else
    STATE=${NX_STATE_DIR:-$ROOT/.state}
fi
case $STATE in /*) ;; *) fail 'state directory must be absolute' ;; esac
[ -d "$STATE" ] || mkdir -p "$STATE"
STATE=$(CDPATH= cd -P "$STATE" && pwd -P) || exit 1
case $ROOT:$STATE in *[!A-Za-z0-9_./:-]*) fail 'unsupported resource path characters' ;; esac
[ "${#ROOT}" -le 160 ] || fail 'mod root exceeds the native path limit'
UI=$ROOT/bin/nxui.arm
[ -x "$UI" ] && [ -r "$ROOT/mfw-panel-actions.sh" ] && [ -s "$ROOT/gui_mfw.NX300M" ] || fail 'panel files are missing'
stock_font=/usr/share/fonts/SDIC_GP_US_20120720.ttf
[ -s "$stock_font" ] || fail 'stock panel font is missing'
# nxui acquires the launcher and UI locks before opening X11. No preparation
# writes require a separate shell lock now that the font is opened by file.
panel_stage resources
export NX300M_MOD_ROOT="$ROOT" NX_STATE_DIR="$STATE" DISPLAY=${DISPLAY:-:0}
unset LD_PRELOAD LD_AUDIT
IFS=' ' read -r NX_PANEL_PREP_UPTIME ignored < /proc/uptime
export NX_PANEL_PREP_UPTIME
if [ "$ui_mode" = connection ]; then
    exec "$UI" --mfw-services --connection --root "$ROOT" --font-file "$stock_font"
fi
if [ "$ui_mode" = settings ]; then
    exec "$UI" --mfw-services --settings --root "$ROOT" --font-file "$stock_font"
fi
exec "$UI" --mfw-services --root "$ROOT" --font-file "$stock_font"
