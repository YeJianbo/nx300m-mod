# 相机启动与服务

从 [安装指南](../../docs/INSTALL.md) 获取完整 SD 包。开机时 MFW 执行卡根目录的 `autoexec.sh`，把运行资源暂存到 `/tmp/nx300m-mfw`，核对后启动后台服务。相册照片保存在 SD 卡，按需读取。用户状态保存在 `nx300m-mod/.state/`。

查看 [MFW 服务和诊断](../../docs/MFW_SERVICES.md) 或 [安装、升级与卸载](../../docs/INSTALL.md)。
