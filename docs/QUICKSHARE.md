# 相机 Quick Share（已停用）

基于 `rquickshare` 的相机端原生 Quick Share 原型（原 `mod/quickshare/`）已停用，并从当前公开源码快照与安装发布包中移除。

## 当前兼容状态

- **发布包与启动**：`NX300M-MOD-SD`、`NX300M-MOD-Windows` 及当前部署打包流程不再包含 `nx-quickshare-armv7` 二进制或网页端 `quickshare.js` / `quickshare.css`。
- **服务兼容字段**：`nx-remote-controller` 仍保留 `--quickshare-binary` 启动参数与 `/api/v1/camera/info` 中的 `quickshare_native`（无原生可执行文件时返回 `false`）及 `/api/v1/media/status` 中的 `quickshare_running` 兼容字段，不影响 NXConnect 常规 Wi-Fi 连接、照片下载、远程控制与 LUT 功能。
- **照片传输替代路径**：请使用 [NXConnect Android](NXCONNECT.md) 或 [网页取景与相册服务](REMOTE.md) 浏览与下载 JPEG / RAW 照片。
