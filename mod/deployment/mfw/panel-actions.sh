#!/bin/sh
# Fixed local actions only; source the existing exact process-identity checks.
set -eu
set -f
[ "$#" -eq 1 ] || exit 64
case $1 in
    status|network-info|remote-auth-on|remote-auth-off|remote-auth-key|disable-autostart|enable-autostart|nxmod-autostart-on|nxmod-autostart-off|nxmod-autostart-status|preview-preference|preview-toggle|preview-enable|preview-s2-enable|preview-probe-once|preview-identity|preview-monochrome|preview-monochrome-timing|preview-sync|preview-stop|preview-restore|preview-status|preview-diag-export|preview-panel-configure|hotspot-status|hotspot-toggle|hotspot-stop|hotspot-credentials|hotspot-band-2g|hotspot-band-5g|hotspot-band-5g-ht40|hotspot-probe-5g|telnet-status|telnet-toggle|telnet-password|telnet-disable) action=$1 ;;
    fw-*) action=$1 ;;
    *) exit 64 ;;
esac
. "${NX300M_MOD_ROOT:-/mnt/mmc/nx300m-mod}/common.sh"
case $action in
    remote-auth-on|remote-auth-off|remote-auth-key)
        # HTTP Basic auth is persisted in .state/remote-auth.* and stays
        # independent of the hotspot SSID/password mode; an open AP does not
        # disable it and a WPA2 AP does not enable it.
        case $action in remote-auth-on) auth_mode=on ;; remote-auth-off) auth_mode=off ;; *) auth_mode=status ;; esac
        "$REMOTE" --http-auth "$auth_mode" || exit 1
        if [ "$auth_mode" != status ]; then
            if ! record_alive; then printf '服务未运行，下次启动生效\n'; exit 0; fi
            auth_prev=
            IFS= read -r auth_prev < "$STATE/remote-auth.status" || :
            kill -HUP "$REC_PID" || exit 1
            auth_deadline=$(monotonic_cs); auth_deadline=$((auth_deadline+200))
            while :; do
                auth_actual=
                IFS= read -r auth_actual < "$STATE/remote-auth.status" || :
                [ "$auth_actual" != "$auth_mode" ] || break
                # A failed publication means the daemon rejected the config
                # (fail closed); surface it immediately instead of burning the
                # deadline on a plain confirmation timeout. Only a failure
                # published after this reload request counts: the pre-HUP
                # content can still hold an older failed state (e.g. a fix
                # attempt right after a config error), and the daemon always
                # republishes within the deadline even when it fails again.
                if [ "$auth_actual" = failed ] && [ "$auth_actual" != "$auth_prev" ]; then
                    printf 'HTTP 连接鉴权配置异常，服务已拒绝外部连接\n' >&2
                    exit 1
                fi
                [ "$(monotonic_cs)" -lt "$auth_deadline" ] || { printf '已保存，服务确认超时\n' >&2; exit 1; }
                sleep 0.05
            done
        fi
        exit 0 ;;
esac
if [ "$action" = network-info ]; then
    # Network inspection touches neither the source card nor media. Keep it
    # available while USB/media access is paused, just like the HTTP status.
    printf '手机连接：先在相机开启无线，再允许手机加入相机 WLAN。\n'
    listen=${NX_REMOTE_LISTEN:-0.0.0.0:8781}
    printf '服务配置：%s\n' "$listen"
    addresses=
    if command -v ip >/dev/null 2>&1; then
        addresses=$(ip -4 addr show up 2>/dev/null | awk '
            /^[0-9]+:/ { iface=$2; sub(/:$/, "", iface) }
            $1=="inet" && $2 !~ /^127\./ { split($2, a, "/"); print iface " " a[1] }
        ')
    fi
    if [ -z "$addresses" ] && command -v ifconfig >/dev/null 2>&1; then
        addresses=$(ifconfig 2>/dev/null | awk '
            /^[^ \t]/ { iface=$1; sub(/:$/, "", iface) }
            /inet addr:/ { value=$2; sub(/^addr:/, "", value); if (value !~ /^127\./) print iface " " value; next }
            $1=="inet" && $2 !~ /^127\./ { print iface " " $2 }
        ')
    fi
    if [ -z "$addresses" ]; then
        printf '当前没有非回环 IPv4 地址，请先开启原厂无线连接。\n'
    else
        printf '%s\n' "$addresses" | awk -v listen="$listen" '
            BEGIN { split(listen, endpoint, ":"); port=endpoint[2] }
            NR<=2 { print $1 ": " $2; if (endpoint[1]=="0.0.0.0" || endpoint[1]==$2) print "http://" $2 ":" port "/" }
            END { if (NR>2) print "更多接口请查看 App 连接诊断。" }
        '
    fi
    printf 'NXConnect 点“查找相机”；NFC 需手机读取到兼容标签。\n'
    exit 0
fi
# Firmware control requests reuse the verified camera_control.sh bridge client.
# They touch neither media nor preview leases; only the small preference record
# reaches the card, for firmware-mod-restore.sh to re-apply at boot.
case $action in
    fw-*)
        control=${NX300M_MOD_ROOT:-$(dirname "$0")}/camera_control.sh
        mode_x11=${NX300M_MOD_ROOT:-$(dirname "$0")}/bin/mode_dial_x11.arm
        mode_x11_action=0
        animation_ram=${NX300M_MOD_ROOT:-$(dirname "$0")}/bin/settings_animation.arm
        animation_ram_action=0
        case $action in fw-animation-0|fw-animation-1|fw-animation-2)
            if [ -f "$animation_ram" ] && [ ! -L "$animation_ram" ] && [ -x "$animation_ram" ]; then animation_ram_action=1; fi ;;
        esac
        case $action in fw-mode-lock-on|fw-mode-lock-off)
            if [ -f "$mode_x11" ] && [ ! -L "$mode_x11" ] && [ -x "$mode_x11" ]; then mode_x11_action=1; fi ;;
        esac
        if [ "$mode_x11_action" = 0 ] && [ "$animation_ram_action" = 0 ]; then
            [ -f "$control" ] && [ ! -L "$control" ] || { printf 'camera_control.sh 不在安装目录\n' >&2; exit 69; }
        fi
        case $action in
            fw-auto-iso-max-6400|fw-auto-iso-max-12800|fw-auto-iso-max-25600|fw-auto-iso-max-3200)
                # Distinct bridge: the exposure module (not firmware-mod) owns
                # the Auto ISO ceiling. 0x003b000e/10/11 are verified stock
                # enums (auto-iso-policy-probe); 3200 restores the stock
                # ceiling (software "off" for the extension). The readback
                # must confirm the exact raw value.
                case $action in
                    fw-auto-iso-max-6400)  ceiling_value=6400;  ceiling_raw=003b000f; text='Auto ISO 上限已设为 6400' ;;
                    fw-auto-iso-max-12800) ceiling_value=12800; ceiling_raw=003b0010; text='Auto ISO 上限已设为 12800' ;;
                    fw-auto-iso-max-25600) ceiling_value=25600; ceiling_raw=003b0011; text='Auto ISO 上限已设为 25600' ;;
                    fw-auto-iso-max-3200)  ceiling_value=3200;  ceiling_raw=003b000e; text='Auto ISO 上限已恢复原厂 3200' ;;
                esac
                # Release the separate legacy lock before asking the exposure
                # bridge for a different ceiling. The ceiling readback still
                # decides success; a stale ready marker cannot fake it.
                if [ "$ceiling_value" != 6400 ] && [ -f /var/run/nx300m-firmware-mod-ready ]; then
                    /bin/sh "$control" iso-lock 0 >/dev/null || exit 1
                fi
                line=$(/bin/sh "$control" auto-iso "$ceiling_value") || exit 1
                set -- $line
                case $# in 6|12|14|15) ;; *) printf '曝光桥响应格式异常\n' >&2; exit 70 ;; esac
                [ "$4" = "$ceiling_raw" ] || { printf 'Auto ISO 读回不一致：%s\n' "$4" >&2; exit 70; }
                printf 'FW_MOD %s · 原厂读回 %s\n' "$text" "$4"
                data=${NX300M_MOD_SOURCE_ROOT:-${NX300M_MOD_ROOT:-}}
                case $data in
                    /*) if mkdir -p "$data/.state" 2>/dev/null &&
                           [ -d "$data/.state" ] && [ ! -L "$data/.state" ]; then
                            target="$data/.state/fw-auto-iso-max"
                            if [ ! -L "$target" ] && { [ ! -e "$target" ] || [ -f "$target" ]; }; then
                                tmp="$data/.state/fw-auto-iso-max.tmp.$$"
                                # The camera's exFAT driver corrupts the directory
                                # when rename() replaces an existing file (763
                                # duplicate fn-key.log entries on the log path).
                                # Remove the old dirent first; a missing target is
                                # an absent preference, not a corrupted one.
                                if printf '%s\n' "$ceiling_value" > "$tmp" 2>/dev/null &&
                                   rm -f "$target" 2>/dev/null &&
                                   mv "$tmp" "$target" 2>/dev/null &&
                                   [ -f "$target" ] && [ ! -L "$target" ]; then
                                    exit 0
                                fi
                                rm -f "$tmp" 2>/dev/null || :
                            fi
                        fi ;;
                esac
                printf 'FW_MOD PERSIST-WARNING: %s · 原厂读回 %s（已应用、未保存）\n' "$text" "$4"
                exit 75 ;;
            fw-mode-lock-on)  op=mode-lock; value=1;    text='拨盘锁定已开启' ;;
            fw-mode-lock-off) op=mode-lock; value=0;    text='拨盘锁定已关闭' ;;
            fw-animation-0)   op=animation; value=0;    text='动画恢复原厂' ;;
            fw-animation-1)   op=animation; value=1;    text='动画已设为瞬切' ;;
            fw-animation-2)   op=animation; value=2;    text='动画已设为隐藏拨盘' ;;
            fw-auto-iso-0)    op=iso-lock;  value=0;    text='Auto ISO 上限锁已解除' ;;
            fw-auto-iso-6400) op=iso-lock;  value=6400; text='Auto ISO 上限已锁定 6400' ;;
            fw-mode-P) op=mode; value=P; text='已切到 P 挡' ;;
            fw-mode-A) op=mode; value=A; text='已切到 A 挡' ;;
            fw-mode-S) op=mode; value=S; text='已切到 S 挡' ;;
            fw-mode-M) op=mode; value=M; text='已切到 M 挡' ;;
            *) exit 64 ;;
        esac
        pref=
        case $op in mode-lock) pref=fw-mode-lock ;; animation) pref=fw-animation ;; iso-lock) pref=fw-auto-iso-lock ;; esac
        # A newer explicit 6400 lock also sets the remembered ceiling to
        # 6400, so an older extended-ceiling record cannot undo it at boot.
        if [ "$op:$value" = iso-lock:6400 ]; then pref='fw-auto-iso-lock fw-auto-iso-max'; fi
        readback_label='原厂读回'
        if [ "$mode_x11_action" = 1 ]; then
            case $value in 1) request=on ;; 0) request=off ;; *) exit 64 ;; esac
            actual=$("$mode_x11" "$request") || exit 1
            [ "$actual" = "$value" ] || { printf '模式拨盘 X11 映射读回不一致\n' >&2; exit 70; }
            mode_name=$actual
            readback_label='X11读回'
        elif [ "$animation_ram_action" = 1 ]; then
            line=$("$animation_ram" "$value") || exit 1
            set -- $line
            [ "$#" -eq 3 ] && [ "$2" = "$value" ] || { printf '动画 RAM 读回不一致\n' >&2; exit 70; }
            mode_name=$2
            readback_label='RAM读回'
        else
        line=$(/bin/sh "$control" "$op" "$value") || exit 1
        set -- $line
        [ "$#" -eq 26 ] || { printf '固件桥响应格式异常\n' >&2; exit 70; }
        mode_name=
        case $4 in
            1) mode_name=SMART ;; 2) mode_name=P ;; 3) mode_name=A ;; 4) mode_name=S ;;
            5) mode_name=M ;; 6) mode_name=BULB ;; 7) mode_name=iFn ;; 8) mode_name=SMARTPRO ;;
            30) mode_name=Wi-Fi ;; *) mode_name="模式$4" ;;
        esac
        fi
        if [ -n "$pref" ]; then
          for pref in $pref; do
            data=${NX300M_MOD_SOURCE_ROOT:-${NX300M_MOD_ROOT:-}}
            persist_ok=0
            case $data in
                /*)
                    if mkdir -p "$data/.state" 2>/dev/null &&
                       [ -d "$data/.state" ] && [ ! -L "$data/.state" ]; then
                        target="$data/.state/$pref"
                        # H4+dangling: refuse ANY symlink first — `-e` is false
                        # for a dangling link, so the link test must come
                        # before the existence test. Then allow only an
                        # absent or plain regular-file target. Checked rename
                        # only: a concurrent swap between check and mv is
                        # outside this boundary.
                        if [ ! -L "$target" ] && { [ ! -e "$target" ] || [ -f "$target" ]; }; then
                            tmp="$data/.state/$pref.tmp.$$"
                            # Same exFAT rule as the ceiling write above: unlink
                            # the old dirent before renaming a replacement in.
                            if printf '%s\n' "$value" > "$tmp" 2>/dev/null &&
                               rm -f "$target" 2>/dev/null &&
                               mv "$tmp" "$target" 2>/dev/null &&
                               [ -f "$target" ] && [ ! -L "$target" ]; then
                                persist_ok=1
                            else
                                rm -f "$tmp" 2>/dev/null || :
                            fi
                        fi
                    fi
                    ;;
            esac
            if [ "$persist_ok" -ne 1 ]; then
                printf 'FW_MOD PERSIST-WARNING: %s · %s %s（已应用、未保存）\n' "$text" "$readback_label" "$mode_name"
                exit 75
            fi
          done
        fi
        printf 'FW_MOD %s · %s %s\n' "$text" "$readback_label" "$mode_name"
        exit 0 ;;
esac
# With the LUT off, a preview toggle only records the user's preference:
# hardware preview without an applied LUT is invalid, and the recorded
# preference takes effect when a LUT is applied again.
case $action in
    preview-preference)
        engine=$ROOT/bin/lut_engine.arm
        [ -f "$engine" ] && [ ! -L "$engine" ] || fail 'preview preference engine unavailable'
        data=${NX300M_MOD_SOURCE_ROOT:-$NX300M_MOD_ROOT}
        case $data in /*) ;; *) fail 'source root must be absolute' ;; esac
        current=0
        if [ -f "$data/.state/lut-preview" ] && [ ! -L "$data/.state/lut-preview" ]; then
            IFS= read -r current < "$data/.state/lut-preview" || current=0
        fi
        case $current in 1) next=0 ;; *) next=1 ;; esac
        # nx_lut_data_root requires the source root and identity together;
        # this panel entry can run without the staged identity in its env.
        engine_source_id=${NX300M_MOD_SOURCE_ID:-}
        [ -n "$engine_source_id" ] || engine_source_id=$(stat -c '%d:%i' "$data" 2>/dev/null) || engine_source_id=
        NX300M_MOD_SOURCE_ROOT=$data NX300M_MOD_SOURCE_ID="$engine_source_id" \
            "$engine" save-preview "$next" ||
            fail 'preview preference write failed'
        case $next in
            1) printf 'FW_MOD 预览偏好已开 · 应用 LUT 后生效\n' ;;
            *) printf 'FW_MOD 预览偏好已关\n' ;;
        esac
        exit 0 ;;
esac
# The probe UI must not hold a preview/media lease. Only its detached RAM job
# obtains them after READY/ACK; no wait for apply or export belongs to the UI.
continuous=0
case $action in
    preview-toggle|preview-s2-enable|preview-enable|preview-monochrome|preview-monochrome-timing|preview-sync)
        # Capability belongs to the installed backend, not a visible test button.
        script=$ROOT/smartfilter-preview.sh
        if [ -f "$script" ] && [ ! -L "$script" ] &&
            [ "$(/bin/sh "$script" capabilities 2>/dev/null)" = continuous-s2 ]; then
            continuous=1
        fi ;;
esac
case $action in
    preview-toggle|preview-enable|preview-monochrome|preview-monochrome-timing|preview-sync)
        if [ "$action" = preview-enable ] || [ "$continuous" != 1 ]; then
            printf '探针包拒绝 S1、持续和非零 LUT 入口；请使用独立连续 S2 候选。\n' >&2
            exit 1
        fi ;;
    preview-probe-once|preview-identity)
        script=$ROOT/smartfilter-preview.sh
        [ -r "$script" ] && [ ! -L "$script" ] || { printf 'RAM preview wrapper unavailable\n' >&2; exit 1; }
        exec /bin/sh "$script" probe-once ;;
esac
# Hotspot and Telnet controls (2026-11-11). These own RAM runtime state only;
# the hotspot driver/hostapd path is camera-side and the toggle never writes
# to the SD data source, so they run before the media-source checks.
# credentials/password print the generated secrets for the UI only; they are
# never persisted by the panel.
case $action in
    hotspot-status|hotspot-toggle|hotspot-stop|hotspot-credentials|hotspot-probe-5g|telnet-status|telnet-toggle|telnet-password|telnet-disable)
        script=$ROOT/hotspot.sh
        case $action in telnet-*) script=$ROOT/telnet_toggle.sh ;; esac
        [ -r "$script" ] && [ ! -L "$script" ] || { printf 'wireless control script unavailable\n' >&2; exit 1; }
        case $action in
            hotspot-status)      exec /bin/sh "$script" status ;;
            hotspot-toggle)      exec /bin/sh "$script" start ;;
            hotspot-stop)        exec /bin/sh "$script" stop ;;
            hotspot-credentials) exec /bin/sh "$script" credentials ;;
            hotspot-probe-5g)    exec /bin/sh "$script" probe-5g ;;
            telnet-status)       exec /bin/sh "$script" status ;;
            telnet-toggle)       exec /bin/sh "$script" toggle ;;
            telnet-password)     exec /bin/sh "$script" password ;;
            telnet-disable)      exec /bin/sh "$script" disable ;;
        esac ;;
esac

# A toggle's direction decides how it may wait for the boot-restore lock, so it
# has to be resolved before the lock is taken. Closing the preview must behave
# like an explicit stop (immediate); enabling may wait for the finite restore.
# The result is reused for the actual call, so the marker is read once.
preview_toggle_operation=
case $action in
    preview-toggle)
        # Same acknowledged RAM marker used by LUT selection sync;
        # no ptrace/status query belongs to a menu toggle.
        preview_backend=
        if [ -e /var/run/nx300m-preview-backend ]; then
            [ -f /var/run/nx300m-preview-backend ] && [ ! -L /var/run/nx300m-preview-backend ] || fail 'invalid preview backend marker'
            IFS= read -r preview_backend < /var/run/nx300m-preview-backend || fail 'invalid preview backend marker'
        fi
        case $preview_backend in
            smartfilter) preview_toggle_operation=stop ;;
            '') preview_toggle_operation=enable-s2 ;;
            *) fail 'another preview backend is selected' ;;
        esac ;;
esac

# Serialize explicit preview changes with the finite boot restore. Keep the
# descriptor in this parent only: loader/engine descendants must not inherit it.
case $action in
    preview-toggle|preview-s2-enable|preview-stop|preview-restore|preview-sync|preview-panel-configure)
        exec 5>"$STATE/lut-boot.lock" || fail 'cannot open boot restore lock'
        case $action in
            preview-s2-enable|preview-toggle)
                if [ "$preview_toggle_operation" = stop ]; then
                    # Toggle-to-stop: no wait, exactly like `preview-stop`.
                    flock -n 5 || fail '预览正在开机恢复，请稍候再操作'
                else
                    # The boot restore is finite, so the enable entries may wait
                    # for it instead of reporting a menu failure the user cannot
                    # explain. Stop/restore/sync keep the immediate failure:
                    # closing the preview or powering off must never wait.
                    preview_lock_try=0
                    while ! flock -n 5; do
                        preview_lock_try=$((preview_lock_try+1))
                        [ "$preview_lock_try" -lt 32 ] || fail '预览正在开机恢复，请稍候再操作'
                        sleep 0.25
                    done
                fi ;;
            *) flock -n 5 || fail '预览正在开机恢复，请稍候再操作' ;;
        esac
        ;;
esac
# Coordinate even read-only source status with the remote's media pause. The
# lock is in RAM for the staged runtime, never on the card being handed off.
exec 6>"$STATE/media-io.lock" || fail 'cannot open media access lock'
flock -s -n 6 || fail 'media access is paused or draining'
[ ! -e "$STATE/media-paused" ] || fail 'media access is paused'
SOURCE_ROOT=${NX300M_MOD_SOURCE_ROOT:-$ROOT}
case $SOURCE_ROOT in /*) ;; *) fail 'source root must be absolute' ;; esac
source_present() {
    [ -d "$SOURCE_ROOT" ] || return 1
    [ -z "${NX300M_MOD_SOURCE_ID:-}" ] ||
        [ "$(stat -c '%d:%i' "$SOURCE_ROOT" 2>/dev/null)" = "$NX300M_MOD_SOURCE_ID" ]
}
if [ "$action" != status ]; then
    source_present || fail 'source SD directory is unavailable or has changed; preference was not saved'
    [ ! -L "$SOURCE_ROOT/DISABLED" ] || fail 'source DISABLED is a symbolic link'
    [ ! -L "$ROOT/DISABLED" ] || fail 'runtime DISABLED is a symbolic link'
fi
case $action in
    hotspot-band-2g|hotspot-band-5g|hotspot-band-5g-ht40)
        script=$ROOT/hotspot.sh
        [ -r "$script" ] && [ ! -L "$script" ] || fail 'wireless control script unavailable'
        case $action in
            hotspot-band-2g)      exec /bin/sh "$script" band 2g 6>&- ;;
            hotspot-band-5g)      exec /bin/sh "$script" band 5g 6>&- ;;
            hotspot-band-5g-ht40) exec /bin/sh "$script" band 5g_ht40 6>&- ;;
        esac ;;
esac
case $action in
    preview-*)
        script=$ROOT/smartfilter-preview.sh
        [ -r "$script" ] && [ ! -L "$script" ] || fail 'preview script unavailable'
        case $action in
            preview-toggle)
                # The direction was resolved before the lock; reuse it rather
                # than reading the marker a second time and risking a different
                # answer mid-command.
                [ -n "$preview_toggle_operation" ] || fail 'preview toggle direction unavailable'
                operation=$preview_toggle_operation ;;
            preview-s2-enable)
                operation=enable-s2-stock
                [ "$continuous" != 1 ] || operation=enable-s2 ;;
            preview-monochrome) operation=test-monochrome ;;
            preview-monochrome-timing) operation=test-monochrome-timing ;;
            preview-sync) operation=sync ;;
            preview-stop) operation=stop ;;
            preview-panel-configure) operation=pause ;;
            preview-restore) operation=restore ;;
            preview-status) operation=status ;;
            preview-diag-export) operation=diag-export ;;
        esac
        if [ "$operation" = diag-export ]; then
            rc=0
            data=$(/bin/sh "$script" diag-export) || rc=$?
            if printf '%s\n' "$data" | awk '/"status"[ \t]*:[ \t]*"no_data"/ { found=1 } END { exit !found }'; then
                printf '没有驻留诊断数据；未创建 RAM 快照，也没有写卡。\n'
                exit 0
            fi
            if [ "$rc" -ne 0 ]; then
                [ -z "$data" ] || printf '%s\n' "$data" >&2
                printf '诊断导出失败；以回执中的快照、写入及错误字段为准，请保留现场。\n' >&2
                exit 1
            fi
            if printf '%s\n' "$data" | awk '/"persisted"[ \t]*:[ \t]*true/ { found=1 } END { exit !found }'; then
                printf 'S2 诊断已保存；窗口已冻结，可正常关机后读卡。\n'
            elif printf '%s\n' "$data" | awk '/"snapshot_created"[ \t]*:[ \t]*true/ { found=1 } END { exit !found }'; then
                printf '已创建 RAM 快照，尚未写卡；这不是持久存证成功。\n'
            else
                printf '未确认创建诊断快照，也未确认写卡；请保留现场。\n'
            fi
            exit 0
        fi
        if [ "$operation" = status ]; then
            data=$(/bin/sh "$script" status)
            if [ -n "${NX_FN_KEY_LOG:-}" ]; then printf 'SmartFilter status=%s\n' "$data" >> "$NX_FN_KEY_LOG" 2>/dev/null || :; fi
            printf '%s\n' "$data" | awk '
                /"installed"/ {
                    gsub(/[{}"]/, ""); n=split($0, fields, ",")
                    for (i=1;i<=n;i++) { split(fields[i], pair, ":"); value[pair[1]]=pair[2] }
                    print "预览模块：" (value["installed"]=="true" ? "已启用" : "未启用")
                    print "风格：" value["look_id"] " · 强度 " value["strength"] "%"
                    print "已请求：" value["requested_generation"] " · 已处理：" value["applied_generation"]
                    print "处理帧：" value["rendered"] " · 原样帧：" value["passthrough"]
                    print "最近错误：" value["last_error"]
                    if (value["diag_window"]>0) {
                        print "诊断窗口：" value["diag_window"] " · 样本 " value["diag_frames"]
                        print "诊断：" (value["enabled"]!="true" ? "已停止" : value["diag_frozen"]==1 ? "已冻结" : "采集中／容量满即停") " · 丢弃 " value["diag_dropped"]
                    }
                    if (value["profile"]==1) {
                        print "S2：" (value["enabled"]=="true" ? "已武装" : "LUT 已软停") " · 路由驻留"
                        print "S2 接管帧：" value["s2_frames"] " · 安全直通：" value["s2_fallback"]
                        print "取景图：" (value["s2_path"]==1 ? "含 LUT 节点" : "原厂") " · 恢复状态 " value["refresh_state"]
                        if (value["refresh_pending"]==1) print "正在等待原厂取景恢复"
                    }
                }
            '
            exit 0
        fi
        if [ "$operation" = sync ] && [ -x "$ROOT/bin/lut_engine.arm" ] && [ -f /var/run/nx300m-lut-selection ]; then
            # 5>&- releases the boot-restore lock, 6>&- the shared media lease:
            # the engine may fork detached workers that outlive this panel
            # entry, and an inherited lease fd would pin media access for
            # their whole lifetime. NX300M_LUT_ENGINE_OWNS_LOCK is not read by
            # lut_engine.arm itself; the sync child closes its own fds.
            engine_source_id=${NX300M_MOD_SOURCE_ID:-}
            [ -n "$engine_source_id" ] || engine_source_id=$(stat -c '%d:%i' "$SOURCE_ROOT" 2>/dev/null) || engine_source_id=
            NX300M_MOD_SOURCE_ROOT="$SOURCE_ROOT" NX300M_MOD_SOURCE_ID="$engine_source_id" \
                "$ROOT/bin/lut_engine.arm" sync-preview 5>&- 6>&-
            exit $?
        fi
        # The first manual enable can land inside a transient liveview/admission
        # window; the wrapper reports that as rc 6/75 instead of a hard failure.
        # Retry those at most three times in total (two 1 s retries) and keep
        # every other result immediate, so a real rejection is not hidden and
        # stop/restore still return at once.
        preview_enable_try=0
        while :; do
            rc=0
            /bin/sh "$script" "$operation" 5>&- 6>&- || rc=$?
            [ "$rc" -ne 0 ] || break
            case $operation:$rc in
                enable-s2:6|enable-s2:75|enable-s2-stock:6|enable-s2-stock:75) ;;
                *) exit "$rc" ;;
            esac
            preview_enable_try=$((preview_enable_try+1))
            [ "$preview_enable_try" -lt 3 ] || exit "$rc"
            sleep 1
        done
        if [ "$action" = preview-panel-configure ]; then
            engine_source_id=${NX300M_MOD_SOURCE_ID:-}
            [ -n "$engine_source_id" ] || engine_source_id=$(stat -c '%d:%i' "$SOURCE_ROOT") || fail 'source identity unavailable'
            NX300M_MOD_SOURCE_ROOT="$SOURCE_ROOT" NX300M_MOD_SOURCE_ID="$engine_source_id" \
                "$ROOT/bin/lut_engine.arm" save-preview 0 5>&- 6>&- ||
                fail 'preview preference write failed'
        fi
        case $operation in
            enable-s2-stock) printf 'S2 原样已请求；保持原厂滤镜关闭。单位表处理仅允许独立单帧探针。\n' ;;
            restore) printf '预览已关闭。S2 为软停，完全退出需正常关机重启。\n' ;;
        esac
        exit 0
        ;;
esac
case $action in
    nxmod-autostart-on|nxmod-autostart-off|nxmod-autostart-status)
        # Closing autostart removes the in-machine recovery path unless the
        # current camera really has the NXMOD row installed. The loader's
        # --menu-status reads the live handler/tables and exits zero only for
        # menu=1; a missing/failed/stale entry must not be treated as usable.
        nxmod_menu_ready() {
            loader=$ROOT/bin/settings_runtime.arm
            [ -x "$loader" ] && [ ! -L "$loader" ] || return 1
            line=$("$loader" --menu-status 2>/dev/null) || return 1
            case $line in pid=*" start="*" menu=1") return 0 ;; esac
            return 1
        }
        data=${NX300M_MOD_SOURCE_ROOT:-$ROOT}
        case $data in /*) ;; *) fail 'source root must be absolute' ;; esac
        pref=$data/.state/nxmod-autostart
        case $action in
            nxmod-autostart-status)
                value=1
                if [ -f "$pref" ] && [ ! -L "$pref" ]; then
                    IFS= read -r value < "$pref" || value=1
                fi
                case $value in 0|1) ;; *) value=1 ;; esac
                printf '%s\n' "$value"
                exit 0 ;;
            nxmod-autostart-on) value=1 ;;
            *) nxmod_menu_ready || fail '未检测到原厂 NXMOD 菜单入口；为保留机内恢复入口，未关闭自启动'
               value=0 ;;
        esac
        mkdir -p "$data/.state" 2>/dev/null || fail 'cannot create state directory'
        [ -d "$data/.state" ] && [ ! -L "$data/.state" ] || fail 'invalid state directory'
        [ ! -L "$pref" ] && { [ ! -e "$pref" ] || [ -f "$pref" ]; } || fail 'invalid autostart preference'
        tmp=$pref.tmp.$$
        printf '%s\n' "$value" > "$tmp" || fail 'cannot write autostart preference'
        rm -f "$pref" 2>/dev/null || :
        mv "$tmp" "$pref" || { rm -f "$tmp" 2>/dev/null || :; fail 'cannot publish autostart preference'; }
        [ -f "$pref" ] && [ ! -L "$pref" ] || fail 'autostart preference publication failed'
        printf '开机自动启动 MOD：%s\n' "$([ "$value" = 1 ] && printf 开 || printf 关)"
        exit 0 ;;
esac
case $action in
    disable-autostart)
        if [ ! -e "$SOURCE_ROOT/DISABLED" ]; then : > "$SOURCE_ROOT/DISABLED"; fi
        [ -f "$SOURCE_ROOT/DISABLED" ] || fail 'source DISABLED is not a regular file'
        # One audit line on the card log: an unexpected disabled boot must be
        # attributable to a user action, not look like a random marker.
        if [ -n "${NX_FN_KEY_LOG:-}" ]; then
            printf '%s panel action disable-autostart source=%s\n' \
                "$(date -u '+%Y-%m-%dT%H:%M:%SZ')" "$SOURCE_ROOT" \
                >>"$NX_FN_KEY_LOG" 2>/dev/null || :
        fi
        # This is a next-boot preference. The source marker stops the next
        # staging pass; copying it into the running RAM root also kills the
        # current shortcut helper and strands the user outside the settings.
        ;;
    enable-autostart)
        [ ! -e "$SOURCE_ROOT/DISABLED" ] || { [ -f "$SOURCE_ROOT/DISABLED" ] && rm -f "$SOURCE_ROOT/DISABLED"; }
        [ ! -e "$SOURCE_ROOT/DISABLED" ] || fail 'cannot clear source DISABLED'
        [ ! -e "$ROOT/DISABLED" ] || { [ -f "$ROOT/DISABLED" ] && rm -f "$ROOT/DISABLED"; }
        [ ! -e "$ROOT/DISABLED" ] || fail 'cannot clear DISABLED'
        # Removing the full-stop marker is the user's explicit request to
        # restore boot auto-start; keep the separate preference in sync. The
        # reverse direction is deliberately not mirrored: DISABLED is stronger
        # than a normal off preference.
        if mkdir -p "$SOURCE_ROOT/.state" 2>/dev/null &&
           [ -d "$SOURCE_ROOT/.state" ] && [ ! -L "$SOURCE_ROOT/.state" ]; then
            [ ! -L "$SOURCE_ROOT/.state/nxmod-autostart" ] || fail 'autostart preference is a symlink'
            printf '1\n' > "$SOURCE_ROOT/.state/nxmod-autostart" || fail 'cannot restore autostart preference'
        else
            fail 'cannot prepare autostart preference'
        fi
        if [ -n "${NX_FN_KEY_LOG:-}" ]; then
            printf '%s panel action enable-autostart source=%s\n' \
                "$(date -u '+%Y-%m-%dT%H:%M:%SZ')" "$SOURCE_ROOT" \
                >>"$NX_FN_KEY_LOG" 2>/dev/null || :
        fi
        ;;
esac
if record_alive; then
    phase=
    if [ -r "$PHASE" ]; then IFS= read -r phase < "$PHASE" || :; fi
    case $phase in
        ready) printf '遥控服务：运行中 (PID %s)\n' "$REC_PID" ;;
        *) printf '遥控服务：进程存活，HTTP就绪待确认\n' ;;
    esac
else
    printf '遥控服务：未运行\n'
fi
# Camera mappings are evidence of loading; readiness files alone are not.
camera_count=0
camera_pid=
set +f
for process in /proc/[0-9]*; do
    executable=$(readlink "$process/exe" 2>/dev/null) || continue
    case $executable in
        /usr/bin/di-camera-app|/usr/bin/di-camera-app-nx300)
            camera_count=$((camera_count+1)); camera_pid=${process##*/} ;;
    esac
done
set -f
if [ "$camera_count" -eq 1 ] && [ -r "/proc/$camera_pid/maps" ]; then
    modules=$(awk '
        BEGIN { n=split("lut_port.so ui_mod.so exposure_controls.so shutter_limit.so color-style.so lcd-capture.so service-loader.so gallery-share.so camera_firmware_mod.so", names, " ") }
        { path=$6; for (i=1;i<=n;i++) if (path == names[i] || (length(path)>length(names[i]) && substr(path,length(path)-length(names[i])) == "/" names[i])) found[i]=1 }
        END { count=0; for (i=1;i<=n;i++) count+=found[i]; print count }
    ' "/proc/$camera_pid/maps") || exit 1
    printf '相机扩展模块：%s/9 已加载\n' "$modules"
else
    printf '相机扩展模块：当前进程无法确认\n'
fi
if ! source_present; then
    printf '下次MFW自动启动：来源卡不可用，无法确认\n'
elif [ -e "$SOURCE_ROOT/DISABLED" ]; then
    printf '下次MFW自动启动：已停用（本次服务继续运行）\n'
else
    autostart_now=1
    if [ -f "$SOURCE_ROOT/.state/nxmod-autostart" ] && [ ! -L "$SOURCE_ROOT/.state/nxmod-autostart" ]; then
        IFS= read -r autostart_now < "$SOURCE_ROOT/.state/nxmod-autostart" || autostart_now=1
    fi
    case $autostart_now in
        0) printf '下次MFW自动启动：已关闭（仅保留原厂菜单入口）\n' ;;
        *) printf '下次MFW自动启动：已启用\n' ;;
    esac
fi
