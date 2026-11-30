# 无线网页遥控、高速取景流与相册服务

相机端 `nx-remote-controller.arm` 运行在内存服务中，同时给**手机网页浏览器**和 **NXConnect App** 提供控制、高清实时取景、网络发现和原图相册接口（默认监听 `8781` 端口，无需单独启动第二个守护进程）。

---

## 一、怎么用网页控制相机

1. 确保相机已经在某个无线网络中（例如在机身 `长按 Custom → 手机连接 → 开启 MOD 热点` 连上相机热点，或与手机连在同一个路由器下）。
2. 在手机/电脑浏览器访问：

```text
http://<相机IP>:8781/remote/
```

---

## 二、核心功能实现

### 1. 高清实时取景流（`/liveview.mjpg` + 透明 OSD 叠加）
- **以前方案的痛点**：老版方案把图像与菜单拼成未压缩的 RGBA 分块传输，首帧 ~1.5 MB、带宽和 CPU 都很吃力。
- **现在的高速流**：服务端直接读取 `/var/run/nx300m-lcd-video-0.yuv` 的 NV12 平面送入原厂 `libjpeg.so.8`（`raw_data_in`，免软件转色、支持 2×2 降采样和发送队列防积压），走长连接 `multipart/x-mixed-replace` 推送给浏览器 ``；上层单独叠一张透明 `<canvas>` 绘制 X11 菜单与图标，并按预乘 alpha 合成。
- QEMU ARM 虚拟机 200 帧实测下，流量降为原先 RGBA 分块方案的 **0.8%–2.0%**，CPU 占用降为 **23%–55%**（真机浏览器实拍叠加仍待更多设备核验）。

### 2. 屏幕按键与触摸控制
- 通过原厂 `XTest` 注入物理按键（MENU、方向键、OK 等）与触屏事件；5 秒无心跳时自动松开长按防卡死。

### 3. 相册与内嵌预览提取
- `GET /api/v1/gallery/preview?p=<相对路径>&size=grid|full`：JPEG 从 EXIF 抽取缩略图，SRW 从 TIFF IFD/子 IFD 中直接抽取内嵌预览图（比传输完整 RAW 快得多）。
- 原文件下载支持 `Range` 断点续传与分块缓存，不改写原始照片。

### 4. 机身真实状态与网络发现
- **模式拨盘**：直接读 `/sys/devices/platform/d4keys-polled/mode`（支持 Lens Priority / Wi-Fi / Smart / Auto / P / A / S / M；节点异常返回 `UNKNOWN`）。
- **电源状态**：读 `/sys/devices/platform/jack/charger1_online` 与电量档位（缺失时如实返回未知）。
- **每秒局域网发现**：通过可用 IPv4 接口每秒向子网发送 64 字节 UDP `5681` 广播包（`NX_REMOTE|0.9|型号|固件|MAC|`），方便手机端自动扫出相机。媒体暂停期间停止广播，避免占用 SD 卡。

---

## 三、开发源码与构建

网页端来自 `WApaperplane/metol`，协议接口兼容 `mewlips/nx-remote-controller-mod` + Mongoose HTTP，改造源码均在 `mod/metol/remote/`：

```powershell
conda activate nx300m-mod
python tools/build_remote.py              # 编译完整 ARM 服务端 + 网页资源（目标 GLIBC 2.4/2.7）
python tools/build_remote.py --client-only # 只改 HTML/JS 时快速更新网页
```

本地开电脑模拟器联调网页时运行 `python tools/simulator.py --profile development`（加 `--host 0.0.0.0` 允许局域网手机访问电脑调试端口 `8765`）。
