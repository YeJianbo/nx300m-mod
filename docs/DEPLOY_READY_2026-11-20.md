# 可上机状态清单（2026-11-20）

**2026-11-20 16:12：已实际写入 H: 卡，260/260 文件逐字节核对一致。**

今晚先做到可上机、其余晚上做。本文件说明**现在能上什么、不能上什么、为什么**。

## 1. 可以上机（已验证）

### 1.1 LUT mod 增量包

`outputs/deployment/lut-mod/nx300m-lut-mod.zip` — 260 文件 / 68 looks。

| 内容 | 验证 |
| --- | --- |
| `bin/lut_engine.arm`（blend 命令、factory 表内嵌、catalog 校验记忆化） | ARM -Werror 编译；host probe 25/25 |
| `bin/nx-remote-controller.arm`（已与当前共享头同代） | qemu 启动冒烟一致 |
| `bin/nxui.arm` | ARM 编译 |
| `lut-panel.sh`（sweep 守卫、tag 白名单） | 夹具 13/13 |
| `lut_ram_blob.bin` | 未改动，ABI 不变 |
| 其余脚本与 looks | 打包门禁全过 |

未包含 `smartfilter_ram.bin`（见 §2）。

### 1.2 卡上逐文件替换的 P0 脚本

不在 lut-mod 包内，需单独放：

- `service.sh`（自动重启：5 次上限/5 分钟清零）
- `autoexec.sh` ← 源 `mod/deployment/mfw/autoexec-connected.sh`（DISABLED 留痕、开机日志轮转、**退出码如实传播**）
- `panel-actions.sh`（审计留痕、source identity 补齐、`6>&-` 释放介质租约）
- `smartfilter-preview.sh`（成功路径回收 job）
- `lut-cycle.sh`（blend 识别、rc=6 成功语义、trap 补全）

每文件先备份到卡上 `.state/bak-20261120/` 再覆盖。

## 2. 暂不能上机（阻塞，非本次改动引入）

**`smartfilter_ram.bin`（含新的 Mailbox seqlock）**

- 代码本身已通过热切换 VM 夹具：**26/26 checks，passed=true**，H1–H7 与 B1–B5 全绿，`h2_hot_ms=250`（证据：`outputs/performance/hot-swap-seqlock-20261120-verify/report.json`）。
- 发布路径 `package_smartfilter_live.py`（卡上部署的 S2 连续包）需要 controls-vm → live-vm 链。状态（2026-11-20 11:00）：
  - **ram-vm：已修复并通过**（两个既存探针 bug：`call()` 拒收 `vm_timeout` 关键字，`TypeError`；wrong-target 断言未跟上 Preview.12 把 stock 移入 admission 等待列表的语义变更，rc 3→75）。报告 build 与当前产物匹配（2886130444，5 hooks）。
  - **controls-vm：已修绿（16/16，2026-11-21 深夜）**——四层修复：call() 参数 bug、fn-gui_mfw 加 `连续预览` 首位（方案 A）、open_preview 改单 Down、BOUNDARY 替身补 capabilities 分支、items=8→6 三处、rejected/status 收尾重写（failure_stays_operable 断言存活 + 双 Menu 关闭）。
  - **live-vm：受阻于既存问题**（11-19 02:19 的历史报告就是 passed=False——这条链从未跑绿过）。新诊断：fixture 主循环在 seq=4（still-mode 查询）response 写完后心跳完全停止、进程存活至被杀；VM 已是 -smp 2，排除单核饿死；疑似驻留 blob 帧线程与 fixture 主线程交互挂起，需 guest 内栈转储。不是 X 注入问题：`open_preview` 的交互序列是 Down+Return 激活 gui_mfw 第一项，而 Samsung 拨盘语义下 Down 直接 `activate_mfw_item(0)`——当前 `fn-gui_mfw.NX300M`（与 Preview.12 发布版逐字节一致）第一项是 "LUT 滤镜|lut"，激活后进入 LUT 面板而非探针等待的 `gui_preview items=8` 子菜单。`nx_load_menu`/焦点/注入层均正常。这是**探针交互序列与 Preview.12 菜单结构的漂移**：`activate_mfw_item` 需要 command 为 `preview` 的菜单项才会切到 gui_preview 子菜单，而当前 fn 主菜单没有该项。修复需要产品决策：菜单加回 `preview` 入口项，或探针改走 `PREVIEW_QUICK_PANEL`/quick 菜单路径（quick 4 项不含全部被测动作）。
  - **深夜推进**：修完三层后 controls-vm 的 monochrome/monochrome-timing/current-lut/sync 四个场景**全部通过**（fn-gui_mfw 加 `button|连续预览|preview` 首位 + open_preview 改单 Down + BOUNDARY 替身补 capabilities 分支）。现卡在 rejected 场景收尾：动作失败后面板按 `failure_stays_operable` 语义保持可用，探针 `finished` 死等退出 → 110 秒超时。剩这一个场景收尾设计 + live-vm。
  - 因此 seqlock 今晚不上卡，卡上 `lib/smartfilter_ram.bin` 保持 Preview.12 原样（撕读窗口仍在）。

## 3. 晚上要做的

1. **controls-vm 探针与菜单漂移**：需产品决策（fn-gui_mfw 加回 `preview` 入口项 vs 探针改 quick 路径）→ live-vm → `package_smartfilter_live.py` → seqlock 上卡。ram-vm 已修完。
2. 实机验收（卡插上后）：blend 0/50/100、重启恢复 A、service.sh 重启注入、P0 留痕、看门狗原型。
3. P2-2 admission 缓存键诊断（实机一分钟 `ls /var/run/nx300m-sf-files-*.cache`）。
4. 若实机时间允许：Mailbox 压力场景（armed 期间反复覆写）在真机上观察 `mail_rejected`/`mail_consumed`。

## 4. 本轮顺带修复的既存问题

`tools/probe_smartfilter_vm.py` 与 `tools/probe_smartfilter_ram_vm.py` 的 `call()` 都不接受 `boundary.main()` 传的 `vm_timeout=` 关键字（`TypeError`），已补参数并让 `timeout` 取 `max(默认, vm_timeout+60)`。修完后 `arm-vm` 能正常出报告（passed=true）；`ram-vm` 才暴露出上述既存断言失败。

## 5. 实际写卡记录（2026-11-20 16:11–16:13）

卡：`H:` exFAT 64 GB，`nx300m-mod` 目录存在。

### 5.1 备份

全部待替换文件先复制到 `H:\nx300m-mod\.state\bak-20261120\`：

- `service.sh`、`mfw-panel-actions.sh`、`smartfilter-preview.sh`、`lut-cycle.sh`、`lut-panel.sh`
- `autoexec.sh`（卡根）
- `bin/lut_engine.arm`、`bin/nx-remote-controller.arm`、`bin/nxui.arm`、`lib/lut_ram_blob.bin`

### 5.2 写入并核对（逐字节一致）

| 卡上路径 | SHA-256（前 16） | 来源 |
| --- | --- | --- |
| `service.sh` | `f964407bb96ff0fc` | `mod/deployment/service.sh` |
| `mfw-panel-actions.sh` | `bdcbd531f29952fa` | `mod/deployment/mfw/panel-actions.sh` |
| `smartfilter-preview.sh` | `15b15a58eac9f327` | 同源目录 |
| `lut-cycle.sh` | `e1b18a6687e79bbe` | 同源目录 |
| `lut-panel.sh` | `f85d5fb8703edf24` | 同源目录 |
| `autoexec.sh`（卡根） | `1eb50e5074b69d28` | `autoexec-connected.sh` |
| `bin/lut_engine.arm` | `cd24372b9e5908b8` | `outputs/metol/` |
| `bin/nx-remote-controller.arm` | `3fd0e15e6426ca65` | `outputs/metol/remote/` |
| `bin/nxui.arm` | `cb85352ede8ee2d1` | `outputs/metol/` |
| `lib/lut_ram_blob.bin` | `8d31572b99c5311d` | 未改动，ABI 不变 |

补充写入 7 个包内差异/缺失文件：`gui_looks.NX300M`、`lib/lut_port.so`、`LUT_CALIBRATION.md`、`LUT_MOD.md`、`mfw-panel.sh`、`runtime-files.list`、`web_root/index.html`。

### 5.3 完整性

增量包 260 个文件全部在卡上 **逐字节一致，missing=0 / diff=0**。卡上无 `DISABLED`、无 `NO_PANEL_SHORTCUT`（自动启动已启用）。

### 5.4 未写入

`lib/smartfilter_ram.bin` 保持卡上原样（含 seqlock 的版本因 ram-vm 夹具既存问题未能出包，见 §2）。

### 5.5 上卡后要观察的

1. 开机后 `logs/fn-key.log` 应出现 `autoexec start`；若被停用会出现 `autoexec skip: DISABLED marker`（本次已确认无该标记）。
2. `supervisor begin root=... restarts=0`；daemon 意外退出时 `supervisor: daemon exited unexpectedly ... restart N/5`。
3. 长按 Custom 开面板、短按切风格；`lut_engine blend <idA> <idB> <percentB>` 可用。
4. 重启后确认恢复的是主源 A（混合为会话级选择，设计如此）。

## 6. 第二轮写卡（2026-11-21 09:20）

卡重新插入后：先备份本轮变更（`logs/` 3MB、`.state/` 1.5MB、`looks/nx-tune-*` 251KB → `outputs/night-2026-11-19/card-backup-20261121/`；相机端选择 `nx-tune-8b5c804d strength=90` 已持久化在 `lut-choice.0`）。

### 6.1 发现并修复昨晚的覆盖错误

昨晚把 **S1 探针版** `smartfilter-preview.sh`（15b15a58）覆盖到了卡上生产路径，而卡上原版是 **continuous live 版**（4350c21c，备份可证）。S1 版会拒绝连续 S2 入口。万幸 `fn-key.log` 尾部仍是 11-19 记录——相机未开机，未被实际触发。已恢复为 live 版（4350c21c ✓）。

**教训**：`smartfilter-preview.sh` 这个路径在卡上生产布局中是 live 版；S1 探针版属于测试探针包，不是这张卡的部署内容。后续写卡清单以 live 包映射为准。

### 6.2 本轮写入（controls-vm 验证组合）

| 卡上路径 | SHA-256 前 16 | 说明 |
| --- | --- | --- |
| `fn-panel/gui_mfw.NX300M` | `677d14422be90266` | **新增连续预览入口（首位）**，6 项 |
| `fn-panel/gui_preview.NX300M` | `565cb691f8bb040c` | 更新为 live 8 项版（替换卡上 6 项旧语义版） |
| `fn-panel/gui_preview_quick.NX300M` | `2ec20012f684114c` | 对齐源码树 |
| `fn-panel/gui_debug.NX300M` | `496f7976305bd00c` | 对齐源码树 |

旧版本已备份到 `.state/bak-20261121/fn-panel/`。

### 6.3 菜单行为（上卡后用户可见）

fn 面板（长按 Custom）菜单首位为**连续预览**：按拨盘 Down 直接进入连续预览菜单（8 项：连续黑白/短采样/连续 S2 · 当前 LUT/同步/预览状态/软停/返回/关闭面板）——此组合已被 controls-vm 16/16 验证。

### 6.4 仍待上卡

`lib/smartfilter_ram.bin`（Mailbox seqlock）——等 live-vm 修绿（fixture 主循环挂起待栈转储）后经 `package_smartfilter_live.py` 出包写入。

## 7. 实机故障：面板打不开（2026-11-21 09:52 首次上机）

### 7.1 根因（两层）

1. **exFAT 目录项损坏**：新版 autoexec 的开机轮转用 `mv fn-key.log.rotating fn-key.log`（rename-over-existing）。相机的 exFAT 实现把它做坏了——logs 目录出现 **3 个同名 fn-key.log dirent**，此后所有 `>>` 写入静默失败（`|| :` 吞错）。今天开机无任何日志、无 .state 写入，服务链疑似连带失败。`autoexec start` 写在轮转**之后**，所以连它都没了。
2. **GUI 写错路径**：`mfw-panel.sh` 加载的是 **mod 根目录** 的 `gui_mfw.NX300M`（`--root "$ROOT"`），昨晚写到了 `fn-panel/` 子目录——根目录还是 11-17 的 5 项旧版，"连续预览"入口未部署到生效路径。

### 7.2 修复

- 损坏日志备份到 `outputs/night-2026-11-19/card-backup-20261121-damage/`（97b065b6，1.5MB 完整 11-19 内容）；逐个 unlink 三个 dirent，重建为最后 4096 行（331KB，轮转本意）。
- **autoexec.sh 轮转改为原位截断**（`cat rotating > log`，同一 dirent、普通写路径、无 rename），sh -n 通过，卡上哈希 `2cda84fa`。
- GUI 部署到根目录：`gui_mfw`（677d1442，连续预览首位）、`gui_preview`（565cb691，8 项 live）、`gui_preview_quick`（2ec20012，新增）、`gui_debug`（496f7976）；旧版备份在卡上 `.state/bak-20261121/gui-root/`。

### 7.3 教训

- 相机 exFAT 对 rename-over-existing 不安全：**运行时代码永远不要 mv 覆盖已存在文件**，用截断回写或先 rm 再 rename。
- 卡上生效路径是 mod 根目录；`fn-panel/` 是遗留目录，不是部署目标。写卡清单以 `mfw-panel.sh`/`nxui.arm` 实际读取路径为准。
- 卡历史上有 FOUND.000/FOUND.001（以前也出过目录损坏）；若再遇怪象优先怀疑 exFAT 目录一致性，必要时 Windows chkdsk。

