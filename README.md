# NX300M Mod / NXConnect

为 Samsung NX300M 原厂 1.15 + MFW 增加机内 3D LUT、实时取景预览、无线遥控、手机相册和拍摄参数扩展。相机从 SD 卡启动 MOD，主要服务在 RAM 中运行。

- [下载相机安装包、Windows 安装器和 Android APK](https://github.com/YeJianbo/nx300m-mod/releases)
- [安装、升级与卸载](docs/INSTALL.md) · [preview.17 安装说明](docs/INSTALL_PREVIEW17.md) · [相机使用指南](docs/USER_GUIDE.md)
- [LUT 面板](docs/LUT_PANEL.md) · [Windows LUT 工作台](docs/WINDOWS_INSTALLER_PUBLIC.md) · [相机风格目录](docs/LOOKS.md)
- [NXConnect 手机操作](docs/NXCONNECT.md) · [网页遥控](docs/REMOTE.md) · [手动镜头](docs/MANUAL_LENSES.md)

## 相机和客户端

- **机内 LUT**。原厂 ISP 使用 9³、每通道 10 位色彩表处理 JPEG。短按 Custom 进入 LUT 面板，可选布局、实时预览、调强度和微调。RAW 传感器数据保持原样。
- **MOD 菜单**。长按 Custom 打开手机连接、镜头管理和系统设置。拍摄中由原厂流程管理快门和成像资源。
- **NXConnect**。连接后可浏览和下载照片、遥控快门、管理卡上 LUT，并在手机内显影 SRW。
- **Windows 工作台**。通过读卡器安装或升级 MOD、导入 LUT、预览和维护风格目录。

## 源码目录

| 目录 | 内容 |
| --- | --- |
| `mod/metol/`、`runtime/` | 相机界面、LUT 引擎、ARM 运行模块、网页和遥控服务 |
| `mod/deployment/` | SD 启动与 RAM 服务脚本 |
| `mod/nxconnect/` | Android 客户端、应用资源和所需依赖 |
| `tools/` | Windows 安装与工作台运行模块、相机端 Telnet 登录模块 |
| `docs/`、`looks/` | 使用说明、许可与随附风格 |

Android 编译入口见 [NXConnect 工程](mod/nxconnect/README.md)。相机与 Windows 成品从 Releases 下载。

[源码范围](SOURCE_SCOPE.md) · [第三方许可](THIRD_PARTY.md) · [固件与素材说明](docs/RISKS_AND_RIGHTS.md)
