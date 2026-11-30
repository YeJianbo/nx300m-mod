# NX300M Mod / NXConnect

给 **Samsung NX300M（固件 1.15 + MFW）** 加上机内 3D LUT、取景实时预览、Wi-Fi 网页高清取景、手机相册遥控和拍照参数扩展。免刷写原厂系统分区，通过 SD 卡根目录的 `autoexec.sh` 把扩展运行在内存（`/tmp/nx300m-mfw`）里，拔卡或放一个 `DISABLED` 文件就能恢复原厂状态。

> [!NOTE]
> **快速入口**
> - **[上手使用指南](docs/USER_GUIDE.md)** —— 装卡、按键怎么用、LUT 微调与排错
> - **[安装与无损升级](docs/INSTALL.md)** —— Windows 安装器、SD 整包安装、停用和回退
> - **[Windows 工具与 LUT 工作台](docs/WINDOWS_INSTALLER_PUBLIC.md)** —— 导入 `.cube`、分屏对比、分组管理
> - **[下载测试版 (Releases)](https://github.com/YeJianbo/nx300m-mod/releases)** · **[风险与版权说明](docs/RISKS_AND_RIGHTS.md)**

> [!WARNING]
> 本项目为爱好者逆向扩展，仅针对 **NX300M 原厂 1.15 + MFW** 验证；其他机型（如 NX300/NX500）或非 1.15 固件未覆盖。测试版有概率遇到卡顿或写入异常，重要拍摄前请备份照片与原卡，先试拍几张确认没问题再上场。

---

## 核心功能一览

### 相机端能力

| 模块 | 能做什么 | 打开方式 | 当前状态 |
| --- | --- | --- | --- |
| **机内拍照 LUT** | 9³ 10-bit 色彩表直入原厂 ISP 编码 JPEG（不改 RAW），支持 0–100% 强度、B-9³ 双风格机内融合、8 项色彩微调 | 取景界面短按 `Custom` | **可用** |
| **实时取景预览** | 复用原厂 SmartFilter 在普通取景叠加 LUT，帧边界无停窗热切换风格，可单独关预览只给成片上色 | LUT 面板顶部「实时预览」开关 | **可用**（热切换 `stop_windows=0`） |
| **MOD 主菜单** | 汇总 LUT 滤镜、镜头管理、曝光增强、手机连接（独立热点）、系统设置（Telnet/日志导出） | 取景界面长按 `Custom` | **可用**（未接入功能置灰禁用） |
| **高速网页取景** | Wi-Fi 打开 `/liveview.mjpg` 硬件 JPEG 视频流叠加透明 OSD，比老 RGBA 传输省流约 98% | 连上相机网络后浏览器访问 `:8781/remote/` | **可用**（真机网页实流待多设备复测） |
| **拍照设置与镜头** | ISO 步长、扩展 ISO、Auto ISO 上限、最快快门、无镜头释放、无镜头开 Wi-Fi 补丁、Quick Share 加密发图 | 主菜单对应入口 | **部分可用**（换手动镜头偏绿修复仍在完善） |

### Android 手机端（NXConnect）

当前仓库源码版本 **0.22.0 / 90**（基于 [NXConnectForNX500](https://github.com/Katsiy/NXConnectForNX500) 深度适配，One UI 8.5/9 风格界面）：

- **无线连接**：自动发现 `8781` 端口服务（兼容原厂 `80` 端口），支持相机独立 MOD 热点和常规 Wi-Fi。
- **相册与照片信息**：RAW + JPEG 配对网格预览、高清预览提取、批量下载/分享、写入镜头型号与等效焦距到 JPEG / SRW 副本。
- **遥控与参数管理**：远程实时画面、触屏对焦、快门控制、机身按键镜像，以及修改曝光、配方和相机 LUT 选择/强度。
- **手机 LUT 库**：批量导入 `.cube`、改名、排序和导出（手机端直传上传到相机的通道待接通）。

> Releases 中历史包曾带 [NXConnect 0.20.35 APK](https://github.com/YeJianbo/nx300m-mod/releases/download/v0.1.0-preview.3/NXConnect-NX300M-v0.20.35.apk)；完整新版需要从 `mod/nxconnect` 源码编译。

---

## 机身按键速查

| 按键 / 手势 | 普通取景界面 | LUT 面板内 |
| --- | --- | --- |
| **短按 `Custom`** | 打开 800×480 LUT 面板 | — |
| **长按 `Custom`** | 打开 MOD 主菜单（5 大入口） | — |
| **`Fn` 键** | — | 在「风格列表」与「8 项微调」间切换（从微调按回列表会自动保存微调但不退出面板） |
| **方向键 / 拨轮** | — | 选风格、切分类（列表第一项再按上进分类栏）、调参数 |
| **`OK` / 顶部「保存」** | — | 提交应用当前风格与微调并退出回取景 |
| **`MENU`** | — | 返回上级；有未保存微调时弹窗确认 |
| **半按快门** | 原厂对焦拍照 | 立刻退出面板，优先让给原厂对焦和快门 |

---

## 它是怎么工作的

所有相机端扩展都跑在内存 RAM 中，不写入原厂 ROM，通过函数表和帧回调把自定义 LUT 注入成像链：

```mermaid
flowchart LR
    SD["SD 卡 (.d4lut 风格表 / 配置)"] -->|开机进 RAM| BOOT["lut-boot / RAM 服务"]
    BOOT -->|共享准入校验缓存| LOADER["纯系统调用加载器 (无 rootfs 改动)"]
    LOADER -->|Hook Update & ipcs_3d_lut| STILL["拍照链路 → 原厂 ISP → 机内 JPEG"]
    LOADER -->|ABI7 Mailbox 帧边界热更新| LV["取景链路 → SmartFilter IPCS → 机内 LCD"]
    SD -->|照片按需直读| HTTP["HTTP :8781 (相册 / 网页取景 / NXConnect)"]
```

---

## 目录与本地构建

| 目录 | 说明 |
| --- | --- |
| `mod/metol/` | Metol 菜单界面、`lut_engine` 引擎、`nx-remote-controller` 遥控与网页端 |
| `mod/deployment/` | MFW 启动与服务脚本、`ram-stage` 内存搬运与 `smartfilter-probe-launcher` |
| `runtime/` | ARM 纯 syscall RAM 加载器、拍照/预览 RAM Hook blob、共享准入缓存、硬件探针 |
| `mod/nxconnect/` | NXConnect Android 客户端工程 |
| `mod/quickshare/` | 相机端 Quick Share 核心实现（基于 rquickshare） |
| `tools/` | 打包、安装器源码、`.cube` 转换工具与隔离 QEMU ARM VM 测试套件 |
| `docs/` | 用户手册、安装说明与架构文档 |
| `looks/` | 仓库自带原创 Hard Mono 风格（更多风格可通过 Windows 工作台自行导入） |

<details>
<summary>本地构建环境与命令（Android / ARM / 模拟器）</summary>

1. **Android App（需 JDK 17 + Android SDK 35）**：

```sh
cd mod/nxconnect/NXConnect
./gradlew :app:assembleDebug    # Windows 用 gradlew.bat
```

2. **相机端 ARM 程序与 QEMU 模拟器（Conda + WSL）**：

```sh
conda env create -f environment.yml
conda activate nx300m-mod
```

复制 `project.example.json` 为 `project.local.json`，填入 NX300M 1.15 rootfs 与工具链路径后即可调用 `tools/build_*.py` 和 `tools/probe_*_vm.py` 进行构建和 ARM 虚拟机回归。

</details>

---

## 文档导航

| 想看什么 | 推荐阅读 |
| --- | --- |
| **我是相机玩家，想直接安装开拍** | [上手使用指南](docs/USER_GUIDE.md) · [安装与无损升级](docs/INSTALL.md) · [Windows 工具与工作台](docs/WINDOWS_INSTALLER_PUBLIC.md) · [实机验机 5 步清单](docs/LUT_ON_CAMERA_TEST.md) |
| **想玩转 LUT 与色彩调节** | [LUT 面板与微调原理](docs/LUT_PANEL.md) · [机内双风格融合 (B-9³)](docs/LUT_IN_CAMERA_BLEND.md) · [LUT 库管理工具](docs/LOOKS.md) · [D4 格式与校色探针](docs/LUT_CALIBRATION.md) |
| **手机 App、网页取景与手动镜头** | [NXConnect Android](docs/NXCONNECT.md) · [网页取景与遥控服务](docs/REMOTE.md) · [Quick Share 传图](docs/QUICKSHARE.md) · [手动镜头扩展](docs/MANUAL_LENSES.md) |
| **开发原理、进展与授权协议** | [当前进展与实测边界](docs/DELIVERY.md) · [相机加载器架构](docs/LUT_MOD.md) · [IPCS Session 与热切换](docs/IPCS_SESSION.md) · [MFW 后台服务](docs/MFW_SERVICES.md) · [隔离 ARM VM](docs/ARM_VM.md) · [第三方许可](THIRD_PARTY.md) · [源码范围](SOURCE_SCOPE.md) |
