# 最终验收报告（原计划 2026-11-20 03:30）

> **补记（2026-11-20 07:24–07:30，用户授权"继续做"后的后续轮）**：终验时受阻的 P1-5 已解除。
> - `tools/build_remote.py --backend-only` 重编 remote（旧版备份于 `outputs/night-2026-11-19/backups/nx-remote-controller.arm.pre-20261120`，`42111c3b…5df4`；新版 `e6a678f7…bc25`，705,840 B）。符号表对比证实旧 remote 本就落后于共享头（旧含 `nx_lut_sync_preview` 2028B，当前头为 `nx_lut_sync_preview_ex` 5448B，11-19 延迟预览同步机制未进入旧 remote）——重编消除了既有的 engine/remote 语义混搭，不是本轮改动单独引起的重编需求。
> - qemu 冒烟：新旧二进制同参数启动输出逐行一致（`NX_REMOTE_READY model=NX300M version=1.15 …`）。
> - `tools/build_lut_mod.py` 全部门禁通过，产出 `nx300m-lut-mod.zip`（260 文件 / 68 looks / 1,318,804 B，SHA-256 `13f86fa5…33fc`），包内 engine=`4caae72d…`、remote=`e6a678f7…`。
> - 注意：qemu 冒烟只覆盖启动路径；新 remote 携带的 11-19 延迟预览同步行为与本轮 blend 映射的**实机**验证仍属下一步清单第 2 项，已把"remote 重编轮次排期"从下一步清单移除。
> - P0 脚本（service.sh / autoexec-connected.sh / panel-actions.sh / smartfilter-preview.sh）不在 lut-mod 包内，部署走卡上逐文件备份替换或下一轮完整发布（见工作记录 §5 部署矩阵）。
>
> **补记 2（2026-11-20 07:40–08:00，用户授权"自己找问题"优化轮）**：修三类问题——① blend 端点哈希未含源组合表字节 → 源表重生成时该比例永久卡死 rc 5，已修复并加回归用例（probe 24/24）；② lut-panel sweep 守卫初版用单命令重定向 fd，`flock -n 9` 恒失败（sweep 在相机上会是静默死代码），夹具当场抓住，改为 exec 持久 fd + fd 形式 flock（qemu 实测相机 busybox 的持有/冲突/释放语义，另确认 busybox find 支持 -mmin/-exec）；③ fn-key.log 开机轮转实现（660 KB→270 KB 夹具验证）。引擎重编 `d2a94a3e…42279`、增量包重打 `b3d93327…a6ff9`，工作记录 §8 有完整叙事。此轮改动未触碰 admission 键、未触碰发布快照。

实际执行：2026-11-20 05:12–05:16，同一会话补跑（定时任务未触发）。只读验收，未修改代码。

独立性声明：工作、中期验收、最终验收均由同一会话完成（原计划三次排程，应用关闭期间均未触发）。本轮以**完整重跑 + 中期验收后改动核查**替代会话隔离。

## 重跑结果（全部通过）

- 五个改动脚本 `sh -n`：OK（service.sh、autoexec-connected.sh、panel-actions.sh、smartfilter-preview.sh、lut-panel.sh）。
- P0 夹具：fails=0。
- `tools/probe_lut_blend.py`：23/23，离线交叉验证 max 1 LSB / mean 0.72 LSB（与中期验收完全一致，可复现）。
- 产物哈希复核：`lut_engine.arm` `4caae72d…402c`、`factory_lut.h` `536984f5…58b7f`，与工作记录/hashes.txt 一致。

## 01:30 之后无回归

- `find mod tools -newermt "2026-11-20 05:05"` 无源码改动（docs 新增两份验收报告属预期产出）。
- 仓库 `looks/`（测试唯一读取的外部数据源）mtime 2026-11-10/11 未变——测试写入全部限于 `outputs/night-2026-11-19/test-fixture`。

## 约束终检

| 约束 | 结论 |
| --- | --- |
| 不写实体卡 | PASS（卡未挂载；所有写入限于 outputs/night-2026-11-19/） |
| 不改 outputs/releases/、outputs/github-source/ | PASS（04:00 后无文件改动） |
| 不重编 nx-remote-controller.arm | PASS（mtime 2026-11-18 12:08，SHA-256 `42111c3b…5df4` 不变） |
| 不放宽测试/跳过校验 | PASS（P1-5 打包受阻被记录，未绕过） |

## 最终结论：GO —— 可进入实机部署准备（附条件）

P0-1~P0-4 与 P1-1~P1-4、P1-6 全部通过；P1-5 部分完成（engine 产物可用，SD 增量包待 remote 轮次或单文件增量）。无未声明的二进制变化。

**附条件与剩余风险**（部署前必须逐条处理或确认）：

1. **service.sh 自动重启仅静态验证**：真实相机上未跑过重启循环。首次上机观察点：`fn-key.log` 中 `supervisor: daemon exited unexpectedly … restart N/5`、`supervisor exit …` 行；确认 `manual-stop` 后不重启。风险：低（身份绑定与锁协议沿用既有原语）。
2. **blend 重启恢复映射到 A**：记录在案的近似。实机需确认：选择 blend → 拍摄 → 重启 → 恢复的是 A 而非报错。
3. **部署路径二选一**（见工作记录 §5）：remote 重编轮次正常打包，或单文件替换卡上 `bin/lut_engine.arm`（核对 `4caae72d…402c`）。卡上原 engine 需先备份。
4. **P0-2/P0-3 真机留痕**：夹具验证过逻辑，真机 boot 链（`autoexec.sh`→staging）上的实际落卡行为需在卡重插后确认一次。
5. **factory 表内嵌**：engine 二进制增大约 4.4 KB（.rodata 2190 词）；`lut_ram_blob.bin` ABI 未动，无需重刷 blob。
6. **泛绿问题未处理**：用户明确推迟，与本轮无关。

## 明确的下一步

1. 卡重插后（只读核对）：`service.sh.bak-20261119` 差异、卡上 `lut_engine.arm` 与新产物对比、`.state` 标记状态。
2. 实机验收清单：blend 0/50/100 拍摄对比；面板内选 blend 目录 + 强度混合；重启恢复 A；P0-2/P0-3 留痕；service.sh 重启注入测试（kill daemon 观察 restart 1/5）。
3. remote 重编轮次排期，解除打包门禁阻塞。
4. 待办：P0-5 看门狗、混合条目登记 `looks.txt`、顺序叠加。
