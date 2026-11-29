# 唤醒卡顿修复与验收（2026-11-28）

按“先止血 exFAT 与唤醒期重型抢占 → 再优化 S2 预览拍照阻塞 → 最后实测验收”推进。

## 0. 前序误判纠偏

`fn-key.log` 的 `"refresh_ms":[a,b]` 是**累计总毫秒 + 单次最大毫秒**，不是两次采样。
`8024 → 29124 → 36215 → 57286` 是同一进程反复重建的累计值；单次上限稳定在
`4,989 ms`，仅有一次 `16,773 ms` 峰值。不存在“越用越慢的会话重建退化”。

## 1. P0-1 exFAT 目录雪崩

- 实查 `H:\nx300m-mod\logs\` 有 **763 个同名 `fn-key.log` 目录项**。
- `chkdsk H: /f /x` 将重复项重命名为 `FN-KEY.LO-755..762` 等并修复目录；随后删除
  763 个残留项，logs 目录恢复为 4 个正常文件。
- `autoexec-connected.sh` 轮转改为：`>= 1 MiB` 时取尾 256 KiB（`sed 1d`），
  **先 `rm -f` 原日志再 `mv`**，禁止 rename-over-existing。已在卡根 `autoexec.sh`
  同步（`8b57874b…`）。
- 全仓库 `mv`/`rename()` 审计：热点/远程/预览/捕获状态都在 `/var/run` 或 `/tmp`
  （RAM），安全；卡上仅 `panel-actions.sh` 两处 `.state` 偏好写入属于危险模式，
  已改为 `rm -f target` 后 `mv`。`lut-cycle.sh` 的 mv 目标在 `/tmp`，无需改。

## 2. P0-2 唤醒期 Wi-Fi 补丁链

`autoexec-wifi.sh`（源 `mod/deployment/mfw/autoexec-lens-wifi-mem.sh`）改为：

1. 用 `/proc/<pid>/comm|exe|stat` 取得相机 `pid + starttime`，在 `/tmp` 建立
   `${pid}.${starttime}` 哨兵；**同进程休眠恢复时直接退出**：0 次工具运行、
   0 次 `/proc/<pid>/mem` 读取、0 次写卡。
2. 无哨兵时只跑一次只读 `status`；`after=[154,234]` 即已打补丁，写哨兵退出；
   仍为 `[10,10]` 才跑一次 `apply`。
3. 移除原来的 `status → apply → status` 三连；卡上日志与 `wifi-mem-entry.log`
   只在状态变化或失败时写。
4. `WIFI_MEM_REQUEST`（apply/restore）优先于哨兵，保持一次性语义。

## 3. P0-3 RAM staging 与 lut-boot 唤醒快路径

- `ram-stage.sh`：新增 manifest 快照 `$STATE/verify.snapshot`
  （源目录 id + 每个清单文件 `path:size:mtime:inode`）。唤醒时若快照一致、
  `RESTART_SERVICE` 不存在、`record_alive` 的 (pid,starttime,boot_id,exe inode)
  全部匹配，则**跳过 `ram_asset_verify.arm` 的全量逐字节读卡**；冷启动无快照，
  源变化/守护进程重启自动回退全量校验。
- `lut-boot.sh`：
  - `choice-status`（只读）确认处于 `Off` 且 `/var/run` 无
    `nx300m-lut-ram-hook` / `nx300m-lut-hook` / `nx300m-preview-backend` 时
    **直接 `exit 0`**：不扫 `/proc`、不跑 boot 引擎、不写卡日志。
  - 预览偏好为 Off 时，每次冷启动后台跑一次 `smartfilter-preview.sh admission-prewarm`：
    新增的 loader 子命令只执行 `target_open`（文件身份哈希 + 缓存落盘）后立即返回，
    **不进入 `attach_all`、不暂停任何线程**。成功后写 `$STATE/admission-prewarmed`，
    失败下次唤醒重试。`status` 不能用于预热，因为它在 stop 窗口内执行。

## 4. P1-1 `__off` 直通与帧率恢复（代码核查，无需改动）

- `nx_sfr_prepare` 仅在 `backend_active != 0` 时进入 futex 等待；关闭态该值为 0。
- `nx_sfr_finish` 只在 `session_mode && captures==1` 时刷新 `capture_hold_ms`；
  `restore` 已把 `session_mode=0`，不会阻止即时释放。
- `restore` 后 `refresh_goal()==0`，帧回调中的 `(!wanted || !capture_settling)`
  对 `wanted=0` **短路**，不等 600/4000 ms 门控；`sync_sensor_fps(0)` 在
  Create 边界把 `saved_sensor_fps`（60）写回。30→60 恢复路径可靠。

## 5. P1-2 S2 预览拍照阻塞

根因（代码级）：每次拍照的 stopped Create 无条件 `s2_path=0`，回到取景的
running Create 再置 1，被帧回调判为拓扑不匹配 → 再排一次 0x39 重建。
`36` 次拍照对应 `51` 次 refresh，重建与下一次快门撞车。

修复：`smartfilter_ram.c` 的 stopped Create（state 1/2）在
`captures || b2y_leases || capture_hold_ms` 期间**保留 `s2_path`**；
非拍照导致的停止仍清零并触发重建。

admission 预热见 §3。`b2y_open/stop/start` 的 0.1–0.4 s 与 refresh 的 16.7 s
单次峰值留待实机按 §7 指标复测，不在无设备数据时盲改超时。

## 6. 构建与回归

| 项目 | 结果 |
| --- | --- |
| `build_lut_ram_blob.py` / `build_lut_live_loader.py` | exit 0 |
| `build_metol.py`（全量） | exit 0，68 recipes |
| `build_remote.py` | exit 0 |
| `build_smartfilter_preview.py --session`（ABI7） | exit 0，build 3764882799 |
| `build_smartfilter_preview.py`（ABI4） | exit 0 |
| `probe_lut_blend.py` | **26/26** |
| `probe_lut_hot_swap_vm.py --output-dir outputs/performance/hot-swap-20261128` | **passed=true，26 checks** |
| `probe_fps_settings_vm.py --output-dir outputs/performance/fps-20261128` | passed=true |
| `probe_smartfilter_ram_vm.py` | **passed=true**（拍摄/ABI4 路径无回归；loader 修改后复跑仍 true） |
| `probe_lut_hot_swap_vm.py`（loader 修改后复跑，`hot-swap-20261128b`） | passed=true |
| `probe_smartfilter_controls_vm.py --continuous --output-dir outputs/performance/controls-20261128` | **16/16** |
| 新增 `tools/test_boot_chain_20261128.sh`（WSL） | rotation 20 轮 1 目录项；lut-boot Off ≤3 s 零写卡；ram-stage 复用 0 次字节校验 —— **ALL PASS** |

## 7. 写卡（2026-11-28）

备份：`H:\nx300m-mod\.state\bak-20261128\`。

| 卡上路径 | SHA-256 前 16 | 说明 |
| --- | --- | --- |
| `autoexec.sh` | `8b57874b119e43de` | 无覆盖轮转，1 MiB/256 KiB |
| `nx300m-mod/mfw-ram-stage.sh` | `a375a8f1b8c38bb9` | manifest 唤醒快路径 |
| `nx300m-mod/lut-boot.sh` | `f89a641dcb626687` | Off 快退 + admission 预热 |
| `nx300m-mod/mfw-panel-actions.sh` | `381fd07e33dd84ad` | `.state` 偏好无覆盖写 |
| `nx300m-lens-debug/autoexec-wifi.sh` | `da994cdfe486587b` | 哨兵幂等、少写卡 |
| `nx300m-mod/lib/smartfilter_ram.bin` | `87646888b5a93657` | ABI7 Session（build 3764882799） |
| `nx300m-mod/bin/smartfilter_loader.arm` | `7be19fa3af438560` | 与 blob 同 build |

约束核对：`smartfilter-preview.sh` 仍为 live 版 `4350c21c…`；`IPCS_SESSION_PREVIEW`
与 `IPCS_OPEN_DIAGNOSTIC` 保留；两套 `gui_mfw` 未改动。写完 `chkdsk H:` 无损坏项。

## 8. 实机验收（三组对照）

1. **基线（原厂）**：放 `DISABLED`，连拍 5 张 + 休眠唤醒 3 次，记体感。
2. **关 LUT / 关预览（日常）**：无 DISABLED、`lut-choice` 为 Off。反复休眠唤醒
   10 次 + 连拍 10 张。要求：快门手感接近基线；`logs\` 目录项数量稳定（仅 1 个
   `fn-key.log`）；`autoexec` 唤醒总耗时 < 200 ms；无 Wi-Fi 补丁日志目录新增。
   `fn-key.log` 应只出现 `autoexec start` 与（若预览偏好 Off）一次性预热行；
   `LUT_BOOT` 不再每醒必写。
3. **开 S2 预览拍照**：记录首开等待（应命中缓存，约 < 200 ms 而非 1.7 s）、
   `b2y_open/stop/start/refresh_ms` 分布、拍照后是否仍有 0x39 重建。目标：
   36 张连拍对应的 `refresh_requests` 明显低于此前 51（理想约为选 look 次数）。

回收 `logs/` 与 `.state/` 后按上述指标核对；`chkdsk H:` 应始终无目录错误。

## 9. 外部复审响应（2026-11-28 晚）

### 9.1 MAJOR 1：预热不能走 `status`（已修）

复审指出 `smartfilter_loader` 的 `status` 位于 `attach_all()` 之后，会 ptrace 暂停
相机全线程。核实成立：`status` 分支在 stop 窗口内（execute 第 757 行）。

修复：新增 `admission-prewarm` 子命令。`main` 取到控制锁后直接调用
`admission_prewarm()`：复用 `target_open()` 完成 ELF/镜像哈希与 `/var/run` 缓存
写入，随后 `target_close()` 返回，**不 fork supervisor、不 `attach_all`、不读目标内存**。
`smartfilter-live-preview.sh` 命令白名单与 `lut-boot.sh` 已改走该命令。
卡上 `smartfilter-preview.sh` 仍来自 live 源（`60f59139…`，含该白名单）。

### 9.2 MAJOR 2：`outputs/metol` 与卡上不一致（已同步）

`build_metol.py` / `build_remote.py` 本轮重编产物已写入卡，做到“测即所装”：

| 卡上路径 | SHA-256 前 16 |
| --- | --- |
| `bin/lut_engine.arm` | `ba0b78e43ff28c98` |
| `bin/nxui.arm`、`fn-panel/bin/nxui.arm` | `54ef065a36df86a7` |
| `bin/nx-remote-controller.arm` | `6d68adea85e809a1` |
| `bin/smartfilter_loader.arm` | `2143850bb6e14fb1`（含 admission-prewarm） |
| `lut-boot.sh` | `2159b0fccde584b4` |
| `smartfilter-preview.sh`（live 源） | `60f59139802ccc2c` |
| `lib/smartfilter_ram.bin` | `87646888b5a93657`（未变） |

`lib/lut_ram_blob.bin` 源未变，卡上仍为 `8d31572b…`。旧文件备份在卡上
`.state/bak-20261128b/`。

### 9.3 MINOR：备份目录语义

`bak-20261128/autoexec.sh` 与当前文件相同（写入顺序造成的）。已在该目录放
`README.txt` 说明；11-20 旧基线仍在 `.state/bak-20261120/autoexec.sh`
（`4dbc6e4e…`）。本轮二次写卡的覆盖前版本在 `bak-20261128b/`。

