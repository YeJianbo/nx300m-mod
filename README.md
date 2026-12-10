<div align="center">

简体中文 · [使用指南](docs/USER_GUIDE.md) · [技术架构](docs/ARCHITECTURE.md) · [NXConnect](docs/NXCONNECT.md) · [更新日志](mod/nxconnect/CHANGELOG.md)

<p>
  <img src="docs/assets/logo.png" width="140" alt="NX300M Mod Logo" />
</p>

<h1>NX300M Mod &amp; NXConnect</h1>

<p>
  <strong>📷 机内 3D LUT · Wi-Fi 实时取景 · 无线遥控 · 手机显影 · Windows 工作台</strong>
</p>

<p>
  📥 <a href="https://github.com/YeJianbo/nx300m-mod/releases"><strong>下载最新版</strong></a>
  &nbsp;·&nbsp;
  📖 <a href="docs/INSTALL.md"><strong>安装与升级</strong></a>
  &nbsp;·&nbsp;
  💬 <a href="https://github.com/YeJianbo/nx300m-mod/issues"><strong>反馈 Bug / 提建议</strong></a>
</p>

<p>
  
  
  
  
</p>

<p>
  
  
  
</p>

<p>
  
  
</p>

<p>
  原厂机身没有 3D LUT · Wi-Fi 慢且缺现代手机客户端 · 多项拍摄参数被藏住 — 这套开源工具链一次补齐 ✨
</p>

<p>
  <img src="docs/assets/hero-banner.png" width="100%" alt="NX300M Mod 与 NXConnect 功能预览" />
</p>

</div>

> [!CAUTION]
> **非官方测试版扩展，使用风险自负。** 本项目仅面向 **Samsung NX300M（1.15 固件 + MFW）** 开发，不会改写机身永久系统分区；重要拍摄前请先备份照片并装卡试拍。拔插 SD 卡前务必先关机并等写卡灯完全熄灭。详细边界与声明见 [固件与素材说明](docs/RISKS_AND_RIGHTS.md)。

---

## ✨ 解决了哪些痛点

| 痛点 | 本项目方案 | 对应入口 |
| --- | --- | --- |
| 原厂无机内 3D LUT 与胶片直出 | 接入 9³×10-bit 硬件 D4 色彩表与 S2 实时取景预览，支持 8 维调色与 68 条配方 | [LUT 面板指南](docs/LUT_PANEL.md) |
| 每次开关/装卸要拔卡且怕冲掉数据 | SD 卡启动、RAM 盘运行；支持原厂设置植入 `NXMOD` 按需拉起，升级自动保留 LUT 与分组 | [安装、升级与卸载](docs/INSTALL.md) |
| 热点名称统一、连接老是重输密码 | MAC 派生唯一 SSID（支持自定义）、热点密码/HTTP 鉴权独立开关、手机端扫码直连 + 记住密码 | [手机连接与热点](docs/USER_GUIDE.md) |
| 5G Wi-Fi 传输偏慢、遥控黑屏无提示 | 2.4G/5G 全开 `wmm_enabled=1` + 40MHz + 128K 发送缓冲；支持 480×720 硬件流自动旋正与 503 诊断 | [网页遥控与接口](docs/REMOTE.md) |
| 相册下载进度靠通知且视频进度不动 | App 内实时下载队列面板（文件名/速度/字节级平滑进度条）、静音节流通知、SRW 并行显影 | [NXConnect 手册](docs/NXCONNECT.md) |

---

## 📸 核心能力

### 1. 相机端（ARM 运行时 + 机内 UI）
- **多种唤起与按需菜单入口**：普通取景下**短按 `Custom`** 打开 LUT 面板，**长按 `Custom`** 进入 MOD 主菜单，支持自定义机顶 `Wi-Fi` 键绑定；新版已支持在原厂设置菜单第 24 项植入 **`NXMOD`** 入口并按需唤醒服务。
- **4 套机内 LUT 面板主题**：提供 **全屏参考图**（支持点击换图/长按对比原图）、**悬浮·原版**、**悬浮·胶片轮播** 与 **悬浮·精简轮播**，可选开关轮播动效。
- **硬件 3D LUT + 8 维微调**：支持 `-10..+10` 亮度/对比度/饱和度/色温/色调/阴影/高光微调及 `0%..100%` 强度，内置 **「预览开/关」** 与一键 **「关闭 LUT」** 恢复原厂；**RAW (SRW) 传感器原片绝不改动**。
- **机身增强与配方扩展**：支持 **68 条** 7 维原厂色彩配方、ISO 步长/扩展、最快快门上限、模式拨盘锁定、切档动画开关与手动镜头焦距/型号记录。
- **独立热点与无线安全**：默认按本机 MAC 生成 `NX300M-XXXX`（可自定义与重置），支持 **WPA2 / 开放网络切换** 与 **独立 HTTP 连接鉴权开关**；开启热点即展示配对二维码，5 GHz 支持 20/40 MHz + WMM 聚合与省电关闭。

### 2. NXConnect Android 客户端（v0.23.2）
- **扫码连接与密码记忆**：内建 CameraX + ZXing 二维码扫描器，扫相机热点二维码一键入网；按 SSID 持久化记忆 Wi-Fi 密码与 HTTP 连接密钥，重连免重复输入。
- **实时遥控与纯叠层 OSD**：`/liveview.mjpg` 硬件 JPEG 流配合 `overlay=1` 透明 X11 菜单叠加，支持触屏遥控、实体按键映射、全屏监看及画质切换热重启。
- **App 内可视化下载队列**：顶部队列徽标 + 底部实时传输条 + 详情弹窗，显示单文件文件名、实时速率、字节级平滑千分比进度条，支持取消/重试失败/清除已完成；系统通知静音防抽风。
- **一键 LUT 切换、7 项微调与三端库管理**：遥控设置栏顶部常驻 LUT 切换与 7 项微调滑块；**手机本地 / 在线相机 / 读卡器**三端全支持 `.cube`/`.zip` 导入导出、6 种排序、自定义分组管理与收藏置顶。
- **RAW 机外显影与 EXIF 写入**：RAW + JPEG 合并展示，集成多线程 LibRaw + 纯 Float 3D LUT 并行显影，导出副本自动写入手动镜头型号与等效焦距。

### 3. Windows 图形工具与 LUT 工作台（`NX300M-MOD.exe`）
- **一键管理 SD 卡**：新卡安装、老用户从 `preview.8` 起无损检查升级并自动本地备份、彻底卸载并归档备份目录、一键本地打包故障日志。
- **可视化 LUT 工作台**：拖放导入 `.cube` / `.vlt` / `.zip` 批量转码为相机 9³ D4 色彩表，左右分屏实图对比预览，支持分组、收藏与重命名；随包附带 **5 款 CC0 原创风格**（Hard Mono、暖阳、晴蓝、柔彩、冷夜）。

---

## 🚀 快速开始

### 普通用户：直接下载成品安装包

前往 [GitHub Releases](https://github.com/YeJianbo/nx300m-mod/releases) 下载对应压缩包（**请勿下载 GitHub 自动生成的 `Source code` 源码包**，那无法直接装进相机）：

| 使用场景 | 下载附件 | 说明 |
| --- | --- | --- |
| **Windows 电脑装卡 / 无损升级 / LUT 工作台** | `NX300M-MOD-Windows-<版本>.zip` | 解压后运行 `NX300M-MOD.exe`，无需 Python 环境 |
| **已有 MOD 命令行脚本无损升级** | `NX300M-MOD-Upgrade-<版本>.zip` | 支持 `preview.8` 及之后版本升级，保留个人 LUT、分组与设置 |
| **空白 MFW 存储卡手动首装** | `NX300M-MOD-SD-<版本>.zip` | 解压到存储卡根目录即可（确认卡内含 `autoexec.sh` 与 `nx300m-mod/`） |
| **Android 手机伴侣** | `NXConnect-NX300M-<版本>.apk` | 直接侧载安装，配合相机热点扫码或手动发现连接 `:8781` |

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

#### 编译相机端 ARM 程序与工具链
在 WSL Debian + `/opt/nx300m-toolchain` 环境下（相机运行模块、Metol 面板与遥控服务）：

```sh
python tools/prepare_metol_deps.py
python tools/build_metol.py
python tools/build_remote.py
```

#### 源码目录结构

| 目录 | 说明 |
| --- | --- |
| `mod/metol/`、`runtime/` | 相机端 LUT 面板/引擎、按需菜单加载器、ARM 运行时钩子与 HTTP/MJPEG 遥控后端 |
| `mod/deployment/` | SD 卡启动、`ram-stage` 内存部署、热点配置与原厂服务脚本 |
| `mod/nxconnect/` | NXConnect Android 客户端源码、LibRaw/LUT 显影原生层与单测 |
| `tools/` | Windows 安装器与 LUT 工作台源码、固件打包脚本、ARM VM 探针与测试集 |
| `docs/`、`looks/` | 使用说明、架构逆向文档、多模块许可及开源风格示例 |

</details>

---

## 📚 文档索引

- **上手与安装**：[安装、升级与卸载](docs/INSTALL.md) · [相机上手使用指南](docs/USER_GUIDE.md) · [Windows 工具与工作台](docs/WINDOWS_INSTALLER_PUBLIC.md)
- **功能详解**：[机内 LUT 面板操作](docs/LUT_PANEL.md) · [相机风格目录格式](docs/LOOKS.md) · [NXConnect 手机操作](docs/NXCONNECT.md) · [网页遥控与接口](docs/REMOTE.md) · [手动镜头支持](docs/MANUAL_LENSES.md)
- **原理与后台**：[技术原理与架构](docs/ARCHITECTURE.md) · [MFW 启动与健康接口](docs/MFW_SERVICES.md)
- **许可与边界**：[源码范围](SOURCE_SCOPE.md) · [第三方开源许可](THIRD_PARTY.md) · [使用风险与版权边界](docs/RISKS_AND_RIGHTS.md) · [GNU AGPL v3](LICENSE)
