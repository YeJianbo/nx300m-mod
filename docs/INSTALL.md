# 安装、升级与卸载

适用于 **Samsung NX300M（固件 1.15）**，前提是你的相机已经刷过支持 SD 卡 `autoexec.sh` 的 MFW 固件。使用 FAT32 或 exFAT 存储卡。

> 开工前先把卡里的照片备份一下，所有读写卡操作都在**相机关机、写卡灯完全熄灭**后通过读卡器完成。

---

## 你该选哪个安装包？

从 [GitHub Releases](https://github.com/YeJianbo/nx300m-mod/releases) 下载当前版本对应的安装附件。具体文件名见 [preview.19 发布说明](releases/v0.1.0-preview.19.md)。

| 你的情况 | 推荐下载 | 特点 |
| --- | --- | --- |
| **Windows 电脑，新装或升级都通用** | `NX300M-MOD-Windows-<版本>.zip` | 自带图形工具 `NX300M-MOD.exe`，不用装 Python，还带 **LUT 工作台**，升级自动保留个人 LUT 和设置 |
| **命令行 / 脚本无损升级老版本** | `NX300M-MOD-Upgrade-<版本>.zip` | 支持从 `preview.8` 及之后版本直接升级到最新，保留个人数据并自动备份旧文件 |
| **空白卡首次安装（不用电脑工具）** | `NX300M-MOD-SD-<版本>.zip` | 解压直接丢进卡根目录就能用，内置 5 款原创风格 |

---

## 一、首次安装到新卡

### 方法 A：用 Windows 图形工具（最省心）

1. 解压 `NX300M-MOD-Windows-<版本>.zip`，双击运行 `NX300M-MOD.exe`。
2. 插入 SD 卡，在软件里选对盘符。
3. 点击 **「安装 MOD 到存储卡」**，等写入和自动校验结束。
4. 安全弹出 SD 卡，插回关机的相机开机。

> 如果卡上原本就已经有 `autoexec.sh`、`nx300m-mod` 或 `nx300m-lens-debug`，程序会直接停下不覆盖，避免把你原先的设置冲掉。

### 方法 B：用 SD 压缩包手动装

1. 把 `NX300M-MOD-SD-<版本>.zip` 全部内容解压到 SD 卡**根目录**（卡根目录能看到 `autoexec.sh` 和 `nx300m-mod/` 目录）。
2. 安全弹出并装回相机开机即可。

---

## 二、老用户无损升级

已有 MOD 切勿直接拿 SD 整包覆盖，否则会把自己的 LUT、收藏、参数冲掉。请用下面任意一种方式升级：

1. **Windows 图形工具（推荐）**：打开新版 `NX300M-MOD.exe` → 点 **「检查升级」** → 核对通过后点 **「升级 MOD」**。
2. **PowerShell 脚本升级**：解压 `NX300M-MOD-Upgrade-<版本>.zip`，在目录里执行（把 `H:` 换成你的读卡器盘符）：

```powershell
powershell -ExecutionPolicy Bypass -File .\update-card.ps1 -CardPath H:\
```

两种升级方式都会先把旧程序备份到工具的 `backups` 目录下，然后只更新核心程序，**保留卡内所有照片、个人导入的 LUT、自定义分类、`looks.txt`、`lenses.txt`、收藏和最近一次的设置**。

---

## 三、临时停用、还原与卸载

| 想干嘛 | 怎么操作 |
| --- | --- |
| **临时关掉 MOD，不删任何东西** | 关机拔卡，在 `H:\nx300m-mod\` 里新建一个**无后缀名的空文件 `DISABLED`**。下次开机相机就会直接跳过 MOD，完全按原厂跑。以后想恢复，删掉 `DISABLED` 就行 |
| **开机进了系统想手动停服务** | 如果相机已经开着且连上了 Telnet，可执行 `/bin/sh /mnt/mmc/nx300m-mod/stop.sh` |
| **彻底卸载 MOD** | 打开 `NX300M-MOD.exe` 点击 **「卸载 MOD」**，程序会把 `autoexec.sh`、`nx300m-mod` 等移到一个 `nx300m-mod-backup-*` 文件夹里（想撤销卸载随时能手动拷回去），不会动照片和 MFW 固件。或者手动把根目录 `autoexec.sh` 删掉也一样不再触发 |
| **出问题退回旧版本** | 使用 Windows 工具自带备份目录，在读卡器恢复原文件即可 |
