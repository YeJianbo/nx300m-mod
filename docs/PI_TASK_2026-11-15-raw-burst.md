# Pi DeepSeek：RAW 连拍与缓存排空离线定位

用户要求与 Pi ECNU 和主线程一起做拍摄优化；最新修订明确：对焦不做。本任务只做 RAW 连拍、缓存排空和 RAW/RAW+JPEG 处理链。

## 所有权

- 你不是独占工作区。Pi ECNU 任务 b4d3e2f2-2ba7-4764-bf76-c82a93decd7a 已修改 `runtime/lut_ram_blob.c`，负责 Still Hook、SmartFilter/IPCS 交接及其探针，不要修改或撤回这些文件。ZCode 负责 nxui 与面板探针。主线程负责 remote 后台轮询/媒体状态检查对拍摄的竞争及最终验收。
- 你负责新建的离线 RAW 连拍分析工具 `tools/inspect_raw_burst.py`（确有必要时）、相关局部离线 fixture、`docs/PI_WORKLOG_2026-11-15-raw-burst.md` 和 `outputs/review/2026-11-15-raw-burst/`。发现生产修复先给具体位置与证据，不能与 ECNU 同时改生产 runtime。不要改原厂二进制。
- 原厂 rootfs 为 `//wsl.localhost/Debian/opt/nx300m-lab/stock-1.15`；现有 `tools/inspect_capture_save.py`、`tools/pipeline_state.py`、`docs/CAPTURE_TASKS.md` 已有文件写入、计数器和完成语义。先复用，不重复逆向已验证内容。
- Python 仅 `D:/conda/envs/nx300m-mod/python.exe -X utf8`。不用 venv。不接实体，不读 H:，不写卡，不刷固件，不推送发布，不覆盖 preview.8。完整 ARM VM 由 ECNU 优先使用，本任务只做静态 ELF 分析/可隔离用户态有限验证，不开完整 VM。

## 工作

1. 从当前原厂 ELF 导出符号及反汇编确认连拍 drive 对象、RAW done/存储分支、RAW/PP/YCC/编码计数、队列/缓冲申请释放、存储后端完成通知。把静态确认与推测分开，记录库、符号、ELF 地址及调用证据；不能把 idle 或初始计数相等当成本张落盘。
2. 明确 RAW-only 是否仍生成内嵌 JPEG/回放图、RAW+JPEG 增加哪些阶段，以及图像路径中哪些可能触发 Still LUT/预览交接。接口名不足以判定时跟到实际分支，不猜图像尺寸/缓存张数/原厂帧率。
3. 查原厂连拍是否因工作计数、写盘队列或全局同步串行；检查已有 MOD 是否额外介入。优先给出可安全删除的重复工作、无效等待或有证据的 MOD 回归，不能通过跳过 RAW 完成、扩大未经核验内存、减少数据校验、强制禁用预览、拒绝第二快门掩盖。
4. 可离线确认的缺陷做有限可复现反例和修复建议；如果确有独立生产文件可改，先写清所有权和受影响面供主线程合入，不越界。工具自身须可运行并在实际原厂 ELF 上产出有效证据，不只任务计划。
5. 提供最小后续实机采样方案：RAW-only/RAW+JPEG、MF 固定曝光、LUT/取景预览状态、前段连拍节奏/降速点/松手后排空耗时/文件完整性；不把此实机步骤当作离线任务阻塞条件，不在本轮上机。对焦与马达/AF 模式不研究不改动。

## 交付

本轮产物使用上述唯一目录，`result.json` 包含 checked_at、source_identity、确认的调用图/缓冲与完成语义、发现及证据、实际实现/运行命令与退出码、剩余项和最小实机步骤。不存在真实写卡测量就明示缺少设备吞吐数据。不要把静态/VM 时间写成机身 RAW 连拍速度。离开时给主线程实际证据路径，不能只说继续研究。
