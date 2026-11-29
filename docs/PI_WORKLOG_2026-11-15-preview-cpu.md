# PI_WORKLOG 2026-11-15 取景预览 CPU 成本与拍摄资源争用

范围：`runtime/smartfilter_*` 预览路径的每帧软件成本。未涉及 RAW 链、编码写盘、nxui 光栅化、面板、remote。
本轮**没有改动任何生产文件**，只修测量资产与报告。

## 0. 测量口径（先读这段，否则数字会被误用）

下面的毫秒数是在 `qemu-arm-static` 用户态、私有 mount/PID namespace 里测的**进程 CPU 时间**，其中原厂硬件 API（open/close/ade_init/write_lut/flush/ycc/reset/iq_initialize/iq_process/semaphore/geometry）全部替换为**计数替身**，替身的自身耗时是合成的。

因此：

- **可以确认**：这些 API 每帧被调用多少次、传多少数据、MOD 自己那层软件占多少 CPU。
- **不能确认**：真机上这些调用各自多贵、哪一项占大头、真机每帧总耗时。这些需要设备侧逐项计时。
- 绝对值只在同机同编译选项内可比。不要把它换算成帧预算比例，也不要叫它"MOD 真实净成本"。

## 1. 结论

1. 生产预览不付诊断时钟成本。`smartfilter_loader.c:569` 在 `timing_requested<0` 时把 `timing_enabled` 默认为 1，但 `mod/deployment/mfw/smartfilter-live-preview.sh:196` 对 enable-s2 / stock / sync 等真实命令显式传 `--s2 --timing 0`，只有 `test-monochrome-timing` 走 `--timing 1`。（源码确认）
2. MOD 自身软件层（诊断关）在本夹具中为 **0.0091 ms/帧**（run-2，200 帧窗口）。这是保留真实 bridge/ipcs 代码、但硬件 API 为计数替身时的用户态 CPU 成本。
3. 同一次运行里诊断打开后为 **0.0331 ms/帧**，每帧 **46.02 次**时钟调用（约 23 对 enter/leave）。差值 0.0240 ms/帧来自诊断层本身。
4. 每帧确认发生一次完整的原厂事务：1 次 open/close、1 次 ade_init、3 次 729 字上传（2187 字）、2 次 flush 合计 921600 字节、1 次 ycc、恢复期 1 次 reset + iq_initialize(0) + iq_process(0)、4 次 trywait + 4 次 post。**调用次数是确认的，代价未测。**
5. 强度 0 / 未选中 / 拍摄挂起走 passthrough：真实拷贝 1.5×帧（460800 字节/帧）+ 同量 flush，不发起原厂事务。这是 ADE 工作区受管的必要代价。
6. 没有"已定位真实最大耗时"。候选热点见第 6 节，需要在设备上逐项计时才能排序。

## 2. 测量方法与边界

- 真实代码：`runtime/smartfilter_lut_bridge.c`、`runtime/smartfilter_ipcs.c`、`runtime/smartfilter_timing.c` 原样编入。夹具 `scratch/pi-preview-bench.c` 只提供后端替身。
- 调用次序按生产形状：`nx_sf_preview()` → 后端 `stock preview` → 同线程再入 `nx_sf_effect()`（帧上下文仍被占用）。若在 preview 返回后再调 effect，tid 已被清空，会落到 stock 路径 —— 夹具第一版就是这个错误。
- 图像 640×480，stride 640，YCC420 = 460800 字节/帧；平面用静态 `.bss` 缓冲，使 `smartfilter_ipcs.c` 的地址溢出闸门与真机 UDD 缓冲一致。
- 编译：`arm-linux-gnueabi-gcc -std=gnu99 -O2 -Wall -Wextra -Werror -Wno-unused-function ...`。`-Wno-unused-function` 是必需的：真实 runtime TU 里有本夹具不调用的 static 辅助函数，不能据此说"全警告干净"。
- 运行：`qemu-arm-static` + `unshare --mount --pid --fork --mount-proc`，未启动完整 ARM VM（已交其他代理）。

## 3. 每帧实测（run-2，权威）

| 场景 | 帧数 | CPU ms/帧 | 说明 |
|---|---|---|---|
| bridge_disabled | 200 | 0.002245 | 钩子挂着但未启用，直通 stock |
| lut100_zero | 200 | 0.009106 | LUT 100%，诊断关，**MOD 软件层成本** |
| lut100_diag | 100 | 0.033132 | 同上 + 真实诊断层，46.02 次时钟/帧 |
| lut100_synth | 200 | 0.013240 | 替身额外触碰 729 字 + 4 KB，用于分离数据量影响 |
| stock | 200 | 1.579541 | 已启用但无 LUT 选择 → passthrough |
| strength0_zero | 200 | 1.458258 | 强度 0 → passthrough |
| capture_pending | 200 | 1.408164 | 拍摄挂起，预览 200/200 帧不获准，仍出帧 |
| capture_race | 200 | 1.407299 | 帧内到达拍摄请求：begin 后 passthrough |
| stock_synth | 200 | 1.399391 | 对照组 |

passthrough 组的毫秒数被模拟的 memcpy 带宽主导，跨 run 波动 1.39–1.58 ms，只能当量级看。

**SELECT（表混音）每次一次性成本**：run-2 = 0.039626 ms，run-1 = 0.065632 ms，另一次中间运行 = 0.042264 ms（均 200 样本、2187 字）。这是每次选择的成本，不是每帧成本；1.7 倍差异是模拟器噪声，按区间报告，不取平均当单一值。先前报告里写的 0.080311 来自更早的、夹具尚有 bug 的运行，与任何一份保留日志都不对应，已作废。

## 4. 诊断记录覆盖率（本轮修正）

`NX_SFT_FRAMES = 128`。`nx_sft_reserve()` 在 `next_frame` 达到容量后返回 NULL 并累加 `dropped`，不是环形覆盖。所以原先用 200 帧窗口测诊断，只有前 128 帧有记录，后 72 帧既无记录也没有时钟调用，混合出来的 29.45 次/帧不是"启用诊断的每帧成本"。

现在诊断场景窗口缩到 **100 帧**（容量内），并断言：

- `records == frames`（100/100）
- `dropped == 0`
- `next_frame < frame_capacity`（100 < 128）
- `d_rendered == frames`、`errors == 0`、`ipcs_failures == 0`

在这份数据上，诊断启用时每帧 46.02 次时钟调用、0.0331 ms/帧，覆盖率 100%。旧的 200 帧窗口作为 `bench/run-1/` 保留，已标记作废，不再引用。

## 5. 计数口径对齐（本轮修正）

`bridge.stats` 从进程启动累计，包含 20 帧热身：`rendered_cumulative = 220`。报告里所有每帧数据改用**测量窗口差值**：`d_rendered = 200`、`d_passthrough = 200`。原厂 API 计数在热身之后清零，本身就是窗口内计数（`open = 200`、`write_lut = 600`）。

夹具现在同时输出累计值与差值，同一测量区可直接对齐，不会再出现 220 与 200 混用。

## 6. 候选热点（未排序，需设备计时）

1. **每帧 3×729 字 LUT 上传 + 2 次 flush（921600 字节）** —— 帧内最大的数据搬运量。真机代价未测。
2. **恢复期每帧 `reset()` + `iq_initialize(0)` + `iq_process(0)`** —— 每个渲染帧都做一次完整的原厂重初始化。这是源码确认的每帧事务，是否必须每帧都做、真机多贵，都没测。
3. **`ycc()` 每帧对整帧做一次色彩转换** —— 原厂代码，非 MOD 新增。
4. **passthrough 的 1.5×帧拷贝** —— 在模拟里主导软件侧数值，但模拟 memcpy 带宽不能迁移到真机。

第 1、2 项是最值得上设备逐项计时的两个；在拿到真机数据前，不能断言哪一个是真实瓶颈。

## 7. 为什么不改生产代码

- 诊断层减半时钟调用需要缓存 `leave_stage` 时间戳给下一次 `enter_stage`，会把阶段间隙计入后一阶段，改变测量语义；而生产根本不启用诊断，属于"改指标不改真实开销"。
- 关闭诊断时 `nx_sft_enter_stage(NULL,…)` 仍零初始化约 28 字节并返回，每帧约 29 次 ≈ 0.3 µs，低于测量噪声。
- 跳过每帧 LUT 重传要依赖"close/open 后表与缓存仍保留"，离线无法验证，一旦不成立就是画面错误。
- passthrough 的 1.5×拷贝是 ADE 工作区受管的必要代价，删不得。

## 8. 自检与失败可判性（本轮新增）

`main()` 现在断言 55 项：9 个场景存在且唯一、`ipcs_init_rc == 0`、每个选择场景 `select_rc == 0` 且 `profile.generation != 0`、LUT 路径每帧原生计数、`errors`/`ipcs_failures` 为 0、passthrough 场景干净（不发起事务且每帧出一帧）、`capture_pending` 预览被拒 200/200、`capture_race` begin 后 passthrough、诊断覆盖率。

- 正常运行：`BENCH_RUN_RC=0`，`VERDICT {"ok":1,"failures":0}`
- 注入一个缺陷（最后一帧跳过 effect）：`BENCH_RUN_RC=1`，`VERDICT {"ok":0,"failures":22}`，`inject_fail=1`

`run.sh` 已改为传播 qemu 退出码，先前"无论 rc 都 exit 0"的漏洞关闭。

## 9. 未验证项

真机每帧 CPU、各原厂调用的设备代价与排序、`reset/iq_initialize/iq_process` 是否必须每帧执行、loader 子进程租约、设备侧 ms 换算、真机 passthrough 占比、30 fps 下是否实际掉帧。全部为设备侧测量，本轮没做。
