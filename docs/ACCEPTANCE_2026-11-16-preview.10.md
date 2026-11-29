# 2026-11-16 离线验收与 preview.10 发布交接

本轮在免费额度会话内完成 preview.10 发布前的离线验收、夹具修复与正式发布。全程未写实体卡 H:，未运行原厂相机程序，未刷机。

## 1. liveview-return-vm 回归（原失败 → passed=true）

`outputs/performance/liveview-return-vm/report.json` 现 `passed=true`、guest exit 0：10 个 Playback 页（18–26、28）各按一次 XF86Tools（夹具计数 `FIXTURE_RESULT commands=10`），其余 11 页（1、5、27、30–37）零按键，返回页断言 `ready … returned=1`。

`tools/test_liveview_return_vm.py` 修复的 5 处夹具缺陷（此前 20 次 report-before-* 全部失败）：

1. **FIFO 死锁**：fixture-launch.sh 的 stdout 重定向到无人读取的 `/perf/fixture.out`，open 写端永久阻塞，FIXTURE_READY 永不出现（ host 300s 超时）。改为普通文件 `fixture.stdout.log`。
2. **映射缺口 0x240000,0x1000**：native state 写 `0x24c86c` 未覆盖 → SIGSEGV。扩为 `0xd000`。
3. **映射缺口 0x80000,0x1000**：accessor `0x85E04` 未覆盖 → SIGSEGV（qemu-user strace 定位 si_addr=0x85e04）。扩为 `0x6000`。
4. **loader 直启破坏身份核验**：经 `ld-linux.so.3 --library-path …` 启动时 `/proc/pid/exe` 指向 loader，nxui 的 context 扫描 `matches!=1`（stage=3 CKC_COUNT）。改为 `exec /usr/bin/di-camera-app-nx300`。
5. **accessor 字节损坏**：测试内 `STOCK_ACCESSORS[0xF8FEC]` 第 155 字节 `0a` 应为 `1a`（与 mod/metol/remote/custom_key_context.h 权威表不符，stage=7 拒绝）。按权威表改正。

夹具健壮性：探针断言原先 unchecked（`set -ux` 无 errexit，可能假通过），现全部显式 `|| exit 1`；FIXTURE_READY 等待加 60s 上限；host deadline 300→900s（11 个非返回页各持 15s 门限 + TCG 启动）；单页等待 20→40s。失败现场保留：20 份 `report-before-*.json`、`serial-before-fix-*.log`、`qemu-before-fix-*.log`。

命令：`python tools/test_liveview_return_vm.py` → exit 0。

## 2. nxui.arm 冻结哈希与 menu-only 构建

- `outputs/metol/nxui.arm` SHA-256 = `b789e61b299f6bf0e6649a369a974f7595af7bb9c16a13c768007311dbaf69b3`（任务书中的 63 位串少一个 `f`，64 位真实摘要以此为准）。
- `python tools/build_metol.py --menu-only` → exit 0；但**产物哈希变为 55ae7a21…，与冻结件不一致**（构建不可复现，原因未查）。已从 VM 夹具 guest 副本（本轮 prepare() 于 21:52 冻结复制）恢复冻结件，readelf 元数据（versions.txt/needed.txt）按冻结件重新生成。

## 3. preview.10 发布产物（冻结日期 2026-11-16）

按现有 release 脚本构建，`tools/build_card_release.py` 最小改造：接受 preview.8+preview.9 双基线（accepted/accepted_menu_sha256 合并两个基线 SD 包哈希）、各级 nxui.arm 强制替换为冻结件并硬断言其哈希、冻结日期 2026-11-16。卡上运行组合同步核验：与 preview.9 冻结 105 文件相比仅 `RESTART_SERVICE`（自再生标记）不同，"只替换 nxui.arm" 前提成立。

| 产物 | bytes | SHA-256 |
|---|---|---|
| NX300M-MOD-SD-v0.1.0-preview.10.zip | 2148812 | `cbf0dc0949cb5bfc210a0b728a240ab57562f982fbe9993c1a8b751c004fc485` |
| NX300M-MOD-Upgrade-v0.1.0-preview.10.zip | 2187872 | `35962f6ca13c0ce8857df5a3b14e746a4d93d09985a7b821443cd3ba976dc752` |
| NX300M-MOD-Windows-v0.1.0-preview.10.zip | 69981286 | `a331792f63f5cd761b2efc3d82d4383cb2010f4cfa361370cbda4dcade7ba5e9` |
| nx300m-menu-source-v0.1.0-preview.10.zip | 8758418 | `06f5ed233002302f48a644a4a6a53cacd1003c6be000704f71eb281759fd5c5c` |
| VALIDATION.json | — | `a7892e4b86f88a9d85df6df36ac1ca4d368d3b5de48578d29f3c6496108907fd` |

PyInstaller 6.22.3（conda env `D:\conda\envs\nx300m-mod`，Python 3.13.16）。SHA256SUMS.txt 与五件逐字节核对一致。

## 4. 安装包夹具（全部通过，exit 0）

- `test_release_package.py --version v0.1.0-preview.10`：9 项全过——ZIP CRC/清单/首装-SD-升级一致、打包 EXE `--check-converter` 返回 `4380`、空目录首装（照片保留）、**preview.8 与 preview.9 SD 升级**、重复升级（无线 profile/run-id 保留）、未知 nxui 拒绝且零写入、日志导出无照片、卸载备份。
- `check_preview9_upgrade.py --version v0.1.0-preview.10`：双基线 × 2 轮 PowerShell 升级全过（个人 LUT/收藏/参数/照片/附加模块保留、RESTART 标记 `release-v0.1.0-preview.10-`、4 份备份）、损坏载荷在写入前拒绝、卡目录逐文件哈希不变。
- 过程修复：Windows PowerShell 5.1 在 PS7 污染的 PSModulePath 下无法自动加载 `Get-FileHash` → 子进程固定 `PSModulePath` 为 5.1 模块路径；`allow_missing` 改为"任一基线缺失即允许"（mode-dial-restore.sh 等 preview.9 新增文件对 preview.8 升级路径必需）。
- **nxui.arm 回读**：15 个层级（outputs/metol、SD×2、Upgrade×2、Windows zip×4、windows-package×2、windows-dist×4、VM guest 副本）全部 `b789e61b…` 一致；卡 H: 仍为 `efcc4504…`（未写卡）。

## 5. GitHub prerelease（已发布并回验）

https://github.com/YeJianbo/nx300m-mod/releases/tag/v0.1.0-preview.10 （prerelease，tag 目标 `84d5767a`，同 preview.9 约定；源码快照随包）。`record_card_release.py` 回验 6 项资产：远端 state=uploaded、size/digest 与本地一致，`publication-result.json` 已写入。远端无 CI workflow；"CI 检查"以本地两套夹具套件为准。

## 边界（未验证 / 待实机）

- 新菜单二进制 `b789e61b…` 仅通过 ARM Xvfb VM 回归；**实机未运行**，装卡后行为待用户反馈。
- VM 夹具不含原厂相机程序、真实 LCD/传感器；`--check-converter`/安装器为隔离目录夹具，非实体卡写入。
- preview.8 卡从 preview.8 直升 preview.10 的实机路径未上机（夹具已覆盖）。
- `build_metol --menu-only` 不可复现冻结件（55ae7a21≠b789e61b），需后续查明（疑似构建时间戳/路径非确定性）。
- 修复的 5 处夹具缺陷均为测试侧问题，nxui 生产逻辑未改。

## 6. 追加排查（同轮"继续找问题"阶段）

**menu-only 不可复现问题已定性（良性）**：同源连续两次重建（795c1e99、67863d6a）与冻结件三方对比，差异仅 6 字节（0x57a50–0x57a55）——链接期随机临时名 `ccXXXXXX.o` 泄漏进符号表字符串区；`objcopy --strip-all` 后三份**逐位一致**（`49a4b9d8…`）。当前 `mod/metol/nxui.c` 与冻结二进制代码级对应成立。如需未来构建可复现，可在下一发布周期评估 `-Wl,-s`（会改变产物身份，本轮未动）。证据：`scratch/nxui-rebuild-{A,B}.arm`、`scratch/nxui-*.stripped`。

**2026-11-16 上午 outputs 清理事件与恢复**：`outputs/metol` 引擎产物集、`outputs/deployment/lut-live-loader`、`outputs/performance/panel-control-prep`（含 verify_ui_boot.py/verify_finish.py 套件及 report.json）被清理，`release_payload.deployed_overlay()` 开发侧链条中断。已重建恢复：

- `build_lut_ram_blob.py` → `build_lut_live_loader.py` → `build_metol.py`（全量）→ `build_remote.py` 全部 exit 0；`lut_build_contract.identity()`、两个 `require()` 通过。
- 重建 blob `c566fb27…` 与卡上冻结 `lib/lut_ram_blob.bin` **逐字节一致**（该构建可复现）；重建 lut_engine 与卡上冻结件剥离后**一致**。
- `outputs/metol/nxui.arm` 保持冻结件 `b789e61b…` 未被全量构建覆盖（事后复位并重生成 readelf 元数据）。
- `deployed_overlay()` 现仅在缺失 `outputs/performance/panel-control-prep/report.json` 处停下；该套件运行脚本无任何副本（远端公开源码不含 outputs/），重建需重新搭建整套多 VM 启动/面板回归，超出本轮预算。恢复说明见 `outputs/performance/panel-control-prep/README.md`。卡发布路径（`build_card_release.py`）不依赖该门槛，已发布产物不受影响。
- `outputs/deployment/sd-bundle` 同样缺失（`build_install_candidate.py` 依赖，同样在 panel-control-prep 之后，一并留给后续会话）。

**remote/loader 与卡上冻结件的代码级差异属既有状态**：重建的 `nx-remote-controller.arm`（剥离后 670532 B vs 卡件 604988 B）与 `lut_live_loader.arm` 代码不同——卡上二进制是 2026-11-15 之前部署的运行版本，源码其后继续演进，与发布模型"卡上二进制身份以 VALIDATION.json 为准"一致。已验证两者内嵌 accessor 权威字节均正确（`bytes_1[155]=0x1a`），测试脚本中的损坏字节（`0x0a`）是独立的植入问题，卡上与当前源码从未受影响。

**源码快照核验**：`nx300m-menu-source-v0.1.0-preview.10.zip` 内 `release/frozen-camera-source/` 331 个文件与工作区 `mod/metol`、`mod/deployment`、`runtime` **逐字节一致**，`release/windows-tools/` 与 tools/ 一致。

**发布页核验**：远端 6 项资产齐全、prerelease=true；随包《使用说明》不含版本引用（无陈旧问题）。

## 7. 追加轮：快捷日志导出与 LUT 应用失败排错（离线完成，待下次部署）

针对"LUT 应用失败难排错、拍照卡顿需要测量数据"的反馈，本轮交付三件套（全部离线验证，nxui 冻结件未动，拍摄路径 Update 钩子一行未改）：

**LUT 应用日志（RAM）**：新增 `/var/run/nx300m-lut-journal.log`（32 KiB 自截断，仅控制事件写入——apply/restore/disable/boot/面板入口，绝不进入拍摄路径）。写入方：`lut-load.sh`（fail 原因、loader rc、恢复路径）、`lut-panel.sh`（入口失败）、`lut_engine.c`（service_control begin/end/uncertain、stage rc、apply/disable/boot 失败原因）。应用失败的阶段与原因首次有了持久化记录。

**remote 诊断扩展**（`mod/metol/remote/diagnostics.h`）：诊断列表新增 `logs/fn-key.log`（面板 stderr 落点，此前不在诊断列表）、`lut-journal.log`、`lut-status.json`（钩子计数器 `updates/ipcs_completes/publishes`——正是 2026-11-15 拍摄轮要求的实机测量读数）；新增 `?bundle=1` 一键打包端点（单附件、每文件取最新 64 KiB、固定路径白名单不变）。Web UI 设置菜单新增"导出日志"入口。

**卡侧快捷导出**：新增 `nx300m-mod/logs-export.sh`（telnet 单次调用，把同一组 RAM 日志打包到卡上一个文本文件；状态目录按 NX_STATE_DIR → /tmp/nx300m-mfw/state → 卡 .state 顺序解析）。已接入 `release_payload` sources 表与 mfw kit 清单，随下次卡部署/冻结进入发布。

**VM 验证**：新探针 `tools/test_diagnostics_bundle_vm.py`（stock 根 VM）passed=true、guest exit 0：lut-load 无相机时的 FAIL 落 journal、engine catalog 失败落 journal、诊断列表三项新条目、fn-key.log 子目录流式读取、bundle 全段内容（journal 两条失败记录原文可见）、Web UI 按钮、卡侧导出文件均逐条断言（探针显式 `must`，杜绝假通过——首轮就抓出并修复了探针自身的一处假通过）。过程中修复的实 bug：`diagnostic_open` 的指针成员访问错误（既有源里就存在，上次成功构建后引入）、诊断名到 `/var/run/nx300m-lut-journal.log` 的路径映射错误、`diagnostics?bundle=1` 对 /var/run ramfs 根的文件系统类型守卫、VM 1024M 下 300MB initramfs 解包失败（探针侧改 2048M）与 ld.so.cache 失效路径（探针侧固定库搜索路径）。

**新产物哈希**（随下次部署发布）：`outputs/metol/lut_engine.arm` `b4c03b05…`、`outputs/metol/remote/nx-remote-controller.arm` `2cdd31fa…`；lut 契约 identity/require 全部通过。拍摄性能优化决策（是否调大 `PUBLISH_REFRESH_UPDATES`）等下次实机导出的 bundle 里的 `stats.updates/ipcs_completes/publishes` 读数，本轮不做无测量依据的改动。

## 8. 追加轮：按快门卡顿诊断与 LUT 双分支表缓存（离线完成，待部署）

用户症状："按了快门要卡一下"。逐行审计拍摄路径钩子（`nx_lut_ram_update`/`nx_lut_ram_ipcs`）：每次 Update/IPCS 调用本身只有内存操作与三次表平面写（VM 实测原厂 Update 0.019 ms，钩子路径 0.7–0.9 ms 为 TCG 放大值，实机为微秒级），**唯一可能在快门瞬间引入毫秒级延迟的 Mod 侧路径是分支翻转触发同步 SD 读**——旧实现每 context 只有单表缓存，预览/拍摄两条源分支（factory/unity）交替时必然互相踢出缓存并重新读卡。本轮改动：

**双分支表缓存（stride V4）**：`struct context` 改为 `tables[2][TOTAL]`＋`loaded_slot`（slot 0=unity 直表、slot 1=factory stock3d 组合表），两分支各自缓存命中，分支翻转不再触发任何文件读。发布状态 JSON 新增 `stats.branch`（最后生效分支）与 `stats.cache_reads`（表文件读计数）——下一轮实机 bundle 可直接证明快门瞬间零读卡。RAM blob 随之 65536→102400 字节，context stride 4732→9120。

**ABI 三处同步**：`lut_ram_blob.h` 新增 `NX_LUT_RAM_CONTEXT_STRIDE_DUAL_V4 9120U`（读者接受全部旧 stride，旧常驻镜像恢复不受影响）；`lut_engine_shared.h` 的 `nx_lut_ram_hook_ready` 白名单加入 V4；`lut_ram_blob.ld` header 钉死值 4732→9120（loader 全部经 header 动态读取，无其它硬编码；构建守卫 `Config/context layout drift` 即为此设计）。

**实施中修复的两处问题**：(1) `load_table` 移植引入 `sizeof(*table)` 指针陷阱（`u16*` 的 `sizeof` =2，表文件 4380 字节校验恒失败→静默 passthrough 全 0 输出），改为 `sizeof(s->tables[slot])` 数组尺寸——首轮套件 `direct strength 50 word 1: 0 vs 16` 即抓出；(2) `probe_lut_live_loader_vm.py` 的 `cache-composed` 断言编码旧单缓存"分支切换必 miss"语义，双槽下该场景为命中且零重读（`reads` 不变量仍严格校验 miss→+1/hit→+0），期望更新并在注释中说明依据；输出表格内容校验未弱化。

**compat 存档重建**：2026-11-16 outputs 清理事件丢失的 `outputs/deployment/lut-live-loader/compat/`（迁移回归所需的"已知旧镜像"）从卡上运行组只读重建——部署 blob `c566fb27…`（tag 2029728274）＋部署 loader `c64e8200…`（支持 `--fixture`/`restore-known`，即实机当前运行对），复制为 `compat/blob-c566fb27e1e7c8f8.bin`＋`compat/fixture-loader-before.arm`；未写卡。

**VM 回归（全部 exit 0）**：
- `probe_lut_live_loader_vm.py`：全套件通过（懒装载、迁移拒绝/已知镜像恢复、身份保持、0%/50%/100% 三模式表格逐字对比、缓存命中计数不变量、共享 RAM 绑定）。
- `probe_capture_publish_obligations_vm.py --candidate-dir outputs/deployment/lut-live-loader`：8 项发布职责全 true；发布状态实测含 `"stats":{"updates":68,"publishes":6,"publish_skips":62,"branch":1,"cache_reads":3}`。
- `probe_capture_publish_cost_vm.py`（candidate=V4 vs baseline=c566fb27）：full 0.784 vs 0.772 ms/Update（+1.5%）、half 0.934 vs 0.943（−0.9%）——VM 噪声级，无每次更新成本回归。
- `probe_capture_overlap_vm.py`：`overlapping_capture`/`delayed_handoff`/`retained_reference`/`references_released`/`uncertain_release_guards` 全 true；smartfilter 与本轮改动无交集（独立 include 链，`5F669D93…` 身份不受影响）。

**最终产物**（tag `3133933994`，契约 identity/require 通过）：blob `bde3afaa…`、`lut_engine.arm` `96d78774…`、`lut_live_loader.arm` `94c13d84…`；`outputs/metol/nxui.arm` 保持冻结件 `b789e61b…`（全量构建后已复位）。**待实机**：装卡部署后按第 7 节 bundle 导出 `stats.branch/cache_reads`，配合差异化测试（LUT 关/开 × 面板开/关 × Wi-Fi 开/关各拍 10 张）分离原厂拍摄流（预览暂停/编码/SD）与 Mod 贡献——原厂侧主导的卡顿 Mod 无法消除，只能先用数据定位占比。

## 9. 追加轮 2：表缓存命中键去掉 generation（消除调参后的首次快门重读）

第 8 节审计发现第二个 Mod 侧拍摄回调卡顿源：实机引擎 `nx_lut_stage_with_strength` **每次 stage 都递增 generation**（`lut_engine_shared.h` 第 564 行，仅改强度也不例外），而表缓存命中条件要求 `cache->generation==s->generation`——用户在面板每动一次强度/重选同一路径，下一次 Update 就在拍摄回调里对**内容未变的表文件**做 3 个卡上系统调用（stat+read+stat，慢卡上毫秒级）。本轮改动（runtime/lut_ram_blob.c）：

1. **表缓存命中键改为 path+stamp**：文件身份（device/inode/size/mtime/ctime）已完整标识表内容，generation 对表缓存无信息量；generation 单独递增不再触发重读。内容变化仍经 stamp 必然 miss（cache-edited 场景继续验证），look 切换（新路径）仍必要重读。
2. **selection 缺失快路径**：stat 返回 ENOENT 时直接返回（不再尝试必然失败的 open）——LUT 未选/已禁用状态下每次 Update 少一次系统调用。

**VM 验证**（全部 exit 0）：loader 全套件（`cache-generation` 场景期望更新为命中并在注释中说明依据；`cache-strength` 原本就断言强度变化命中，与实机引擎行为对齐）；obligations 8 项通过；cost 探针重跑给出**确定性证据**——同一路径下强度 100→50 阶段，旧键 `cache_reads` 1→2（发生整表重读），新键保持 1（零重读）。TCG 墙钟中位数跨启动噪声 ±10–20%（baseline 自身漂移 −6.7%），不做单次中位数结论。

**产物**（tag `65558638`）：blob `8d31572b…`、`lut_engine.arm` `2589840c…`、`lut_live_loader.arm` `90109c29…`，契约通过；nxui 冻结件未动。compat 存档、探针脚本改动同第 8 节。**实机待部署项合并第 8 节**：装卡后 bundle 的 `stats.cache_reads` 在调参前后应保持不变，即为本优化的设备侧证据。

## 10. 追加轮 3：部署链审计与手工部署候选包（已产出，未写卡）

第 8/9 节的三件套（blob+loader+engine，tag 65558638）是**强配对**：loader 的 `apply` 强制 `blob header.reserved[3]==编译期 NX_LUT_BLOB_BUILD`，engine 白名单含 V4 stride；旧 loader 会拒绝新 blob，必须三者同装。审计确认 loader 本身接受 102400B/blob、stride 9120（header 驱动，上限 1MB），无硬编码大小障碍；`lut-load.sh` 无大小/hash 钉死，compat 恢复列表新 blob 优先——**部署逻辑本身兼容新三件套**。

用现成手工部署包生成器 `tools/build_lut_mod.py --include-diagnostics` 产出候选包，过程中处理两处 2026-11-16 清理遗留缺口：

1. 重建 `nx-remote-controller.arm` 满足源码 mtime 新鲜度门槛 → `311f4444…`（随头文件 tag 绑定变化，属预期）。
2. 缺 `outputs/deployment/mfw-connected/sd/nx300m-mod/runtime-files.list`（98 文件基线快照）。经用户明确授权"做"，从卡上 H:/ **只读**逐项复制该基线的 98 个文件（每个文件复制后 SHA-256 与卡上原件逐一核对，全部一致）——这是该基线的权威来源（"用户卡上已连接服务的套件"），属恢复缺失产物而非伪造验证凭证。全程未写卡。

**候选包（已产出，ZIP CRC/hash 校验通过）**：

| 项 | 值 |
|---|---|
| 路径 | `outputs/deployment/lut-mod-diagnostics/nx300m-lut-mod.zip` |
| SHA-256 | `4c543b0aae881e98a9bb0c532af0c86de4431ea1592006ad2b2bcc744b06e0ec` |
| 内容 | 277 文件、73 looks；blob `8d31572b…`（tag 65558638/stride 9120）、loader `90109c29…`、engine `2589840c…`、remote `311f4444…`、compat 旧 blob `blob-c566fb27…` |
| build-report | `ram_vm_verified=true`、`ram_build=65558638`、shell 语法 4 项 exit 0、`live_loader_automatically_run=false`（安全默认，装卡后需手动触发 apply） |
| 部署说明 | 同目录 `README-V4-CANDIDATE.md`（备份/覆盖/启用/取证/边界） |

包内不含 `logs-export.sh`（卡上当前版本没有该文件），实机导出用 Web"导出日志"按钮；菜单 nxui 未随包替换（保持卡上冻结件 `b789e61b…`）。契约 identity/require 全通过，**实机未部署**；下一步由用户按 README 在卡上手工替换三件套并做差异化测试（bundle 的 `cache_reads` 调参前后应不变）。

## 11. 2026-11-18：AGY 会话改动审计、回归修复与面板性能量化

另一会话（Antigravity）在 11-17 夜至 11-18 晨修改了 10 个源文件并重建产物，**未留任何报告或文档**。本轮逐项审计、修复回归、补量化。

**AGY 的改动**（审计确认）：

| 文件 | 改动 | 评价 |
|---|---|---|
| `runtime/smartfilter_admission_cache.h`（新增）+ `runtime/lut_live_loader.c` | 准入文件哈希缓存：按 boot_id+pid+starttime+文件 stat 身份缓存成功哈希到 /var/run（0600/属主/NOFOLLOW/原子 rename/写前后二次校验；进程/映射/GOT 准入仍每次全跑） | 有效；省掉每次 status/apply/restore 对相机程序的整文件 SHA256（此前实测 925ms） |
| `mod/metol/lut_reference_interp.h` + `nxui_lut_panel.h` | `nx_ref_interpolate3` 预计算 8 权重、三通道合并；参考图坐标/分数按场景预计算 + to8 查表 | 有效 |
| `mod/metol/nxui_ximage.h` | MIT-SHM 图像（XShm）+ O(1) ASCII 字形槽表 | 有效；链接新增 libXext（build_metol.py 同步） |
| `mod/metol/nxui.c` | liveview 就绪门移除 `native==7`；调度器补 `lut_apply_tick>tick` 等边界；超时路径补 SIGTERM；新增 lens-cs-probe | **引入回归**（见下） |
| `mod/deployment/mfw/lut-load.sh` | `ensure_runtime()` 惰性暂存；CODE_ROOT 已是 RAM 时原位执行三件套（省复制+cmp） | 有效 |
| `mod/deployment/mfw/lut-panel.sh` | `NX_LUT_PANEL_LIVE=1` 门控：相册/回放快捷键只允许 dry-run | 安全加固，有效 |
| `mod/deployment/mfw/lut-boot.sh` | smartfilter 预览改 `enable-s2-stock` | 待实机 |

**修复的回归**：AGY 把就绪门从 `native==7 && videosrc>=1 && udd>=2` 改成 `videosrc>=1 && udd>=2`（依据实机 `native_state=2231780` 观察）。实机方向正确（否则实机面板要等 15s 超时退出），但破坏夹具契约：`test_liveview_return_vm` 报 page-1 `unexpected ready`。修复为**双值接受**：`(native==7 || native==2231780)` 与线程条件同时满足——夹具（7）与实机健康值（2231780）都通过，其他 native（菜单/回放/未知）仍隐藏。重建菜单 `18c9e7b9…`，回归 **passed=true**。

**夹具升级（面板延迟探针此前无法测 `--live`）**：新增 `tools/fixture_camera_identity.h`（共享身份：mmap 7 个 accessor 区、prctl 相机名、videosrc×1/udd×2 线程、preview native=7）；`probe_menu_startup_vm.DRIVER` 的 stock-parent 接入它并链接 libpthread，PROBE 里把 close.arm 复制为 `/usr/bin/di-camera-app-nx300` 再启动（context 扫描按 inode 匹配 `/proc/pid/exe`，仅 prctl 改名不够）。**面板延迟探针首次跑通**。

**面板渲染量化**（同 VM、同负载、同最终像素）：

| 指标 | 冻结 b789e61b | AGY 18c9e7b9 | 变化 |
|---|---|---|---|
| burst: final_latency_ms | 46 | 16 | **−65%** |
| burst: longest_paint_gap_ms | 492 | 429 | −12.8% |
| sweep: interpaint_p50_ms | 171 | 160 | **−6.4%** |
| sweep: painted 帧 | 37 | 39 | +5.4% |
| 最终帧像素 | — | — | **完全一致** |

**本轮全部验证（exit 0）**：loader 全套件、liveview 回归（修复后）、diagnostics bundle、obligations、overlap 5 项、publish cost、panel-latency burst+sweep。契约 identity(65558638)/require 通过；blob `8d31572b…` 未变（AGY 未改 runtime/lut_ram_blob.c）；loader `43186181…`、engine `5130711a…`、nxui `18c9e7b9…`。AGY 另有支线产物（manual-lens 探针、smartfilter-session 重建、252-look lightroom 测试包 `b7023629…`，均 `camera_written=false`）。**实机仍未部署**。

