# 当前进展与基线状态

这里汇总 **NX300M Mod / NXConnect** 当前版本（`v0.1.0-preview.15`）的实际可用度、核心机制与待上机测试项目，不保留过程流水账。

---

## 一、核心成果汇总

### 1. 机内拍照 LUT 与开机优化
- **D4 色彩管线与机内融合**：RAM Hook 直接对接原厂 `ipcs_3d_lut` 与 Update 入口，将 9³ 10-bit（4380 B）风格表送入原厂 ISP 编出机内 JPEG（RAW 不改动）；支持 `0–100%` 强度与 [B-9³ 机内双风格融合](LUT_IN_CAMERA_BLEND.md)。
- **共享准入证明缓存**：`lut_live_loader` 与 `smartfilter_loader` 共用 `/var/run/nx300m-admission-files.cache`（`schema=2`，`boot_id + 规范化路径 + stat64 + 预期 SHA-256` 命中，`flock(LOCK_EX)` 并发合并写入），同一启动内跳过重叠原厂 `.so`（约 6–11 MB）重复全量 SHA-256 读取，仍保留 `O_NOFOLLOW`、`load_maps`、代码段和 GOT 核验。
- **开机让路与低频诊断**：`lut-boot.sh` 与 `ram-stage.sh` 默认开启可回退的 `NX_BOOT_SERIALIZE=1`，后台预热和延迟网页资源复制在前景恢复期间主动让路；`NX_BOOT_DIAG=1` 只读采样开机期相机主线程 `state/wchan/syscall` 与 `videosrc/udd` 到 RAM，另提供默认关闭的 `BOOT_MILESTONE_SYNC` 可选刷盘开关。
- **ptrace 信号隔离**：在 `SIGTRAP|0x80` 停窗下暂存可恢复异步信号并在 `detach_all` 按 `SigCgt` 放行或拦截未捕获定时器信号，防止注入瞬时定时器信号误杀原厂进程。

### 2. SmartFilter 实时预览与无停窗热切换
- **帧边界热切换**：运行态采用 Mailbox seqlock + 消费端原子 CAS 清零（`runtime/smartfilter_ram.h`），预览开启后切 LUT 或调强度在帧边界无停窗生效（真机热切换 `hot-apply 24 ms`、`stop_windows=0`）。
- **直通 `--sync` 与 `0400` 诊断同步**：RAM 环境下合并执行一次原生 `--sync`；`smartfilter-probe-launcher` 修复了同步只读 `0400` 诊断资产时权限报错的问题；`pause` 与 `关闭 LUT` 路径支持幂等快退。
- **exFAT 抗损坏写入**：所有 SD 卡日志轮转与偏好写盘均采用“写临时文件 → `rm -f` 原文件 → `mv` 改名”，避开原厂 exFAT 驱动就地覆盖重命名导致目录项交叉损坏的坑。

### 3. 无线高速取景、相册与 NXConnect
- **NV12 直出硬件 MJPEG 流**：`nx-remote-controller` 提供 `/liveview.mjpg`，直接把相机 `/var/run/nx300m-lcd-video-0.yuv` NV12 平面送进 `libjpeg.so.8` 硬编码长连接流，网页端将其作为底图层置于透明 X11 OSD `<canvas>` 之下；ARM VM 实测流量仅为旧未压缩 RGBA 方案的 `0.8%–2.0%`，CPU 降为 `23%–55%`。
- **NXConnect Android（源码 `0.22.0 / 90`）**：已完成 One UI 8.5/9 界面重做、WLAN/NFC 配对发现、Basic Auth 凭据绑定、RAW+JPEG 配对浏览下载、Quick Share 加密发图、镜头 EXIF 回写和手机本地 `.cube` 管理库。

---

## 二、当前实测与待验证清单

| 模块范围 | 当前状态 | 详细说明 |
| --- | --- | --- |
| **安装包、无损升级与工具链** | **已验证** | Windows `NX300M-MOD.exe`、SD 包与升级脚本全面通过 `preview.8`~`preview.14` 升级/备份/卸载测试；全部 ARM ELF 兼容 `GLIBC_2.4`（低于固件 `2.13`）。 |
| **拍照 LUT、预览热切换与 `0400` 同步** | **实机已确认** | 真机已完成 `SigCgt`、`0400` 同步、`hot-apply 24 ms / stop_windows=0` 热切换、面板交互及 exFAT 安全写入验证。 |
| **共享准入缓存、开机诊断与让路闸门** | **单测与 4 项 ARM VM 全绿，实卡待测** | `preview.15` 已过 9 项正/负向/并发缓存单测、脚本门禁、部署/collector 单测与 `lifecycle`/`hot-swap`/`sync-reject`/`lut-off` ARM VM；实卡冷启耗时缩减幅度、真机 `lut-boot-diag.log` 与 `BOOT_MILESTONE_SYNC` 成本待实卡确认。 |
| **连拍细节 / 网页实流 / 手动镜头消绿** | **待长测 / 开发中** | 开预览连拍与半按快门长测、`45/60 fps` 实测、真机浏览器 `/liveview.mjpg` 叠加待进一步收集实拍；手动镜头 PP 偏绿修复和电子镜头通信仍在深入，手机端 LibRaw 暂为 8-bit 管线。 |
