# NX300M MOD 继续优化任务书（2026-11-29）

## 背景与当前基线

`v0.1.0-preview.13` 已解决休眠唤醒慢、exFAT 日志覆盖损坏目录项及 76 线程下的 `sig=42` 注桩失败问题。2026-11-29 真机实测日志（`fn-key.log`）确认：
- `lut_live_loader` 优选辅线程 `tid=270` 一次注桩成功（`exit=0`）；
- `smartfilter` 预览开启、`Hot transaction`（108 ms，`stop_windows=0`）、切回 `__off`（652 ms）与再次复用启用均零报错通过。

以下任务书按 **体感收益 / 风险隔离** 排序，聚焦尚存的真实性能瓶颈与长期稳定性问题。

> 2026-11-29 实施状态：P0/P1 代码与 P2 部署校验已完成，VM 回归通过；真机长测尚未执行，
> **未写卡**。逐项证据、产物 hash 与真机验收步骤见
> [`FIXES_OPTIMIZATION_2026-11-29.md`](FIXES_OPTIMIZATION_2026-11-29.md)。

---

## 任务 1（P0）：消除首次点选 LUT 的 2.3 秒准入哈希停顿

- **现状与实机证据**：
  - `fn-key.log#L819-L832` 显示首次确认 LUT 总耗时 **3482 ms**，其中 `Still control admission: full_hash` 占 **2287 ms**（对 `di-camera-app-nx300`、`libiq-fw-slpcam.so`、`libudd.so.3.1`、`libc-2.13.so` 做全量 SHA256）。
  - 当前仅在 `lut-boot.sh` 为 `smartfilter_loader`（8 个文件，前缀 `nx300m-sf-files`）做了无 `ptrace` 的 `admission-prewarm`，`lut_live_loader`（4 个文件，前缀 `nx300m-lut-files`）未预热，且两者算的是同一批文件却不共享缓存。
- **实施要求**：
  1. 为 `runtime/lut_live_loader.c` 增加只读 `admission-prewarm` 命令（与 `smartfilter_loader.c` 相同边界：在锁内只做 `target_open`/文件身份校验写 `/var/run` 缓存后直接返回，绝不调用 `attach_all` / `ptrace`）。
  2. 评估在 `runtime/smartfilter_admission_cache.h` 支持或对齐两者的只读共享身份缓存条目（或由 `lut-boot.sh` 在 `LUT=Off` 快退前、以及开预览预热时按需顺带触发 `lut_live_loader admission-prewarm`），避免相机同一进程对这 4 个 8MB+ ELF 重复算 SHA256。
- **验收标准**：
  - 首次开机（未手点预热）后直接按 `Fn` 选中任意 LUT：`Still control admission` 命中 `cached_file_identity`（< 100 ms），首次点选 LUT 总耗时从 ~3.5 s 降至 ~1.2 s 以内；
  - 预热路径在 `LUT=Off` 时仍 0 次 `ptrace attach`，不阻塞面板弹出和快门；
  - 保持现有文件身份过期/篡改检测、权限（0600/tmpfs/O_NOFOLLOW）与 QEMU VM 契约不弱化。

---

## 任务 2（P1）：缩减 `lut-load.sh` 外围唤醒/复用开销与重复 `__off` 停顿

- **现状与实机证据**：
  - `fn-key.log#L1111-L1115`：从 `__off` 重新启用 LUT 且 `mapping_reused=true` 时，原生准入 52 ms + stop window 117 ms 仅 169 ms，但 `lut-load.sh apply` 全程仍耗时 **1054 ms**（脚本层占近 885 ms）。
  - `fn-key.log#L1034-L1049`：预览已处于 `state=5`（`预览随 LUT 暂停`）时，若用户再次确认 `__off`，仍会进入 `smartfilter-preview.sh pause`，耗时 **484 ms** 并对相机执行一次 235 ms 全线程 `ptrace` 暂停。
- **实施要求**：
  1. 分解 `lut-load.sh` 在 `loader_runtime=/tmp/nx300m-mfw/runtime`（且映射已存在）时的时间开销（如冗余子进程、`journal` 锁/读取、兼容性复制、状态检查或 `restore-selection`），清理不必要的 fork 与阻塞等待。
  2. 在 `mfw-panel-actions.sh` / `smartfilter-live-preview.sh` 处理 `pause` 前，先检查轻量 `/var/run/nx300m-preview-backend` 与驻留状态（必要时走只读 `status`），确认预览适配器本就未启用/已卸载时直接幂等返回 0，避免无意义的 235 ms `ptrace` 停顿。
- **验收标准**：
  - `mapping_reused=true` 下 `lut-load.sh apply` 端到端耗时降至 ≤ 350 ms；
  - 已处于 `预览随 LUT 暂停` 后再次确认 `__off`，`pause` 不产生 `Target stop window`（0 ms `ptrace` 暂停）。

---

## 任务 3（P1）：实机连续拍摄与休眠唤醒长测 + 单次会话重建稳定性验证（“退化”前提已纠偏）

- **现状与缺口（2026-11-29 已纠偏）**：
  - `fn-key.log` 的 `"refresh_ms":[a,b]` 是**累计总毫秒 + 单次最大毫秒**，不是两次采样。`8 s → 57 s` 是同一进程反复重建的累计值；单次上限稳定在约 4,989 ms，仅一次 16,773 ms 峰值。**不存在“越用越慢的会话重建退化”**，因此不得据此盲改 `smartfilter_session.inc` / `ipcs_session.c`。
  - 2026-11-29 实机短测仅验证了面板交互，尚未采集 **休眠半按唤醒、开预览连拍 5–10 张、以及连续开关预览 ≥ 5 次** 的真机日志。
- **实施要求**：
  1. 先完成一轮实机对照采集（LUT 关 / LUT 开+预览关 / LUT 开+预览开 各连续拍摄 5–10 张 + 2 次休眠半按唤醒 + 5 次连续开关预览），记录快门时延、`Target stop window`、`refreshes`、`create_deferred` 与单次/累计重建时间曲线；解析 `refresh_ms` 时必须区分累计值与单次最大值。
  2. 只有在**单次**重建耗时或停窗随循环次数单调上升、且能排除累计字段误读时，才按 `smartfilter_session.inc` / `ipcs_session.c` 的上下文表、KDD/B2Y lease 或队列残留定位；否则保持现状。另在 VM 中用 10 轮 `enable-s2` ↔ `pause` 验证单次耗时恒定。
- **验收标准**：
  - 连续 5–10 轮 `enable-s2` ↔ `pause` 循环后，每次拓扑重建时间与停顿窗口保持稳定（无线性/指数爬坡）；
  - 真机连拍无明显附加快门延迟且 `refreshes` 与 `capture_settling` 行为正常。

---

## 任务 4（P2）：部署收敛与其余复用 loader 的统一重编

- **现状**：
  - 卡上开启 `IPCS_OPEN_DIAGNOSTIC` 时，主目录与 `ipcs-diagnostic/` 并存两套二进制，人工写卡易遗漏导致版本错配（本次已踩过一次）。
  - 其余复用 `runtime/live_loader_core.h` 的 loader（`cs_live_loader.c`、`lut_preview_loader.c`、`ipcm_preview_loader.c`、`settings_runtime.c`、`settings_animation.c`）尚未重新编译上线验证。
- **实施要求**：
  1. 在写卡部署工具中统一强制校验 `nx300m-mod/{bin,lib}` 与 `ipcs-diagnostic/{bin,lib}` 成对对齐（或默认关闭非调试卡的 `IPCS_OPEN_DIAGNOSTIC` 标记）。
  2. 为上述复用 `live_loader_core.h` 的辅助 loader 补全编译检查并同步更新必要线程选择调用，确认 `-Wall -Wextra -Werror` 与 `GLIBC_2.4` 要求全通。

---

## 全局边界约束

- 所有二进制改动严禁突破 `GLIBC <= 2.13` ABI、`-std=gnu99 -Wall -Wextra -Werror` 及只读 SHA/文件身份安全边界；
- 任何写卡操作前必须确保先删后移（避免 exFAT `rename()` 覆盖目录项损坏）并附 `chkdsk` 与全量 SHA256 校验；
- 每次改动后需同时跑通对应 ARM VM 测试与发布包校验脚本，区分 VM 验证与真机验证边界。
