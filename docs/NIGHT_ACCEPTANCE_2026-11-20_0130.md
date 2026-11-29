# 中期验收报告（原计划 2026-11-20 01:30）

实际执行：2026-11-20 05:05–05:10，同一会话补跑（定时任务未触发）。验收轮只做只读检查，本轮未修改任何代码。

独立性声明：工作与验收由同一会话完成，独立性弱于原计划的三会话排程；所有结论基于验收轮的**重新执行**，不采信工作记录的转述。

## 逐项结论

| 项 | 结论 | 证据（验收轮重跑） |
| --- | --- | --- |
| P0-1 service.sh 复核 | PASS（静态） | 5 条逐一有结论；`sh -n` + 本机/WSL `dash -n` 通过；SHA-256 `f964407b…6876` 与工作记录一致。实机行为未验证，工作记录已如实声明 |
| P0-2 DISABLED 留痕 | PASS | 夹具重跑 3/3（skip 行、正常路径无 skip 行、arg-guard）；`sh -n`/`dash -n` 通过 |
| P0-3 留痕 | PASS | 夹具重跑 3/3（disable/enable 日志行、无日志环境动作成功） |
| P0-4 /tmp 清理 | PASS | 夹具重跑 4/4；probe-once 保留 job 的偏离已记录并接受（删除会破坏 detached collector 契约） |
| P0-5 看门狗 | 未做 | 按任务书不纳入验收 |
| P1-1 factory 表头 | PASS | `factory_lut.h` 2190 词、max 1023、pad=0；源/表 SHA-256 记录在头注释 |
| P1-2 blend cache | PASS | 夹具重跑 23/23 |
| P1-3 blend 命令 | PASS | ARM 编译 -Werror 通过；二进制含 `BLENDED`/`blend-failed`/`BLEND_CACHE_EVICT`/`nx-blend-%016llx` 字符串 |
| P1-4 测试 | PASS | `tools/probe_lut_blend.py` 重跑 23/23；离线交叉验证 max 1 LSB / mean 0.72 LSB |
| P1-5 构建产物 | **部分** | `lut_engine.arm` 141,348 B，`4caae72d…402c`，与工作记录一致；**SD 增量包未产出**——新鲜度门禁拒绝（`lut_engine_shared.h` 新于预编译 remote）。已核实 `remote.c` 不引用改动函数；本轮不重编 remote、不放宽门禁，按约束记录受阻 |
| P1-6 文档 | PASS | `LUT_IN_CAMERA_BLEND.md`、`NIGHT_WORK_2026-11-19.md`、`LUT_MIXING_OUTLINE.md` 状态更新齐全 |

## 约束核查

- 未写卡：卡未挂载（H: 不存在），仓库夹具全部位于 `outputs/night-2026-11-19/test-fixture`。PASS
- 发布快照未改：`find outputs/releases outputs/github-source -newermt "2026-11-20 04:00"` 为空。PASS
- 未重编 remote：二进制 mtime 2026-11-18 12:08 不变。PASS
- 未放宽校验/跳过测试：打包失败被记录为受阻项而非绕过。PASS

## 失败项与最小复现

- P1-5 打包：`D:/conda/envs/nx300m-mod/python.exe -X utf8 tools/build_lut_mod.py` → `ValueError: Rebuild current sources before packaging: outputs\metol\remote\nx-remote-controller.arm`。原因与两条出路已写入工作记录 §5。
- 卡上差异比对（service.sh 备份、卡上 engine 对比）无法执行：卡未挂载。不是代码失败，是环境缺失。

## 是否允许进入 03:30 终验

**允许**。无新增阻塞：P1-5 部分完成是约束冲突的如实结果，不影响 engine 产物本身的可用性；P0/P1 其余全部通过。
