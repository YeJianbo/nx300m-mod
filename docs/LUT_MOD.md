# 相机端加载器与双链架构

MOD 不改相机 rootfs、内核或分区，所有控制都在 `/tmp/nx300m-mfw` 内存盘里通过运行中的 `di-camera-app-nx300` 注入 RAM 代码实现。

---

## 一、两条核心链路

```text
1. 成片拍照链（lut_live_loader.arm + lut_ram_blob.bin）
   挂接 libiq Update 虚表项 + ipcs_3d_lut GOT 槽 → 拍照写表前换成卡内 9³ D4 表

2. 取景实时预览链（smartfilter_loader.arm + smartfilter_ram.bin, ABI7 Session）
   复用原厂 SmartFilter 异步 YCC 帧处理 → RAM Mailbox 在帧边界热换表（无停窗）
```

两个加载器共享同一套底层安全检查（`runtime/live_loader_core.h`）：

- **纯系统调用远程映射**：暂停目标进程并核对线程身份与 `/proc/<pid>/maps` 后，借用已核验的原厂 `libc` `svc` 执行 `mmap2`、`cacheflush`、`mprotect`，不调用目标进程的 `dlopen` / `malloc`，避免死锁。
- **异步信号隔离**：等待 `SIGTRAP|0x80` 时暂存并按原生 `SigCgt` 重放异步信号（避免 `sig=42` 等内部定时器误杀相机主进程）。
- **两套分支表分开缓存**：原厂成片拍照会有「静态组合表 (`table-stock3d.d4lut`)」与「动态分支 (`table.d4lut`)」两路；0% 强度时直接把原厂指针透传出去。

---

## 二、开机预热与共享准入缓存

早期如果开机没做预处理，第一次点选 LUT 或开预览时要对 `di-camera-app-nx300` 及 7–8 个原厂库重新算一遍 SHA-256，导致首次操作卡顿约 2 秒。

现在两个加载器共同使用一份内存里的只读文件校验证明缓存（`runtime/smartfilter_admission_cache.h`）：

- **共享缓存路径**：`/var/run/nx300m-admission-files.cache`（`schema=2`，测试夹具严格隔离在 `.fixture.cache`）。
- **命中键**：`boot_id + 规范化路径 + stat64(dev/ino/mode/size/mtime/ctime) + 预期 SHA-256`。只要在同一启动周期内且文件未改动，`lut_live_loader` 与 `smartfilter_loader` 对重叠库直接命中，跳过全量 SHA-256 读取。
- **不放松安全门禁**：就算命中文件哈希缓存，每次准入仍会重新 `open(O_NOFOLLOW)`、`fstat64`、`load_maps`、逐项核对函数字节与 GOT 槽；多个 loader 并发写入时持 `flock(LOCK_EX)` 重新读盘去重合并并原子 `rename`。
- **冷启让路与诊断**：[lut-boot.sh](../mod/deployment/mfw/lut-boot.sh) 与 [ram-stage.sh](../mod/deployment/mfw/ram-stage.sh) 默认启用 `NX_BOOT_SERIALIZE=1`，后台预热和延迟资源加载会在前景恢复期间主动让路；`NX_BOOT_DIAG=1` 在关键节点只读采样主线程 `state/wchan/syscall` 到 `$state/lut-boot-diag.log`。

---

## 三、手动命令行调试（机身 Shell）

如果你通过 Telnet 连上了正在运行的主机，可以手动查看状态或接管加载（仅在普通取景、没有拍照和传输时执行）：

```sh
# 查看成片 Hook 与安装状态（只读，不修改内存）
/bin/sh /mnt/mmc/nx300m-mod/lut-load.sh status

# 安装或恢复成片 Hook
/bin/sh /mnt/mmc/nx300m-mod/lut-load.sh apply
/bin/sh /mnt/mmc/nx300m-mod/lut-load.sh restore

# 切风格、调整强度或关闭 LUT 选择（请通过 RAM 运行目录内的 engine）
export NX300M_MOD_ROOT=/mnt/mmc/nx300m-mod
/tmp/nx300m-mfw/runtime/bin/lut_engine.arm apply nx300-hard-mono 80
/tmp/nx300m-mfw/runtime/bin/lut_engine.arm stock

# 控制 SmartFilter 取景预览（ABI7 Session）
/bin/sh /mnt/mmc/nx300m-mod/smartfilter-preview.sh enable-s2
/bin/sh /mnt/mmc/nx300m-mod/smartfilter-preview.sh pause
```

- `stock` 只把选择还原回原厂表，不卸载 RAM Hook；`restore` 会在原厂在途调用排空后把虚表和 GOT 指针还回原厂，期间不会卸载可执行映射避免野指针崩溃。
- `lut-boot.sh` 调试开关：设为 `NX_BOOT_SERIALIZE=0` 可关闭开机让路恢复全并发；存在 `BOOT_MILESTONE_SYNC` 标记或 `NX_BOOT_MILESTONE_SYNC=1` 时会在离散里程碑点加 `sync` 刷盘（默认关闭）。
