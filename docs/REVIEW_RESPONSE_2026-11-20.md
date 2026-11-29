# 外部审查响应（2026-11-20）

两份外部审查的逐条核实结论。修复全部在主机可验证的范围内完成；相机驻留代码（Mailbox）的修复需要 VM 轮，见 §3。

## 1. Preview.12 外部审查的 P1：Mailbox 并发竞态 —— 成立，需 VM 轮修复

用当前源码逐行核实（`runtime/smartfilter_ram.c` / `runtime/smartfilter_loader.c`）：

- **撕读窗口真实存在**。消费者 `mail_consume`（smartfilter_ram.c）读 seq → 校验和 → 拷贝到 config → release 发布代数。生产者（loader hot_transaction L589-605）允许覆写一条仍 armed 的请求：rc 76 pending（预算内帧边界未安全）之后再次 tap，skip 条件（L582）要求 `!live.mail.seq` 不成立 → 走覆写。覆写的 poke 与消费者拷贝之间无互斥；校验和先于拷贝，保护不了拷贝阶段。
- **触发前提收窄**：单生产者（engine 锁 + 预览租约串行）使覆写只发生在"上一请求 pending + 用户快速重选"时；窗口是帧线程拷贝的微秒级。概率低但非零，且后果是撕裂的 look 表被应用。
- **过期复活**：完整事务入口清零 mail.seq（loader L919-921），回滚路径恢复快照值（L978-980）。单次重试场景下 `generation!=c->generation` 的相等守卫能拦住（armed 代数 == 新提交代数 → 拒绝）；多次重试使 armed 代数低于新提交代数时守卫失效。可达性需要具体代数序列，未定案。
- **修复设计**（下一 VM 轮执行，本轮不动驻留代码）：
  1. 消费者 seqlock：`mail_consume` 改为整 Mailbox 快照 → 校验快照 → 提交前 `memcmp(snap,m,…)` 复读校验 → 失配有界重试。不加字段、不改 ABI、生产者不变。
  2. 完整事务恢复 armed seq 前加守卫：仅当恢复代数 > cfg->generation 才恢复，否则丢弃。
  3. 压力测试进 VM 夹具：armed 期间反复覆写 + 断言提交内容始终等于某一次完整发布。
- **审查其余各项**：鉴权默认关闭（按指示不管）；45/60 fps 与 UI 帧率区分（测量纪律，无代码动作）；RAW 显影精度（本轮未涉及）；120s+300s 等待上限（设计内，已披露）。

## 2. 2026-11-20 代码审查（12 文件）——6 缺陷全部确认并修复

| # | 缺陷 | 判定 | 处置 |
| --- | --- | --- | --- |
| 1 | deferred worker 混用旧 staged / 无去重 | 成立 | pending 写统一用拿锁后重读的最新 generation；worker 加 `/var/run/nx300m-lut-deferred-sync.lock` 非阻塞单例；expired 写前读 pending，仅 staged≥记录值才覆盖 |
| 2 | blend 接受 nx-blend-*/nx-tune-* 源 → 恢复卡死 | 成立（nx_lut_id_valid 放行这些前缀） | `nx_blend_cache` 入口显式拒绝（rc 2），nx-tune- 前缀一并拒绝（同一恢复卡死模式）；probe 加 `nested-blend-rejected` 回归用例 |
| 3 | remote 长驻进程 fork 僵尸 + fd 泄漏 | 成立（本轮 remote 重编使 11-19 延迟同步代码首次进入 remote） | boot worker 与 deferred_sync_start 改 double-fork（父进程 waitpid 中间进程）；sync 子进程 exec 前按 /proc/self/fd 清扫 fd>2 |
| 4 | autoexec 末行日志吞退出码 | 成立 | 日志先行（含 rc= 字段），`exit "$wifi_service_rc"` 显式传播；轮转失败分支清理 .rotating 残留 |
| 5 | blend cache 32 位 stat 溢出风险 | 成立（与 tune cache/choice store 的 stat64 约定不一致） | 改 `struct stat64` + 架构分叉 lstat 包装 `nx_blend_lstat`（ARM 走 __lxstat64(3)，宿主走 lstat——宿主上 version-3 ABI 无效，第一版转换曾在宿主夹具暴露 rc4，已修） |
| 6 | panel-actions 单传 SOURCE_ROOT + fd 6 泄漏 | 成立 | engine 调用点补算 `NX300M_MOD_SOURCE_ID`（继承优先、缺失才 stat）；sync-preview 与 script 子进程加 `6>&-`；删除 inert 的 NX300M_LUT_ENGINE_OWNS_LOCK |

次要项同步落地：lut-cycle.sh 识别 `nx-blend-*`（读 blend.txt `a=`）、rc=6 视为成功（已 stage、预览延迟）、trap 覆盖 `$keys.favorites`；lut_engine.c blend 在 rc=6 时仍打印回执与 journal；lut_engine.c 删除与共享头重复的 `camera_pid_scan`（改用 `nx_lut_camera_pid_scan`）；lut-panel.sh 对 `NXUI_LOCK_TAG` 加白名单（空/-flash）。

probe 补 1 用例后 **25/25**；P0 夹具 **13/13**（autoexec 退出码语义变化已反映到夹具期望）；全部脚本 sh -n/dash -n 通过。

未立即采纳（记录在案）：probe 补 evict/LRU 用例（需 25+ blend 目录与 mtime 操控，价值低）；panel-actions 巨型 case 的拆分（结构债，见结构评审）。

## 3. 需要实机/VM 轮的事项清单

1. P2-2 admission 缓存键诊断（实机一分钟探针）。
2. 实机验收总清单（终验报告"下一步"）。

## 4. Mailbox P1 修复落地记录（2026-11-20 10:20–10:40）

**消费者 seqlock 已实现**（`runtime/smartfilter_ram.c::mail_consume`）：快照 body → 校验 seq 未变 → 逐字节复读比对 → 只提交校验过的快照；失配视为丢竞态，下个帧边界重试（上限 4 次）。不加字段、不改 ABI、生产者不动。提交改用 `snap` 而非 `m`，关闭"校验后又读到新值"的窗口。

验证：`tools/probe_lut_hot_swap_vm.py` **26/26 checks、passed=true**（H1–H7、B1–B5 全绿，`h2_hot_ms=250`），证据 `outputs/performance/hot-swap-seqlock-20261120-verify/report.json`。

**完整事务恢复守卫：经复核判定不需要。** `smartfilter_loader.c` L978-980 只在 `rc != 0`（事务失败回滚）时执行，恢复的是进入事务前的 armed 快照；此时 `cfg` 也被回滚到 `prior_cfg`，两者代数一致，不存在"恢复更老 armed 到更新 cfg"的状态。原先担心的场景不成立。

**打包受阻（非本次代码问题）**：`package_smartfilter_preview.py` 需要 `ram-vm` 报告，而该夹具在 `original-mode` 就失败。A/B 对照（临时回退 seqlock 重建）证明**同样失败**，属既存夹具/QEMU 问题。因此本轮 `smartfilter_ram.bin` 未打包，详见 `docs/DEPLOY_READY_2026-11-20.md`。

顺带修复：两个 smartfilter 探针的 `call()` 不接受 `vm_timeout=`（`TypeError`），已补。
