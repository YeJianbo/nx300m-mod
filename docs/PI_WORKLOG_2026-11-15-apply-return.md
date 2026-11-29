# Pi ECNU：LUT 应用/关闭回取景器的控制事务（2026-11-15 第二轮）

任务书 `docs/PI_TASK_2026-11-15-apply-return.md`。起点时钟 `2026-11-15T14:17:25+08:00`。

本轮只做离线工作：未接相机或手机，未读写实体卡，未刷固件，未推送发布，未改动 `nxui*`、`outputs/metol/nxui.arm`、remote 与 RAW 路径，未覆盖 preview.8 冻结附件与上轮证据。按任务要求没有启动会复用串口/QMP 的完整 ARM VM（ZCode 在用）；全部验证在隔离用户态（qemu-arm-static + 私有 mount/PID 命名空间）完成，未触碰共享 `/var/run`。

## 1. 起点身份

| 文件 | 起点 |
| --- | --- |
| `mod/metol/lut_engine.c` | `C33B5C4A…7D3F71E0CA`（本轮未改） |
| `mod/metol/lut_engine_shared.h` | `93621F5C…CB22DCCC8`（本轮未改） |
| `mod/metol/lut_table_cache.h` | `B1E8B8AE…AC709D7E` → `B17EA95E…DD53B7D`（本轮修复，见 §5） |
| `mod/deployment/mfw/lut-load.sh` | `C12B8247…1611137E6`（本轮未改） |
| `mod/deployment/mfw/smartfilter-preview.sh` | `9C2E3DC1…5E9FBB882`（本轮未改） |
| `mod/deployment/mfw/smartfilter-live-preview.sh` | `6FC627DF…E37F9E2C`（本轮未改） |
| `outputs/metol/lut_engine.arm` | `5104107…`，mtime 2026-11-11 08:26，**比源码落后三天**（本轮不覆盖） |

`B1E8B8AE…` 与上一轮 `result.json` 记录的 `lut_table_cache.h` 身份一致，确认本轮起点没有别人的并发改动混入。

## 2. 控制事务的真实边界（沿代码与既有日志）

一次“应用”/“关闭”到回到取景器，经过这些层：

| 层 | 谁持有 | 关键事实 |
| --- | --- | --- |
| `lut_engine` 进程 | `nx_lut_lock(0,1)` 阻塞独占 `/var/run/nx300m-lut-engine.lock`，`O_CLOEXEC` | 锁只属于 engine 进程，engine 退出即释放；子链不会继承，所以“engine 退出”不等于“工作结束” |
| `service_control()`（Still 侧：`lut-load.sh`） | 自己 fork + `waitpid` 轮询，外层预算默认 20000 ms（`NX_LUT_CONTROL_BUDGET_MS` 可覆盖） | 到点返回 4 `CONTROL-UNCERTAIN`，**不杀子链** |
| `nx_lut_sync_preview()`（预览侧：`smartfilter-preview.sh` / RAM 内的 live 包装） | 自己 fork + 轮询，外层预算默认 15000 ms（`NX_LUT_SYNC_BUDGET_MS` 可覆盖） | 到点返回 6，不杀子链；失败/超时只在 guard 已存在时补一条提示 |
| `lut-load.sh` | `/tmp/nx300m-smartfilter-preview.lock`（fd 9，`flock -n`）、`/tmp/nx300m-smartfilter-preview.uncertain` guard | **先查 guard、再抢锁**，然后才扫描目标进程、建 RAM 目录、拷贝资源、ptrace |
| `smartfilter-live-preview.sh` | 同一把 preview 锁（fd 9）、同一 guard | **先抢锁、再查 guard**（顺序与 `lut-load.sh` 相反），然后才做身份扫描/私有 job 拷贝 |
| launcher `--run 30` | 内层 30 s 预算 + guard 发布 | 超时用 `O_EXCL` 发布 guard 文本（含子 PID 与 starttime），**不杀** loader，并让子进程保留 fd 6/9 租约 |
| 选择 generation | `nx_lut_stage_with_strength()` 每次 +1 并落盘 `NX_LUT_COUNTER`/`NX_LUT_SELECTION`，再 `nx_lut_persist_selection()` 写卡 | 每次应用（含同值重试）都会推进 generation |
| 预览偏好 | `<data_root>/.state/lut-preview`，`nx_lut_preview_preference()` 写入并 `fsync` | 与“本次是否应用成功”是两件独立事实 |
| 硬件确认 | loader 的 restore/apply 退出码；`lut_engine disable` 只有在 `lut-load.sh restore` 返回 0 后才打印 `native_still_restored=true` | UI 的“已保存”不等于硬件确认 |

所以“应用后回取景器卡住/停在正在应用”的可离线入口就是：外层预算到点返回、子链仍在跑，而这段时间里**唯一**阻止第二次进入的是 preview 锁（guard 还没发布）。

## 3. 20 s 外层 / 30 s+ 内层窗口：实测结论

新夹具 `tools/probe_lut_apply_return_window.py`：真实 `lut_engine.c`（`#include` 后编译，函数未改）+ 真实 `lut-load.sh` + 真实 `smartfilter-preview.sh`，数据根 `/perf` 在私有 tmpfs，预算用现有 `NX_LUT_*_BUDGET_MS` 覆盖缩到 600 ms。证据 `window-run-3/report.json`，harness rc=0，10/10 用例通过。

| 用例 | 结果 | 证据（脚本自身输出） |
| --- | --- | --- |
| W1 guard 存在 → 真实 `lut-load.sh apply` | 拒绝，rc=1，guard 保留，未创建任何 RAM 运行时目录 | `guard_gate` 消息 ×1 |
| W2 **窗口态**：worker 存活、guard 尚未发布、preview 锁被占 | 拒绝，rc=1，未创建 RAM 目录 | `lock_gate` 消息 ×1 |
| W3 两道闸门都空 | 同一脚本继续走到目标进程检查才停下 | `target_check` 消息 ×1 |
| W4 真实 `smartfilter-preview.sh sync` + guard | 在扫描器/IPCS 之前拒绝 | 退出码非 0 |
| W5 外层预算到点 | 返回 4 `CONTROL-UNCERTAIN`，worker 未被杀（marker 在返回后才出现，耗时 < 3000 ms） | `phase=timeout-uncertain child=74` |
| W5b worker 仍活时立刻再发一次 control | **engine 层接纳**（rc=0、脚本被启动） | `phase=end rc=0` |
| W6 选择已 staged、预览 sync 失败 | rc=6，选择文件保持 `generation 路径 强度` 原样 | — |
| W6b 同值重试 | rc=0，且 generation 继续 +1 | — |
| W7 偏好目录被符号链接阻断 | 写入返回失败；恢复目录后返回成功 | — |
| W8 `disable` 时预览 sync 失败 | `nx_lut_stock()` 传播 6，不冒充成功 | — |

结论（实测，不是阅读推断）：

- **窗口内不会错误进入**：外层 20 s（sync 侧 15 s）到点后 engine 锁确实释放、guard 可能还不存在（guard 由内层 30 s 预算触发），但此时 preview 锁仍被 loader 子进程持有（launcher 超时分支明确让子进程保留 fd 6/9 租约），真实 `lut-load.sh` 因此在扫描目标进程之前就以 “preview control is running; no LUT installation attempted” 退出（W2）；guard 发布之后则由 guard 挡住（W1）。两个闸门测得的报错文本互不重叠，各出现一次，W3 证明“拒绝”来自闸门而不是更早的失败。
- **engine 层不做第二次拦截**（W5b）：这是设计分工，不是缺口——engine 锁是进程级租约，工作却活在子链里；把排除放在脚本层，才能同时覆盖 engine 崩溃、UI 退出、重启引擎三种情况。因此本轮**没有**在 engine 里加“重入检查”，否则会与 `lut-load.sh`/live 包装的 guard+锁形成两套不一致的仲裁。
- 分工细节值得记录：`lut-load.sh` 是“先 guard 后锁”，live 包装是“先锁后 guard”。两者都能挡住窗口态，但 `lut-load.sh` 的 guard 判定更早（在任何资源落地之前），这也解释了为什么 W1 能证明“未创建 RAM 目录”。

## 4. 失败后的一致性

- 选择已 staged 而预览 sync 失败：`nx_lut_stage_with_strength()` 返回 6，`NX_LUT_SELECTION` 保持本次 generation 与路径（W6），并打印 `PREVIEW-WARNING SmartFilter preview sync failed; still selection retained`。下一次同值重试不再带着旧 generation（W6b）。
- 关闭（`disable`）：`nx_lut_stock()` 先 `unlink` 选择、写 session 标记、落卡偏好，再把 sync 的结果原样返回；sync 失败时返回 6（W8），`lut_engine` 的 `disable` 分支因此提前返回并打印 `LUT_OFF_FAILED preview stop incomplete`，**不会**打印 `native_still_restored=true`（该串只在 `lut-load.sh restore` 返回 0 之后出现）。
- 偏好写入失败：`nx_lut_preview_preference()` 在目标不是真实目录（符号链接）时返回 0（W7），`smartfilter-live-preview.sh` 对此只打印 `PERSIST-WARNING 预览已切换，但开机偏好未保存。`——硬件已切换、偏好未保存，两件事没有互相冒充。
- guard 不会被提前删除：W1/W4 之后 guard 仍存在，只有外部确认恢复后才由使用者/恢复方清理；本轮没有任何代码路径删除它。
- 恢复不会重放运行中的旧 generation：`lut-load.sh` 在 loader 成功后先 `flock -u 9` 再调用 `lut_engine restore-selection`，后者读的是当前 `NX_LUT_SELECTION`（新 generation），不是子链启动时的快照。

## 5. 本轮实际修复：LUT 控制链在当前工作树上无法构建

`tools/build_metol.py` 的 engine 编译命令（`mod/metol/lut_engine.c` + `compat.c` + `crt0_arm.S`，`-Wall -Wextra -Werror`）在本轮起点直接失败：

```
mod/metol/lut_table_cache.h:155:13: error: 'nx_table_cache_summary' defined but not used [-Werror=unused-function]
mod/metol/lut_table_cache.h:76:13: error: 'nx_table_cache_invalidate' defined but not used [-Werror=unused-function]
cc1: all warnings being treated as errors
```

这两处是 2026-11-14 新增的 `static void` 头内函数，只有 `nxui.c` 用到；凡是没用到它们的 TU（`lut_engine.c`、`remote.c`，以及本轮两个夹具的 harness）都会把 `-Werror` 变成硬错误。后果是 `outputs/metol/lut_engine.arm` 停在 2026-11-11 的旧构建，之后任何 engine/菜单重建都会失败。

修复：`mod/metol/lut_table_cache.h` 中这两处 `static void` → `static inline void`（GCC 不对未使用的 `static inline` 报警）。行为不变，仅去掉“头文件里定义但本 TU 未使用”的硬错误。

跨界影响与边界：该头被 `mod/metol/nxui.c`、`mod/metol/remote/remote.c`、`lut_engine.c` 共同包含。改动只影响“是否报未使用警告”，不改变任何函数的语义、内联与否由编译器决定；ZCode 的菜单构建因此也能重新通过（此前不可能）。本轮**没有**重建或覆盖 `outputs/metol/nxui.arm` 与 `outputs/metol/lut_engine.arm`，engine 候选只放在 `outputs/review/2026-11-15-apply-return/candidate/lut_engine.arm`（`FC7FCD1F…`，74736 字节，当前源码构建）。若主线程要让该修复进入出厂产物，需要在它自己的菜单构建里重建并写卡。

修复后 `tools/probe_lut_recovery_protocol.py`（既有 11 项恢复协议契约）也能重新编译并全部通过：`baseline-recovery/report.json`，`contracts_passed=true`，`real_guard_refusals=2`。

## 6. 有证据的重复工作（本轮只测量，不改语义）

`nx_lut_stage_with_strength()` 对“同值重试”不做去重：每次调用都写 `NX_LUT_COUNTER`、重写 `NX_LUT_SELECTION`、落卡、再跑一遍预览同步链。W6b 实测同值重试后 generation 继续 +1，即一次相同设置的重试会带来：一次额外的选择/计数写入、一次额外的卡内偏好/选择持久化、一次完整的预览控制链（含 launcher 与 loader 重启路径）、以及 Still 钩子侧因 generation 变化而失效的表缓存。

分段耗时（qemu 用户态，仅表示比例关系，不是机身时间）：`ram-selection` 1–5 ms、`card-persist` 2–12 ms、`preview-sync` 21–26 ms；`lut-load.sh` 端到端 41–48 ms（W1/W2/W3，均在各闸门处提前退出）。可见控制事务里真正的等待在预览同步链，而不是选择写入。

**没有实现**去重：generation 是 UI/确认语义的一部分（面板与 `lut_engine status` 都读它），在缺少机身证据的情况下取消递增会改变“本次应用是否发生过”的可观测行为，属于本任务明令禁止的“用缩短等待/改语义假装提速”。可执行的下一步是实机测量同值重试的实际频率（例如连续按两次 OK 是否必然产生两次 generation），再决定是否让 `stage` 在“内容与当前选择完全一致”时跳过递增。

## 7. 命令与退出码

| 命令 | 结果 |
| --- | --- |
| `sh -n` 于 `lut-load.sh`、`smartfilter-live-preview.sh`、`smartfilter-preview.sh`、`lut-boot.sh`、`lut-panel.sh`、`lut-cycle.sh`、`lut-launch.sh`、`ram-stage.sh`、`panel-actions.sh` | 9/9 `SYNTAX_OK`，退出 0 |
| `scratch/pi-apply-return-build-engine.sh`（arm-linux-gnueabi-gcc，与 `build_metol.py` 同参数） | 修复前退出 1（上述 `-Werror` 错误）；修复后退出 0，产物 `candidate/lut_engine.arm` |
| `python tools/probe_lut_recovery_protocol.py --output-dir …/baseline-recovery` | 退出 0，11/11 契约通过 |
| `python tools/probe_lut_apply_return_window.py --output-dir …/window-run-3` | 退出 0，10/10 用例通过，harness rc=0 |

失败日志保留：`window-run-1/`、`window-run-2/` 是本夹具自身的三处缺陷（`need(FILE*)` 类型、`.state` 用 root 权限构造阻塞失败、`/perf2` 未挂独立 tmpfs 导致跨轮残留、以及漏拷真实 `lut-load.sh` 造成 `service_control` 提前返回 4）。它们的 `stdout.log`/`stderr.log` 原样保留，不删除。

## 8. 剩余与最小实机步骤

未验证（只有机身能给）：真实 20 s/30 s 时间尺度下的窗口、launcher 子进程保租约的实际时长、`lut-load.sh` 41–48 ms 的端侧折算、同值重试在 UI 上的实际发生率、预览偏好写卡失败后的重启行为。

最小实机步骤：

1. 选一款 LUT 应用后立即再按一次 OK（同值重试），采 `LUT_CONTROL phase=ram-selection|card-persist|preview-sync` 三段与 `NX_LUT_SELECTION` 的 generation，确认是否每次 +1。
2. 应用后立刻连按两次关闭（disable），观察是否出现 `LUT_OFF_FAILED preview stop incomplete` 与 guard 文件，确认窗口内第二次进入被 “preview control is running” 拒绝而不是卡住。
3. 拔卡（或只读卡）后应用 LUT，确认出现 `PERSIST-WARNING`、UI 不显示“已保存”，且取景器仍正常回到预览。
