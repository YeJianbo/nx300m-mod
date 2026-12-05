# 首页设备示意图

首页标题区使用 `app/src/main/res/drawable/home_device_cutout.xml`，是一张由基本几何图形拼出的紧凑相机轮廓：机身、顶盖、快门、镜头、握把与模式转盘。它不含三星产品照片、Samsung 标识或任何第三方图像素材，以项目自身主题色绘制，按项目根许可证发布。

示意图只表达"这是一台相机"，不指认具体机型。首页设备名称按实际连接或已保存的型号显示。

此前的 `drawable-nodpi/home_device_photo.jpg`（Samsung Newsroom Korea 发布的 NX300 产品照，2013-01-07，https://news.samsung.com/kr/3848）及其去背衍生图 `home_device_cutout.png` 已于 2026-12-04 从仓库移除：产品照权利归三星电子及相关权利人，公开再分发缺少明确许可依据。

# CXO FilmPack

RAW 显影的胶片色彩引擎与胶片资产来自 [Macchen666816/CXO-FilmPack](https://github.com/Macchen666816/CXO-FilmPack)，固定为 `v1.0.1`、提交 `4ae863da62ae435ed6fd4c72fde02af9271717c4`。NXConnect 保留其 Kotlin 色彩核心，新增 Android RAW 适配、分类选择、强度、分块渲染、取消与配方持久化。

CXO FilmPack 使用非商业许可，允许非商业使用、修改和分发，要求保留版权与许可证并标明修改。许可证全文位于 APK 资产的 `cxo-filmpack/LICENSE.txt`，第三方声明位于 `cxo-filmpack/THIRD_PARTY_NOTICES/`。胶片名称、数据、商标和其他第三方素材仍受各自权利约束；该集成不表示 DxO 或相关品牌授权或背书。
