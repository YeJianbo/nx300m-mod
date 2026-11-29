# NX300M 夜间任务书（2026-11-19）

状态：已执行（2026-11-20 04:40–05:16 同会话补跑；定时任务三次均未触发）。结果见 `NIGHT_WORK_2026-11-19.md` 与两份验收报告。  
执行窗口：23:30 开工，01:15 前交工作记录；01:30 中期验收；03:30 最终验收。  
工作区：本仓库根目录。实体相机卡可能不在电脑上，**禁止猜测盘符或写卡**。

## 0. 今晚只做两条线

1. **P0 面板/mod 稳定性**：把“用着用着面板打不开”的恢复链补完整，并让下次被 `DISABLED` 停用时留下证据。
2. **P1 LUT 机内一次性混合（B-9³）**：先在相机侧把 A/B 两张直接表合成一张新表，再套原厂 3D LUT；热路径仍然只吃一张表。

不做：泛绿修复、写卡、刷机、发布包、相册/取景新功能。  
P2 只在 P0/P1 全部通过后做，且不纳入今晚验收。

## 1. 硬约束

- 不修改 `outputs/releases/`、`outputs/github-source/` 里的发布快照。
- 不覆盖实体卡上的生产文件；卡若出现，只读核对，不写入。
- 不重编 `nx-remote-controller.arm`（P0-5 除外，且 P0-5 不纳入今晚验收）。
- 每个 shell 改动先备份，再 `sh -n`；每个 C/头文件改动先编译或做静态检查。
- 失败保留现场和日志，不通过放宽测试、跳过校验或改提示文字“解决”。
- 所有今晚产物放 `outputs/night-2026-11-19/`，并在工作记录里列哈希。

## 2. P0 面板/mod 稳定性

### P0-1 验证 `service.sh` 自动重启（repo 已改，需复核）

文件：`mod/deployment/service.sh`

当前状态（11 月 19 日已改并部署过一版）：

- 新增 `stopping`、`restarts`、`ready_at`；
- `TERM/HUP/INT` 改为置 `stopping=1`，不再直接 `exit 0`；
- 主循环在 daemon 意外退出、runtime root 仍有效、且没有 `manual-stop` 时：
  - 关闭 supervisor 锁 fd 8；
  - `exec /bin/sh "$ROOT/start.sh"` 走完整启动链；
  - 每次 boot 最多 5 次，稳定运行 5 分钟后计数清零；
- 关键分支写 `fn-key.log`：
  - `supervisor: daemon exited unexpectedly ... restart N/5`
  - `supervisor: runtime root changed; stopping daemon`
  - `supervisor exit root_present=... stop_request=... stopping=...`

今晚要做：

1. 逐行复核上述逻辑，确认：
   - `manual-stop` 存在时绝不重启；
   - runtime root 变化时只停旧 daemon，不重启；
   - `start.sh` 重入时 stale PID/PHASE 能被清理；
   - fd 8 关闭后 `start.sh` 能重新拿到 service lock；
   - 正常 `stop.sh` 不会被误判为“意外退出”。
2. `sh -n` 和 `dash -n` 都通过。
3. 如有安全的主机夹具，补一个静态/夹具测试；没有就写清楚“仅静态复核”，不要假装实机验证。
4. 记录当前 `service.sh` 的 SHA-256；与卡上备份 `H:\nx300m-mod\.state\service.sh.bak-20261119` 的差异只在预期位置。

验收：语法通过；上述 5 条逐条有结论；没有改动 `start.sh`/`stop.sh` 的既有语义。

### P0-2 `DISABLED` 启动留痕

文件：`mod/deployment/mfw/autoexec-connected.sh`

问题：`[ ! -e "$service/DISABLED" ] || exit 0` 在日志初始化之前，导致被停用的开机完全静默。

今晚要做：

1. 把提前退出改成先写一行再退出，例如：

```sh
if [ -e "$service/DISABLED" ]; then
    mkdir -p "$service/logs" 2>/dev/null || :
    printf '%s autoexec skip: DISABLED marker\n' \
        "$(date -u '+%Y-%m-%dT%H:%M:%SZ')" \
        >>"$service/logs/fn-key.log" 2>/dev/null || :
    exit 0
fi
```

2. 保持检查仍在 Wi-Fi/service 启动之前，不改变停用语义。
3. 用临时目录夹具验证：
   - 存在 `DISABLED` 时退出码 0，日志出现 `autoexec skip: DISABLED marker`；
   - 不存在时仍走原启动路径。
4. 不写实体卡。

验收：`sh -n` 通过；夹具日志行存在；停用时不启动任何服务。

### P0-3 `disable/enable-autostart` 操作留痕

文件：`mod/deployment/mfw/panel-actions.sh`

今晚要做：

1. `disable-autostart` 创建 `SOURCE_ROOT/DISABLED` 后，追加一行：

```text
<UTC> panel action disable-autostart source=<SOURCE_ROOT>
```

2. `enable-autostart` 清除后，追加：

```text
<UTC> panel action enable-autostart source=<SOURCE_ROOT>
```

3. 日志目标优先 `NX_FN_KEY_LOG`；没有该变量时跳过，不影响动作本身。
4. 不改 `source_present`、不把 `DISABLED` 复制进运行中的 RAM root。

验收：`sh -n`；夹具或静态检查确认两行日志；动作语义不变。

### P0-4 `/tmp` 任务目录清理（有条件再做）

现状：

- `lut-panel.sh` 每次打开创建 `/tmp/nx300m-lut-panel.XXXXXX`，`exec nxui` 后不回收；
- `smartfilter-preview.sh` 创建 `/tmp/nx300m-sf-job.XXXXXX`，成功路径也没有统一删除；
- 长时间多次开面板/切 LUT 会慢慢吃 tmpfs。

今晚只做**低风险**的一半：

1. `smartfilter-preview.sh` 成功（`rc=0`）时删除自己的 `$job`；失败仍保留现场。
2. `lut-panel.sh` 如果能在不改变焦点/信号语义的前提下改为“子进程 + wait + trap 清理”，就做；否则只加一个启动时清理**超过 10 分钟**的旧目录的 sweep。
3. sweep 必须：
   - 只匹配白名单前缀；
   - 不跟随符号链接；
   - 只删 `-mmin +10` 的目录；
   - 不删当前 selection 指向的目录。

如果任何一步无法安全验证，**跳过 P0-4**，写进工作记录，不影响今晚验收。

### P0-5 可选：helper 失明看门狗（不纳入今晚验收）

只在 P0/P1 全部通过且时间充足时做设计/原型，不部署：

- `menu_key.h` 每 100–200 ms 用 `EVIOCGKEY` 对比目标键状态；
- 检测到“事件队列没事件、但键状态变化”时合成按下/松开；
- 记录 `grab-suspect` 日志并尝试重开设备；
- 需要重编 `nx-remote-controller.arm`，今晚只允许构建到 `outputs/night-2026-11-19/`，不写卡。

## 3. P1 LUT 机内一次性混合 B-9³

目标：相机侧把 A/B 两张**直接表**按比例合成 `M`，再用 factory 3D LUT 组合出 `C`，最后只 stage 一张表。热路径仍是“一张表 + 强度混合”。

算法定义：

```text
M(x) = (1 - t)·A(x) + t·B(x)              // 9³ 直接表，10-bit
C(x) = M(factory(x))                      // factory 表先作用，再套混合后的 Look
```

说明：现有组合表是 `L(factory(x))`，不是 `factory(L(x))`。因此：

```text
blend(L_A(factory(x)), L_B(factory(x))) == M(factory(x))
```

A 和 B 在颜色语义上等价；B 的优点是量化只发生在组合后的最后一步。

### P1-1 factory 表头

今晚要做：

1. 新增生成脚本，例如 `tools/generate_factory_lut_header.py`：
   - 调用 `tools/stock_lut.py` 的 `factory_3d_lut()`；
   - 校验 2190 words、`max <= 1023`、`word[729]=word[1459]=word[2189]=0`；
   - 输出 `outputs/night-2026-11-19/factory_lut.h`（或 `mod/metol/factory_lut.h`，二选一，保持构建可复现）；
   - 头文件带 `static const uint16_t nx_factory_lut[2190]`、生成时间、源文件 SHA-256 和表 SHA-256。
2. 在 `mod/metol/lut_engine.c` 或新头文件里包含该表。
3. 如果 `project.local.json` 的 rootfs 不可用，记录错误并停止 P1，不要伪造 factory 表。

### P1-2 `nx_blend_cache`

新增 `mod/metol/lut_blend_cache.h`（优先独立文件，避免 `lut_tune_cache.h` 继续膨胀）：

- 输入：`idA`、`idB`、`percentB`（0–100）。
- 校验：
  - `nx_lut_id_valid`；
  - `nx_lut_validate_look` 两张源；
  - 两张 `table.d4lut` 均 4380 字节、9³、10-bit、pad=0。
- 0% / 100%：
  - 直接复制对应源的 `table.d4lut`；
  - 若源有 `table-stock3d.d4lut` 则复制；没有则用 factory 组合生成。
  - 端点必须逐字节等于源表，避免重算引入误差。
- 1–99%：
  - `M[i] = (A[i]*(100-p) + B[i]*p + 50) / 100`，i=0..2189；
  - 对 729 个格点，用 factory 输出的 RGB 在 `M` 上三线性采样，生成 `C`；
  - 写入 `C[729]=C[1459]=C[2189]=0`。
- 输出目录：`looks/nx-blend-<16位hash>/`，包含：
  - `table.d4lut`（M）
  - `table-stock3d.d4lut`（C）
  - `blend.txt`（schema、A/B id、A/B 表哈希、percent、算法 `camera-direct-blend-v1`、factory 哈希、输出哈希）
- 原子发布：私有临时目录 `.nx-blend-<pid>` → `fsync` → `rename`；
- 缓存校验：目录存在时逐字节比较两张表和 `blend.txt`；不一致返回错误，不静默复用；
- 淘汰：参照 `nx_tune_cache_evict`，但只扫描 `nx-blend-*`，最多 24 个，保护当前 selection/saved choice/刚生成的目录；
- 安全：`lstat`、`O_NOFOLLOW`、拒绝符号链接、只删自己拥有的文件。

### P1-3 `lut_engine blend` 命令

文件：`mod/metol/lut_engine.c`

新增：

```text
lut_engine blend <idA> <idB> <percentB>
```

行为：

1. 解析并校验 3 个参数；`percentB` 必须是 0–100 整数。
2. 调 `nx_blend_cache()` 生成/命中目录。
3. 调现有 `stage(path, 100)`（或等价入口）把生成的 `table.d4lut` 交给 loader。
4. 输出：

```text
BLENDED dir=<path> generation=<n> a=<idA> b=<idB> percent_b=<p>
STAGED generation=<n> strength=100 path=<path>
```

5. 失败走现有错误码：2 用法、4 I/O、5 表/源无效；写 journal。
6. 不修改 `nx_lut_ram_blob.c` 的热路径；不增加每帧混合。

### P1-4 测试

至少新增 `tools/probe_lut_blend.py`（主机 Python，读写仓库 `looks/` 和 `outputs/night-2026-11-19/`）：

1. 端点：
   - 0% 的 `table.d4lut` 与 `table-stock3d.d4lut` 逐字节等于 A；
   - 100% 逐字节等于 B。
2. 50%：
   - 用 `tools/nx300m_lut_core.py` 的 `blend_luts(A33, B33, 0.5)` + `tools/cube_to_d4.py` 的 `compile_cube(..., factory_3d_lut())` 生成参考；
   - 与机内 B-9³ 结果比较最大/平均 10-bit 误差；
   - 记录误差分布；如果最大误差超过预定阈值（建议先记录，不强行判失败），在报告里明确。
3. 交换：
   - `blend(A,B,p)` 与 `blend(B,A,100-p)` 的直接表最大误差应为 0 或 ≤1 LSB。
4. 表合法性：4380 字节、max ≤1023、pad=0。
5. 缓存：同参数第二次应命中；改 percent 应 miss；坏表/缺表应拒绝。
6. 所有测试日志写到 `outputs/night-2026-11-19/test-logs/`。

如果主机 Python 能直接调用 C 实现（例如编译 x86 小夹具），优先做；否则 Python 参考实现 + C 代码逐行复核，并在报告里写明验证边界。

### P1-5 构建产物

1. 用项目 Python 构建：

```text
D:\conda\envs\nx300m-mod\python.exe -X utf8 tools/build_lut_mod.py
```

2. 产物应包含 `outputs/metol/lut_engine.arm` 和对应的 SD 增量包。
3. 记录：
   - 文件大小；
   - SHA-256；
   - `versions.txt`；
   - 与卡上现有 `lut_engine.arm` 的大小/哈希差异（只读，不写卡）。
4. 不部署到实体卡；部署清单写到工作记录。

### P1-6 文档

新增 `docs/LUT_IN_CAMERA_BLEND.md`：

- B-9³ 算法和组合顺序；
- A/B 等价性证明；
- 9³ 量化误差和“机内近似”边界；
- CLI 用法、目录布局、缓存/淘汰；
- 与离线 33³ 混合的关系；
- 验收记录占位。

同时更新 `docs/LUT_MIXING_OUTLINE.md` 的状态：机内一次性 B-9³ 候选已实现/待实机，顺序叠加仍未做。

## 4. P2 可选（不纳入今晚验收）

只在 P0/P1 全部通过后做设计，不写生产代码：

- source ID 从 inode 改为卡上持久 UUID，附“重新同步卡片”动作；
- LUT admission 的 8 文件 full hash 缓存（当前每次 2.3 s，cache_hits=0）；
- 面板健康页：daemon/helper 状态、最后按键时间、`DISABLED` 标记、`/tmp` 余量、模块加载数；
- `fn-key.log`/`lens-cs-probe.log` 轮转。

## 5. 验收

### 01:30 中期验收（只读，不改代码）

1. 读 `docs/NIGHT_WORK_2026-11-19.md`。
2. 自己重跑：
   - 所有改动脚本 `sh -n`；
   - `tools/probe_lut_blend.py`；
   - 表合法性/端点/50%/交换/缓存检查；
   - `lut_engine.arm` 产物存在且哈希与工作记录一致。
3. 核对 P0-1/P0-2/P0-3 的代码和测试证据；P0-4/P0-5 只记录状态。
4. 检查没有写卡、没有改发布快照、没有重编 remote（P0-5 除外）。
5. 写 `docs/NIGHT_ACCEPTANCE_2026-11-20_0130.md`：
   - 逐项 pass/fail；
   - 失败证据和最小复现；
   - 是否允许进入 03:30 终验。
6. 不修代码。发现失败只记录。

### 03:30 最终验收（只读，不改代码）

1. 读工作记录和 01:30 验收。
2. 重跑完整测试集；检查 01:30 之后是否有新改动/回归。
3. 核对最终产物哈希、文档、部署清单。
4. 确认没有写卡、没有生产发布改动、没有未声明的二进制变化。
5. 写 `docs/NIGHT_ACCEPTANCE_2026-11-20_0330.md`：
   - 最终 pass/fail；
   - 是否达到“可进入实机部署准备”的 go/no-go；
   - 剩余风险和明确的下一步。
6. 不修代码。

## 6. 交付物

- 源码改动：P0/P1 对应文件。
- `outputs/night-2026-11-19/`：
  - `factory_lut.h`（或等价生成物）
  - `lut_engine.arm`
  - `test-logs/`
  - `hashes.txt`
- `docs/NIGHT_WORK_2026-11-19.md`
- `docs/LUT_IN_CAMERA_BLEND.md`
- `docs/NIGHT_ACCEPTANCE_2026-11-20_0130.md`
- `docs/NIGHT_ACCEPTANCE_2026-11-20_0330.md`

## 7. 停止条件

出现以下任一情况，停止扩大范围，保留现场并写报告：

- factory 表无法从 `project.local.json`/rootfs 校验获得；
- `nx_blend_cache` 的端点不能逐字节等于 A/B；
- 50% 误差大到明显不可用（先记录，不强行通过）；
- 构建工具链不可用或产物无法复现；
- 需要写实体卡才能继续；
- 任何改动会触碰发布快照或相机生产文件。

今晚不以“全部完成”为目标，以“可验收、可复现、没有隐藏写卡”为目标。
