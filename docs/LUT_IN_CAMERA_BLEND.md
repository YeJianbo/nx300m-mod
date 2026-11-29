# 机内 LUT 一次性混合（B-9³）

日期：2026-11-20（夜间任务 2026-11-19 产出）。状态：主机测试 23/23 通过；ARM 构建通过；**实体相机未验收**。

## 1. 是什么

在相机侧把两款已有 Look 的**直接表**按比例合成一张新表，再用原厂 factory 3D LUT 组合出配套的组合表。热路径不变：`lut_ram_blob.c` 仍然只加载一张表 + 强度混合，不引入逐帧多 LUT 运算。

```text
M(x) = (1 - t)·A(x) + t·B(x)        // 两张 9³ 直接表，10-bit 整数混合
C(x) = M(factory(x))                // factory 先作用，再套混合后的 Look
```

CLI 入口：

```text
lut_engine blend <idA> <idB> <percentB>
```

`percentB` 为 0–100 整数（B 的权重）。0% = 纯 A，100% = 纯 B。

## 2. 与离线混合的关系（A/B 等价性）

现有编译器产出的组合表是 `L(factory(x))`（先 factory，后 Look），不是 `factory(L(x))`。因此：

```text
blend(L_A(factory(x)), L_B(factory(x))) = M(factory(x)) = C(x)
```

即“先混合两张组合表再上机”与“机内先混合直接表再组合”在颜色语义上完全等价；B-9³ 的唯一优势是把量化留在组合后的最后一步（离线流水线在 33³ 重采样后才混合，两者都对，精度路径不同）。

实测（`tools/probe_lut_blend.py`，50% 交叉验证）：机内 B-9³ 输出与离线 33³ `linear-srgb-output-v1` 流水线逐 10-bit 词比较，最大误差 **1 LSB**，平均 0.72 LSB，95/99 分位均 ≤1，没有超过 4 LSB 的词。

## 3. 数据布局

生成目录 `looks/nx-blend-<16位FNV hex>/`：

| 文件 | 内容 |
| --- | --- |
| `table.d4lut` | M：混合后的直接表（4380 字节，3×730 词，pad=0） |
| `table-stock3d.d4lut` | C：`M(factory(x))` 组合表 |
| `blend.txt` | 配方与来源（见下） |

`blend.txt` 固定 `key=value` 行格式（无时间戳，内容确定性，可逐字节校验）：

```text
algorithm=camera-direct-blend-v1
a=<idA>
b=<idB>
percent_b=<p>
a_table_fnv1a=<hex>
b_table_fnv1a=<hex>
factory_fnv1a=<hex>
table_fnv1a=<hex>
stock3d_fnv1a=<hex>
table_source=copied|blended
stock3d_source=copied|composed
endpoint=0|1
```

哈希为 FNV-1a 64（与 tune cache 同族的非加密来源哈希）；正确性不依赖它——缓存命中一律逐字节比对。

目录名哈希输入：算法标签 + idA + idB + percent 十进制 + A 表 4380 字节 + B 表 4380 字节 + **两源组合表字节（存在时）** + factory 表 4380 字节 + 两源组合表可用性标志 + 输出格式标签。

> 2026-11-20 优化轮修订：源组合表字节纳入哈希。此前若某个源的 `table-stock3d.d4lut` 被重新生成（内容变化、直接表不变），端点混合的哈希不变 → 旧目录的逐字节校验永远失败 → 该比例**永久卡死 rc 5**。修订后落到全新目录；旧目录由淘汰器回收。`blend.txt` 相应增加 `a_stock3d_fnv1a` / `b_stock3d_fnv1a` 两行（无则 `-`）。

## 4. 端点与组合规则

- **0%/100%**：直接复制对应源表，逐字节等于源（不重算）。源有 `table-stock3d.d4lut` 则复制；没有则用内嵌 factory 表对源直接表组合生成。
- **1–99%**：`M[i] = (A[i]·(100-p) + B[i]·p + 50) / 100`（含 pad，结果仍为 0）；对 729 个格点用 factory 输出在 M 上三线性采样生成 C。
- factory 表由 `tools/generate_factory_lut_header.py` 从已验证的 rootfs 拷贝（`libiq-fw-slpcam.so`，符号 `CIpcs3DLutD4::m_sRLutE/m_sGLutE/m_sBLutE`）嵌入 `mod/metol/factory_lut.h`；表 SHA-256 `8e90e5a7…09a07a`。rootfs 不可用时生成脚本直接失败，不伪造。

## 5. 缓存与淘汰

镜像 `nx_tune_cache` 的契约：

- 命中校验：目录存在时逐字节比较两张表和 `blend.txt`；不一致返回 rc 5，**绝不静默复用**。
- 原子发布：私有 `.nx-blend-<pid>` 目录（0700/0600/O_NOFOLLOW/fsync）→ 单次 rename → 目录与 looks 目录 fsync。
- 淘汰（`nx_blend_cache_evict`）：只扫 `nx-blend-` 前缀（名字必须为 9+16 位 hex）、lstat 不跟随符号链接、只删生成器自己的三个文件、保护当前 RAM selection、两个有效 choice 槽、legacy 记录和刚生成的目录；最多保留 24 个，新鲜（<60s）目录免淘。
- session 表缓存复用 `lut_table_cache.h`（dev/ino/size/mtime/ctime 身份校验）。

## 6. 选择恢复语义（实机注意）

保存的 choice 记录混合目录路径。`nx_lut_selection_id` 对 `nx-blend-` 前缀解析 `blend.txt` 的 `a=` 行，把恢复映射回**主源 Look**（A）：

- 好处：重启后 saved choice 不会因为目录里没有 catalog 条目而把 boot/restore 卡死（`missing from catalog`）。
- 代价：混合结果是**会话级选择**；重启后恢复的是 A（零微调），不是混合表。这是记录在案的近似，不是 bug。
- 若要混合条目出现在面板目录并跨重启可选，需要登记 `looks.txt`（本轮未做，避免改动目录契约）。

## 7. CLI 行为

```text
lut_engine blend <idA> <idB> <percentB>
BLENDED dir=<path> generation=<n> a=<idA> b=<idB> percent_b=<p>
STAGED generation=<n> strength=100 path=<path>; awaiting original firmware LUT callback
```

- 参数校验失败 rc 2；I/O 失败 rc 4；表/源无效 rc 5（与现有错误码一致）。
- 成功/失败都写 `nx_lut_journal`（`blend` / `blend-failed`）。
- stage 走既有 `stage_full`（强度 100），失败返回其错误码；预览同步仍由 stage 内部的 `nx_lut_stage_with_strength` 处理。
- `lut_engine.c` 的 `stage()` 重构为 `stage_full(path,strength,gen_out,announce)`：blend 需要拿 generation 并按固定顺序打印两行；其他调用方行为不变。

## 8. 验证记录（主机，2026-11-20）

`tools/probe_lut_blend.py`（WSL Debian x86 夹具，直接编译真实 C 实现）23/23 通过：

- 端点 0%/100% 逐字节等于源表；
- 无组合表源的端点生成 C 与 Python 参考逐字节一致；
- 50% 直接表/组合表与 Python 逐字节镜像完全一致（IEEE 双精度、相同求值顺序）；
- 交换律：`blend(A,B,30)` 与 `blend(B,A,70)` 逐字节相同；
- 表合法性（4380 词、max≤1023、pad=0）；
- 缓存命中不改写目录；percent 变化产生新目录；污染/缺文件 rc 5；坏 id rc 2；缺 look rc 5；percent 101 rc 2；
- FNV 目录名与独立 Python 计算一致；
- 离线 33³ 交叉验证：max 1 LSB / mean 0.72 LSB。

**验证边界**：主机夹具验证的是 `nx_blend_cache` 的真实 C 代码；ARM 产物只做编译级验证（`tools/build_metol.py`，-Werror）；stage/hook 链与实机表 callback 未验证，等实体卡阶段做。

## 9. 构建与部署状态

- `outputs/metol/lut_engine.arm` 已重编（141,348 字节，SHA-256 `d2a94a3e…42279`，含 2026-11-20 优化轮的哈希修订），包含 blend 命令与内嵌 factory 表。
- `outputs/deployment/lut-mod/nx300m-lut-mod.zip` 已重新打包（1,319,175 字节，SHA-256 `b3d93327…a6ff9`），含本轮的 `lut-panel.sh` sweep 守卫。
- **SD 增量包未重新打包**：`tools/build_lut_mod.py` 的构建新鲜度门禁正确拒绝——`lut_engine_shared.h` 比预编译的 `nx-remote-controller.arm` 新（改动头文件后必然如此）。已核实 `remote.c` 不引用本轮改动的函数（二进制行为不受影响），但门禁按 mtime 工作，本轮既不允许重编 remote、也不允许放宽门禁。部署时二选一：
  1. 在允许重编 remote 的轮次里重编后正常打包；
  2. 单文件增量：只替换卡上 `bin/lut_engine.arm`（用上面的哈希核对）。
- 卡当前不在电脑上；本轮未写卡。

## 10. 后续（未做）

- 实机验收：blend 三档（0/50/100）上机拍摄对比、面板里选 blend 目录后的强度混合、重启后恢复 A 的行为确认。
- 混合条目登记 `looks.txt`（跨重启面板可选）。
- 顺序叠加 `B(A(x))`：仍按 `docs/LUT_MIXING_OUTLINE.md` 属后续扩展。
