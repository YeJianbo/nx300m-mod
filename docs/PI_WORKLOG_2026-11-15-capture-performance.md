# Pi ECNU：拍摄链路软件开销与状态发布节流（2026-11-15）

任务书 `docs/PI_TASK_2026-11-15-capture-performance.md`。本轮只做离线工作：未连接相机或手机，未读写任何实体卡（H: 未访问），未刷固件，未推送发布，未覆盖 `outputs/releases/v0.1.0-preview.8/` 或任何已冻结归档，未修改 `mod/metol/nxui*.c/h`、`outputs/metol/nxui.arm` 与 Windows 安装器。面板部分由主线程负责。

## 1. 起点与基线

起点时钟 `2026-11-15T13:20:12+08:00`。起点身份（SHA256，见 `result.json`）：

| 文件 | 起点 |
| --- | --- |
| `runtime/lut_ram_blob.c` | `5A83DEBA…89D834F9` |
| `outputs/deployment/lut-live-loader/lut_ram_blob.bin` | `702A7552…E1A86D19` |
| `outputs/deployment/lut-live-loader/lut_live_loader.arm` | `270D1ECD…3272DB1` |
| `runtime/smartfilter_ram.c` | `7D7038B3…85A6EE72`（与 2026-11-14 交接报告一致，未改） |
| `runtime/smartfilter_session.inc` | `E9731CB3…FBE448`（同上，未改） |
| `runtime/smartfilter_ram_fixture.c` | `8780A17B…CDB0B492`（同上，未改） |
| `outputs/deployment/smartfilter-session/smartfilter_ram.bin` | `5F669D93…AFBBA991`（同上，未改） |

读过的既有证据：`outputs/review/2026-11-14-capture-overlap/final/report.json`（三项 runtime 源、两产物身份、五类交接检查全部 true）、相邻 `playback-regression/report.json`、`docs/LUT_CAPTURE_PERFORMANCE.md`（选择缓存旧基线）、`outputs/review/2026-11-13-performance-25hz/hook-status/hook-status.json`（上一轮把 HOOK-STATUS 记为“无收益、不启用”）。

旧基线与本轮的关系：`hook-status` 上一轮只统计了“每次更新恰好一次发布”，据此认为去重无收益。该结论只回答了“发布次数是否可减”，没有回答“每次发布要多少系统调用和字节”。本轮从这条缺口继续，先量化单次发布的代价，再决定实现。

## 2. 生产调用链复核：成本落在哪一段

拍摄一次的时间由传感器、原厂 B2Y/Still IQ、预览让路、JPEG 编码、SD 写入决定；本仓库的软件钩子只占其中两小块：

- **Still LUT 钩子**（`runtime/lut_ram_blob.c`，原厂 `CIpcs3DLutD4::Update` → 三条通道写表）。每次 Update 的软件动作：`gettid`、选择文件 `stat64`、trace 开关 `access`、通道 0 的表文件 `stat64`、三通道写表，随后在 `forwarded==7` 时 `publish()`。
- **拍摄交接**（`runtime/smartfilter_session.inc` + `runtime/ipcs_session.c`）：B2Y Open 先 `nx_ips_hold(CAPTURE)` 再 `nx_ips_drain(750)`，让在途预览帧收尾；`nx_sfr_prepare` 再 futex 等 `backend_active` 归零。这两段是必要的硬件互斥等待，本轮不改。

`publish()` 原先每次都做：`getpid`、`open`、`write`、`close`、`rename` 五个系统调用，并在栈上拼约 360–900 字节的 JSON。状态没有变化时，这些工作对拍摄没有任何贡献，纯粹重复 I/O。这就是本轮唯一找到的、有证据的重复工作。

同一路径上也确认了没有第二处重复动作：`ensure_body` 只在 `synced_generation` 变化时下发选择；`nx_sfr_message_handle` 的预览重建以 `(generation<<1)|goal` 为键，并先比较 `s2_path`，相同设置不会重复停启预览或重建会话。这两条是阅读结论，不是本轮改动。

## 3. 改动（`runtime/lut_ram_blob.c`）

在既有 per-slot 缓存模式（`table_caches[]`、`selection_caches[]`）旁边新增 `publish_caches[]`，**不改变** loader 配置 ABI（仍 196 字节）、上下文 stride（仍 4732）、原厂写表、原厂 Reset、三通道提交、选择/表缓存、trace 通道。

`publish()` 现在：

1. 用 FNV-1a 对“状态身份”做 32 位散列：root、选择路径、generation、strength、active、composition。派生出的 `stage`/`composition` 文本是这些字段的函数，因此不需要单独入键。
2. 命中条件（全部满足才跳过）：上次发布成功且散列相同、距上次发布不足 32 次 Update、`/var/run/nx300m-lut-status.json` 的 `stat64` 身份与“上次自己写出的文件”完全一致。
3. 跳过时只 `++skips` 并返回，不做 open/write/rename。
4. 发布成功后才记录文件身份（device/inode/mode/size/mtime/ctime）；写失败或 rename 失败**不写缓存**，下一次 Update 重试。
5. JSON 增加 `stats.publish_skips`，使“这次的计数是快照、其间还有多少次被节流”对外可见。

保留的职责：首次发布、任何状态变化（路径/强度/generation/active）、错误与恢复（`active` 由 1 变 0 即变散列）、状态文件被删除或被外部改写（stat 身份不符）、写失败重试、散列相同但计数已滞后 32 次时的定版刷新。

`PUBLISH_REFRESH_UPDATES = 32` 是刻意的有界刷新：`stats.updates` 是文字记录过的采样手段（用一段时间内的增量估调用频率），无限期不刷新会破坏它。以 32 为界，计数的最大滞后是 31 次 Update，采样误差在这一量级内可算。

编译与契约检查：`tools/build_lut_ram_blob.py` 输出 `context_stride=4732`、`config_abi_bytes=196`、`no_runtime_relocations=true`、`no_libc=true`，build tag `2029728274`；`tools/build_lut_live_loader.py` 通过 stock ELF 身份校验并生成匹配 tag 的 loader（`lut_build_contract.identity()` 要求两者同 tag）。

## 4. 测量：同一次 VM 启动内的基线→候选对照

工具 `tools/probe_capture_publish_cost_vm.py`：在**同一次**私有 ARM VM 启动、同一个 fixture 进程上，先 apply 候选镜像测 4 组，再 apply 起点镜像测 2 组，最后 restore 并测 stock-after。区间内关闭 trace，每次 Update 前执行原厂 `Reset`（`reset_each=true`），真实写出三通道；每批 256 次 Update，9 批取中位数。

证据：`outputs/review/2026-11-15-pi-capture-performance/run-1/`（VM 已停止，`report.json.passed=true`）。

| 场景 | 起点镜像 ms/次（墙钟） | 候选 ms/次（墙钟） | 变化 |
| --- | ---: | ---: | --- |
| 无钩子前测 | 0.0141 | — | — |
| LUT 100% | 1.7584 | 0.7195 | **−1.0389（−59.1%），比值 0.409** |
| LUT 50% | 1.8851 | 0.7591 | **−1.1260（−59.7%），比值 0.403** |
| LUT 0%（保留适配器） | 未测 | 0.5739 | — |
| 无钩子后测 | 0.0171 | — | — |

线程 CPU 与墙钟同步（例如 LUT 100%：1.7481 → 0.7124 ms/次），说明减少的是本线程实际工作，不是等待。

发布计数（同一 VM，来自状态文件自身计数）：

| 阶段 | 起点镜像 | 候选 |
| --- | --- | --- |
| LUT 100%：Update / 发布 / 跳过 | 2305 / 2305 / — | 2305 / 73 / **2232** |
| 每次发布对应更新数 | 1.0 | **31.6** |
| LUT 50%：Update / 发布 | 2305 / 2305 | 2305 / 73 |

每次发布写出约 360 字节，即同一阶段的状态文件写入量从约 830 KB 降到约 27 KB（−96.7%）。

三通道正确性：`run-1` 的 `analyze` 对每个变体逐字比对 2190 个 16-bit 字三通道镜像——stock 场景等于原厂表、100% 等于目标表、50% 等于逐字 `(a+b+1)/2`；`restore.json` 中 `restored=true`，原厂槽位已恢复。

### 这条数字该怎么读

QEMU 全系统模拟里系统调用相对设备贵一到两个数量级。按代码统计，一次 Update 的系统调用是 **9 → 5**（`gettid`、选择 stat、trace access、表 stat、发布 5 个 → 发布降为 1 个 stat），发布路径字节约 **360 → 11**（每次平均）。因此可以确定的是：

- **减少的是一次 Hook 调用的软件开销**：VM 内该钩子路径 2.4 倍变快，绝对量 −1.04 ms/次（100%）、−1.13 ms/次（50%）。
- **不能换算成“每张照片快多少”**：原厂相机一次拍照调用 Update 的次数离线未知；按设备系统调用量级（每个约几微秒）推算，单次 Update 省下的量级是几十微秒，而一张照片的落盘由传感器/编码/SD 主导。设备上的真实收益必须实测。

## 5. 正确性验证

### 5.1 状态发布职责（本轮改动专属）

`tools/probe_capture_publish_obligations_vm.py`，真原厂 Update + UDD RAM 写表，证据 `obligations-run-1/`，`passed=true`：

| 检查 | 结果 | 依据 |
| --- | --- | --- |
| 首次发布 | 通过 | `steady-a`：`stage=forwarded-to-stock-api` |
| 同值不重写 | 通过 | 32 次更新 → 发布 +1、跳过 +31（`unchanged_state_delta`） |
| 文件被删除 | 通过 | 删除后一次更新即恢复为当前状态 |
| 文件被外部改写 | 通过 | 外部写入 `{"stage":"foreign","active":9}` 后被覆盖回真实状态 |
| 强度变化 | 通过 | 100 → 40 立即重发，文件内 `strength=40` |
| 路径变化 | 通过 | 切换选择后 `selection_path` 指向新表 |
| rename 被阻塞 | 通过 | 目标路径替换为目录时 4 次更新未崩溃、未写陈旧文件，钩子仍在计数 |
| 阻塞解除 | 通过 | 恢复路径后立即重发 |

### 5.2 既有 loader 夹具全量套件

`tools/probe_lut_live_loader_vm.py --build-dir …/candidate`，证据 `suite-candidate/`，`passed=true`。覆盖并全部通过：懒装入后的首调用、已知镜像恢复、未知镜像拒绝且不写槽、目标身份保持、原厂缓存参数重载、原厂选择恢复、0% 原样指针、100% 缓存平面转发、同选择读缓存命中、同尺寸原地编辑/删除/恢复失效、重复 apply、恢复后再 apply、直接源分支、共享 RAM 绑定；`physical_camera_verified=false`，VM 已停止。

### 5.3 连续拍摄交接回归

`tools/probe_capture_overlap_vm.py`，证据 `overlap-regression2/report.json`，`passed=true`：`overlapping_capture`、`delayed_handoff`、`retained_reference`、`references_released`、`uncertain_release_guards` 全部 true。三项 runtime 源的哈希与 2026-11-14 交接报告记录值一致，本轮重新构建的 `smartfilter_ram.bin` 也与报告产物同为 `5F669D93…AFBBA991`，即交接模型与其证据的字节内容未变。

第一次重跑在取回证据时失败：guest 夹具本身跑完（exit 0、`CAPTURE_OVERLAP_PROBE_DONE`），但模拟内核把一行 `hrtimer: interrupt took 30547120 ns` 插进了 `sha256sum` 的输出行，采集正则的行尾锚点因此不匹配（串口原文：`1ea5827d…e315ffe  /tmp/smartfilter-evidence.tar.gz[   87.344473] hrtimer: interrupt took 30547120 ns`，同段仍打印了 `ARCHIVE_BYTES=6631` 与 `__ARM_VM_END_…__:0`）。去掉了该采集正则的行尾锚点（`tools/probe_smartfilter_vm.py`，分块与整档仍按 guest SHA256 校验），第二次重跑通过。这是测量工具的问题，不涉及拍摄路径。

那一次失败运行的目录在收尾清理大 initramfs 时被一并删除，现存记录只有上面这段串口原文与第二次通过的完整证据。

## 6. 净结果

- 拍摄链路唯一找到的重复软件工作：状态发布的重复 I/O。已按内容/版本缓存节流，保留全部发布职责。
- 单次 Update 系统调用 9 → 5，状态写入字节每阶段 −96.7%；VM 内钩子路径 −59%（100%）与 −60%（50%）。
- 原厂写表、Reset、Still IQ、IPCS Session、拍照仲裁、RAW、LCD DMA、连续拍摄交接一行未动。
- 未在实体相机上验证：快门到落盘、JPEG 编码、SD 写入、25/30 Hz 预览、以及原厂一次拍照调用 Update 的真实次数。

## 7. 仍未验证（需实机）

最小实机步骤：固定场景/曝光/照片格式，分别拍「滤镜关」「黑白 LUT 100%」「彩色 LUT 50%」，各拍 5 张并连拍 3 张，记录快门到写入完成的墙钟；同时采 `stats.updates/ipcs_completes/publishes/publish_skips` 一组读数，确认设备侧 Update 频次与节流比例，再决定是否需要把 `PUBLISH_REFRESH_UPDATES` 调大。
