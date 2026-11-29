# ZCode：面板绘制与 LUT 切换性能收尾

用户要求 ZCode 同时干活；拍摄优先，Pi ECNU max 负责拍摄 runtime，本任务负责面板。直接实施有效优化、构建并验证，不只出审查或计划。

VM 协调更新：主线程在 2026-11-15 05:50:55 UTC 核对 Pi 状态及工作日志，Pi 明确报告「No VM left running. Now write result.json」。本轮拍摄 VM 已释放；启动前仍检查其最终工作日志/自身私有 VM 状态，其他任务不使用完整 VM。主线程 backend-only 构建已完成，不动 nxui。

## 分工与边界

- 使用网关解析的当前权威工作区。根目录无 Git；`outputs/github-source/nx300m-mod` 只是发布镜像，不能替代开发。你不是独占工作区，保留其他人的修改。
- 本任务拥有 `mod/metol/nxui.c`、`nxui_ximage.h`、必要的 `nxui_lut_panel.h`、面板性能探针及本轮产物。主线程把这几处交给你，不同时修改。
- Pi 任务 `b4d3e2f2-2ba7-4764-bf76-c82a93decd7a` 正在处理拍摄软件成本、Still Hook 和 runtime。不要改拍摄 runtime、引擎/部署控制脚本、remote/custom_key 或 Windows 安装器四工具；发现跨界问题写具体证据交主线程。
- 不访问实体卡（包括 H:）、相机或手机，不刷固件、不写卡、不推送发布，不改 `outputs/releases/v0.1.0-preview.8/`。发布菜单 d9023a60 与当前实验产物分开。
- 私有 ARM VM 优先由 Pi 使用。先做本机/用户态一致性与构建，不启动 VM；只有主线程或 Pi 明确确认释放 VM 后，才串行做完整 VM 对照。不要停别人的进程/VM，不在共享 WSL mount `/var/run`；需要 mount/PID 时隔离命名空间。等待协调不妨碍前面的独立工作。
- Python 仅 `D:/conda/envs/nx300m-mod/python.exe -X utf8`。可用 clang `D:/Program Files/LLVM/bin/clang.exe`；WSL 工具链 `/opt/nx300m-toolchain/usr`，原厂库 `/opt/nx300m-lab/stock-1.15`。先核对已有脚本参数，复用有效环境。

## 已有基线与未验收候选

- 上轮已完成：`docs/ZCODE_WORKLOG_2026-11-15-performance.md`、`outputs/review/2026-11-15-zcode-performance/result.json` 及 `parent-acceptance.json`。不要重做上轮开机探针，也不要用重复审查代替优化。
- 上轮同 VM pingpong P50 109→92ms、P95 197→136ms，但 CPU 990→1152ms，多画 5 帧。burst 813 次输入完整，停止后终帧 47→36ms；sweep wakeups 65→34。只能按该输入负载解释。
- 主线程已把基线备份到 `outputs/review/2026-11-15-panel-upload/`：`before-nxui_ximage.h`（7c6cfe099487c27ad97e6cc273e564da77fb19519fdc10beeb6747813e1222a4）、`before-nxui.c`（cfecaff30fe9cac63ab6b565ba315fbbb2aa688eb1fe99f99a2b9fb7e723e4fd）、`before-nxui.arm`（12c08289cb73529148ca2724db443c3d1a6d1a50bdbdf993754ad5ed76b82285）。不得覆盖这些备份。
- 当前 `nx_cpu_upload()` 的 16×16 tile 改为 x 外层/y 内层，使旋转目标写入连续；部分更新每列累计 first/last changed 后合并 bounding box。这个实验只编译成功，还没有像素一致性或性能收益证据。
- 当前还新增阶段计时：`last_rotate_us/last_put_us/last_flush_us`，三处绘制 `XFlush` 替换为 `nx_cpu_flush`；仅测量已有进入 LUT 页的 `XSync`。`PANEL_DRAW` 末尾追加 rotate_us、put_us、flush_us、sync_us，保留旧字段。`tools/probe_panel_latency_vm.py` 尚未解析新字段。先核对实际文件，记录完整起点身份。
- 已成功执行 `tools/build_metol.py --menu-only`。当前二进制是未验收实验，不得当作已发布或已实机验证。

## 要完成的工作

1. 接续当前旋转上传实验，先验证实际函数的像素和提交范围。可写有限 standalone C harness，提取/复用前后实际实现，覆盖整帧、空变化、单像素、稀疏/密集变化、非 16 对齐边界、不同尺寸、XImage 行 padding；检查旋转像素字节、精确 bounding box、计数及 retained image/expose。不要拿独立重写的近似算法冒充生产实现验证。
2. 先构建受影响菜单，再使用受控本机/ARM 用户态对照筛选当前遍历顺序。若算法无收益或回退，撤回仅这轮转置实验，保留有用阶段计时与上轮调度、相册交互修改。不要恢复曾失败的多区域 renderer，不大改 UI。
3. 在实际面板探针中解析追加阶段字段，缺失阶段不得算 0。VM 获准后同条件基线/候选/恢复运行，分清 raster、rotate、put、flush、既有 sync、reference 与 event 时间；至少保留原始日志、输入数、绘制数、CPU、P50/P95、末输入到终帧。持续转盘完整消费输入，中途定期绘制、终值正确且及时显示；空闲不忙轮询。只跑必要既有检查和与本次真实风险对应的有限短测。
4. 找到当前切 LUT/转盘负载里有证据的最大成本后，继续做一项局部有效优化；避免只改探针收工。可优先消除相同状态重复工作或缩小真正无效的绘制成本，不加入常驻 worker、动画或新开关。没有收益就如实保留测量结果和具体下一步，不伪造提升。
5. 保留 Fn 只保存当前款且留菜单、OK 保存应用后回取景、MENU 草稿及退出焦点、触摸/方向键/转盘、相册 Custom 短按原厂删除/长按 MOD。不要恢复菜单实时取景，不替换用户参考图，不降低图片质量掩盖问题，不删除安全校验或减少原厂硬件写表。

## 交付

- 更新 `docs/ZCODE_WORKLOG_2026-11-15-panel-upload.md`；原始日志、候选菜单和 `result.json` 放 `outputs/review/2026-11-15-panel-upload/`，不覆盖 before 文件。
- JSON 包含真实 checked_at、起点/最终 source_identity、modified_files、builds、correctness、逐项 measurements/原始证据、保留或撤回的实验、remaining、vm_coordination、execution_boundaries。只有全部本轮离线可验收项通过，all_actionable_passed 才为 true。超时、非零退出、缺样本不能写通过。
- 最终报告实际改了哪里、同负载改善多少、CPU/内存有无代价、构建与检查结果、产物路径、最小后续实机步骤。当前任务不以上机为前置，不把 VM 数据写成机身帧率。
