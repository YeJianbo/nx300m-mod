#!/bin/sh
# Fixed local actions only; source the existing exact process-identity checks.
set -eu
set -f
[ "$#" -eq 1 ] || exit 64
case $1 in
    status|network-info|remote-auth-on|remote-auth-off|remote-auth-key|disable-autostart|enable-autostart|nxmod-autostart-on|nxmod-autostart-off|nxmod-autostart-status|preview-preference|preview-toggle|preview-enable|preview-s2-enable|preview-probe-once|preview-identity|preview-monochrome|preview-monochrome-timing|preview-sync|texture-sync|preview-stop|preview-restore|preview-status|preview-diag-export|preview-panel-configure|hotspot-status|hotspot-toggle|hotspot-stop|hotspot-credentials|hotspot-band-2g|hotspot-band-5g|hotspot-band-5g-ht40|hotspot-probe-5g|telnet-status|telnet-toggle|telnet-password|telnet-disable|body-status|lens-cs-on|lens-cs-off|lens-cs-status|lens-cs-probe|view-assist-sync|view-assist-status|interval-start|interval-stop|interval-status|keepawake-on|keepawake-off|highiso-nr-0|highiso-nr-1|highiso-nr-2|back-focus-on|back-focus-off|back-focus-status) action=$1 ;;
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
        # The RAM animation helper owns the dial entries only when it can
        # inspect stock or its own blob entries. The firmware-mod preload
        # patches the same two entries at load, so a present helper file
        # proves nothing: probe the live owner and let the bridge path
        # below decide when the helper cannot inspect the entries.
        if [ "$animation_ram_action" = 1 ]; then
            "$animation_ram" status >/dev/null 2>&1 || animation_ram_action=0
        fi
        shutter_safe_action=0
        case $action in fw-shutter-safe-0|fw-shutter-safe-1|fw-shutter-safe-2|fw-shutter-safe-3|fw-shutter-safe-4|fw-shutter-safe-5) shutter_safe_action=1 ;; esac
        auto_iso_action=0
        case $action in fw-auto-iso-max-6400|fw-auto-iso-max-12800|fw-auto-iso-max-25600|fw-auto-iso-max-3200) auto_iso_action=1 ;; esac
        if [ "$mode_x11_action" = 0 ] && [ "$animation_ram_action" = 0 ] && [ "$shutter_safe_action" = 0 ] && [ "$auto_iso_action" = 0 ]; then
            [ -f "$control" ] && [ ! -L "$control" ] || { printf 'camera_control.sh 不在安装目录\n' >&2; exit 69; }
        fi
        case $action in
            fw-shutter-safe-0|fw-shutter-safe-1|fw-shutter-safe-2|fw-shutter-safe-3|fw-shutter-safe-4|fw-shutter-safe-5)
                # Distinct bridge: shutter_safe.so owns the P/A Auto ISO
                # minimum shutter. The acknowledged control client verifies
                # the live camera PID, the loaded module, and the exact
                # read-back (fixed Tv16/us table, or the focal snapshot for
                # the equivalent-focal choice) before anything is saved.
                safe_value=${action##*-}
                safe_control=${NX300M_MOD_ROOT:-$(dirname "$0")}/shutter-safe-control.sh
                [ -f "$safe_control" ] && [ ! -L "$safe_control" ] || { printf '安全快门控制脚本不在安装目录\n' >&2; exit 69; }
                line=$(/bin/sh "$safe_control" "$safe_value") || exit 1
                set -- $line
                [ "$#" -eq 10 ] || { printf '安全快门响应格式异常\n' >&2; exit 70; }
                [ "$3" = "$safe_value" ] || { printf '安全快门读回不一致：%s\n' "$3" >&2; exit 70; }
                case $safe_value in
                    0) text='安全快门已关闭' ;;
                    1) text='安全快门已设为 1/60' ;;
                    2) text='安全快门已设为 1/125' ;;
                    3) text='安全快门已设为 1/250' ;;
                    4) text='安全快门已设为 1/500' ;;
                    5) if [ "$6" -ge 1 ] 2>/dev/null; then text="安全快门已设为焦距 · 等效 $6 mm"; else text='安全快门已设为焦距 · 焦距未读回'; fi ;;
                esac
                data=${NX300M_MOD_SOURCE_ROOT:-${NX300M_MOD_ROOT:-}}
                case $data in
                    /*) if mkdir -p "$data/.state" 2>/dev/null &&
                           [ -d "$data/.state" ] && [ ! -L "$data/.state" ]; then
                            target="$data/.state/fw-shutter-safe"
                            if [ ! -L "$target" ] && { [ ! -e "$target" ] || [ -f "$target" ]; }; then
                                tmp="$data/.state/fw-shutter-safe.tmp.$$"
                                if printf '%s\n' "$safe_value" > "$tmp" 2>/dev/null &&
                                   rm -f "$target" 2>/dev/null &&
                                   mv "$tmp" "$target" 2>/dev/null &&
                                   [ -f "$target" ] && [ ! -L "$target" ]; then
                                    printf 'FW_MOD %s · 原厂读回 %s\n' "$text" "$3"
                                    exit 0
                                fi
                                rm -f "$tmp" 2>/dev/null || :
                            fi
                        fi ;;
                esac
                printf 'FW_MOD PERSIST-WARNING: %s · 原厂读回 %s（已应用、未保存）\n' "$text" "$3"
                exit 75 ;;
            fw-auto-iso-max-6400|fw-auto-iso-max-12800|fw-auto-iso-max-25600|fw-auto-iso-max-3200)
                # auto-iso-control.sh owns both live bridges: the exposure
                # preload (firmware installs) and the pure-MFW RAM blob.
                # 0x003b000e/10/11 are verified stock enums
                # (auto-iso-policy-probe); 3200 restores the stock ceiling
                # (software "off" for the extension). The extended codes
                # are bridge codes only and never enter the stock
                # preference: UserData stays at 003b000f for them while IQ
                # parameter 37 carries the real ceiling. Success requires
                # the effective code, the IQ readback and the stock
                # preference readback to agree.
                case $action in
                    fw-auto-iso-max-6400)  ceiling_value=6400;  ceiling_raw=003b000f; ceiling_stock_raw=003b000f; text='Auto ISO 上限已设为 6400' ;;
                    fw-auto-iso-max-12800) ceiling_value=12800; ceiling_raw=003b0010; ceiling_stock_raw=003b000f; text='Auto ISO 上限已设为 12800' ;;
                    fw-auto-iso-max-25600) ceiling_value=25600; ceiling_raw=003b0011; ceiling_stock_raw=003b000f; text='Auto ISO 上限已设为 25600' ;;
                    fw-auto-iso-max-3200)  ceiling_value=3200;  ceiling_raw=003b000e; ceiling_stock_raw=003b000e; text='Auto ISO 上限已恢复原厂 3200' ;;
                esac
                iso_control=${NX300M_MOD_ROOT:-$(dirname "$0")}/auto-iso-control.sh
                [ -f "$iso_control" ] && [ ! -L "$iso_control" ] || { printf 'Auto ISO 控制脚本不在安装目录\n' >&2; exit 69; }
                # Release the separate legacy lock before asking for a ceiling
                # other than 6400. The ceiling readback still decides success;
                # a failed preload can leave its ready marker behind, so only
                # a live stock camera process owning that marker still counts.
                legacy_preload_owner_alive() {
                    marker=/var/run/nx300m-firmware-mod-ready
                    [ -f "$marker" ] && [ ! -L "$marker" ] || return 1
                    legacy_pid=; legacy_rest=
                    IFS=' ' read -r legacy_pid legacy_rest < "$marker" || :
                    case $legacy_pid in ''|*[!0-9]*) return 1 ;; esac
                    [ "$legacy_pid" -gt 1 ] || return 1
                    kill -0 "$legacy_pid" 2>/dev/null || return 1
                    legacy_exe=$(readlink "/proc/$legacy_pid/exe" 2>/dev/null) || return 1
                    case $legacy_exe in
                        /usr/bin/di-camera-app|/usr/bin/di-camera-app-nx300) return 0 ;;
                    esac
                    return 1
                }
                if [ "$ceiling_value" != 6400 ] && legacy_preload_owner_alive; then
                    [ -f "$control" ] && [ ! -L "$control" ] || { printf 'camera_control.sh 不在安装目录\n' >&2; exit 69; }
                    /bin/sh "$control" iso-lock 0 >/dev/null || exit 1
                fi
                line=$(/bin/sh "$iso_control" "$ceiling_value") || exit 1
                set -- $line
                case $# in 6|12|14|15) ;; *) printf '曝光桥响应格式异常\n' >&2; exit 70 ;; esac
                [ "$4" = "$ceiling_raw" ] || { printf 'Auto ISO 读回不一致：%s\n' "$4" >&2; exit 70; }
                # 15-field responses also prove the IQ parameter 37 value and
                # that no extended code was written to the stock preference.
                # Shorter legacy responses already derive field 4 from the IQ
                # value inside the bridge, so field 4 remains their proof.
                if [ "$#" -eq 15 ]; then
                    [ "$9" = "$ceiling_value" ] || { printf 'Auto ISO IQ 读回不一致：%s\n' "$9" >&2; exit 70; }
                    [ "${13}" = "$ceiling_stock_raw" ] || { printf 'Auto ISO 原厂偏好读回不一致：%s\n' "${13}" >&2; exit 70; }
                fi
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
            # A manual choice wins over a pending cold-start restore.
            if [ -f "$STATE/dial-boot.pending" ]; then
                exec 8>"$STATE/dial-boot.lock"
                flock -x 8 || exit 69
                rm -f "$STATE/dial-boot.pending"
            fi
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
    preview-toggle|preview-s2-enable|preview-enable|preview-monochrome|preview-monochrome-timing|preview-sync|texture-sync)
        # Capability belongs to the installed backend, not a visible test button.
        script=$ROOT/smartfilter-preview.sh
        if [ -f "$script" ] && [ ! -L "$script" ] &&
            [ "$(/bin/sh "$script" capabilities 2>/dev/null)" = continuous-s2 ]; then
            continuous=1
        fi ;;
esac
case $action in
    preview-toggle|preview-enable|preview-monochrome|preview-monochrome-timing|preview-sync|texture-sync)
        if [ "$action" = preview-enable ] || [ "$continuous" != 1 ]; then
            printf '探针包拒绝 S1、持续和非零 LUT 入口；请使用独立连续 S2 候选。\n' >&2
            exit 1
        fi ;;
    preview-probe-once|preview-identity)
        script=$ROOT/smartfilter-preview.sh
        [ -r "$script" ] && [ ! -L "$script" ] || { printf 'RAM preview wrapper unavailable\n' >&2; exit 1; }
        exec /bin/sh "$script" probe-once ;;
esac
# Body status (H04): one explicit panel refresh runs the read-only helper
# once. --temperature is part of that same manual press, so the thermister
# device is touched only here, never by merely opening the page; the
# helper's prefman children stay inside the helper process while the panel
# itself keeps its event loop. Unknowns print as `unknown` (see
# body_status_probe.c --panel); nothing here writes camera or card state,
# so the action runs before the media-lease section below.
case $action in
    body-status)
        helper=$ROOT/bin/body_status_probe.arm
        [ -f "$helper" ] && [ ! -L "$helper" ] && [ -x "$helper" ] || { printf '机身状态读取程序不可用\n' >&2; exit 69; }
        exec "$helper" --panel --temperature ;;
esac
# View-assist overlay (V01-V05): sync the resident daemon with the saved
# .state/view-* switches. RAM state only, like body-status above; the
# sync script itself decides start/stop from the preferences.
case $action in
    view-assist-sync|view-assist-status)
        script=$ROOT/view-assist.sh
        [ -r "$script" ] && [ ! -L "$script" ] || { printf '取景辅助控制脚本不可用\n' >&2; exit 69; }
        case $action in
            view-assist-sync) exec /bin/sh "$script" sync ;;
            *) exec /bin/sh "$script" status ;;
        esac ;;
esac
# Interval shooting / temporary keep-awake (I01/I02) and high-ISO NR (N01).
# All three run before the media lease lock: the interval daemon detaches
# with its own log redirection and must never inherit the lock fd.
# Missing helpers fail closed (exit 69) so a partial install never shows a
# working switch. The interval config is the nxui-written .state file on
# the data root; daemon state lives under the runtime $STATE/interval.
case $action in
    interval-start|interval-stop|interval-status)
        script=$ROOT/mfw-interval.sh
        [ -r "$script" ] && [ ! -L "$script" ] || { printf '间隔拍摄控制脚本不可用\n' >&2; exit 69; }
        export NX_INTERVAL_STATE="$STATE/interval"
        export NX300M_MOD_ROOT="$ROOT"
        case $action in
            interval-start)
                data=${NX300M_MOD_SOURCE_ROOT:-$ROOT}
                config=$data/.state/interval.conf
                [ -f "$config" ] && [ ! -L "$config" ] || { printf '间隔拍摄配置不可用\n' >&2; exit 69; }
                exec /bin/sh "$script" start "$config" ;;
            interval-stop) exec /bin/sh "$script" stop ;;
            *) exec /bin/sh "$script" status ;;
        esac ;;
    keepawake-on|keepawake-off)
        script=$ROOT/mfw-interval-power.sh
        [ -r "$script" ] && [ ! -L "$script" ] || { printf '防休眠控制脚本不可用\n' >&2; exit 69; }
        export NX300M_MOD_ROOT="$ROOT"
        # pid=0 lease: trusted until its 1800 s expiry. The daemon and the
        # panel's own power guard renew their own holders separately;
        # this lease only survives while its expiry is in the future.
        case $action in
            keepawake-on)
                /bin/sh "$script" acquire panel-ui 1800 0 || exit 1
                printf '临时防休眠已开\n'
                exit 0 ;;
            *)
                /bin/sh "$script" release panel-ui || exit 1
                printf '临时防休眠已关\n'
                exit 0 ;;
        esac ;;
    highiso-nr-0|highiso-nr-1|highiso-nr-2)
        level=${action##*-}
        script=$ROOT/high-iso-nr-control.sh
        [ -r "$script" ] && [ ! -L "$script" ] || { printf '高感降噪控制脚本不可用\n' >&2; exit 69; }
        line=$(/bin/sh "$script" "$level") || exit 1
        set -- $line
        [ "$#" -eq 9 ] && [ "${3:-}" = "$level" ] || { printf '高感降噪读回不一致\n' >&2; exit 70; }
        case $level in
            0) text='高感降噪已关' ;;
            1) text='高感降噪已设为轻' ;;
            *) text='高感降噪已设为强' ;;
        esac
        data=${NX300M_MOD_SOURCE_ROOT:-$ROOT}
        case $data in
            /*) if mkdir -p "$data/.state" 2>/dev/null &&
                   [ -d "$data/.state" ] && [ ! -L "$data/.state" ]; then
                    target="$data/.state/fw-highiso-nr"
                    if [ ! -L "$target" ] && { [ ! -e "$target" ] || [ -f "$target" ]; }; then
                        tmp="$data/.state/fw-highiso-nr.tmp.$$"
                        if printf '%s\n' "$level" > "$tmp" 2>/dev/null &&
                           rm -f "$target" 2>/dev/null &&
                           mv "$tmp" "$target" 2>/dev/null &&
                           [ -f "$target" ] && [ ! -L "$target" ]; then
                            printf 'FW_MOD %s\n' "$text"
                            exit 0
                        fi
                        rm -f "$tmp" 2>/dev/null || :
                    fi
                fi ;;
        esac
        printf 'FW_MOD PERSIST-WARNING: %s（已应用、未保存）\n' "$text"
        exit 75 ;;
esac
# REC back-focus (K02): a RAM-only switch for the current boot, never a
# persisted preference. Enabling runs the verified blob control first and
# publishes /var/run/nx300m-back-focus-enabled (the REC helper's contract:
# "<stock pid> <start ticks>\n") only after a status read-back proves the
# blob enabled; a failed publish disables the blob again so the switch and
# the hardware cannot disagree. Disabling removes the marker first, so the
# saved REC gestures resume even when the blob cleanup then fails.
bf_enabled_file=/var/run/nx300m-back-focus-enabled
bf_parse_status() {
    [ "$#" -eq 18 ] && [ "${2:-}" = 0 ] || return 1
    case "${3:-}" in 0|1) ;; *) return 1 ;; esac
    case "${4:-}" in 0|1|2|3|5|6|7) ;; *) return 1 ;; esac
    case "${15:-}" in 0|1) ;; *) return 1 ;; esac
    case "${16:-}" in 0|1) ;; *) return 1 ;; esac
    case "${17:-}" in 0|1) ;; *) return 1 ;; esac
    case "${18:-}" in ''|*[!0-9]*) return 1 ;; esac
    [ "${18:-0}" -gt 1 ] || return 1
    bf_enabled=$3; bf_phase=$4; bf_release_intent=${15}; bf_start_unresolved=${16}
    bf_installed=${17}; bf_pid=${18}
}
# Publishable right after enable: installed, enabled, a stable phase
# (ON, or an already-held press), and no release/cleanup outstanding.
# FAILED, STUCK and RELEASING are never published as on.
bf_usable_on() {
    [ "$bf_installed" = 1 ] && [ "$bf_enabled" = 1 ] || return 1
    case "$bf_phase" in 1|2|3) ;; *) return 1 ;; esac
    [ "$bf_release_intent" = 0 ] && [ "$bf_start_unresolved" = 0 ]
}
# A clean off: disabled, phase OFF, and no release or unresolved start
# still outstanding. The never-installed loader line (all zero) passes too.
bf_clean_off() {
    [ "$bf_enabled" = 0 ] && [ "$bf_phase" = 0 ] &&
        [ "$bf_release_intent" = 0 ] && [ "$bf_start_unresolved" = 0 ]
}
# Exceptional for the status action: FAILED/STUCK at any enabled value,
# an enabled claim without an installed stable phase, or a disabled
# claim whose cleanup has not finished. A normal press hold (2/3) and
# the transient release (6 while still enabled) are not exceptional.
bf_exceptional() {
    case "$bf_phase" in 5|7) return 0 ;; esac
    if [ "$bf_enabled" = 1 ]; then
        [ "$bf_installed" = 1 ] && [ "$bf_phase" != 0 ] || return 0
        return 1
    fi
    bf_clean_off || return 0
    return 1
}
# Undo a just-succeeded enable: drop this boot's marker, disable the
# blob, and prove the clean-off read-back. Any step short of that proof
# fails, so a caller must never claim the rollback recovered.
# Bounded status re-read for recovery paths: a transient unreadable
# first read gets up to 20 tries (about 2 s); persistent failure is
# returned as-is, never upgraded to a proven state.
bf_read_status() {
    bf_status_rc=1; bf_try=0
    while [ "$bf_try" -lt 20 ]; do
        bf_try=$((bf_try + 1)); bf_status_rc=0
        line=$(/bin/sh "$script" status 2>/dev/null) || bf_status_rc=$?
        if [ "$bf_status_rc" = 0 ]; then
            set -- $line
            if bf_parse_status "$@"; then return 0; fi
            bf_status_rc=70
        fi
        [ "$bf_try" -lt 20 ] && sleep 0.1
    done
    return 1
}
bf_rollback() {
    rm -f "$bf_enabled_file" 2>/dev/null || :
    /bin/sh "$script" disable >/dev/null 2>&1 || return 1
    bf_read_status || return 1
    bf_clean_off
}
# Pre-enable snapshot: whether the blob was already enabled (and for
# which stock pid) before this invocation sent anything. A rollback
# must never clear a switch that predates this click, and a repeat
# click on an already-on switch must stay on.
bf_capture_pre() {
    bf_pre_known=0; bf_pre_enabled=0; bf_pre_published=0; bf_pre_pid=0; bf_pre_rc=0
    line=$(/bin/sh "$script" status 2>/dev/null) || bf_pre_rc=$?
    if [ "$bf_pre_rc" != 0 ]; then return 0; fi
    set -- $line
    if ! bf_parse_status "$@"; then bf_pre_rc=70; return 0; fi
    bf_pre_known=1; bf_pre_enabled=$bf_enabled; bf_pre_pid=$bf_pid
    if bf_published; then bf_pre_published=1; fi
    return 0
}
# End state after a failed enable, by fresh read-back:
#   0 = verified clean off (nothing live to undo)
#   3 = a pre-existing on-switch was restored and re-published
#   1 = rollback was attempted but the clean off is unproven
#   2 = unreadable, a different stock pid, or a pre-existing
#       on-switch left untouched
# Identity first: the pid must still be the pre-capture process.
# A different pid is a different process — its state was not started
# by this invocation, so it is never rolled back or published over;
# a verified clean off there still needs no undo. A disable is
# issued only against the captured pid this invocation may have
# freshly enabled — never against a switch already on before.
bf_restore_after_fail() {
    bf_read_status || return 2
    if [ "$bf_pid" != "$bf_pre_pid" ]; then
        if [ "$bf_enabled" = 0 ] && bf_clean_off; then return 0; fi
        return 2
    fi
    if [ "$bf_enabled" = 0 ]; then
        if bf_clean_off; then return 0; fi
        if [ "$bf_pre_enabled" = 1 ]; then return 2; fi
        bf_rollback || return 1
        return 0
    fi
    if [ "$bf_pre_enabled" = 1 ]; then
        if bf_usable_on && bf_publish; then return 3; fi
        return 2
    fi
    bf_rollback || return 1
    return 0
}
bf_published() {
    ticks=$(process_start "$bf_pid") || return 1
    [ -f "$bf_enabled_file" ] && [ ! -L "$bf_enabled_file" ] || return 1
    [ "$(awk 'END { print NR }' "$bf_enabled_file" 2>/dev/null)" = 1 ] || return 1
    [ "$(cat "$bf_enabled_file" 2>/dev/null)" = "$bf_pid $ticks" ]
}
bf_publish() {
    ticks=$(process_start "$bf_pid") || return 1
    [ ! -d "$bf_enabled_file" ] || return 1
    tmp="$bf_enabled_file.tmp.$$"
    if ! printf '%s %s\n' "$bf_pid" "$ticks" > "$tmp" 2>/dev/null ||
       ! mv "$tmp" "$bf_enabled_file" 2>/dev/null; then
        rm -f "$tmp" 2>/dev/null || :
        return 1
    fi
    bf_published
}
case $action in
    back-focus-on|back-focus-off|back-focus-status)
        script=$ROOT/mfw-back-focus-control.sh
        if [ ! -r "$script" ] || [ -L "$script" ]; then
            if [ "$action" = back-focus-off ]; then
                rm -f "$bf_enabled_file" 2>/dev/null || :
            fi
            printf '后键对焦控制脚本不可用\n' >&2
            exit 69
        fi
        case $action in
            back-focus-on)
                bf_capture_pre
                if [ "$bf_pre_known" != 1 ]; then
                    # No valid prior evidence: fail this click without
                    # touching the marker or sending enable. A clean
                    # off (including never-installed) is valid evidence
                    # and reaches the enable below.
                    printf 'REC 后键对焦状态未读回\n' >&2
                    exit "${bf_pre_rc:-1}"
                fi
                rm -f "$bf_enabled_file" 2>/dev/null || :
                bf_ok=1; bf_rc=1; bf_msg='REC 后键对焦开启失败'
                bf_enable_rc=0
                /bin/sh "$script" enable >/dev/null || bf_enable_rc=$?
                if [ "$bf_enable_rc" != 0 ]; then
                    # Unknown outcome, not a clean failure: the enable
                    # may have been queued (send timeout, or the settle
                    # wait timed out while a late LockOn was in flight
                    # and lands afterwards). The restore path below
                    # rolls back only what this invocation may have
                    # started and proves the end state by read-back;
                    # the nonzero result is preserved either way.
                    bf_ok=0; bf_rc=$bf_enable_rc
                else
                    # Enable succeeded: every read-back or publish
                    # failure below takes the same restore path
                    # (marker off, disable when ours, clean-off proof)
                    # and keeps its nonzero code.
                    bf_status_rc=0
                    line=$(/bin/sh "$script" status) || bf_status_rc=$?
                    if [ "$bf_status_rc" != 0 ]; then
                        bf_ok=0; bf_rc=$bf_status_rc; bf_msg='REC 后键对焦状态未读回'
                    else
                        set -- $line
                        if ! bf_parse_status "$@"; then
                            bf_ok=0; bf_rc=70; bf_msg='REC 后键对焦状态未读回'
                        elif ! bf_usable_on; then
                            bf_ok=0
                        elif ! bf_publish; then
                            bf_ok=0
                        fi
                    fi
                fi
                if [ "$bf_ok" != 1 ]; then
                    bf_restore_rc=0
                    bf_restore_after_fail || bf_restore_rc=$?
                    case $bf_restore_rc in
                        3) printf 'REC 后键对焦已开\n' ;;
                        1) printf '%s，撤回失败\n' "$bf_msg" >&2; exit "$bf_rc" ;;
                        *) printf '%s\n' "$bf_msg" >&2; exit "$bf_rc" ;;
                    esac
                else
                    printf 'REC 后键对焦已开\n'
                fi ;;
            back-focus-off)
                rm -f "$bf_enabled_file" 2>/dev/null || :
                /bin/sh "$script" disable >/dev/null || { printf 'REC 后键对焦关闭失败\n' >&2; exit 1; }
                line=$(/bin/sh "$script" status) || { printf 'REC 后键对焦状态未读回\n' >&2; exit 1; }
                set -- $line
                bf_parse_status "$@" || { printf 'REC 后键对焦状态未读回\n' >&2; exit 70; }
                # enabled=0 alone is not off: a release or start the
                # blob has not finished cleaning up must stay a failure
                # the user can retry, never a reported 已关.
                bf_clean_off || { printf 'REC 后键对焦关闭失败\n' >&2; exit 1; }
                printf 'REC 后键对焦已关\n' ;;
            *)
                line=$(/bin/sh "$script" status) || { printf 'REC 后键对焦状态未读回\n' >&2; exit 1; }
                set -- $line
                bf_parse_status "$@" || { printf 'REC 后键对焦状态未读回\n' >&2; exit 70; }
                if bf_published; then published=1; else published=0; fi
                printf 'enabled=%s phase=%s installed=%s published=%s pid=%s\n' \
                    "$bf_enabled" "$bf_phase" "$bf_installed" "$published" "$bf_pid"
                # Exceptional reads stay nonzero so callers (the panel
                # probe) keep the switch at 未确认 instead of 开/关.
                if bf_exceptional; then
                    printf 'REC 后键对焦状态异常\n' >&2
                    exit 1
                fi ;;
        esac
        exit 0 ;;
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
    preview-toggle|preview-s2-enable|preview-stop|preview-restore|preview-sync|texture-sync|preview-panel-configure)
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
    lens-cs-on|lens-cs-off|lens-cs-status)
        cs_reply() { printf '%s\nCS_STATE=%s\n' "$2" "$1"; exit 0; }
        loader=$ROOT/bin/cs_live_loader.arm
        blob=$ROOT/lib/manual_lens_cs_ram.bin
        [ -x "$loader" ] && [ ! -L "$loader" ] && [ -f "$blob" ] && [ ! -L "$blob" ] ||
            cs_reply unknown '偏绿修复组件缺失'
        exec 7>"$STATE/lens-cs.lock"
        flock -n 7 || cs_reply unknown '镜头设置正在更新'
        pid=
        set +f
        for proc in /proc/[0-9]*; do
            [ "$(readlink "$proc/exe" 2>/dev/null)" = /usr/bin/di-camera-app-nx300 ] || continue
            [ -z "$pid" ] || cs_reply unknown '相机进程不唯一'
            pid=${proc##*/}
        done
        set -f
        [ -n "$pid" ] || cs_reply unknown '未找到相机进程'
        cs_run() { "$loader" "$1" --pid "$pid" --blob "$blob" 2>>"$STATE/lens-cs.log"; }
        if [ "$action" = lens-cs-status ] && [ ! -e "/var/run/nx300m-cs-live-$pid.state" ]; then
            cs_reply off '偏绿修复已关闭'
        fi
        if [ "$action" = lens-cs-on ]; then
            if detail=$(cs_run session-on); then :; else
                rc=$?
                printf 'CS session-on rc=%s %s\n' "$rc" "$detail" >>"$STATE/lens-cs.log"
                case "$detail" in
                    *manual-lens-admission*) cs_reply unknown '启用失败，请确认已换手动镜头' ;;
                    *stock-admission*) cs_reply unknown '相机运行环境校验失败' ;;
                    *) cs_reply unknown "偏绿修复启用失败 ($rc)" ;;
                esac
            fi
        elif [ "$action" = lens-cs-off ] && [ -e "/var/run/nx300m-cs-live-$pid.state" ]; then
            tries=0
            while :; do
                cs_run session-off >/dev/null && break
                rc=$?
                tries=$((tries+1))
                [ "$rc" = 4 ] && [ "$tries" -lt 4 ] || cs_reply unknown '关闭未确认，请重试'
                sleep 0.1
            done
        fi
        report=$(cs_run status) || cs_reply unknown '无法核实校正状态'
        case "$report" in
            *'"rw_slots_original":true'*) cs_reply off '已关闭，下次初始化沿用原厂校正' ;;
            *'"ram_hooks_installed":true,"enabled":1'*'"session_switch":1'*) ;;
            *) cs_reply unknown '校正状态未确认' ;;
        esac
        case "$report" in
            *'"live_raw_lens_state":-1,'*|*'"live_raw_lens_state":-2,'*) ;;
            *) cs_reply failed '镜头状态已变，请关闭修复' ;;
        esac
        case "$report" in
            *'"phase":3,"reason":0,'*) cs_reply on '校正表已提交' ;;
            *'"phase":1,'*|*'"phase":2,'*) cs_reply pending '等待原厂初始化，请拍一张再查看' ;;
            *) cs_reply failed '校正未生效，请关闭后重试' ;;
        esac ;;
    lens-cs-probe)
        probe=$ROOT/bin/manual-lens-probe.arm
        [ -f "$probe" ] && [ -x "$probe" ] && [ ! -L "$probe" ] || fail '镜头采集工具不可用'
        logs=$SOURCE_ROOT/logs
        log=$logs/lens-cs-probe.log
        [ ! -L "$logs" ] && mkdir -p "$logs" || fail '日志目录不可用'
        [ ! -L "$log" ] && { [ ! -e "$log" ] || [ -f "$log" ]; } || fail '日志文件不可用'
        rc=0
        sample=$("$probe") || rc=$?
        case "$sample" in
            '{"schema":1,'*'}') printf 'TS=%s RC=%s\n%s\n' "$(date -u '+%Y-%m-%dT%H:%M:%SZ')" "$rc" "$sample" >> "$log" || fail '镜头日志保存失败' ;;
            *) fail '未取得镜头状态' ;;
        esac
        case "$rc:$sample" in
            0:*'"ok":true,'*) result='已采集' ;;
            4:*'"stage":"cs"'*'"identity_rechecked":true,"singleton_pointers_rechecked":true'*)
                result='已采集，校正表未读出' ;;
            *) fail '采集失败，详情已记录' ;;
        esac
        case "$sample" in
            *'"electronic_ready":true'*) lens='就绪' ;;
            *'"electronic_ready":false'*) lens='未就绪' ;;
            *) lens='未知' ;;
        esac
        printf '电子镜头：%s，%s\n已追加保存到 logs/lens-cs-probe.log\n' "$lens" "$result"
        exit 0 ;;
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
    preview-*|texture-sync)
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
            texture-sync) operation=texture-sync ;;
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
        BEGIN { n=split("lut_port.so ui_mod.so exposure_controls.so shutter_limit.so shutter_safe.so color-style.so lcd-capture.so service-loader.so gallery-share.so camera_firmware_mod.so", names, " ") }
        { path=$6; for (i=1;i<=n;i++) if (path == names[i] || (length(path)>length(names[i]) && substr(path,length(path)-length(names[i])) == "/" names[i])) found[i]=1 }
        END { count=0; for (i=1;i<=n;i++) count+=found[i]; print count, n }
    ' "/proc/$camera_pid/maps") || exit 1
    set -- $modules
    printf '相机扩展模块：%s/%s 已加载\n' "${1:-0}" "${2:-9}"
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
