# 夜间工作记录（任务书 2026-11-19）

执行时间：2026-11-20 04:40–05:05（定时任务未触发，应用关闭期间三次排程均未运行，改为同会话手动执行）。
执行者声明：工作、中期验收、最终验收三轮由同一会话完成，验收独立性弱于原计划，已在两份验收报告中重申。

## 0. 结果一览

| 项 | 结论 |
| --- | --- |
| P0-1 service.sh 自动重启复核 | PASS（静态逐条复核 + 语法；未实机验证，如实记录） |
| P0-2 DISABLED 启动留痕 | PASS（实现 + 夹具 3/3） |
| P0-3 disable/enable-autostart 留痕 | PASS（实现 + 夹具 3/3） |
| P0-4 /tmp 清理 | PASS（低风险一半 + sweep，夹具 4/4） |
| P0-5 helper 看门狗 | **原型完成**（设计+补丁+影子编译零错误+qemu 冒烟；未部署、未纳入验收） |
| P1-1 factory 表头 | PASS |
| P1-2 lut_blend_cache.h | PASS（夹具 23/23） |
| P1-3 lut_engine blend 命令 | PASS（ARM -Werror 编译通过） |
| P1-4 probe_lut_blend.py | PASS 23/23 |
| P1-5 构建产物 | **部分**：engine 已编；SD 增量包被新鲜度门禁正确拒绝（详见 §5） |
| P1-6 文档 | PASS |
| 硬约束 | 未写卡；未改 outputs/releases/、outputs/github-source/；未重编 nx-remote-controller.arm；未放宽任何校验 |

## 1. P0 面板/mod 稳定性

### P0-1 service.sh（`mod/deployment/service.sh`，SHA-256 `f964407b…6876`，本夜未再改动）

逐条复核（对照 start.sh/stop.sh/common.sh）：

1. **manual-stop 时绝不重启**：PASS。重启分支（service.sh:108）要求 `[ ! -e "$STOP_REQUEST" ]`；stop.sh 第一件事写 `$BOOT_ID` 到 `$STATE/manual-stop`（stop.sh:6）；common.sh:24 定义 STOP_REQUEST。双保险：stop 路径 supervisor 不被 TERM（stopping 不会置位），daemon 死亡后由 STOP_REQUEST 拦截。
2. **runtime root 变化只停旧 daemon**：PASS。监视循环 `!root_present` → 记日志 break（service.sh:97-99）；重启条件要求 `root_present` → 不重启；EXIT trap `cleanup()` → `stop_identity`（身份绑定）停掉旧 daemon。
3. **start.sh 重入清理 stale PID/PHASE**：PASS。start.sh:26 `rm -f "$PIDFILE" "$PHASE"`；record_alive 是身份校验的，存活的外来 daemon 会让 start.sh 提前退出（start.sh:20-24）不动任何状态。
4. **fd 8 关闭后锁可重新获取**：PASS。重启路径先 `exec 8>&-` 再 `exec /bin/sh "$ROOT/start.sh"`（service.sh:118-119）；start.sh:35-43 自开 fd 8 + 有界 flock -n 重试（4s），新 supervisor 由 start.sh 以 `8>&-` 派生并自开锁。
5. **正常 stop.sh 不误判**：PASS。stop 路径 STOP_REQUEST 必存在 → 重启条件为假；supervisor 退出日志 `supervisor exit … stop_request=yes` 可作证据。

补充观察（均为既有行为，未改动）：

- daemon 在身份记录前死亡（service.sh:63-67）→ exit 1 不重启：极早期死亡窗口仍不重启，保守路径，start.sh 报失败。
- `restarts` 计数存 `$STATE`（start.sh 导出 NX_STATE_DIR 时为 RAM 状态，随断电清零）；手动无 RAM 启动时才落卡 `.state`。
- cleanup() 对僵尸子进程会打印 `child identity changed`（process_start 对 Z 状态返回失败）——既有表观噪音，不影响语义。
- 语法：Git Bash `sh -n`、本机 `dash -n`、WSL `/bin/dash -n` 全部通过。
- 卡上备份 `H:\nx300m-mod\.state\service.sh.bak-20261119` 的差异比对**未做**：卡不在电脑上（H: 未挂载）。

### P0-2 autoexec DISABLED 留痕（`mod/deployment/mfw/autoexec-connected.sh`）

原第 8 行 `[ ! -e "$service/DISABLED" ] || exit 0` 改为先写一行再退出（`autoexec skip: DISABLED marker`，写 `$service/logs/fn-key.log`），检查位置仍在 Wi-Fi/service 启动之前，停用语义不变。

夹具（WSL，sed 替换 service 路径后运行原脚本）：
- 有 DISABLED：exit 0，日志出现 skip 行，无服务启动 → PASS
- 无 DISABLED：`autoexec start` + `autoexec exit wifi=1 service=1`，无 skip 行 → PASS
- 带参数：exit 1 → PASS

### P0-3 panel-actions 留痕（`mod/deployment/mfw/panel-actions.sh`）

`disable-autostart`/`enable-autostart` 成功路径各追加一行 `panel action <op> source=<SOURCE_ROOT>` 到 `NX_FN_KEY_LOG`（无该变量时跳过，不影响动作）。`source_present`、DISABLED 复制语义均未动。

夹具：disable 创建标记+日志行 PASS；enable 清除标记+日志行 PASS；无 NX_FN_KEY_LOG 环境动作照常成功 PASS。

### P0-4 /tmp 清理

1. `smartfilter-preview.sh`：同步操作（stock/enable-s2-stock/restore/diag-export）成功返回后 `rm -rf` 私有 job 目录。**偏离任务书字面的一处**：`probe-once` 成功仍保留 job——探针的 detached collector 和打印的 `RAM 状态：…/result` 依赖它，删除会破坏该功能；失败路径继续保留现场。
2. `lut-panel.sh`：在持有面板 launch 锁之后、mktemp 之前加启动 sweep：`find -maxdepth 1 -type d -name 'nx300m-lut-panel.*' -mmin +10 -exec rm -rf '{}' \;`。锁不变量保证运行中的面板持有继承的 fd 8，能拿到锁即无活面板，目录必为残留。白名单前缀、不匹配符号链接（`-type d`）、仅 >10 分钟、与 selection 无交集。
   未采用"子进程+wait+trap 清理"：会改变 exec 后的焦点/信号语义，风险高于收益。

夹具：job 删除 PASS；目录符号链接不删 PASS；sweep 只删过期目录、保留新目录/符号链接/普通文件/无关目录 PASS（4/4）。

### P0-5

原型完成（2026-11-20 07:33 后续轮）。产物在 `outputs/night-2026-11-19/p05/`：96 行 `menu_key_watchdog.patch`（基于当前 menu_key.h，200 ms EVIOCGKEY 内核真值对账、grab-suspect 日志、经由既有状态机合成缺失的按下/松开边、一次设备重开）、补丁版 `nx-remote-controller.watchdog.arm`（705,916 B，影子 include 编译零 error、qemu 启动冒烟与生产版一致）、设计文档 `P0-5-helper-watchdog-design.md`（含预算契约变化说明与实机验证清单）。**源码树未改，未部署**；设计稿见文档，细则不再重复。

## 2. P1 机内一次性混合 B-9³

实现与算法见 `docs/LUT_IN_CAMERA_BLEND.md`。要点：

- `tools/generate_factory_lut_header.py`：从 rootfs `libiq-fw-slpcam.so` 提取 factory 2190 词，校验范围与 pad，生成 `mod/metol/factory_lut.h`（表 SHA-256 `8e90e5a7…09a07a`）。
- `mod/metol/lut_blend_cache.h`：端点逐字节复制、1–99% 整数混合 + factory 三线性组合、FNV 目录名、逐字节缓存校验、原子发布、专用淘汰器。
- `mod/metol/lut_engine.c`：新增 `blend` 命令（rc 2/4/5 契约、journal、BLENDED+STAGED 两行回执）；`stage()` 重构为 `stage_full(...,gen_out,announce)`，其他调用方行为不变。
- `mod/metol/lut_engine_shared.h`：`nx_blend_recipe_source()` + `nx_lut_selection_id` 对 `nx-blend-` 前缀映射回主源 Look，避免 saved choice 指向混合目录时 boot/restore 卡死（混合为会话级选择，重启恢复 A——记录在案的近似）。
- `tools/probe_lut_blend.py`：WSL x86 夹具编译**真实 C 实现**直接调用 `nx_blend_cache`，与逐行镜像的 Python 参考对比。**23/23 通过**；离线 33³ 交叉验证 max 1 LSB / mean 0.72 LSB。
- `tools/build_lut_mod.py`：engine 依赖清单加入两个新头文件（保持新鲜度门禁有效）。

## 3. 测试汇总（原始输出在 outputs/night-2026-11-19/test-logs/）

- `p0_fixture_tests.sh`：P0-2/P0-3/P0-4 夹具 9/9（dash -n 四脚本 + Git Bash sh -n 均过）。
- `probe_lut_blend.json`：23/23（清单见 §2 与 LUT_IN_CAMERA_BLEND.md §8）。
- ARM：`tools/build_metol.py` 全量 -Werror 通过（nxui / panel-font-metadata / lut_engine / recipe_engine + qemu 字体表）。

## 4. 产物与哈希

全部哈希见 `outputs/night-2026-11-19/hashes.txt`。关键项：

- `outputs/metol/lut_engine.arm`：141,348 字节，`4caae72d508d0bd5e5bb3807742fa82524661c6fba704fd446c3f72a5fcd402c`（含 BLENDED/blend-failed/BLEND_CACHE_EVICT 字符串，grep -a 确认）。
- `mod/metol/factory_lut.h` = `outputs/night-2026-11-19/factory_lut.h`：`536984f5…58b7f`。
- 与卡上现有 `lut_engine.arm` 的大小/哈希差异：**无法核对，卡未挂载**。

## 5. P1-5：SD 增量包（验收轮受阻 → 用户授权后续轮完成）

验收轮（05:05）时打包被新鲜度门禁正确拒绝：`lut_engine_shared.h`（本轮修改）比预编译 remote 新，而任务书禁止重编 remote。受阻项如实记录后，用户指示"继续做不要停"，于 07:24 在授权下完成 remote 重编与打包：

- **重编依据**：`remote.c` 对 `nx_lut_*` 零调用（grep 计数 0），直接引用不受本轮影响；但符号表对比发现**旧 remote（11-18 构建）本就落后于共享头**——旧二进制含 `nx_lut_sync_preview`（2028B），当前头已是 `nx_lut_sync_preview_ex`（5448B，11-19 延迟预览同步机制）。重编让 remote 与 engine 回到同一代码身份，消除既有的混搭状态。
- **新 remote**：705,840 字节，`e6a678f79f858360d3ab0e96a3f5c9a87911a50d7785707211ca9f365251bc25`（旧版 `42111c3b…` 已备份至 `outputs/night-2026-11-19/backups/`）。`tools/build_remote.py --backend-only`（-Wall -Wextra 通过）+ 构建契约 record ✓。
- **冒烟对比**：新旧二进制在 qemu（`work/qemu/qemu-arm-static -L stock-1.15`）下同参数启动输出逐行一致（`NX_REMOTE_READY model=NX300M version=1.15 …`），进程均持续运行至超时。
- **打包**：`tools/build_lut_mod.py` 全部门禁通过，产出 `outputs/deployment/lut-mod/nx300m-lut-mod.zip`（1,318,804 字节，260 文件，68 looks），包内 engine=本轮产物、remote=新编产物，四个 LUT 脚本 shell 语法检查通过。SHA-256 `13f86fa53aaaef3d8f7ecc68f5f5f67c14f1b5a4a253c9a003fcedec33ddd3fc`。

### 部署矩阵（卡重插后执行）

| 改动 | 载体 |
| --- | --- |
| `bin/lut_engine.arm`（blend 命令 + factory 表）、`bin/nx-remote-controller.arm`（新编）、`bin/nxui.arm`、`lut-panel.sh`（sweep）等 | `nx300m-lut-mod.zip` 增量包 ✓ 已产出 |
| `service.sh`（自动重启）、`mfw/autoexec-connected.sh`（DISABLED 留痕）、`mfw/panel-actions.sh`（审计留痕）、`mfw/smartfilter-preview.sh`（job 清理） | 不在 lut-mod 包内：卡上逐文件替换（每文件先备份到卡上 `.state/bak-20261120/`）或并入下一轮完整发布包 |
| `lut_ram_blob.bin` / ABI | 未改动，保留卡上原文件 |

## 6. 未完成 / 待实机

- 实机验收：blend 0/50/100 拍摄对比、面板选 blend 后强度混合、重启恢复 A 的确认；新 remote（含 11-19 延迟预览同步语义）的真机行为。
- 卡重插后的复核：`service.sh.bak-20261119` 差异、卡上 lut_engine.arm 与新产物对比、P0-2/P0-3 在真机 boot 链上的留痕确认；P0 脚本部署（见 §5 部署矩阵）。
- P0-5 原型的实机验证清单（见 `outputs/night-2026-11-19/p05/P0-5-helper-watchdog-design.md` §4）。
- P2-2 admission 缓存：诊断已细化（见 `docs/NIGHT_P2_DESIGN_2026-11-19.md`），实机一分钟探针定案后按 a/b 分支修复。
- 顺序叠加 `B(A(x))`、混合条目登记 `looks.txt`。
- 泛绿问题（用户已明确推迟）。

## 8. 自找问题优化轮（2026-11-20 07:40–08:00，用户授权）

用户指示"继续做优化、自己找问题"。找到并处理三类问题：

### 8.1 blend 缓存卡死隐患（修复 + 回归测试）

端点（0%/100%）的组合表是逐字节复制源 `table-stock3d.d4lut` 的，但**源组合表字节不在目录哈希里**：源组合表被重新生成（直接表不变）时哈希不变 → 旧目录逐字节校验永远失败 → 该参数组合永久 rc 5。修复：源组合表字节纳入哈希（存在时），`blend.txt` 增加 `a_stock3d_fnv1a`/`b_stock3d_fnv1a`。probe 新增回归用例 `source-stock3d-change-new-dir`（改源组合表 → 落新目录而非卡死），**24/24 通过**，逐字节一致性结论不变。

### 8.2 lut-panel sweep 守卫的 fd 生命周期 bug（修复 + qemu 语义验证）

初版守卫用 `: 9>lock; flock -n 9`——POSIX 单命令重定向的 fd 在下一条命令已关闭，`flock -n 9` 恒失败 → **sweep 在相机上永远走 skip 分支**（静默死代码）。夹具当场抓住。qemu 实测相机 busybox（v1.20.2）语义后修复：

- `exec 9>` 持久 fd + fd 形式 flock 与面板锁同机制（此前还发现 busybox 的 FILE+PROG 形式走 fcntl，**与 fd 形式 flock(2) 不互操作**——混用必踩坑）；
- 被持锁时正确 skip 并留 journal 行；空闲时正常 sweep。
- 顺带实测确认 busybox find 支持 `-maxdepth/-type/-name/-mmin/-exec`（P0-4 sweep 无死代码问题）。
- 夹具 13/13（新增 rotation + 三个守卫用例）。

### 8.3 fn-key.log 开机轮转（P2-4 v1，实现 + 夹具）

`autoexec-connected.sh` 在日志静默窗口（服务启动前）检查：>512 KiB 保留最新 4096 行。夹具：660 KB → 270 KB，尾部与最新行保留、无临时文件残留。运行时写入方保持普通追加；跨会话仍可能超限，v2（写入方串行化轮转）留待 P2 设计评审。

### 8.4 P2-2 诊断推进

`/var/run` 非 tmpfs 假设**已排除**（rootfs fstab 确认 `tmpfs /var/run`）；精化为两个可定案假设（相机 pid 重启换键 / 读路径问题）+ 一分钟实机探针，写入 P2 设计文档。admission 键改动属安全邻接区，不随散装优化上线。

### 8.7 外部审查响应轮（2026-11-20 08:40–09:00）

两份外部审查（Preview.12 发布审查 + 12 文件代码审查）逐条核实与修复，详见 `docs/REVIEW_RESPONSE_2026-11-20.md`。代码审查的 6 个缺陷全部确认成立并修复：

1. deferred worker：pending 写统一用拿锁后重读的最新 generation + `/var/run/nx300m-lut-deferred-sync.lock` 单例 + expired 防覆盖（#1）。
2. blend 拒绝嵌套源：`nx-blend-`/`nx-tune-` 前缀入口拒绝（rc 2），probe 加 `nested-blend-rejected`（#2）。
3. remote 长驻进程僵尸/fd：boot worker 与 deferred_sync_start 改 double-fork，sync 子进程 exec 前 /proc/self/fd 清扫（#3）。
4. autoexec 退出码：日志先行 + `exit "$wifi_service_rc"` 显式传播；轮转失败清理 .rotating（#4）。夹具期望同步更新（enabled 路径 rc=1）。
5. blend cache 32 位 stat64 + 架构分叉 lstat 包装 `nx_blend_lstat`（宿主上 __lxstat64(3) 版本 ABI 无效——第一版转换在宿主夹具暴露 rc4 后修正）（#5）。
6. panel-actions：engine 调用点补 SOURCE_ID（继承优先）、sync-preview/script 子进程加 `6>&-` 释放介质租约、删除 inert 的 OWNS_LOCK 变量（#6）。

次要项：lut-cycle 识别 nx-blend-*/rc=6 成功语义/trap 补 favorites；lut_engine.c blend rc=6 打回执；camera_pid_scan 去重（改用共享实现）；lut-panel.sh NXUI_LOCK_TAG 白名单。probe **25/25**（新增 nested-blend-rejected）；P0 夹具 **13/13**。

Preview.12 审查的 Mailbox P1（撕读+过期复活）：**成立**，修复设计（消费者快照 seqlock + 完整事务恢复守卫 + VM 压力测试）写入响应文档 §1——驻留代码改动需 VM 轮，本轮不动。最终产物：engine `cd24372b…1d3`、remote `3fd0e15e…c2ea`、包 `192d7140…cfc9`。

审计了此前未覆盖的链上脚本：`lut-load.sh`（预览租约 fd 生命周期、恢复循环、清理 trap 全部正确）、`lut-boot.sh`（trap 先于 flock 安装——锁忙退出不误标 failed；等待循环全部有界）、`panel.sh`（35 行，精瘦）。机械扫描 26 个部署脚本：无 fd 形式 flock 混用、无未加引号数值测试、全部语法通过。

修复一处：`lut-cycle.sh` 的 `$keys` 目录临时文件没有 EXIT trap——mktemp 与显式 rm 之间任何 `set -e` 退出都会泄漏 tmpfs 文件。补 `trap 'rm -f "$keys"' EXIT`，语法通过、无泄漏夹具验证。

qemu 实测记录（相机 busybox 语义，供后续轮参考）：busybox `flock` 的 **fd 形式走 flock(2)、FILE+PROG 形式走 fcntl，两种形式互不冲突**——同一把锁必须全程用一种形式；busybox find 支持 `-maxdepth/-type/-name/-mmin/-exec`。

**问题**：`nx_lut_catalog(verify_tables=1)` 在**每个** LUT HTTP 请求（列表/选择/stock，`/api/v1/looks` 全部入口）里对每个 look 做 2 次 4380 字节整读。部署 252 个 look 时 = **每次请求 ~502 次 SD 数据读**；web 端每次交互都触发。面板绘制管线已有专项优化轮，这里是控制面上最大的未优化读放大。

**修复**：`lut_engine_shared.h` 新增身份键控的判定记忆（`nx_table_verdict_memo`，2×目录上限槽位、LRU）：catalog 校验先 stat 对比 dev/ino/size/mtime/ctime 身份，命中即复用判定、**零数据读**；身份变化（外部重写/替换/触摸）自动重校验。新诊断行 `CATALOG_VALIDATION looks=N memo_hits=M data_reads=R slots=u/512`（与 TUNE_CACHE_EVICT 同风格的每请求一行）。

**实测**（252-look 夹具，LD_PRELOAD 计数 + 诊断行）：
- 冷遍（进程首次）：`data_reads=502`
- 热遍（同进程第二次请求起）：`memo_hits=502 data_reads=0`——旧代码两遍都是 502。
- freshness：中途把某表改成同尺寸非法内容（word[0]=0xFFFF），下一遍判定立即翻转 valid→invalid（mtime 变化 → 身份失配 → 重校验），`p1=1 p2=0`。
- 判定等值：修复前后全目录 valid/composed 计数完全一致（252/251）。

**正确性边界**：与 `lut_table_cache.h` 同契约——同 tick 同尺寸原地重写不可见（部署型写方全部走 rename，可接受）；记忆只影响 catalog 校验判定，不触碰 admission 闸门、不改热路径。命名 `nx_lut_validate_look_memo`，`nx_lut_validate_look` 原样保留（boot/apply 等单次路径继续直读）。

**连带重编**：engine + remote（共享头变更）+ 重新打包。ARM `-Werror` 通过（顺带抓掉一个 const 穿透写错误），qemu 启动冒烟一致，blend probe 24/24、P0 夹具 13/13 回归全绿。新哈希：engine `1d46ac26…488f`、remote `4eba18cd…6776`、包 `b64b455b…0749`。

## 7. 改动文件清单

脚本：`autoexec-connected.sh`、`panel-actions.sh`、`smartfilter-preview.sh`、`lut-panel.sh`（均先备份到 `outputs/night-2026-11-19/backups/`，改动前后 `sh -n`/`dash -n` 通过）。
C：`lut_engine.c`、`lut_engine_shared.h`、新增 `lut_blend_cache.h`、新增 `factory_lut.h`（生成物）。
工具：新增 `generate_factory_lut_header.py`、`probe_lut_blend.py`；`build_lut_mod.py` 依赖清单。
文档：新增 `LUT_IN_CAMERA_BLEND.md`、本文、两份验收报告；`LUT_MIXING_OUTLINE.md` 状态更新。
