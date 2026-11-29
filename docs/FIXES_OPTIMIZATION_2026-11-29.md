# 2026-11-29 优化任务实施记录

对应 `docs/OPTIMIZATION_ROADMAP_2026-11-29.md`。本轮完成 P0/P1 代码修正与 P2 部署收敛；
真机长测未执行，**未写卡**。以下 ARM 数据全部来自隔离 VM（fixture camera / 合成 UDD），
不代表实体 LCD FPS、实体快门或 RAW/SRW 结果。

## 0. 任务书前提纠偏（再次确认）

`fn-key.log` 的 `"refresh_ms":[a,b]` 是 **累计总毫秒 + 单次最大毫秒**，不是两次采样。
`8 s → 57 s` 是同一进程反复重建的累计值；单次最大值稳定在约 4,989 ms，仅一次 16,773 ms
峰值。**不存在“越用越慢的会话重建退化”**。任务书任务 3 已同步改写：只有单次耗时/停窗
随循环单调上升且排除累计字段误读时，才允许修改 `smartfilter_session.inc` / `ipcs_session.c`。
本轮没有据此盲改会话重建代码。

## 1. P0：LUT 首次点选准入预热

### 1.1 代码

- `runtime/lut_live_loader.c`
  - 新增 `admission-prewarm --pid PID [--fixture]`。
  - 只执行：`task_identity` → `admission_cache_begin` → `/proc/pid/exe` 身份校验 →
    `load_maps` → stock app/IQ/UDD/libc 的 `admission_file_hash` / ELF 结构校验 →
    `admission_cache_save`。
  - 在 `attach_all()` 之前返回；不 fork supervisor、不读 `/proc/pid/mem`、不写槽位/状态文件。
  - 相机 stock 库尚未进入 maps 时返回 75，供 boot 后台重试；其他失败返回 3。
  - 保留原来的缓存键（`pid + starttime + boot_id + build + fixture`）、0600、
    `/var/run` tmpfs、O_NOFOLLOW 与 temp+rename 语义。
- `mod/deployment/mfw/lut-boot.sh`
  - 在 Off 快退和相机 readiness 等待之前启动后台 LUT 预热；使用 `/proc/*/comm` 先筛
    `di-camera-app-n`，再 readlink 确认 `/usr/bin/di-camera-app-nx300`。
  - `nice -n 19`，仅生产 fixture=0；成功写 RAM 标记
    `$state/lut-admission-prewarmed`；库未映射（75）每秒重试，最多 60 次；真实失败不写标记，
    下次唤醒重试。
  - 相机扫描与 `lut-load.sh` 一致：`comm` 先按 `di-camera-app*` 放宽，再由
    `/proc/pid/exe` 精确匹配 `di-camera-app-nx300`。
  - LUT 与 SmartFilter 两份预热通过 `$state/admission-prewarm.lock` 串行化实际哈希段，
    避免冷启动时在单相机 CPU 上并发读取同一批 stock ELF/库。两者缓存前缀/槽位仍独立
    （LUT 4 槽、SF 8 槽，且 build 键不同）；合并缓存需要同时改两套 cache ABI，本轮不做。
  - 不写卡日志，不阻塞面板/快门。

### 1.2 VM 证据

`outputs/performance/lut-off-prewarm-20261129c/report.json`：

```json
{
  "passed": true,
  "admission_prewarm_no_attach": true,
  "admission_prewarm_vm_ms": 620,
  "apply_reused_prewarmed_identity": true
}
```

- 预热日志为 `Still control admission prewarm: full_hash ...; no attach`；
- 预热后 `mutate` 日志为 `Still control admission: cached_file_identity`；
- 预热没有生成 `nx300m-lut-worker-*.log`，目标 `TracerPid` 为 0。
- VM 的 620 ms 是 QEMU 时间；真机目标仍是 < 100 ms 准入、首次点选 ≤ ~1.2 s。

## 2. P1：脚本外围开销与 pause 幂等

### 2.1 `lut-load.sh` 相机扫描

原实现遍历 `/proc/[0-9]*/exe`，对每个进程执行一次 `readlink`；相机上约 68 个进程，
这是 `mapping_reused=true` 时脚本层 ~885 ms 的主要嫌疑。现改为：

1. 遍历 `/proc/[0-9]*`，用 shell 内建 `read` 读 `comm`；
2. 仅对 `di-camera-app*`（fixture 模式 `smartfilter_fix*`）候选执行 `readlink`；
3. 仍以 `/usr/bin/di-camera-app-nx300` 或 `/usr/bin/smartfilter_fixture.arm` 作为身份门禁。

同时新增 journal 阶段行：`script-begin`、`identity-end`、`runtime-ready`、`loader`、`done`，
用于真机直接计算各阶段耗时。真机 ≤350 ms 目标尚未验证。

### 2.2 `smartfilter-live-preview.sh` pause 幂等

在第一次读取 `/var/run/nx300m-preview-backend` 后增加快路径：

- 仅当 `command=pause`、backend 标记不存在、且无 `.uncertain` guard 时进入；
- 先获取同一个 `/tmp/nx300m-smartfilter-preview.lock`，重新读取 marker/guard；
- 二次确认已暂停后输出 `LUT_PREVIEW_PAUSED already=1` 并返回 0；
- 不启动 identity scanner、不创建私有 job、不执行 loader，因此没有
  `Target stop window` / ptrace 全线程暂停；
- marker 或 guard 在锁内出现时释放锁并走原有完整 stop/restore 路径。

### 2.3 VM 证据

- 2 轮：`outputs/performance/lut-off-prewarm-20261129c/report.json`
  - `pause_already_stopped_no_loader=true`；
  - `still_stop_windows_vm_ms=[32,32]`；
  - 幂等 pause 260 ms 是 QEMU shell 启动/前置检查时间，日志中无 identity/loader/停窗。
- 10 轮：`outputs/performance/lut-stability-20261129/report.json`
  - `cycles=10`、`passed=true`；
  - `still_stop_windows_vm_ms=[34,36,32,32,29,29,33,31,31,34]`，无爬坡；
  - `pause_already_stopped_vm_ms=[260,260,260,270,240,250,260,250,260,260]`；
  - `session_references_balanced=true`，最终 `TracerPid=0`。

## 3. P2：部署收敛与统一重编

### 3.1 生产/诊断配对

- `tools/prepare_ipcs_diagnostic_card.py`
  - 同一份 ARM 已测字节同时打包到
    `nx300m-mod/{bin,lib}` 与 `nx300m-mod/ipcs-diagnostic/{bin,lib}`；
  - 写卡前断言两套
    `bin/smartfilter_loader.arm`、`bin/smartfilter_probe_launcher.arm`、
    `lib/smartfilter_ram.bin` 逐字节相同；
  - 写卡后再次校验卡上两套字节与 package 一致，且不改变 `autoexec.sh`。
- `tools/deploy_smartfilter_card.py`
  - 写卡前若卡上存在 `ipcs-diagnostic` 对应文件，则要求其与本次生产候选逐字节一致；
    不一致直接拒绝写入，避免再次出现 2026-11-29 09:49 的旧诊断 blob
    （build 578,882,475）与生产 loader（build 3,764,882,799）混用。

### 3.2 统一重编（`live_loader_core.h` 复用者）

`runtime/live_loader_core.h` 的 `wait_for_liveview` 增加 `__attribute__((unused))`，
使不复用该函数的 loader 也能在严格 `-Werror` 下编译，不改变调用者行为。全部使用
`-std=gnu99 -O2 -Wall -Wextra -Werror`（部分脚本保留既有的
`-Wno-unused-function` 等窄豁免）并验证 ELF 版本需求：

| 产物 | SHA-256 前 16 | GLIBC 需求 |
| --- | --- | --- |
| `cs_live_loader.arm` | `73d22f1432f010da` | `GLIBC_2.4` |
| `lut_live_loader.arm` | `0bf61d1456773ec9` | `GLIBC_2.4` |
| `lut_preview_loader.arm` | `e3e350beddbdd60c` | `GLIBC_2.4` |
| `ipcm_preview_loader.arm` | `4e96c977c6885953` | `GLIBC_2.4` |
| `settings_runtime.arm` | `4104cea22d460b41` | `GLIBC_2.4` |
| `settings_animation.arm` | `db42757a5576b053` | `GLIBC_2.4` |

`build_settings_runtime.py` / `build_settings_animation.py` 本轮补上了构建期 GLIBC 上限检查，
失败则拒绝产出。ABI7 `smartfilter_loader.arm` 仍为 `1d4b5f28…`、blob 仍为 `87646888…`
（build 3,764,882,799）；ABI4 loader 重建为 `97b0d478…`。

## 4. 构建与回归

| 检查 | 结果 |
| --- | --- |
| `build_lut_live_loader.py` | exit 0，`0bf61d14…` |
| `build_cs_live_loader.py` / `build_lut_preview.py` / `build_ipcm_preview.py` | exit 0 |
| `build_settings_runtime.py` / `build_settings_animation.py` | exit 0 |
| `build_smartfilter_preview.py --session`（ABI7） | exit 0，loader/blob 未变 |
| `build_smartfilter_preview.py`（ABI4） | exit 0 |
| `probe_lut_preview_vm.py` | `passed=true`，原厂 execute/vtable/字节一致性/restore |
| `probe_settings_runtime_vm.py --output-dir …/arm-vm-20261129-final` | `passed=true`，14 项安装/回滚/电源键检查；`loader_sha256=4104cea2…` 与当前产物一致 |
| `probe_lut_live_loader_vm.py` | `passed=true`，26 项热路径/恢复检查 |
| `probe_lut_hot_swap_vm.py --output-dir outputs/performance/hot-swap-20261129` | `passed=true`，26 checks |
| `probe_lut_off_vm.py`（2 轮，预热/pause 幂等） | `passed=true` |
| `probe_lut_off_vm.py`（`NX_LUT_OFF_CYCLES=10`） | `passed=true`，10 轮停窗稳定 |
| `probe_lut_lifecycle_vm.py` | `passed=true`，LUT Off/偏好保留/恢复 |
| `test_diagnostics_bundle_vm.py` | `passed=true`，journal 阶段行与导出正常 |
| `test_boot_chain_20261128.sh` | ALL PASS（rotation / Off 快退 / RAM staging） |
| `test_smartfilter_deploy_checks.py` | 41/41 OK |
| `build_lut_mod.py` | exit 0，68 looks / 260 files |

辅助 loader 的功能 VM 覆盖：`lut_preview_loader` 与 `settings_runtime` 已实跑通过；
`cs_live_loader` 的 `probe_manual_lens_cs_ram_vm.py` 需要 `work/stock-1.15/rootfs.tar`，
当前工作区只有 `nx300m.bin`/`extracted`，无法执行；`ipcm_preview_loader` 的
`probe_ipcm_preview_vm.py` 需要缺失的 profile/legacy-profile 夹具；`settings_animation`
在仓库中没有独立功能 VM 入口，本轮只能完成严格重编与 GLIBC 门禁。以上均为既有测试
基础设施缺口，不是本轮二进制回归失败。

注意：这些 ARM loader 采用一步式 GCC 链接，链接器会把随机临时对象名写进 `.symtab`，
同一源码两次构建的 SHA-256 可能不同。因此 VM 报告必须与实际待部署文件同一次生成；
不能用旧报告校验后来重编的文件。`settings_runtime` 的最终报告已按当前
`4104cea2…` 产物重跑并核对 `loader_sha256`。

`tools/test_first_install_fixture.py` 依赖的
`outputs/deployment/smartfilter-session/preview-navigation-vm/report.json` 当前不在工作区，
本轮无法执行；这是既有证据缺失，不是本轮改动引入的失败。

## 5. 尚未完成的真机项

未写卡。需要在明确授权后部署下列文件并做真机验收：

- `nx300m-mod/bin/lut_live_loader.arm`（`0bf61d14…`）
- `nx300m-mod/lut-boot.sh`（`84e37ca3…`）
- `nx300m-mod/lut-load.sh`（`184b0ee5…`）
- `nx300m-mod/smartfilter-preview.sh`（`b797cbcd…`，仍必须来自 live 源）
- 若使用诊断路径，`nx300m-mod/{bin,lib}` 与 `ipcs-diagnostic/{bin,lib}` 必须同 build。

真机验收点：

1. LUT=Off 冷启动/唤醒：`lut-boot.sh` 后台预热后，首次点选日志应为
   `Still control admission: cached_file_identity`，无 `Target stop window`，无 worker 日志。
2. `mapping_reused=true` 再选 LUT：看 journal 的 `script-begin → identity-end →
   runtime-ready → loader → done`，目标端到端 ≤350 ms。
3. 预览已暂停时再次 `__off`：应输出 `LUT_PREVIEW_PAUSED already=1`，无 `SF_STAGE ...
   stage=identity`、无 `Target stop window`。
4. 连续拍摄 5–10 张、2 次休眠半按唤醒、5 次预览开关：记录快门时延、单次
   `refresh_ms` 最大值（不要把累计值当单次）与 `create_deferred`；若单次值不随循环上升，
   不得据此改会话重建代码。
