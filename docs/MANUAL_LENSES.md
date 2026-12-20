# 手动镜头扩展与换镜偏绿

## 无镜头释放

无电子触点的老镜头和转接环可启用「无镜头释放」。对应脚本读写原厂偏好 `APPPREF_B_ENABLE_NO_LENS_RELEASE`，已在实体 NX300M 的 M/S 档实拍验证。

```sh
/bin/sh manual_lens_release.sh status
/bin/sh manual_lens_release.sh enable
/bin/sh manual_lens_release.sh disable
```

## 无镜头无线

原厂会根据电子镜头与卡口状态限制部分无线入口。MOD 的运行模块对当前机型和原厂版本做核验，在 RAM 中处理无镜头导致的无线入口限制，保留原厂忙态判断。相机包的相关资源位于 **SD 卡根目录的 `nx300m-lens-debug/`**，由安装包的启动入口加载。已在实体相机验证无镜头时可进入无线界面。

## 换镜后边缘泛绿

从有电子触点的 NX 镜头换到转接手动镜头后，部分实拍出现边缘绿／紫偏色。反汇编沿 `libiq-fw-slpcam.so` 的 `CPreProcessorD4::UpdateCsParam` 和 `InitCsParam` 分析表明，断开电子镜头后校正数据来源会被清除。更新函数在没有有效数据时可提前返回，处理器先前收到的镜头色彩阴影校正表可能仍生效。

恢复默认表的方案已通过独立 ARM 桥接和策略夹具。色偏消除和硬件提交时序尚待固定曝光下的 RAW+JPEG 实拍验证，正式菜单当前没有该选项。三条件只读采样与中心、四角 G/R、G/B 测量流程见[手动镜头调试卡](MANUAL_LENS_DEBUG_CARD.md)的 L01 章节和 `tools/analyze_manual_lens_green_cast.py`；该流程不加载候选。
