# 第三方来源与许可

本项目使用的组件、来源和许可如下，各目录保留 LICENSE、NOTICE 与源码署名。

| 组件 | 来源 | 许可与修改 |
| --- | --- | --- |
| Metol 适配 | [WApaperplane/metol](https://github.com/WApaperplane/metol)，`ddbe8b119e046798e557add13837834f5e8d90ac` | AGPL-3.0；NX300M UI、LUT 后端及服务集成见 `mod/metol/PORT.md` |
| NXConnect | [Katsiy/NXConnectForNX500](https://github.com/Katsiy/NXConnectForNX500)，`4597f4483ffb544a444160bfb07930c767bc8f69` | AGPL-3.0-or-later；NX300M 连接、相册、遥控、One UI 风格界面与 LUT 管理适配；见 `mod/nxconnect/NOTICE` |
| jsmn | [zserge/jsmn](https://github.com/zserge/jsmn)，`25647e692c7906b96ffd2b05ca54c097948e879c` | MIT；许可见 `mod/metol/vendor/jsmn-LICENSE` |
| SESL 图标 | [tribalfs/sesl-androidx](https://github.com/tribalfs/sesl-androidx) | Apache-2.0；改编范围见 NXConnect NOTICE，许可副本位于其 `licenses/` |
| Gradle Wrapper | [Gradle](https://github.com/gradle/gradle) | Apache-2.0；保留 wrapper 启动文件，不包含 Gradle 分发包 |
| PySide6 / Qt | [PySide6](https://pypi.org/project/PySide6/)、[Qt](https://www.qt.io/) | LGPL-3.0-only；Windows 客户端以动态链接的 PySide6/Qt 共享库发布，许可见 `docs/licenses/PySide6-LGPL-3.0-only.txt` |
| LUT Previewer | [hestela/lut-previewer](https://github.com/hestela/lut-previewer) | MIT；改编真实照片前后分割、拖动、缩放、平移和强度预览交互，许可见 `docs/licenses/LUT-previewer-MIT.txt` |
| CUBE to XMP | [OwenWhw/CUBE-to-XMP](https://github.com/OwenWhw/CUBE-to-XMP) | MIT；交叉核对并改编 LUT 解析、本地资料库和批量导入结构，许可见 `docs/licenses/CUBE-to-XMP-MIT.txt` |
| CXO FilmPack | [Macchen666816/CXO-FilmPack](https://github.com/Macchen666816/CXO-FilmPack)，`4ae863da62ae435ed6fd4c72fde02af9271717c4`（`v1.0.1`） | 非商业许可；完整第三方目录位于 `mod/nxconnect/third_party/cxo-filmpack/`，许可全文 `LICENSE`、声明 `THIRD_PARTY_NOTICES` 随目录发布，集成说明见 `mod/nxconnect/NXConnect/NOTICE.md` |

Nuklear 相关声明见其源文件及 Metol 上游。Cargo / Gradle 依赖按各自许可证获取，不随本仓库打包依赖缓存。

LUT 面板的三张低分辨率参考样图来自 NASA、danielbuechele 和 SpaceX。风景图采用 CC BY 2.0，人像与发射照片为公共领域；裁剪、缩放说明及原始链接见 [素材来源](mod/metol/assets/README.md)。这些样图和生成的 RGB 头文件随源码提供。


Samsung 固件、SDK、工厂标定、Adobe / 第三方相机配置及由其导出的风格数据不在源码快照中。App 首页的设备示意图为项目自绘矢量图（`res/drawable/home_device_cutout.xml`），不含厂商产品照片或商标素材；早期版本使用的 Samsung NX300 产品照及其衍生图已移除，来源与移除原因见 `mod/nxconnect/NXConnect/NOTICE.md`。

Metol 历史血缘见 `mod/metol/ATTRIBUTION.md`。项目公开准备事项集中记录在 [SOURCE_SCOPE.md](SOURCE_SCOPE.md)。
