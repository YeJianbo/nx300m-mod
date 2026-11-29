#!/bin/sh
# Regression tests for the 2026-11-28 wake-path fixes.
# Run under Linux/POSIX sh (WSL is enough):
#   sh tools/test_boot_chain_20261128.sh
# Covers:
#   1. fn-key.log rotation never leaves duplicate dirents (20 cycles).
#   2. lut-boot Off fast path exits before camera waits/log writes.
#   3. mfw-ram-stage reuses the RAM runtime on an unchanged manifest and alive
#      daemon without invoking the byte verifier.
set -eu
ROOT=$(CDPATH= cd -P "$(dirname "$0")/.." && pwd -P)
TMP=$(mktemp -d /tmp/nx300m-bootchain.XXXXXX)
trap '[ "${KEEP_TMP:-0}" = 1 ] || rm -rf "$TMP"; [ "${KEEP_TMP:-0}" != 1 ] || echo "kept: $TMP"' EXIT
fail() { printf 'FAIL: %s\n' "$*" >&2; exit 1; }
pass() { printf 'ok: %s\n' "$*"; }

# ---------------------------------------------------------------- 1. rotation
mkdir -p "$TMP/rot/logs" "$TMP/fakebin"
LOG=$TMP/rot/logs/fn-key.log
: > "$LOG"
awk '/^boot_log_size=/{f=1} f{print} f&&/^fi$/{exit}' \
    "$ROOT/mod/deployment/mfw/autoexec-connected.sh" > "$TMP/rot/rotate.sh"
grep -q 'rm -f "\$NX_FN_KEY_LOG"' "$TMP/rot/rotate.sh" || fail 'rotation block lost the unlink step'
grep -q 'mv "\$NX_FN_KEY_LOG.rotating"' "$TMP/rot/rotate.sh" || fail 'rotation block lost the rename step'
i=0
while [ "$i" -lt 20 ]; do
    head -c 1048576 /dev/zero | tr '\0' '\n' >> "$LOG"
    NX_FN_KEY_LOG=$LOG sh "$TMP/rot/rotate.sh"
    count=$(find "$TMP/rot/logs" -maxdepth 1 -type f -name 'fn-key.log' | wc -l)
    [ "$count" -eq 1 ] || fail "rotation cycle $i left $count fn-key.log dirents"
    [ ! -e "$LOG.rotating" ] || fail "rotation cycle $i left $LOG.rotating"
    size=$(wc -c < "$LOG")
    [ "$size" -le 262144 ] || fail "rotation cycle $i left $size bytes"
    i=$((i+1))
done
pass 'rotation: 20 cycles, one dirent, <=256 KiB, no temp residue'

# --------------------------------------------------------- 2. lut-boot Off exit
mkdir -p "$TMP/lut/runtime/bin" "$TMP/lut/source/.state" "$TMP/lut/state"
printf 'NXCH1 1 00000000 0\n' > "$TMP/lut/source/.state/lut-choice.0"
cat > "$TMP/lut/runtime/bin/lut_engine.arm" <<'EOF'
#!/bin/sh
printf '%s\n' "$*" >> "${FAKE_ENGINE_LOG:?}"
if [ "$1" = choice-status ]; then
    echo 'CHOICE valid=1 recorded=1 off=1 generation=1 strength=100 table=(none) slot'
    exit 0
fi
echo '{"ready":true}'
exit 0
EOF
chmod 755 "$TMP/lut/runtime/bin/lut_engine.arm"
cat > "$TMP/lut/runtime/smartfilter-preview.sh" <<'EOF'
#!/bin/sh
exit 0
EOF
chmod 755 "$TMP/lut/runtime/smartfilter-preview.sh"
# test-only: allow a temporary source root; the production case statement only
# accepts /mnt/mmc/nx300m-mod.
sed "s|0:/mnt/mmc/nx300m-mod|0:$TMP/lut/source|" \
    "$ROOT/mod/deployment/mfw/lut-boot.sh" > "$TMP/lut/runtime/lut-boot.sh"
grep -q "0:$TMP/lut/source" "$TMP/lut/runtime/lut-boot.sh" || fail 'test source-root rewrite failed'
# The host test filesystem is not tmpfs; drop only that runtime guard from the
# test copy (the deployed script keeps it).
tmpfs_line=$(grep -n "stat -f -c '%T' \"\$HERE\"" "$TMP/lut/runtime/lut-boot.sh" | cut -d: -f1)
[ -n "$tmpfs_line" ] || fail 'tmpfs guard line not found'
sed "${tmpfs_line}s|.*|:|" "$TMP/lut/runtime/lut-boot.sh" > "$TMP/lut/runtime/lut-boot.tmp"
mv "$TMP/lut/runtime/lut-boot.tmp" "$TMP/lut/runtime/lut-boot.sh"
# stat wrapper: report tmpfs for the RAM-runtime check, delegate the rest.
cat > "$TMP/fakebin/stat" <<'EOF'
#!/bin/sh
if [ "$1" = -f ] && [ "$2" = -c ] && [ "$3" = %T ]; then echo tmpfs; exit 0; fi
exec /usr/bin/stat "$@"
EOF
chmod 755 "$TMP/fakebin/stat"
: > "$TMP/lut/engine.log"
start=$(date +%s)
PATH=$TMP/fakebin:$PATH FAKE_ENGINE_LOG=$TMP/lut/engine.log \
NX300M_MOD_SOURCE_ROOT=$TMP/lut/source NX_STATE_DIR=$TMP/lut/state \
    sh "$TMP/lut/runtime/lut-boot.sh" > "$TMP/lut/run.out" 2>&1 || {
        cat "$TMP/lut/run.out"; fail 'lut-boot Off fast path returned non-zero'
    }
elapsed=$(($(date +%s)-start))
[ "$elapsed" -le 3 ] || fail "lut-boot Off fast path took ${elapsed}s"
grep -q 'choice-status' "$TMP/lut/engine.log" || fail 'lut-boot did not query choice-status'
grep -q ' boot' "$TMP/lut/engine.log" && fail 'lut-boot ran the boot engine despite Off'
[ ! -e "$TMP/lut/source/logs/fn-key.log" ] || fail 'lut-boot Off fast path wrote the card log'
pass 'lut-boot: Off + no residency exits in <=3s with zero engine boot/log writes'

# ------------------------------------------------------- 3. ram-stage reuse
mkdir -p "$TMP/stage/source/bin" "$TMP/stage/source/fonts" "$TMP/stage/source/web_root" \
         "$TMP/stage/nx300m-mfw" "$TMP/stage/fakebin"
SRC=$TMP/stage/source
RAM=$TMP/stage/nx300m-mfw
cat > "$SRC/runtime-files.list" <<'EOF'
runtime-files.list
common.sh
start.sh
stop.sh
service.sh
mfw-ram-stage.sh
mfw-services.sh
mfw-panel.sh
mfw-panel-actions.sh
gui_mfw.NX300M
bin/ram_asset_verify.arm
bin/nx-remote-controller.arm
bin/nxui.arm
fonts/fonts.conf.in
ram-start.sh
panel.sh
fonts/SDIC_GP_US_20120720.ttf
web_root/index.html
EOF
cat > "$SRC/common.sh" <<'EOF'
# Test stand-in: the real common.sh validates the same five-line record.
STATE=${NX_STATE_DIR:-${NX300M_MOD_ROOT:-.}/.state}
PIDFILE=$STATE/remote.pid
record_alive() {
    [ -f "$PIDFILE" ] || return 1
    {
        IFS= read -r rec_pid &&
        IFS= read -r rec_start &&
        IFS= read -r rec_boot &&
        IFS= read -r rec_exe &&
        IFS= read -r rec_exe_id
    } < "$PIDFILE" || return 1
    [ -d "/proc/$rec_pid" ] || return 1
    [ "$(readlink "/proc/$rec_pid/exe" 2>/dev/null)" = "$rec_exe" ] || return 1
    [ "$(stat -L -c '%d:%i' "/proc/$rec_pid/exe" 2>/dev/null)" = "$rec_exe_id" ] || return 1
    return 0
}
EOF
printf '#!/bin/sh\nexit 0\n' > "$SRC/start.sh"
printf '#!/bin/sh\nexit 0\n' > "$SRC/stop.sh"
printf '#!/bin/sh\nexit 0\n' > "$SRC/service.sh"
printf '#!/bin/sh\nexit 0\n' > "$SRC/mfw-services.sh"
printf '#!/bin/sh\nexit 0\n' > "$SRC/mfw-panel.sh"
printf '#!/bin/sh\nexit 0\n' > "$SRC/mfw-panel-actions.sh"
printf 'button|LUT 滤镜|lut\n' > "$SRC/gui_mfw.NX300M"
printf 'font\n' > "$SRC/fonts/fonts.conf.in"
printf '#!/bin/sh
exit 0
' > "$SRC/ram-start.sh"
printf '#!/bin/sh
exit 0
' > "$SRC/panel.sh"
printf 'ttf
' > "$SRC/fonts/SDIC_GP_US_20120720.ttf"
printf '<html></html>\n' > "$SRC/web_root/index.html"
cat > "$SRC/bin/ram_asset_verify.arm" <<'EOF'
#!/bin/sh
case ${1:-} in --process-scan) exit 0 ;; esac
printf '%s\n' "$*" >> "${VERIFY_LOG:?}"
exit 0
EOF
printf '#!/bin/sh\nexit 0\n' > "$SRC/bin/nx-remote-controller.arm"
printf '#!/bin/sh\nexit 0\n' > "$SRC/bin/nxui.arm"
# Point the mount-table probe at a fixture that declares this RAM dir tmpfs.
printf 'none %s tmpfs rw,exec,relatime 0 0\n' "$RAM" > "$TMP/stage/mounts.fixture"
sed "s|/proc/mounts|$TMP/stage/mounts.fixture|" \
    "$ROOT/mod/deployment/mfw/ram-stage.sh" > "$SRC/mfw-ram-stage.sh"
chmod 755 "$SRC"/*.sh "$SRC/bin/"*
# awk wrapper: the RAM filesystem here is not tmpfs; accept the mount probe.
cat > "$TMP/stage/fakebin/awk" <<'EOF'
#!/bin/sh
for last; do :; done
[ "$last" = /proc/mounts ] && exit 0
exec /usr/bin/awk "$@"
EOF
chmod 755 "$TMP/stage/fakebin/awk"
: > "$TMP/stage/verify.log"
run_stage() {
    PATH=$TMP/stage/fakebin:$PATH VERIFY_LOG=$TMP/stage/verify.log \
    NX300M_MOD_SOURCE_ROOT=$SRC NX_STATE_DIR=$RAM/state \
        sh ${DEBUG_STAGE:+-x} "$SRC/mfw-ram-stage.sh" --service "$SRC" "$RAM" 
}
run_stage > "$TMP/stage/run1.log" 2>&1 || { cat "$TMP/stage/run1.log"; fail 'ram-stage first run failed'; }
[ "$(wc -l < "$TMP/stage/verify.log")" -eq 1 ] || fail 'first run should verify the staged tree exactly once'
RUNTIME=$RAM/runtime
[ -x "$RUNTIME/bin/nx-remote-controller.arm" ] || fail 'first run did not publish the runtime'
# Replace the placeholder with a real process image, start it, and publish the
# exact five-line ownership record the fast path checks.
rm -f "$RUNTIME/bin/nx-remote-controller.arm"
cp /bin/sleep "$RUNTIME/bin/nx-remote-controller.arm"
chmod 500 "$RUNTIME/bin/nx-remote-controller.arm"
"$RUNTIME/bin/nx-remote-controller.arm" 300 &
daemon=$!
starttime=$(awk '{print $22}' "/proc/$daemon/stat")
bootid=$(cat /proc/sys/kernel/random/boot_id)
exe_id=$(stat -L -c '%d:%i' "/proc/$daemon/exe")
{
    printf '%s\n' "$daemon"
    printf '%s\n' "$starttime"
    printf '%s\n' "$bootid"
    printf '%s\n' "$RUNTIME/bin/nx-remote-controller.arm"
    printf '%s\n' "$exe_id"
} > "$RAM/state/remote.pid"
for p in /proc/[0-9]*; do
    if ls -l "$p/fd" 2>/dev/null | grep -q stage.lock; then
        printf 'LOCK_HOLDER %s cmdline=%s
' "${p##*/}" "$(tr ' ' ' ' < "$p/cmdline" 2>/dev/null)"
    fi
done
before=$(wc -l < "$TMP/stage/verify.log")
run_stage > "$TMP/stage/run2.log" 2>&1 || { cat "$TMP/stage/run2.log"; fail 'ram-stage wake run failed'; }
after=$(wc -l < "$TMP/stage/verify.log")
[ "$before" -eq "$after" ] || fail "wake run invoked the byte verifier ($before -> $after)"
grep -q 'manifest metadata and daemon identity unchanged' "$TMP/stage/run2.log" || {
    cat "$TMP/stage/run2.log"
    ls -l "$RAM/state"
    cmp -s "$RAM/state/verify.snapshot.now" "$RAM/state/verify.snapshot" && echo SNAP_SAME || { echo SNAP_DIFF; diff "$RAM/state/verify.snapshot" "$RAM/state/verify.snapshot.now" | head -8; }
    ( NX300M_MOD_ROOT=$RUNTIME NX_STATE_DIR=$RAM/state . "$RUNTIME/common.sh" && record_alive ) && echo RA_OK || echo RA_FAIL
    cat "$RAM/state/remote.pid"
    echo "exe=$(readlink /proc/$(sed -n 1p "$RAM/state/remote.pid")/exe 2>&1)"
    fail 'wake run did not take the reuse fast path'
}
kill "$daemon" 2>/dev/null || :
pass 'ram-stage: unchanged manifest + live daemon reuses RAM with zero byte-verifier calls'

printf 'ALL PASS\n'
