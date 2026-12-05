# NX300M MOD preview.16 安装与升级

安装条件为 NX300M 1.15、已装 MFW，以及 FAT32 或 exFAT 存储卡。取卡前先关机。

## 下载哪个文件

| 用途 | Release 附件 |
| --- | --- |
| Windows 首装、升级、卸载、导出日志、管理 LUT | `NX300M-MOD-Windows-v0.1.0-preview.16.zip` |
| 已装 preview.15，用 PowerShell 升级 | `NX300M-MOD-Upgrade-v0.1.0-preview.16.zip` |
| 新卡首次安装，直接解压到卡 | `NX300M-MOD-SD-v0.1.0-preview.16.zip` |
| Android 手机安装 NXConnect | `NXConnect-NX300M-v0.23.1.apk` |

## 已有 preview.15，保留照片和配置

1. 关机，取卡并插入电脑读卡器。把 Windows ZIP **完整解压到电脑**，运行解压目录里的 `NX300M-MOD.exe`。
2. 选择相机卡盘符，点 **检查升级 → 升级 MOD**。工具会备份旧程序，写入后回读核验。照片、镜头列表、个人 LUT、收藏、分组、微调和预览偏好随原卡保留。
3. 完成后安全弹出 SD 卡，装回相机开机。
4. 需要保留旧程序时，安装器备份在解压目录的 `backups/`。有问题可在「诊断与日志」导出日志。

使用独立升级 ZIP 时，先解压到电脑，再在解压目录运行下列命令。把 `H:\` 换成实际卡盘符。

```powershell
powershell -ExecutionPolicy Bypass -File .\update-card.ps1 -CardPath H:\
```

从 `preview.15` 可直接升级。更早版本请先升级到 `preview.15`。

## 已装 MFW，新卡第一次装 MOD

- **Windows 图形安装**。把 Windows ZIP 解压到电脑，运行 `NX300M-MOD.exe`，选中卡盘符，点 **安装 MOD 到存储卡**。
- **手动安装**。把 SD ZIP 内容解压到卡的根目录，确保根目录直接能看到 `autoexec.sh`、`nx300m-mod/` 和 `nx300m-lens-debug/`。相机开机后通过原有的 MOD 快捷键进入菜单。

首装会放入运行文件和原创风格。Windows 安装器可通过「卸载 MOD」把本 MOD 的启动入口和目录移到卡内备份，照片仍留在原来的目录。

## 更新日志

- **新增半屏悬浮 LUT 实时预览**。在 **设置 → LUT 界面布局** 选择 **悬浮**，再打开 LUT 面板并开启预览。转拨盘或点选卡片时，可以直接在取景画面看滤镜效果。**全屏**为默认布局。按 **OK** 应用并回到取景，按 **Fn** 保存当前风格的微调。
- **打开即定位当前滤镜**。列表自动滚到当前风格并高亮。
- **相机设置**。设置列表铺满屏幕，选项在右侧浮层打开，选择和返回固定在底部。手机连接页调整了布局和配网二维码尺寸。
- **NXConnect 0.23.1**。首页改用机身矢量图，并关闭 Android 应用数据备份。

## Android 安装

下载签名 APK 后在 Android 手机上打开。使用同一签名的旧版可直接覆盖安装。相机端仍需单独安装 MOD。手机连接优先使用相机屏幕上显示的热点信息。
