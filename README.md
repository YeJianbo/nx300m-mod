<div align="center">

简体中文 · [使用指南](docs/USER_GUIDE.md) · [技术架构](docs/ARCHITECTURE.md) · [NXConnect](docs/NXCONNECT.md) · [更新日志](mod/nxconnect/CHANGELOG.md)

<p align="center">
  <img src="docs/assets/logo.png" width="128" alt="NX300M Mod Logo" />
</p>

<h1>NX300M Mod &amp; NXConnect</h1>

<p align="center">
  <strong>📷 机内 3D LUT · Wi-Fi 实时取景 · 无线遥控 · 手机显影 · Windows 工作台</strong>
</p>

<p align="center">
  📥 <a href="https://github.com/YeJianbo/nx300m-mod/releases"><strong>下载最新版</strong></a>
  &nbsp;·&nbsp;
  📱 <!-- nxconnect-apk-shortcut:start --><a href="https://github.com/YeJianbo/nx300m-mod/releases/download/v0.1.0-preview.17/NXConnect-NX300M-v0.23.2.apk"><strong>安卓 APK</strong></a><!-- nxconnect-apk-shortcut:end -->
  &nbsp;·&nbsp;
  📖 <a href="docs/INSTALL.md"><strong>安装与升级</strong></a>
  &nbsp;·&nbsp;
  💬 <a href="https://github.com/YeJianbo/nx300m-mod/issues"><strong>反馈建议</strong></a>
</p>

<p align="center">
  <a href="docs/INSTALL.md"><img src="https://img.shields.io/badge/Camera-NX300M%201.15%20%2B%20MFW-20C997?style=flat-square&logo=samsung&logoColor=white" height="20" alt="Camera" /></a>&nbsp;<a href="docs/NXCONNECT.md"><img src="https://img.shields.io/badge/Android-7.0%2B%20(SDK%2035)-20C997?style=flat-square&logo=android&logoColor=white" height="20" alt="Android" /></a>&nbsp;<!-- nxconnect-apk-badge:start --><a href="https://github.com/YeJianbo/nx300m-mod/releases/download/v0.1.0-preview.17/NXConnect-NX300M-v0.23.2.apk"><img src="https://img.shields.io/badge/NXConnect-v0.23.2-00BCD4?style=flat-square" height="20" alt="NXConnect v0.23.2 APK" /></a><!-- nxconnect-apk-badge:end -->&nbsp;<a href="LICENSE"><img src="https://img.shields.io/badge/license-AGPL--3.0-blue?style=flat-square" height="20" alt="License" /></a>
</p>

<p align="center">
  <a href="https://github.com/YeJianbo/nx300m-mod/releases"><img src="https://img.shields.io/github/v/release/YeJianbo/nx300m-mod?include_prereleases&style=flat-square&color=20C997&label=release" height="20" alt="Release" /></a>&nbsp;<a href="https://github.com/YeJianbo/nx300m-mod/releases"><img src="https://img.shields.io/github/downloads/YeJianbo/nx300m-mod/total?style=flat-square&color=00BCD4&label=downloads" height="20" alt="Downloads" /></a>&nbsp;<a href="docs/LUT_PANEL.md"><img src="https://img.shields.io/badge/LUT%20Engine-9%C2%B3%C3%9710--bit%20D4%20%2B%208%20Tune-20C997?style=flat-square" height="20" alt="LUT Engine" /></a>&nbsp;<a href="https://github.com/YeJianbo/nx300m-mod/commits/main"><img src="https://img.shields.io/github/commit-activity/m/YeJianbo/nx300m-mod?style=flat-square&color=20C997&label=commit%20activity" height="20" alt="Commit Activity" /></a>&nbsp;<a href="https://github.com/YeJianbo/nx300m-mod/stargazers"><img src="https://img.shields.io/github/stars/YeJianbo/nx300m-mod?style=flat-square&color=00BCD4&label=stars" height="20" alt="Stars" /></a>
</p>

<p align="center">
  <img src="docs/assets/hero-banner.png" width="100%" alt="NX300M Mod 与 NXConnect 功能预览" />
</p>

</div>

> [!CAUTION]
> **非官方测试版扩展，使用风险自负。** 本项目仅面向 **Samsung NX300M（1.15 固件 + MFW）** 开发，不会改写机身永久系统分区；重要拍摄前请先备份照片并装卡试拍。拔插 SD 卡前务必先关机并等写卡灯完全熄灭。详细边界与声明见 [固件与素材说明](docs/RISKS_AND_RIGHTS.md)。

---

## 📸 核心功能

### 1. 相机端（ARM 运行时 + 机内 UI）
- **唤起与按需入口**：取景下**短按 `Custom`** 打开 LUT 面板，**长按 `Custom`** 进入 MOD 主菜单，支持自定义机顶 `Wi-Fi` 键绑定；支持在原厂设置菜单第 24 项植入 **`NXMOD`** 入口按需拉起服务。
- **4 套机内 LUT 面板主题**：提供 **全屏参考图**、**悬浮·原版**、**悬浮·胶片轮播** 与 **悬浮·精简轮播**，可选开关轮播动效。
- **硬件 3D LUT + 8 项微调**：接入 `9³×10-bit` D4 硬件色彩表与 S2 实时取景预览，支持 `-10..+10` 亮度/对比度/饱和度/色温/色调/阴影/高光及 `0%..100%` 强度，提供一键 **「预览开/关」** 与 **「关闭 LUT」**；**RAW (SRW) 原片绝不改动**。
- **自备 LUT 与机身增强**：公开仓库仅附带原创 [Hard Mono](looks/nx300-hard-mono/) 示例（**个人与第三方 LUT 不随仓库上传**，需通过工作台或手机端自行导入 `.cube` / `.vlt`）；另支持 ISO 步长/扩展、最快快门上限、模式拨盘锁定、切档动画开关与手动镜头焦距/型号记录。
- **独立热点与无线安全**：按本机 MAC 派生唯一 SSID（支持自定义与重置），支持 **WPA2 / 开放网络切换** 与 **独立 HTTP 连接鉴权开关**；开启热点即展示配对二维码，5 GHz 支持 20/40 MHz + WMM 聚合与省电关闭。

### 2. NXConnect Android 客户端（v0.23.2）
- **扫码连接与密码记忆**：内建 CameraX + ZXing 二维码扫描器，扫相机热点二维码一键入网；按 SSID 持久化记忆 Wi-Fi 密码与 HTTP 连接密钥，重连免重复输入。
- **实时遥控与纯叠层 OSD**：`/liveview.mjpg` 硬件 JPEG 流配合 `overlay=1` 透明 X11 菜单叠加，支持触屏遥控、实体按键映射、全屏监看及画质切换热重启。
- **App 内下载队列面板**：顶部队列徽标 + 底部实时传输条 + 详情弹窗，展示文件名、实时速率与字节级平滑千分比进度条，支持单条取消、重试失败与清除已完成。
- **快捷 LUT 切换、7 项微调与三端库管理**：遥控设置栏顶部支持快捷 LUT 切换与 7 项微调滑块；手机本地、在线相机与读卡器均支持 `.cube` / `.zip` 导入导出、多维排序、自定义分组与收藏置顶。
- **RAW 机外显影与 EXIF 写入**：RAW + JPEG 合并展示，集成多线程 LibRaw + 纯 Float 3D LUT 并行显影，导出副本自动写入手动镜头型号与等效焦距。

### 3. Windows 图形工具与 LUT 工作台（`NX300M-MOD.exe`）
- **SD 卡管理**：支持新卡安装、从 `preview.8` 起无损升级并本地备份、卸载清理与本地打包故障日志。
- **LUT 工作台**：导入 `.cube` / `.vlt` / `.zip` 批量转为相机 `9³` D4 色彩表，分屏对比预览并管理分组、收藏与重命名。

---

## 🚀 快速开始

### 普通用户：直接下载成品安装包

前往 [GitHub Releases](https://github.com/YeJianbo/nx300m-mod/releases) 下载对应压缩包（**请勿下载 GitHub 自动生成的 `Source code` 源码包**，那无法直接装进相机）：

| 使用场景 | 下载附件 | 说明 |
| --- | --- | --- |
| **Windows 电脑装卡 / 无损升级 / LUT 工作台** | `NX300M-MOD-Windows-<版本>.zip` | 解压后运行 `NX300M-MOD.exe`，无需 Python 环境 |
| **已有 MOD 命令行脚本无损升级** | `NX300M-MOD-Upgrade-<版本>.zip` | 支持 `preview.8` 及之后版本升级，保留个人 LUT、分组与设置 |
| **空白 MFW 存储卡手动首装** | `NX300M-MOD-SD-<版本>.zip` | 解压到存储卡根目录即可（确认卡内含 `autoexec.sh` 与 `nx300m-mod/`） |
| **Android 手机伴侣** | <!-- nxconnect-apk-row:start -->[NXConnect-NX300M-v0.23.2.apk](https://github.com/YeJianbo/nx300m-mod/releases/download/v0.1.0-preview.17/NXConnect-NX300M-v0.23.2.apk)（`v0.1.0-preview.17`）<!-- nxconnect-apk-row:end --> | 直接侧载安装，配合相机热点扫码或手动发现连接 `:8781` |

> [!TIP]
> 装卡插回已关机的相机开机后，首次 RAM 加载需要几秒到十几秒，请等屏幕右上角可拍张数刷出后再按 `Custom` 键。若需临时彻底跳过 MOD，在卡内 `nx300m-mod/` 目录新建空文件 `DISABLED` 即可。

### 开发者：从源码编译

<details>
<summary>展开查看 Android APK 与相机端构建说明</summary>

#### 编译 NXConnect Android APK
要求 **JDK 17** 与 **Android SDK 35**（SDK 路径写在本地 `mod/nxconnect/NXConnect/local.properties`）：

```sh
cd mod/nxconnect/NXConnect
./gradlew :app:testDebugUnitTest :app:assembleDebug   # Windows 请使用 gradlew.bat
```

更多改造细节见 [NXConnect 工程说明](mod/nxconnect/README.md)。

#### 编译相机端面板、LUT 引擎和运行模块

在 Windows 上从仓库根目录运行。将 WSL 默认发行版设为 Debian，交叉工具链放在 `/opt/nx300m-toolchain`，NX300M 1.15 原厂文件系统放在 `/opt/nx300m-lab/stock-1.15`。完整构建还需要 Clang、LLD 和 Python 包 `pyelftools`、`capstone`。

只编译面板可运行 `python tools/build_metol.py --menu-only`。完整构建前，按下表准备本地输入：

| 构建目标 | 需要另行准备的文件 | 输出目录 |
| --- | --- | --- |
| Metol 面板、LUT 和配方引擎 | `work/qemu/qemu-arm-static`、与 `runtime/lut_ram_blob_build.h` 匹配的 `outputs/deployment/lut-live-loader/lut_ram_blob.bin` | `outputs/metol/` |
| ARM 运行模块 | 原厂 `work/stock-1.15/rootfs.tar`，并将其中的相机程序放到 `outputs/deployment/stock/usr/bin/di-camera-app-nx300` | `outputs/hook-modules/` |

```sh
python tools/build_metol.py
python tools/build_hook_modules.py
```

#### 源码目录结构

| 目录 | 说明 |
| --- | --- |
| `mod/metol/`、`runtime/` | 相机端 LUT 面板/引擎、按需菜单加载器、ARM 运行时钩子与 HTTP/MJPEG 遥控后端 |
| `mod/deployment/` | SD 卡启动、`ram-stage` 内存部署、热点配置与原厂服务脚本 |
| `mod/nxconnect/` | NXConnect Android 客户端源码、LibRaw/LUT 显影原生层与单测 |
| `tools/` | Windows 安装器与 LUT 工作台源码、固件打包脚本、ARM VM 探针与测试集 |
| `docs/`、`looks/` | 使用说明、架构文档、多模块许可及原创风格示例 |

</details>

---

## 📚 文档索引

- **上手与安装**：[安装、升级与卸载](docs/INSTALL.md) · [相机上手使用指南](docs/USER_GUIDE.md) · [Windows 工具与工作台](docs/WINDOWS_INSTALLER_PUBLIC.md)
- **功能详解**：[机内 LUT 面板操作](docs/LUT_PANEL.md) · [相机风格目录格式](docs/LOOKS.md) · [NXConnect 手机操作](docs/NXCONNECT.md) · [网页遥控与接口](docs/REMOTE.md) · [手动镜头支持](docs/MANUAL_LENSES.md)
- **原理与后台**：[技术原理与架构](docs/ARCHITECTURE.md) · [MFW 启动与健康接口](docs/MFW_SERVICES.md)
- **许可与边界**：[源码范围](SOURCE_SCOPE.md) · [第三方开源许可](THIRD_PARTY.md) · [使用风险与版权边界](docs/RISKS_AND_RIGHTS.md) · [GNU AGPL v3](LICENSE)
