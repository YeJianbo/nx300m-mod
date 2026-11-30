# NXConnect Android 客户端

配套三星 NX300M 服务的 Android 手机端，基于 [Katsiy/NXConnectForNX500](https://github.com/Katsiy/NXConnectForNX500) 适配，当前仓库源码版本 **0.22.0 / 90**。

---

## 主要能力

- **One UI 8.5 / 9 风格界面**：重做了首页、设备卡片、浮动工具栏、底栏与页面切换。
- **连接与服务识别**：自动通过相机端 UDP 5681 广播发现设备，接入 `:8781` MOD HTTP 服务并兼容原厂 `:80` 接口；绕过系统代理直接走相机绑定的 WLAN Network。支持扫描发现、手动输入 IP，以及在相机端主菜单「手机连接」打开独立热点后直接连入。
- **RAW + JPEG 配对相册**：合并展示同名拍照，支持按需拉取内嵌 JPEG 大图预览、原图批量下载与系统分享。
- **写入镜头 EXIF 信息**：可管理手动镜头预设，在下载/导出照片时自动把镜头型号和等效焦距写入 JPEG 或兼容的 SRW 副本。
- **远程遥控与参数管理**：接入原厂 Remote Viewfinder 实时画面、触屏对焦、快门触发，也支持直接操作相机端屏幕镜像和物理按键、修改曝光/配方参数以及选择切换相机当前 LUT（调整强度、恢复原厂）。
- **手机端 LUT 库**：支持 `.cube` 批量导入、重命名、排序和导出（手机直传上传至相机尚在接通）。

---

## 下载与本地编译

- 历史预编译包曾随早期 Release 发布：[NXConnect 0.20.35 APK](https://github.com/YeJianbo/nx300m-mod/releases/download/v0.1.0-preview.3/NXConnect-NX300M-v0.20.35.apk)。
- 体验新版功能需从本仓库源码构建（要求 **JDK 17** 与 **Android SDK 35**）：

```sh
cd mod/nxconnect/NXConnect
./gradlew :app:assembleDebug    # Windows 使用 gradlew.bat
```

SDK 路径通过本地 `local.properties` 指定，签名配置见 `keystore.properties`；源码改造说明在 [mod/nxconnect/README.md](../mod/nxconnect/README.md)，整体进度见 [当前进展](DELIVERY.md)。
