# 2026-11-18 上卡部署记录

## 部署内容

卡 `H:/nx300m-mod/`（读写均经用户明确要求"上卡啊 我测一下"）。

| 文件 | 部署前 | 部署后 |
|---|---|---|
| `bin/nxui.arm` | `a9995a43bdcc1f7c` | **`18c9e7b9e177e8a5`** |
| `web_root/index.html` | `93843627ed787c64` | **`dd57c51096a7c70b`** |
| `lib/lut-compat/blob-c566fb27e1e7c8f8.bin` | 缺失 | `c566fb27e1e7c8f8`（补旧镜像，供 loader 恢复匹配） |

其余已就位无需改动（部署前核对一致）：`bin/lut_live_loader.arm` `43186181…`、`bin/lut_engine.arm` `5130711a…`、`lib/lut_ram_blob.bin` `8d31572b…`、`bin/nx-remote-controller.arm` `03899a23…`、`lut-load.sh` `fb78ccb9…`、`lut-panel.sh` `2e2d38b9…`、`lut-boot.sh` `b0b9fcf0…`、`lut-cycle.sh` `23d1f760…`。

## 备份（可回退）

`scratch/card-backup-20261118T100937/`
- `bin/nxui.arm` = `a9995a43bdcc1f7c`（AGY 版）
- `web_root/index.html` = `93843627ed787c64`

回退命令：把上述两文件覆盖回 `H:/nx300m-mod/` 对应路径即可。

## 验证

- 卡上 105 项 `runtime-files.list` 全部存在，`missing=0`。
- 四个关键件回读哈希与工作区逐字节一致。
- `bin/nxui.arm` 与 VM liveview 回归实际测试的二进制**同一哈希** `18c9e7b9…`（该回归 `passed=true`、guest exit 0：10 个 Playback 页各按一次 XF86Tools 并返回，11 个非返回页零按键）。
- 三件套 tag 配对：blob header tag 65558638 = loader 编译期常量；契约 identity/require 通过。
- **未运行原厂相机程序，未刷机。**

## 首轮实机反馈：LUT 面板"点不动"（已定位并修复）

**症状**：面板正常显示，但点击无任何反应。

**根因**：AGY 给 `lut-panel.sh` 加的门控是
```sh
if [ "$force_dry" -eq 0 ] && [ "${NX_LUT_PANEL_LIVE:-0}" = 1 ]; then set -- --live; else set -- --dry-run; fi
```
但全仓库**没有任何调用方设置 `NX_LUT_PANEL_LIVE`**——唯一启动器 `mod/metol/remote/panel_shortcut.h` 的 `panel_launch_script(..., lut=1)` 分支没有 setenv 它。于是 Fn 长按打开面板后永远走 `--dry-run`：UI 渲染正常、所有点击被吞。这是 AGY 改动引入的完整功能回归，VM 套件当时没覆盖"从启动器到 interactive"这条链。

**修复（双保险）**：
1. `mod/deployment/mfw/lut-panel.sh`：**默认 live**，只有显式 `--dry-run`（`lut-cycle.sh` 的探针）或 `NX_LUT_PANEL_DRY=1` 才 dry。
2. `mod/metol/remote/panel_shortcut.h`：Fn 长按的 LUT 分支显式 `setenv("NX_LUT_PANEL_LIVE","1",1)`，意图明确（下轮 remote 构建生效）。

**上卡**：`lut-panel.sh` 已更新（`d35c75ea…`，旧版备份在 `scratch/card-backup-20261118T100937/lut-panel.sh.before-20261118T101509`）。脚本每次启动重新读取，**关掉面板再重新打开即生效**，无需重启服务。VM `test_diagnostics_bundle_vm` 复跑 exit 0。

**注意**：`lut-cycle.sh` 调用时显式传 `--dry-run`，语义不变；行为变化只影响"用户主动打开 LUT 面板"这条路径——这正是需要能操作的那条。

## 第二轮实机反馈：LUT 确认后应用失败（exit 75）——已定位并修复

用户插入卡实测后回报"插了卡还是卡死/点不动"。从卡上 `logs/fn-key.log`（当时刚写入）读到了完整证据链，**推翻第一轮的判断**：

```
PANEL_PRESENT mode=cpu-ximage shm=1                        ← 新 nxui 生效
PANEL_LIVEVIEW ready native_state=2231780 returned=0        ← 修好的就绪门工作正常
LUT_TOOLBAR action=3                                        ← 点击有响应
LUT_CHOICE event=confirm index=59 key=cxo-cineautumn        ← 确认被接受
LUT_SUBMIT ... committing=1 generation=1
lut-load apply exit=75 camera_pid=265                       ← 真正失败点
RAM LUT Liveview admission waiting: state=004c9f04 native_state=2231780 videosrc=1 udd_intr_handle=2 status=0
```

即：**面板本身完全是好的**（第一轮的 dry-run 猜测虽是真 bug，但不是本次症状）。失败在点击确认后的 `lut-load.sh apply`。

**根因**：`runtime/live_loader_core.h:126` 的 `liveview_ready_snapshot()` 与 AGY 在 nxui.c 里犯的是同一个错误——只接受夹具标记：

```c
return native==7 && *videosrc>=1 && *udd>=2 ? 1 : 0;
```

实机健康 liveview 的 `native_state=2231780`，所以条件永不成立，`wait_for_liveview` 空转满 12 秒超时，loader 返回 75。日志里 `native_state=2231780 videosrc=1 udd_intr_handle=2` 三项全满足，只差这一个常量判断——铁证。

**修复**：`(native==7||native==2231780) && videosrc>=1 && udd>=2`。重建 loader `d48c6a6d…`（blob tag 65558638 未变，engine 契约仍通过），loader VM 全套件复跑 exit 0，已上卡。

**同类第三处（未改，需实机判断）**：`runtime/smartfilter_ram.c:494/602` 也有 `==7`，但它读的是 `liveview_instance()+0x34` 的 stream 状态机字段，与预览 native state 不是同一个值，语义不同。smartfilter 有自己的实机验证路径，本轮不动；如实机 SmartFilter 异常再单独排查。

**上卡内容**：`bin/lut_live_loader.arm` `d48c6a6d…`（旧版备份 `scratch/card-backup-20261118T100937/lut_live_loader.arm.before-*`）；`RESTART_SERVICE` 更新为 `release-loader-native2231780-d48c6a6d…` 触发 RAM 重载。

## 实机验证结果（2026-11-18 通过）

用户重启相机后实测："可以了"。面板可开、上下键高亮随动、确认后 LUT 正确应用。

**最终上卡组合（实机验证通过）**：

| 文件 | SHA-256 前缀 | 对应修复 |
|---|---|---|
| `bin/nxui.arm` | `50c0d1e8c66a3423` | 禁用 MIT-SHM（Samsung X.Org 1.9.3 上 partial XShmPutImage 不落屏） |
| `bin/lut_live_loader.arm` | `d48c6a6de3005500` | liveview 门接受设备值 `native_state=2231780`（修 exit 75） |
| `lut-panel.sh` | `d35c75eae62d70d0` | 默认 live，只有显式 `--dry-run`/`NX_LUT_PANEL_DRY=1` 才 dry |
| `lib/lut_ram_blob.bin` | `8d31572b99c5311d` | 双分支表缓存 + 缓存键去 generation（tag 65558638） |
| `bin/lut_engine.arm` | `5130711abe61f16c` | 与 blob 契约配对 |

**三个实机 bug 的教训（VM 全部测不出，全部是设备环境差异）**：

1. **面板点不动**：门控环境变量无任何调用方设置 → 默认改 live。
2. **确认后 LUT 不生效（exit 75）**：liveview 就绪门只认夹具标记 `7`，实机是 `2231780`；同一错误在 `nxui.c` 与 `live_loader_core.h` 各有一份。
3. **上下键高亮不动**：MIT-SHM partial 上传在 Samsung X.Org 1.9.3 不落屏（VM 的 Xvfb 1.21 正常）。

**夹具已同步实机条件**：`tools/fixture_camera_identity.h` 的 native 值改为 `2231780`，面板延迟探针今后跑的就是实机就绪路径。SHM 已禁用，今后新增渲染优化必须在实机验证，不能只靠 VM。

## 实机测试要点

1. **开机后面板应能正常打开**（就绪门同时接受夹具标记 7 与实机健康值 2231780；此前 AGY 版本把 `native==7` 去掉后夹具回归失败，本版已修）。
2. **LUT 应用速度**：loader 首次 apply 会对相机程序做一次整文件 SHA256（约 0.9 s），之后同一相机进程内的 apply/status 命中准入缓存直接跳过。
3. **拍摄卡顿**：面板调强度后拍第一张，观察是否还有"卡一下"。理论上 generation 变化不再触发整表 SD 重读（blob 层改动）。
4. **导出日志**（设置菜单）：`lut-status.json` 的 `stats.cache_reads` 在"调强度前后"应保持不变；换 look 会 +1（必要重读）。`stats.branch` 是当前源分支。
5. **面板流畅度**：滚动参数滚轮，帧间隔应比旧版短（VM 量化：sweep p50 171→160 ms，饱和 burst 最终延迟 46→16 ms）。

## 如出问题

1. 先用备份回退 `bin/nxui.arm`（影响面板）或 `web_root/index.html`（影响 Web UI）。
2. 若 LUT 相关异常，`/var/run/nx300m-lut-journal.log` 记录控制路径每步；导出日志后发回。
3. 若面板完全打不开，`restore-known` 恢复路径可用 compat 里的旧镜像。
