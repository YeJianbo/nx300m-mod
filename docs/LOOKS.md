# 相机 LUT 与风格目录

从 [Windows LUT 工作台](WINDOWS_INSTALLER_PUBLIC.md) 导入 `.cube` 或 `.vlt`，转换后写入相机卡。也可通过 [NXConnect](NXCONNECT.md) 管理支持版本上的卡内风格。机身界面见 [LUT 面板](LUT_PANEL.md)。

风格位于卡上 `nx300m-mod/looks/<id>/`，由 `nx300m-mod/looks.txt` 列出。风格 ID 关联当前选择、收藏和微调，改名时使用工作台或 NXConnect。

| 文件 | 用途 |
| --- | --- |
| `look.json` | 显示名称、输入色域、来源和备注 |
| `source.cube` | 可编辑的源 LUT，部分风格提供 |
| `table.d4lut` | 相机读取的 9³、每通道 10 位色彩表，共 4380 字节 |
| `table-stock3d.d4lut` | 一些风格附带的原厂组合表 |

仓库附带 [Hard Mono](../looks/nx300-hard-mono/) 示例。
