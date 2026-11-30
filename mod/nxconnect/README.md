# NXConnect NX300M 适配工程

基于 [Katsiy/NXConnectForNX500](https://github.com/Katsiy/NXConnectForNX500) 改造的 Android 客户端，当前源码版本 **0.22.0 / 90**。

## 相比上游的改动亮点

- **界面升级**：One UI 8.5 / 9 风格视觉体系、折叠标题、底部弹窗与明暗主题。
- **无线与发现**：适配 NX300M `:8781` 服务发现、Basic Auth 凭据主机绑定、WLAN 强制选网与绕过代理。
- **相册与元数据**：RAW + JPEG 配对展示、内嵌大图提取、批量下载与手动镜头信息（型号/等效焦距）写入副本。
- **相机遥控与 LUT**：整合原厂 Remote Viewfinder 对焦/拍照、屏幕镜像与物理按键、曝光/配方控制，以及机内 LUT 切换与离线 `.cube` 库。

## 编译

要求 JDK 17 与 Android SDK 35：

```sh
cd NXConnect
./gradlew :app:assembleDebug
```

Windows 下换用 `gradlew.bat`。更多连接与使用说明见 [NXConnect 使用说明](../../docs/NXCONNECT.md)，许可与原作者信息见 [NOTICE](NOTICE) 和 [LICENSE](LICENSE)。
