# NX300M 手动镜头调试卡

此入口用于已有 MFW／autoexec 支持的 NX300M，开机后后台采集三次有限状态。默认只读；只有存在与本轮 RUN_ID 匹配的 `ENABLE_NO_LENS_RELEASE` 请求时，才执行一次无镜头释放设置并读回确认，成功后删除该请求。它不启动旧 NXMOD、NXConnect 服务、Custom／Fn 监听或任何进程内补丁，也不刷固件、改快照、改校准及照片。

v5 用于先验证无镜头释放：关机时去掉此前人为压开关的纸片，安装手动镜头，装卡、断开 USB 正常开机。等待约 15 秒后按用户日常的 S 挡尝试拍一张，开机总计停留约 45 秒。此次无需再重复进入无线菜单；Wi-Fi 修复仍是未加载的进程内候选。随后正常关机，取卡接读卡器，让开发端先读取 `nx300m-lens-debug/entry.log`，再读取 `nx300m-lens-debug/logs/<RUN_ID>/`。入口版本为 5；`RUN_ID` 由开发端写入卡上同名文件。同一 RAM 会话内同一 RUN_ID 最多执行一轮，非循环常驻任务；下一轮由开发端换新标识，不需要清除休眠快照。

本轮已完成：round-05 回收确认偏好0→1且读回成功、一次性请求已删除，用户确认 S 挡能拍。SAM_5065／5066 的 RAW＋JPEG 已回收校验，EXIF 为 S 挡1/125秒。无需重复此项测试。用户仍反馈 Wi-Fi 不可用；当前入口没有加载无线补丁，后续工作是实际加载路径，不是再次采集相同门禁状态。证据：`outputs/deployment/manual-lens-debug/card-LOCAL_REDACTED/camera/round-05/report.json`。

`entry.log` 在前置检查前写入，记录进入、启动后台任务和失败原因；若日志仍不存在，只能确认没有留下入口标记，不能仅凭这一点认定固件不支持脚本。后台任务退出时保存已采集的日志，即使采样未全部成功。缺少 boot_id 不再阻断采集。

`session.txt` 记录各样本退出码。`complete.txt` 只说明采集／复制步骤完成，不代表每次读取成功或颜色正常。若进程不可读、型号／字节不符，保留失败原因，不尝试注入、停止或重启相机。

2026-10-27 回收 v2：入口确实执行，三次采样都找到 PID 265 并通过全部 10 项原厂代码核对，但在 singleton 读取处退出 3。原探针对库路径的限定漏掉了匿名 BSS 尾页；两个 singleton 均在 `libiq-fw-slpcam.so` 的 `PT_LOAD` BSS 范围内。修正后仅允许原厂 ELF `p_memsz` 范围内的可读匿名 BSS 尾页，并排除页尾填充、其他库映射及不可读内存。ARM 编译和 9 项合成映射检查通过；尚待下一轮实体采样确认。v3 另记录原厂进程 maps、status 及筛选后的 `LD_PRELOAD`／`NX300M_` 环境设置，用于核对加载条件，不采集全部环境。

同日回收 v3：三次均读到 IQ 和 PP 对象，进程身份与 singleton 指针复核通过；GPIO88=0（检测开关闭合），IQ ready=0、镜头数组计数为0、shading指针为空。用户说明装着手动镜头，并塞了卫生纸压开关，不确定是否生效；此读数确认采样时开关为闭合状态，不能据此说电子镜头已识别。CS 源位于 `/dev/d4_bma` 映射，外部读取返回 EIO，不能确认硬件表内容。原厂进程未映射项目 SO，筛选的 loader 环境为空。两轮相同 boot_id、PID 和 start ticks 不能证明重新执行过原厂 app。

v4 不再读取设备映射的 CS 表，返回 `device_cs_buffer_not_observed`（退出4，部分观察），继续保留 IQ／PP 与身份核对结果。新增只读 `wifi_lens_cache`，来自已核对原厂 getters 对应的三个 UI 缓存：Kmount=`0x4db140`、Lensconnection=`0x4db144`、Lenslock=`0x4db148`。缓存不是实时 driver ioctl 结果，尤其 Kmount 可能尚未刷新。另执行候选释放脚本的 `status` 分支，保存当前无镜头释放偏好；不执行 enable／disable。三次采样约位于启动后0／10／30秒，有限开销后可能略延迟。

v4 实体回收三次均为 Kmount=1、Lensconnection=1、Lenslock=0，无镜头释放=0，14项原厂字节核对全部通过。与原厂分支对应后，Kmount 拒绝块是目前明确的无线拦截条件。v5 不再重复采集相同场景，按用户已有无镜头释放需求准备一次 `enable`；脚本先读合法bool、按需写1，再读回。`no-lens-release.txt` 保留原值／结果，`session.txt` 保留操作及退出码。成功删除请求后，之后启动恢复为只读；失败保留请求和错误，不伪报已开启。该偏好不能单独跳过无线 Kmount 检查。

后续可分别记录“原厂电子镜头关机后换手动镜头”与冷启状态，比较镜头检测、IQ 缓存和 PP 状态。内存快照未加原厂对象锁，不能当作同一瞬间的原子状态；CPU 表也不能代替传感器、DMA 或照片像素。

`candidates/` 里的颜色补丁仅准备在卡上，本入口不会加载 SO。无镜头释放脚本按上述显式请求执行 `enable`，否则只读 `status`；不调用偏好 reset／init／save。颜色及无线候选需要可靠的进程启动加载条件，单独复制 SO 不会生效。详细边界见项目 `docs/MANUAL_LENSES.md`。

## L01 三条件只读采样（无终端用户流程）

目标是区分手动镜头固有偏色与电子头换回后的换镜残留（见 `docs/FEATURE_ROADMAP.md` 的 L01）。三种手动头条件统一命名，各拍 2 组 RAW+JPEG：`manual-cold`（同手动头真冷启）、`manual-swap`（电子头在同一会话中用过、关机换回同一手动头）、`manual-again`（同手动头再次真冷启）。电子头只作 `manual-swap` 前的中间步骤，拍到的电子头照片仅是可选额外数据，不得作默认对照：跨镜头比较会混入两支镜头固有光学差异。本流程只运行只读探针并拍摄 RAW+JPEG：不加载颜色候选 SO，不启用 RAM CS 候选，不写无镜头释放偏好。无镜头释放按用户平时能正常拍摄的装法处理并记录，三种条件保持一致（同一支手动镜头、转接环、朝向、光圈环位置和装法）。

### 会话与 RUN_ID 核对（关机／冷启的实际机制）

后台任务在 RAM 的 `/tmp/nx300m-lens-debug/<RUN_ID>/` 建目录后才采样；同一 RAM 会话内同名目录已存在时只记 `run_directory_already_present`，不再采样。普通关机再开机是休眠恢复：`boot_id` 不变、`/tmp` 保留，换新 `RUN_ID` 即可在同一会话再跑一轮，不需要清休眠快照。真正取下电池后冷启才换 `boot_id` 并清空 `/tmp`。因此每个需要探针的开机步骤，开发端必须在相机关机、卡接读卡器时用现有 `tools/prepare_manual_lens_debug_card.py` 的 update 流程预先写入该轮新 `RUN_ID`（如 `round-L01-manual-cold`、`round-L01-manual-swap`、`round-L01-manual-again`），不加 `--enable-no-lens-release`；update 只替换 `RUN_ID`、探针、说明和 `autoexec.sh`，不改照片、也不删除卡上已有的 `logs/<旧RUN_ID>/`，场景（三脚架、灰墙、设置）在取卡期间不动即可保留现场。已用过的 `RUN_ID` 不得在同一 RAM 会话复用，重做一轮用新标识（如 `round-L01-manual-again-r2`）。

每轮回收后先核对 `logs/<RUN_ID>/session.txt` 的 `boot_id=...`、`complete.txt` 和各采样退出码，再按核对结果分组，并把 `boot_id` 与取电池记录写进拍摄记录：

- `manual-cold` 与 `manual-again` 必须是真冷启：开机前实际取下电池至少 1 分钟，两轮 `boot_id` 必须不同。若只做了普通关机重开而 `boot_id` 与上一轮相同，该轮是休眠恢复、不是冷启，不得标为冷启条件；须换新 `RUN_ID`、实际取电池后重做。
- `manual-swap` 全程（手动冷启后、电子头中间步骤、换回手动头、卡预备期间）不得取电池，其 `boot_id` 必须与 `manual-cold` 相同。若不同，说明中途已冷启、换镜残留前提不成立，整组三条件须从 `manual-cold` 重新开始。
- `boot_id=unavailable` 时冷启／同会话只能记为未核实，不得在结论中宣称两个冷启已核实。

共通拍摄条件（三种条件完全一致）：三脚架固定，均匀灰墙或灰卡布满画面；关闭 LUT、创意滤镜和智能滤镜；固定同一个白平衡设置；用 M 档固定快门、光圈和 ISO，使灰墙约为中灰且直方图不溢出；保存 RAW+JPEG；保持原始 `SAM_` 文件名，不要删除或改名。每轮记录 `RUN_ID`、`boot_id`、装镜头方式、开关机与取电池步骤、电子头中间步骤、拍摄模式与参数、SAM 编号和异常现象。等待约 45 秒是为了让开机 0／10／30 秒的三次只读采样和日志抄回 `logs/<RUN_ID>/` 完成。

| 步骤 | 操作 | 拍摄／探针 |
|---|---|---|
| `manual-cold` | 开发端预备 `round-L01-manual-cold`；相机关机取下电池至少 1 分钟（预备卡期间可同时取电池），装好同一手动镜头与卡后装回电池，正常开机 | 等约 15 秒拍 2 组，开机满约 45 秒后正常关机；探针 `boot_id` 记为冷启会话 |
| 电子头中间步骤（非条件） | 正常关机后在关机状态取下手动头、装电子头（卡保留、电池不取、`RUN_ID` 暂不换，自动入口会因目录已存在不再采样，这是故意的）；不要带电拆装 | 开机等电子头识别稳定（约 15 秒）后至少拍 1 张测试帧确认 capture 管线走过电子头，保留的照片只能标为可选额外数据 `electronic-use`；正常关机后取下电子头、装回同一手动头 |
| `manual-swap` | 关机取卡，开发端预备 `round-L01-manual-swap`（电池仍不取）；装卡，同一手动头已装好，正常开机 | 等约 15 秒拍 2 组，开机满约 45 秒后正常关机；探针 `boot_id` 必须与冷启相同 |
| `manual-again` | 开发端预备 `round-L01-manual-again`；保持手动头安装，关机取下电池至少 1 分钟后装回电池和卡，正常开机 | 等约 15 秒拍 2 组，开机满约 45 秒后正常关机；探针 `boot_id` 必须与冷启不同 |

卡回收后，开发端先完成上节 `boot_id` 核对，把照片按条件复制到 `manual-cold/`、`manual-swap/`、`manual-again/` 文件夹（只复制，不改原卡；可选的电子头照片另放 `electronic-use/`），并以拍摄记录把每组照片与对应 `RUN_ID` 对应（卡上 `entry.log` 会被每次开机覆盖，不能单独用来对应轮次；以各轮 `logs/<RUN_ID>/` 为准）。再运行：

```powershell
python -X utf8 tools/analyze_manual_lens_green_cast.py --dir <照片副本目录> --probe-dir <卡>/nx300m-lens-debug/logs --output outputs/controls/manual-lens/green-cast/l01-<日期>.json
```

工具默认以同手动头的 `manual-cold` 为对照（`reference_group`），对同场景 RAW 与 JPEG 分别报告中心和四角的 G/R、G/B 绝对中位数及相对中心的百分比偏差，并汇总每个 RUN_ID 的探针状态（含 `boot_id`）；照片组与探针 RUN_ID 的对应关系以核对后的拍摄记录为准，工具不自动假定对应。报告中的 `l01_complete`／`l01_completeness` 只有在三种条件各有至少 2 组独立、元数据可核实且 RAW+JPEG 中心及四角 G/R、G/B 均可用的配对时才为真（同一对文件重复输入或跨组复用只计一次，缺测原因见报告的 `reasons`/`excluded_pairs`），缺任何一组或验证不足都会列入 `incomplete_groups` 并告警，不得宣称三组齐全；需要硬性拦截时加 `--require-l01-complete`（报告仍写出，退出码 4）。如确需探索跨镜头差异，显式加 `--reference electronic-use` 自选对照并在结论中写明这是跨镜头比较、混有固有光学差异，不作 L01 默认对照。判读时先看两个冷启条件各自两组重复拍摄的波动范围，再看 `manual-swap` 相对 `manual-cold` 的超出量是否超出该范围、`manual-again` 是否回到冷启范围，并与探针的 IQ／PP 状态和 `boot_id` 核对结果对照。照片和探针的异常分布只能支持或削弱残留表假设；`device_cs_buffer_not_observed` 时硬件 CS 表仍未观测到，不能据此认定修复或启用写入。

停用调试入口可将根目录 `autoexec.sh` 改名，或创建 `nx300m-lens-debug/DISABLED`。此前原有文件已备份到电脑；根目录旧 `nx300m.bin` 已移入 `.nx300m-debug-originals/`，避免被当成当前升级包。不要从该旧文件执行升级。
