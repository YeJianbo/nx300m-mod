# I01–I03 集成手册（间隔拍摄 / 防休眠租约 / B 门）

本文件是给面板与打包集成方的交接协议。本子任务未改 nxui、remote、
panel-actions.sh 与共享构建；下列接线由集成方按协议补齐，缺任一项时
对应入口必须保持隐藏或禁用，不得显示假开关。

## 交付文件

| 文件 | 作用 |
|---|---|
| `mod/deployment/mfw/interval_power.sh` | I01 防休眠租约管理器（pt 通道） |
| `mod/deployment/mfw/interval.sh` | I02 间隔守护进程 + I03 B 门计时前端 |
| `mod/metol/interval_shutter.c` | 快门边沿 + 只读忙态助手源码 |
| `tools/build_interval.py` | 专属构建（ARM；`--mock` 附主机模拟二进制） |
| `outputs/metol/interval_shutter.arm` | 构建产物（69,660 B） |

构建命令：

```
D:\conda\envs\nx300m-mod\python.exe tools\build_interval.py --mock
```

打包清单需在 `tools/build_mfw_services.py` 文件映射中补三项（集成方）：

```
"nx300m-mod/mfw-interval.sh": ROOT / "mod/deployment/mfw/interval.sh",
"nx300m-mod/mfw-interval-power.sh": ROOT / "mod/deployment/mfw/interval_power.sh",
"nx300m-mod/bin/interval_shutter.arm": ROOT / "outputs/metol/interval_shutter.arm",
```

`interval.sh` 找 `interval_power.sh` 的顺序：`$NX300M_MOD_ROOT/mfw-interval-power.sh`，
其次脚本同目录。状态默认在卡上 `$ROOT/.state/interval/`（RAM 暂存运行时
文件在 `/var/run/nx300m-interval/`，重启自动清空即恢复原厂）。

## I01 租约协议（所有持有者共用）

真实通道只有一条：settings_runtime `--power-only` 轮询的
`/var/run/nx300m-settings-request`，内容 `pt 1 <tick>\n` /
`pt 0 <tick>\n`；blob 自带 45 秒看门狗，续期停止即自动恢复原厂计时。
禁止直接写 vconf `memory/pwrmgr/trigger`（曾致开关机卡死）。

文件协议：每持有者一个 `$RT/power-<holder>.lease`，行格式
`holder= / pid= / boot_id= / expires=<epoch> / start=<proc启动序号|->`。
`reconcile` 校验 boot_id、属主存活（pid>0 时核对 /proc 启动序号防复用）、
到期时间，无效即回收；有任一有效租约写 `pt 1`，全部结束且曾由本管理器
开启时才写 `pt 0`。命令：

```
mfw-interval-power.sh acquire <holder> <ttl> [pid]
mfw-interval-power.sh renew   <holder> <ttl> [pid]
mfw-interval-power.sh release <holder>
mfw-interval-power.sh hold    <holder> <seconds>   # 前台持有，trap 保证释放
mfw-interval-power.sh status / reconcile
```

集成要求（nxui）：panel 现有 `service_power_release` 直接写 `pt 0` 会打断
其他持有者（守护进程 15 秒续期可自愈，但有 ≤15 秒空窗）。集成时把面板
释放改为先 `acquire panel-<pid>`、退出只删自身租约并调用 `reconcile`；
Wi-Fi 传图（remote）同理以文件租约或调用本脚本持有，禁止各自直写 pt。

LCD 关闭（I01 增量）：走原厂设备节点 `/dev/d4_lcd_panel_manager`
背光 ioctl（on=0x6c05 / off=0x6c06，`UI_Operate_Lcd_Panel`→
`device_set_lcd_panel`→`OEM_sys_set_lcd_panel_light` 链，1.15
反汇编证实；与关 DP 的 `UI_Operate_Lcd_DP_OnOff` 不同，不动 DP
与电源计时）。`interval_shutter lcd on|off|recover|probe` 实现，
账本 `lcd.ledger` 记属主（守护 pid）：off 在他人活属主持有时拒绝，
on 只点亮自家关闭的，recover 只在属主 pid 已死时点亮；守护启
dark 时拉起独立有界看守（5 秒轮询、上限 12 小时），守护进程
崩溃（含 SIGKILL）后自动亮屏，`stop`/`status` 亦机会调用 recover。
仅在配置显式 `lcd=off` 时生效，默认 keep；设备不可用时降级 keep
并记 `lcd_off_available=0`。注意背光状态不可读：账本只仲裁模块
间归属，无法感知用户以其他方式预先熄屏（守护结束会亮屏）。
硬件行为尚未在真机验证，菜单文案只能写“息屏拍摄”，不得称已证实。

## I02 菜单调用协议（panel-actions 集成方补）

建议动作名（面板按钮只写动词）：

```
interval-start   # nxui 写好配置后调用，参数为配置文件路径
interval-stop
interval-status
bulb-cancel
```

底层命令（`mfw-interval.sh`，与 panel 同目录安装）：

```
mfw-interval.sh start <config>   # setsid 守护；重复 start 拒绝
mfw-interval.sh stop             # 先写 stop-request 再 TERM，等待退出
mfw-interval.sh status           # daemon_alive / phase / ok / skipped /
                                 # unconfirmed / next_due / 电源租约 /
                                 # lcd_off_available / bulb_available
mfw-interval.sh run <config>     # 内部前台入口，菜单不要直接调
mfw-interval.sh bulb <sec>       # 见 I03，未验证时 exit 77 且不按快门
mfw-interval.sh bulb-cancel
```

配置格式（key=value 一行一条，守护进程校验，非法直接拒绝不猜测）：

```
interval=10        # 槽间隔秒，整数 1..86400（必填）
count=30           # 槽总数，0=直到停止/卡满/低电
delay=0            # 首槽延迟秒
lcd=keep           # keep|off（off=仅背光，见上；不可用时降级 keep）
af_wait_ms=350     # S1 保持（对焦等待）
settle_timeout=30  # 单张确认超时秒
min_battery=1      # Capacity 数字档位下限（未知不拦，永不换算百分比）
media_root=/mnt/mmc/DCIM
helper=<可选，默认 $ROOT/bin/interval_shutter.arm>
```

语义：槽位跑在以首槽为锚的固定格点上；写卡忙（助手 `status` 的
`busy_bit=1`，即 stock `Ui_Get_Cap_Run_State` 的 0x200 位）或上一张确认
跨过槽点时跳过该槽并计数，不补拍、不叠拍。张数只在“新文件出现 + 大小
跨两次 1 秒轮询稳定 + 忙位清除”三者齐备时计入 `ok`，超时记
`unconfirmed`，XTest 送达本身永不计为保存。卡可用空间低于 16 MiB
（`df`）或电量数字低于下限时在下一槽前结束并写原因。默认关闭：
无配置、无租约、不自动启动，菜单未接线前相机行为与原厂一致。

短文案建议（stop-describing-ui）：按钮 `间隔拍摄`、`停止`；状态行只报
`已拍 <ok>/<count> · 跳过 <n>`，不写功能说明句。

## I03 B 门门控

`bulb <sec>`（1..1800）在相机端按 S1→S2 按下、计时、S2→S1 释放，
取消文件 / TERM / 超时 / 异常均走同一释放路径并记录实际保持时长。
但 stock 在 B 门下保持/释放的曝光语义未证实（`StopCapture` 在 Bulb
的取消语义未核对），故真实门仍关闭：未验证时命令直接 exit 77、
不发任何边沿，`status` 报 `bulb_available=0`，菜单必须隐藏该入口。
双门控缺一不可：(1) shell 仅允许 mock 助手+`NX_INTERVAL_MOCK=1`
的模拟路径，或非 mock 助手配结构化证据文件 `$STATE/interval/bulb.verified`
（含 `check_exposure=pass`、`check_cancel=pass`、`check_repeat=pass`
三行，须为普通文件）；单独的标记名或单独的 mock 环境变量都不能绕过。(2) 真实助手二进制未定义 `NX_INTERVAL_BULB_VERIFIED` 时
`down1/down2` 一律拒绝（exit 77，释放命令不受限以保证配对）。
实机核对清单（通过后落结构化证据并在专属构建中定义上述宏）：

1. 镜头盖下在 BULB 挡执行 `bulb 3`，实测曝光时长与保持时长一致
   （误差 ≤0.5 s），且释放后正常写卡；
2. 计时中 `bulb-cancel` 能释放并写卡，TERM 守护端同样释放；
3. 连测两次（3 s、10 s）均可重复，期间半按/菜单干扰不改变结果。

仅模拟验证（`NX_INTERVAL_MOCK=1` + 主机 mock 助手）已覆盖按下/保持/
到期/取消/信号释放顺序与租约联动，不代表硬件曝光已证实。

## 助手二进制接口

`interval_shutter.arm tap [af_ms] | down1|down2|up1|up2|release-all | status`
边沿走既有 XTest 路径（Super_L=S1、Super_R=S2，与 remote/input_stock
一致）；焦点只验不抢：唯一 `di-camera-app` 窗口的 `_NET_WM_PID`
须等于 stock pid 且处于焦点链上，否则拒绝。每次按下前复核同一
pid/start、窗口、取景空闲态（ui=1、忙位清、未录制、预览成立）与
物理键占用，S1→S2 等待期间每 50 ms 复查，切回放/失焦/取消/TERM
即放弃后续按下并只释放本助手已按的键（跨进程持有另有账本
`keys.ledger`，属主为守护进程 pid，只释放属主自己的键）；半按
曝光锁位不拦截 S2。任一步失败即按 S2、S1 顺序释放并以非零退出。
`status` 输出 `status ok=1 pid= ui_state= cap_run= busy_bit=
recording= preview_ok= window_ok= s1_held= s2_held=`，不可读时
`ok=0` 退出 2；守护进程对不可读按跳过处理，永不按未知态放行。
主机 mock 版（`-DNX_INTERVAL_MOCK`）在
`scratch/opt/interval-i01-i03/run_mock_tests.sh` 中被全程驱动。

## 验证证据（本机模拟，非真机）

`scratch/opt/interval-i01-i03/run_mock_tests.sh` 输出存于同目录
`mock-test-output.txt`：77 项检查全过，覆盖租约引用计数/到期/属主死亡
回收、3 张正常间隔落盘计数、忙态整轮跳过、慢写跨槽跳过不补拍、
中途 stop 释放边沿与租约、低电首槽前结束、B 门到期与取消释放顺序、
未验证时拒绝且零边沿、status 不可读整轮跳过、AF 等待中切回放放弃
S2 并配对释放、TERM 中断 tap 配对释放、物理键占用拒绝、标记/mock
环境单独不能绕过 B 门；息屏生命周期、设备失败降级 keep、守护
SIGKILL 后看守自动亮屏、他属时拒绝点亮/恢复。ARM 二进制经
qemu-arm-static 在无原厂进程环境运行：`status`/`tap` 均以“stock
context unavailable”退出 2/1 不崩溃，`lcd probe/off` 在设备节点
缺失时以 errno=2 退出 2 不崩溃。
仍需原厂 VM 验证：VM 中唯一窗口的 WM_CLASS/_NET_WM_PID 与焦点链
是否成立、合成 S1 后 `cap_run` 忙位与曝光锁位变化（确认不误拦 S2）、
XQueryKeymap 对 XTest 按键的可见性、回放切换时序、休眠唤醒后焦点恢复。
未验证项另含：真机 XTest 边沿被原厂接受程度、B 门曝光语义、背光
ioctl 在真机上的实际息屏/亮屏、实卡 `df`/写盘时延、休眠唤醒后
`/var/run` 租约目录重建。
