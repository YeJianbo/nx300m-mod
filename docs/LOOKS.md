# LUT 库与本地转换工具

所有风格存放在 `looks/<id>/` 下，仓库默认附带一套原创 `nx300-hard-mono`（Hard Mono）；更多个人风格的 `.cube` / `.vlt` 可通过 Windows 客户端的「LUT 工作台」可视化导入，或者用这里的 Python CLI 批量处理。

---

## 一、单款风格目录长什么样

```text
looks/my-look/
├── look.json            # 显示名称、输入色域 (srgb 等)、来源与备注
├── source.cube          # 原始可编辑 .cube（若有）
├── table.d4lut          # 编译好的 9³ 10-bit 直接表（4380 B）
└── table-stock3d.d4lut  # 叠加原厂 factory LUT 后的兼容组合表（4380 B）
```

---

## 二、命令行管理（Conda 环境）

```powershell
conda activate nx300m-mod

# 导入 .cube / .dcp / Metol 槽文件并自动编译成 D4 表
python tools/looks.py add "path/to/film.cube" my-look --label "胶片模拟" --input-space srgb
python tools/looks.py add-dcp-look "path/to/profile.dcp" my-dcp --label "DCP 风格"

# 常用维护
python tools/looks.py list                     # 查看已编译风格清单
python tools/looks.py rename my-look "新名称"    # 仅改显示名，不破坏 ID 和选择状态
python tools/looks.py build my-look            # 改过 source.cube 后重编 D4 表
python tools/looks.py sync                     # 同步到本机模拟器环境
```

---

## 三、在 Python 里直接调用（批量导出或预览图）

记得把 `tools/` 加到 `PYTHONPATH`：

```python
from look_library import LookLibrary

lib = LookLibrary()
lib.add_cube("example.cube", "my-look", label="我的风格", input_space="srgb")
lib.build("my-look")
lib.preview("my-look", "sample.jpg", "compare.png", amount=0.8)
```
