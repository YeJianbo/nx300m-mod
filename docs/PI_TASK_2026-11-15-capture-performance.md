# Pi ECNU max：优先优化拍摄链路

用户最新指示：面板也要优化，但拍摄最重要，交给 Pi ECNU 处理。主线程同时负责面板；本任务专门处理拍摄相关的软件开销与已知等待。

2026-11-15 补充分工：用户最新明确「对焦不做」。Pi DeepSeek 任务 `48bd1e12-81e1-492e-8ef6-55cbb46d57b6` 负责 RAW 连拍原厂链路离线定位（见 `PI_TASK_2026-11-15-raw-burst.md`）；ZCode 负责 nxui/面板，主线程只修改 remote 后台辅助进程及验收，均不覆盖本任务 runtime。

## 分工和约束

- 权威工作区为当前工作区，根目录无 Git。不是独占工作区，不覆盖别人修改，不在发布镜像或临时克隆替代开发。
- Pi 负责拍摄运行路径、Still LUT Hook、相关 runtime 头/fixture/测量工具，以及必要的 LUT 引擎和加载控制路径。主线程负责 `mod/metol/nxui.c`、`nxui_ximage.h`、`nxui_lut_panel.h`、面板测量工具，Pi 不修改这些文件或 `outputs/metol/nxui.arm`。Windows 安装器四个工具也不要动。
- 当前开始，按约三小时工作规模持续完成诊断、有效局部实现和必要验证，不只交计划。可离线工作不能以没有实体相机为由停止；实际硬件数字缺证据时如实单列。
- 只做离线：不访问 H: 或其他实体卡，不连接相机/手机，不刷固件，不推送发布，不覆盖 `outputs/releases/v0.1.0-preview.8/` 或已有冻结运行归档。
- 保持原厂 Reset、Still IQ 恢复、IPCS Session、硬件串行锁、拍照仲裁、RAW、LCD DMA 的有效职责，不能删除保护、拦截第二次快门或强制关预览来掩盖问题。不要恢复菜单实时取景。
- 与旧菜单任务不同，本轮授权研究并优化拍摄软件路径；发现明确根因、可复现反例且有对应回归时，可做必要的局部修复。但不要未经证据重构已通过的 IPCS 生命周期/交接模型。
- Python 仅 `D:/conda/envs/nx300m-mod/python.exe -X utf8`，PowerShell UTF-8，必要时 PATH 前加 `D:/Program Files/LLVM/bin;C:/Windows/System32`。VM 私有且串行，mount/PID namespace 隔离，禁止共享 WSL mount `/var/run`。
- 本轮私有 ARM VM 优先供 Pi 使用；主线程先做面板源码/构建，暂不并行开测量 VM。其他任务若确实活跃，先协调，不能停共享服务或其他人的 VM。离开时回收自己的 VM/大 initramfs，保留失败日志。

## 当前基线

- preview.8 刚写卡与发布：菜单 d9023a60、remote 1a986fd0、SmartFilter ABI7 / build 345225401。完整身份在 `outputs/releases/v0.1.0-preview.8/VALIDATION.json` 和 `publication-result.json`。卡回读在 `outputs/review/2026-11-15-card-crash/LOCAL_REDACTED/write-result.json`；这里读已有日志文件，不读实体卡。
- 当前工作树后续菜单是 12c08289、remote c692333d，尚未写卡。本轮只读参考这些菜单改动，不误用旧 source_identity。
- 拍摄重叠交接基线：`outputs/review/2026-11-14-capture-overlap/final/report.json`（三个 runtime 源码、两产物身份及五类交接检查），相册回归在相邻 `playback-regression/report.json`。
- 历史用户故障：选滤镜应用后回拍摄页卡死；预览开时第一张未写完马上再拍会卡死、电源键失效。已有 build345225401 修复候选，当前实机反馈尚未关闭这些项，不宣称已测好。
- 原厂调用方不检查 B2Y Open 返回值；原修复保留 native 生命周期锁交接，750ms drain 超时不能简单 fail-open 到并发硬件或直接拒绝原厂 Prepare。不要回退已有重叠拍摄修复。
- Still 性能旧基线见 `docs/LUT_CAPTURE_PERFORMANCE.md`，测量时每轮原厂 Reset，确保三通道真的写出，不用原厂缓存短路路径对比实际写表。旧文中 build 和毫秒只作历史参考。

## 执行顺序

1. **先复核现有日志和生产调用链，定位真实可优化工作。** 按需读上面的交接/写卡记录、`runtime/lut_ram_blob.c`、`smartfilter_session.inc`、`smartfilter_ram.c`、`ipcs_session.c`、`mod/metol/lut_engine.c`、相关控制脚本和已有拍摄成本探针。区分快门接收、预览让路、原厂 B2Y/Still IQ、JPEG LUT 更新、状态发布、编码/SD 写入。已有日志没有设备时间戳时，明确缺口，不凭 VM 捏造快门到落盘耗时。
2. **优先找拍摄热路径的重复 I/O 和无效提交。** 特别检查 `lut_ram_blob.c` 的 `s->forwarded==7` 后 `publish(s)`：是否同一状态每次生成 JSON、open/write/rename，以及错误、状态变化、文件删除、重注入时的发布职责。允许在保留这些职责和原厂所有写表的前提下，通过内容/版本缓存减少纯重复的状态输出；真实自然调用频率未知，就把收益限定为每次实际调用的软件成本，不能说每张照片节约多少。先测当前读写/系统调用数，再以证据决定实现，不依赖机内增开常驻 worker。
3. **检查选择/LUT 数据缓存和拍摄交接等待。** 复核已有选择 stat 缓存、表缓存、重复校验和缓慢卡上的同步文件读取是否进入拍照线程。缓存必须正确失效于 LUT/强度/路径/文件身份变化、错误及重新加载。确保相同设置的控制操作不重复停启预览或重建整个会话。只减少有证据的无效工作，不缩减必要硬件等待上限。存在实际竞态就用两拍重叠、预览/控制并发的确定性 fixture 先复现再修。
4. **做同条件基线→候选→恢复对照。** 复用 `tools/probe_lut_capture_cost_vm.py` 和现有 runtime/session fixture；先看参数与依赖，只重跑受影响路径。计时区间关闭跟踪输出，真实写三通道，至少覆盖 LUT 关、0%/50%/100%、黑白/彩色、更换选择、错误/删除恢复。测 CPU/墙钟、重复状态写入数/字节数；尽量加入受控慢 I/O，确认不会把新等待塞进拍照关键路径。
5. **交接正确性优先于节约几毫秒。** 改 Still 状态发布，要覆盖同值/不同值、强度变化、文件丢失、写失败同值重试、重注入及恢复原厂。触及 preview/capture/control 交接时，必须覆盖现有 overlapping_capture、delayed_handoff、retained_reference、references_released、uncertain_release_guards、相册切换；计数平衡、原厂写表不能减少，原图/RAW 行为保持。

## 交付

- 先编译受影响代码/产物，再做必要现有测试。生产改动必须有真实有效收益和对应检查；如果某实验无收益，撤回仅本轮实验，保留别人起点改动。
- 进度写 `docs/PI_WORKLOG_2026-11-15-capture-performance.md`，原始证据及 `result.json` 放 `outputs/review/2026-11-15-pi-capture-performance/`。不要覆盖上轮证据、发布附件、已冻结 zip。候选二进制先放本轮独立目录，禁止覆盖主线程菜单产物。
- JSON 写真实 checked_at（从时钟取值，不推测时间）、起点/最终 source_identity、逐项 status/证据、前后测量条件及实数、builds、remaining、device_steps_minimal、execution_boundaries。Guest 非零/覆盖不全/环境超时算失败或未验证。只有本轮全部可离线验收项通过，all_actionable_passed 才 true。
- 明确区分“减少一次 Hook 的软件开销”和“每张拍照更快”；设备编码/SD 物理速度只列待测。不要以拒绝连续快门、禁用预览或整体屏蔽相册交付。
- 最终给主线程：实际改动、改善了哪一段、可量化结果、构建和检查证据、真实候选路径、仍缺的最小实机验证。若没有找到有效优化，也要给出有证据的最大成本与可执行的下一步，不能用泛泛审计代替工作。
