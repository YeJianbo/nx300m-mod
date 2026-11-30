# 当前进展与工程结论

本项目为三星 NX300M（固件 1.15 + MFW）与 Android 客户端 **NXConnect** 的运行时功能扩展，包含机内 3D LUT、SmartFilter 实时取景、无线高速取景与遥控相册服务。开发过程草稿不放入公开文档，本文仅汇总当前代码基线结论与验证边界。

## 核心结论

### 1. 机内拍照 LUT 与熔断安全
- **D4 表与强度/融合**：通过 RAM Hook 挂接原厂 `ipcs_3d_lut` / Update 入口，将 9³ 10-bit（4380 B）表交给原厂 ISP 编码，支持 0–100% 强度平滑、0% 原始指针透传以及 B-9³ 机内双风格融合（[LUT_IN_CAMERA_BLEND.md](LUT_IN_CAMERA_BLEND.md)）。`nx-blend-*` 融合结果已支持目录登记与跨重启恢复，不再退回主源。
- **跨 Loader 共享准入证明缓存与串行预热**：`lut_live_loader` 与 `smartfilter_loader` 共用 `/var/run/nx300m-admission-files.cache`（`schema=2`，按 `boot_id + canonical_path + stat64 + expected_sha` 命中，持 `flock(LOCK_EX)` 并发合并写入，`target_pid/start` 与 `producer` 仅作审计），省略重复全量 ELF SHA-256（VM 实测跨进程跳过 ~6.2 MB / ~11.2 MB），仍保留每次打开、`fstat64`、`load_maps`、代码段和 GOT 校验；[lut-boot.sh](../mod/deployment/mfw/lut-boot.sh) 与 [ram-stage.sh](../mod/deployment/mfw/ram-stage.sh) 默认启用可回退的 `NX_BOOT_SERIALIZE=1` 让路闸门，避免冷启动单核抢占。
- **冷启主线程只读诊断与可选里程碑刷盘**：[lut-boot.sh](../mod/deployment/mfw/lut-boot.sh) 在关键阶段以低频只读方式记录相机主线程 `state/wchan/syscall` 与 `videosrc/udd` 计数（`NX_BOOT_DIAG=1`），不改变 `liveview-ready` 阈值；`NX_BOOT_MILESTONE_SYNC=1` / `BOOT_MILESTONE_SYNC`（默认关闭）支持在少数开机里程碑触发安全 `sync`。
- **ptrace 稳定性保障**：[live_loader_core.h](../runtime/live_loader_core.h) 通过 `/proc/<pid>/task` `openat` 快照优选干净辅线程运行远程系统调用，在 `SIGTRAP|0x80` 等待窗口内暂存并无损重放可暂缓异步信号（避免 `sig=42` 抢占失败），并在 `detach_all` 阶段结合 `SigCgt` 掩码拦截未捕获定时器信号，防止 `SIG_DFL` 误杀相机主进程。

### 2. SmartFilter 实时取景与无停窗热切换
- **无停窗热切换**：运行态采用 Mailbox seqlock 快照 + 消费端原子 CAS 清零 `seq`（[smartfilter_ram.h](../runtime/smartfilter_ram.h)），在已开启预览下切换滤镜/强度直接经内存邮箱于帧边界生效，不暂停相机线程。
- **原生 `--sync` 快路径与 `0400` 诊断同步**：`lut_engine` 与 `smartfilter-preview.sh sync` 在 RAM 环境下直接合并执行一次原生 `--sync`（复用已逐字节校验的私有 job 与表复制）；[smartfilter-probe-launcher.c](../mod/deployment/mfw/smartfilter-probe-launcher.c) 在同步只读 `0400` 诊断资产前先置可写后写回并还原只读权限，修复重启重同步覆盖失败；`pause` 与 `LUT=Off` 路径支持幂等快退。
- **休眠/存储可靠性**：RAM staging 通过只读 stat 快照免除唤醒重复校验；exFAT 卡端日志轮转与偏好保存均采用“写临时文件 → 先 `rm -f` → `mv`”，规避原厂 exFAT 驱动覆盖重命名造成的重复目录项损坏。

### 3. 无线服务、高速实时取景与 NXConnect
- **NV12 MJPEG 取景流**：`nx-remote-controller` 新增 `/liveview.mjpg`（`multipart/x-mixed-replace` 长连接），直接将 `/var/run/nx300m-lcd-video-0.yuv` NV12 平面送入 `libjpeg.so.8`（`raw_data_in` 免软件转色，支持 2×2 降采样与发送队列防积压），网页端将 `` 置于透明 X11 OSD `<canvas>` 下叠加。QEMU ARM VM 200 帧压测显示传输字节降至原未压缩 `/osd` RGBA 块的 **0.8%–2.0%**、CPU 占用降至 **23%–55%**。
- **NXConnect（源码 `0.22.0 / 90`）**：支持 One UI 风格界面、WLAN/NFC 服务发现、Basic Auth 凭据主机绑定（`CameraAuthBinder`）、RAW＋JPEG 相册浏览/下载/Quick Share 加密传图、镜头元数据写入，以及手机端 `.cube` 导入管理与上传。

## 当前验证状态与边界

| 范围 | 当前结论 | 说明 |
|---|---|---|
| **打包、安装器与基础运行** | **已验证** | Windows 安装器、SD 包与无损升级支持 `preview.8`–`preview.14` 基线（含回退与个人数据保留）；全部重编 ARM ELF 符号需求为 `GLIBC_2.4`（低于目标固件 `2.13`）。 |
| **机内 LUT、热切换与 `0400` 同步** | **实机与 VM 均已确认** | 真机实拍与日志已验证 `SigCgt`、`CAS`、`0400` 诊断资产同步、预览热切换（`hot-apply 24 ms`、`stop_windows=0`）与 exFAT 修复有效。 |
| **共享准入缓存、开机诊断与让路闸门** | **本地单测与 4 项 ARM VM 全绿，实卡待测** | `preview.15` 已完成 9 项跨进程/负向/并发缓存单测、脚本契约测试、部署/collector 单测与 `lifecycle`/`hot-swap`/`sync-reject`/`lut-off` ARM VM 回归；实卡冷启耗时缩短幅度、真机主线程 `lut-boot-diag.log` 与 `BOOT_MILESTONE_SYNC` 刷盘成本待写卡实测。 |
| **其他长期实拍与研究项** | **实机待测 / 研究中** | 开预览连拍与半按快门唤醒、`45/60 fps` 实测帧间隔、真机浏览器 `/liveview.mjpg` 叠加；手动镜头 PP 泛绿校正与电子镜头更新链仍在定位，手机端 LibRaw 当前使用 8-bit 管线。 |
