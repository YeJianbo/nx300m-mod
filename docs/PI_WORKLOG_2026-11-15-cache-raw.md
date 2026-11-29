# PI_WORKLOG 2026-11-15 LUT 缓存可靠性 + NXConnect 高位深 RAW

任务书：`docs/PI_TASK_2026-11-15-cache-raw.md`。A 已完成后先通报父线程，再进入 B。

## A：LUT 缓存

### A.1 空槽提前 break 漏命中（已修）

`nx_table_cache_load` 原来在扫描循环里 `if (!s->used) { victim = i; break; }`，遇到第一个空槽就跳出，于是**后面槽里的同路径命中项永远看不到**：文件被重新读一遍，再存进前面那个空槽，造成**同一路径两个槽**。

修法：整表扫描完再选受害者，优先级 同路径但身份已变（就地复用该槽）→ 首个空槽 → LRU。存储时额外遍历一次，把任何残留的同路径槽降级，保证"一个路径最多一个槽"的不变量。

### A.2 读后身份检查（已修）

原来只有一次 fstat（open 之后、read 之前），且缓存身份取自 open **之前**的 `stat()`。现在：

1. `stat(path)` → `st`（路径身份）；
2. `open(O_RDONLY|O_NOFOLLOW)`；
3. `fstat` → `opened_at`，必须与 `st` 元数据相等，否则拒绝；
4. 读满 4380 字节 + 1 字节越界探测；
5. **read 之后、close 之前**再 `fstat` → `closed_at`，必须与 `opened_at` 相等，否则拒绝；
6. 任一步失败：不写 `out`、不入缓存、错误计数，调用方拿到 `-EIO`，下次调用重试。

缓存身份改为记录 `closed_at`（在读校验通过后取到的最终身份）。

明确边界：这是**元数据相等**，不是并发原子快照。写方在同一文件系统时间戳粒度内、以相同大小和相同 inode 原地重写，仍然看不出来。这一点写进头注释，没有夸大。

### A.3 写方现状（调查结果，跨界部分交父线程）

- **`looks/nx-tune-<hash>/`（同文件 `mod/metol/lut_tune_cache.h`）**：`nx_tune_cache()` 在私有临时目录写完后 `rename()` 发布目录，路径由输入表 + 调整参数的 hash 决定。**唯一内容路径 + 原子发布，发布后不可变**，身份检查足够。
- **`looks/<id>/table.d4lut`（源 look 表）**：在本仓库内**没有写入方**。树内只有读方（`nxui_lut_panel.h:367`、`lut_tune_cache.h:169`）。写入来自树外（App/FTP/主机侧导入）。→ **跨界，报父线程**，具体路径模式：`<data_root>/looks/<id>/table.d4lut`，以及同名 `table-stock3d.d4lut`。
- **`nx_table_cache_invalidate()` 全仓没有任何调用者**（只有 `mod/metol/lut_table_cache.h:76` 的定义）。头注释原先声称"save/import/delete/reset 会调用"，与代码不符。已把注释改成事实描述，并写明：若将来出现就地重写已发布表的写方，必须在写完后调用它。

结论：本轮只保证缓存能准确覆盖的范围——外部 rename/替换、大小变化、任何 mtime/ctime 变化、open 到读末之间被改动。不扩大到所有持久化重构。

### A.4 构建与验证

- 交叉编译（`build_metol.py` 同参数，`-std=c99 -O1 -Wall -Wextra -Werror`）：`outputs/review/2026-11-15-cache-raw/candidate/lut_engine.arm`，`A_ENGINE_BUILD_OK`，`build.stderr` 空。未覆盖 `outputs/metol/lut_engine.arm`。
- 头文件里的小辅助函数统一 `static inline`，避免某 TU 未调用时触发 `-Werror=unused-function`（上一轮 AR-1 同类问题）。
- 主机夹具 `scratch/pi-table-cache-test.c` + 注入 shim `scratch/pi-table-cache-inject.c`，探针 `tools/probe_lut_table_cache.py` 同时跑 baseline 与 candidate。

**Candidate（修复后）全绿**

| 用例 | 结果 |
|---|---|
| 空槽在命中前（A,B 缓存后 invalidate A，再读 B） | 命中，reads 保持 2，无重复槽 |
| A→B 循环 20 轮 | reads=2，hits=18，每次字节与文件一致 |
| 读中原地改动（LD_PRELOAD 在真实 read 边界重写） | `-EIO`，`out` 未被写（全 0xAA），未入缓存，`misses` 不增 |
| 改动后重试 | 成功，字节正确；再读命中，reads 不再增长 |
| 缺失/尺寸错误 | `-ENOENT`×2，不入缓存，`reads==0` |

**Baseline（原始头）精确复现缺陷**

| 缺陷 | 证据 |
|---|---|
| 空槽漏命中 | `empty_slot_before_hit_no_reread` FAIL，reads 3（应 2） |
| 同路径重复槽 | `no_duplicate_slot` FAIL，dup=1 |
| 读中改动被接受 | `read_change_rejected` FAIL，返回值 0，`errors=0`、`misses=2`——把读中改动的表当有效表缓存并返回 |

`outputs/review/2026-11-15-cache-raw/report.json` 记录 candidate 全通过、baseline 三项缺陷复现、源码 sha256 与原始日志。

### A.5 A 的剩余

- 真机卡上的时间戳粒度与写入行为未测；"同 tick 同大小同 inode 原地重写"仍不可见，需写方遵守发布协议或调用 invalidate。
- 无并发读者测试（夹具单线程，刻意不依赖线程随机竞态）。

## B：NXConnect 高位深 RAW

（进行中，见后续 checkpoint）
