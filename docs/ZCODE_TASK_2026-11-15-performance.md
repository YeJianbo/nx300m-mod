# ZCode：继续优化菜单和开机响应

用户授权：继续性能优化，交给 ZCode。使用 Start Plan GLM-5.3-Flash / max，当前开始，按约三小时的工作规模安排；完成有价值的局部改动和验证即可交付，不为凑时长继续改动。

## 基线和已有改动

- 权威工作区为当前工作区，根目录无 Git；`outputs/github-source/nx300m-mod` 只是发布镜像，不在镜像、临时克隆中代替实现。不是独占工作区，先检查活跃写入和 VM，保留别人已有修改。
- 已发布 `v0.1.0-preview.8`，相机源码提交 `84d5767a0fffcdb19ebae32b9a0f4352b1837601`。菜单 `d9023a60dd6ba82ad560494af37cb2943187429f350593da268e0bc8b057db31`，remote `1a986fd0fcd5709bcdef2ce5e778475ea176de705e825b1198b974cbf809c01b`，SmartFilter ABI7 / build `345225401`。这套已写卡、已回读，实体稳定性尚待反馈。只把它作为对照，禁止改写发布附件或原证据。
- 当前工作源码和 `outputs/metol` 已包含后续尚未上机的修改，不能用旧报告声称它们就是已发布版本。先记录本轮起点的源码和二进制身份。
- 当前已实现参考图重建移出 `draw()`、按期限合并请求、去掉连续输入开始时的额外一帧等待；同时改好了相册 Custom 短/长按。保留这些修改，沿当前源码继续。
- 相册最终按键语义：短按 Custom 保留原厂删除；长按 Custom 仍打开 MOD。不要整体禁止相册入口。证据：`outputs/review/2026-11-15-panel-followup/playback-keys-final/report.json`（已通过，软件状态夹具）。
- `sweep-r3`：93 次输入完整消费，wakeups 66→35；CPU 和帧间隔整体改善有限。`sweep-final` 的行复用/多区域 renderer 试验没有收益，`nxui_ximage.h` 已恢复。不要误把撤回代码算作现存优化，也不要照搬再改一遍。
- Windows EXE 刚补到同一 Release。`tools/installer_backend.py`、`tools/nx300m_installer.py`、`tools/build_windows_installer.py`、`tools/test_release_package.py` 的本地修改属于已完成工作，保留，勿改；本轮不再重打 Windows 包。

先按需读 `docs/PI_TASK_2026-11-15-performance.md`、`docs/PI_WORKLOG_2026-11-15-performance.md`、`outputs/review/2026-11-15-pi-performance/result.json`，以及 followup 目录的 `sweep-r3/report.json` 和 `sweep-final/report.json`。旧 LOOK-CACHE、IDLE-CHECK 已在前轮完成，不重复列待做。

## 边界

- 全程离线：不连接或读写实体相机/存储卡，不刷固件，不推送 GitHub，不发布，不覆盖 `outputs/releases/v0.1.0-preview.8/` 与已验收冻结归档。不要访问 H:。不因缺实机停止可离线执行的工作。
- 不修改生产 `runtime/smartfilter_ram.c`、`runtime/smartfilter_session.inc`、`runtime/ipcs_session.c`、`runtime/smartfilter_ipcs.c`、`runtime/lut_ram_blob.c`；保留 Reset、Still IQ、Session、拍照仲裁、RAW、LCD DMA。发现相关风险只记录具体调用链和证据，交回主线程。
- 不恢复菜单实时取景，不换参考图、不添加动画或新的 UI 开关；不牺牲按键事件、终值、画面正确性来换帧率。
- Fn 保存当前款并留在菜单；OK 保存应用并返回取景；MENU 保持退出/草稿语义；触摸与实体键功能均保留。浏览和微调不逐次提交 IPCS。
- Python 只用 `D:/conda/envs/nx300m-mod/python.exe -X utf8`。PowerShell 文本 UTF-8；必要时给构建 PATH 添加 `D:/Program Files/LLVM/bin;C:/Windows/System32`。
- 私有 ARM VM 串行；mount/PID 命名空间隔离，不在共享 WSL mount `/var/run`。保留原始失败日志，停止本轮 VM，删除本轮可重建的大 initramfs 副本，不清理其他任务证据。

## 顺序

1. **测清连续转盘剩余瓶颈，再做小改动。** 复用 `tools/probe_panel_latency_vm.py`，同 VM/素材/输入/参数比较已发布菜单、本轮起点、最终候选；饱和 burst 与真正不顶到参数上限的持续输入分开。现有 sweep 的输入节拍约 150ms，不能拿它宣称连续积压时的最高帧率。先读计时日志，区分事件、参考图、构建绘制指令、CPU 光栅化、XImage 上传的成本。目标是实际响应，不是把 deadline 改成 40ms 就宣称 25FPS。
2. **优先优化切 LUT/微调的重复工作。** 依据上述测量选择少量有效修改：避免同一状态的重复参考图计算、只变参数时的无效绘制、绘制中小状态文件的重复读取、重复加载同一 LUT。已有缓存先确认，不能再造一个平行缓存。状态缓存需在真实动作/打开页/后台任务结束时刷新，不能导致 LUT/预览开关与硬件状态显示不同步。没有收益的 renderer 实验撤回本轮实验部分，保留任务开始前他人改动。
3. **检查开机到面板可用的剩余等待。** 分开记录原厂窗口就绪、Custom ready、服务 ready、面板首帧。BOOT-KEY 快速重试、启动参数、RAM staging 已有优化先复核，不重做。找实际串行等待、重复冷读、无用进程创建；局部修改必须保留原有完整性校验与原厂就绪条件，不能靠提前不安全注入或常驻更多服务提速。没有可离线改善点，写明具体瓶颈和最小实机测量入口即可。
4. **余力继续查测量中最大的菜单热点。** 可以检查字号对应的字形复用、静态背景、绘制状态读取等，但只保留有相同条件前后证据的改动。Still Hook 自然频率缺实机证据，本轮不做生产去重。

## 验证与交付

- 先构建受影响代码，再执行对应必要的现有验证。菜单可用 `tools/build_metol.py --menu-only`；修改 remote 后编译真实 remote。先读取相关探针的参数和依赖，保留测试契约，不降低阈值、不把超时写通过。
- 转盘检查必须包含输入完整、最终数值正确、持续输入中间画面、停止后终值延迟、CPU、帧间隔 P50/P95、最长无绘制间隔；最终画面应与对照一致。报告软件 VM 数字，设备 FPS 另列待测。
- 对改动触及的 Fn/OK/MENU、相册短长按及焦点恢复复用已有针对性回归；隐藏应用等待不能重新产生 zero-timeout 忙循环。旧结果只有源码/产物仍对应时才复用。
- 只在 `outputs/review/2026-11-15-zcode-performance/` 存本轮原始日志、身份记录、最终 `result.json` 和候选资源清单；进度写 `docs/ZCODE_WORKLOG_2026-11-15-performance.md`。不要覆盖其他轮结果。
- `result.json` 包含 checked_at、起点/最终 source_identity、逐项状态/证据、前后条件及实数、builds、reused_tests、remaining、device_steps_minimal、execution_boundaries。只有所有本轮可离线验收项通过时 all_actionable_passed 才为 true。没有性能收益的结果照实写；不要把 wakeups 减少等同于整体 CPU 或设备速度同比改善。
- 若候选打包会覆盖已冻结归档，改为本轮独立候选位置，或只交付真实已测二进制和逐文件身份，说明还缺哪些正式打包门槛。禁止跳过门槛冒称完整发布包。
- 最终交回：实际改动、各项量化收益、构建/检查结果、候选位置、剩余项和最少设备验证步骤。主线程再验收，用户另行决定写卡。
