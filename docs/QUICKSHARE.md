# 相机 Quick Share

在相机端集成基于 [rquickshare](https://github.com/Martichou/rquickshare) 的快速分享协议，支持从相册入口直接把拍到的 JPEG 或 RAW 加密传给 Android 手机。

---

## 怎么用

1. 当前版本通过已有 IP 局域网发现对方设备（蓝牙广播与 Wi-Fi Direct 自动建链尚未实现，因此需先让相机与接收端手机连在同一 Wi-Fi 或相机热点下）。
2. 在相册分享入口挑选要发送的 JPEG/RAW 文件并选择目标手机，核对两端显示的 4 位 PIN 码确认即可传图。

---

## 源码位置

- 协议核心与相机端 CLI 位于 `mod/quickshare/`（GPL-3.0，来源声明见 [THIRD_PARTY.md](../THIRD_PARTY.md)）。
- 相册入口适配代码与构建入口分别位于 `mod/metol/` 和 `tools/build_gallery_share.py`。
- 目前 ARM 协议客户端在 QEMU 环境对 Android 手机传输测试通过；实体相机相册全链路实传仍待实机验证。
