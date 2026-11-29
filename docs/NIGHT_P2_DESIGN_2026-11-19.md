# P2 设计稿（2026-11-19 夜间任务 · 只设计，不写生产代码）

状态：P0/P1 已全部通过后按任务书第 4 节做设计。以下四项都未改生产代码。

## P2-1 source ID 改为卡上持久 UUID

**现状**：`NX300M_MOD_SOURCE_ID` 是 `st_dev:st_ino`（`lut_engine_shared.h` 的 `nx_lut_data_root` 校验）。换卡插回、电脑端重新格式化或某些读卡器重枚举都会改变 inode，导致"身份不符"拒绝，用户视角是"mod 失效"。

**设计**：

1. 首次部署时在卡上 `nx300m-mod/.state/source-uuid` 写入 16 字节随机 hex（`/dev/urandom`，0600）。
2. RAM stage（`ram-stage.sh`）读到该文件后导出 `NX300M_MOD_SOURCE_UUID`；`nx_lut_data_root` 校验顺序改为：先比 UUID 文件内容，一致再退回 inode 比对（两道都过才放行，UUID 只是把"同一张卡"从 inode 身份升级为内容身份）。
3. 面板动作新增 `resync-card`：当前 root 有效时重写 UUID 文件并更新 RAM 导出，用于"换了新卡但导入同一套 mod"的场景；动作留痕到 `NX_FN_KEY_LOG`（复用 P0-3 的模式）。
4. 迁移：老卡没有 UUID 文件时按现状走 inode；首次成功启动后补写。不做一次性强迁，避免老卡升级即拒绝。

**风险**：UUID 文件被复制到另一张卡会造成双卡同身份——设计上接受（内容一致即可信），文档写明。

## P2-2 LUT admission 哈希缓存（2.3 s → 目标 <100 ms）

**现状**：`runtime/lut_live_loader.c:256` 每次 still 控制事件输出 `Still control admission: full_hash elapsed_ms=2313 cache_hits=0 hashed_files=8`。仓库已有 `runtime/smartfilter_admission_cache.h`（`admission_cache_begin/save`，键为 camera pid+starttime），但现场 `cache_hits` 恒为 0。

**先诊断再修**（顺序）：

1. ~~`/var/run` 不是 tmpfs~~ —— **已排除**（2026-11-20）：rootfs fstab 明确 `tmpfs /var/run`，statfs 守卫会放行。
2. 已排除项之外的两个新假设（2026-11-20 代码复读）：
   a) **相机进程重启**：缓存键含 `pid+starttime`（`admission_cache_begin(pid,start,fixture)`，文件名 `/var/run/nx300m-sf-files-<pid>-<build>.cache`）。di-camera-app 每次重启都换 pid → 旧缓存成孤儿、新键必 miss。若一个拍摄会话内相机重启过，正好复现"每次 full_hash"。
   b) **缓存文件确实写了但从未被读到**：`admission_cache_save` 只在 `misses>0` 时写（首轮写 ✓），`begin` 读取条件与写入对称，代码看着闭环——需要实机证据定案。
3. **实机一分钟的定案探针**：跑两次 apply 之间 `ls -la /var/run/nx300m-sf-files-*.cache`。一个文件且第二次仍 full_hash = 读取路径坏；两个文件（不同 pid）= 假设 a 成立。
4. 若 a 成立的修复方向：缓存键去掉 `pid/start`，保留 `boot_id + fixture + build`。文件哈希证明的是"rootfs 文件未被改动"，与进程身份无关；进程身份仍由每次必跑的 maps/threads/code admission 把守，所以这**不放松任何闸门**，只是不再把"相机重启"误判为"文件变了"。这是 admission 邻接区改动，须单独一轮 VM 验证，不随散装优化上线。
5. 度量：修复后第二次同类控制事件日志必须是 `cached_file_identity`，`elapsed_ms` 两位数。

**风险**：admission 是安全闸门——缓存只允许跳过"哈希"，不允许跳过"身份校验"；身份校验本身必须每次做。

## P2-3 面板健康页

**现状**：排障要 SSH/telnet 上机拼日志；`hold_key_status`（menu_key.h:304）已输出 helper 状态 JSON，但只对 HTTP 可见。

**设计**：`nxui.arm` 面板尾部加一页（复用现有 feature page 机制，`nxui_feature_pages.h`），只读渲染：

- 服务：`PHASE` 文件 + PID 存活（`record_alive` 等价：读 `/proc/<pid>/stat` starttime）；
- helper：`hold_key_status` JSON 直读（triggers/failures/reason/heartbeat 距今）；
- `DISABLED` / `NO_PANEL_SHORTCUT` 标记存在性（来源卡与 RAM root 都查）；
- `/tmp` 余量（`statfs`，与 lut-panel.sh 的 tmpfs 检查同源）；
- 相机扩展模块加载数（panel-actions.sh 里已有的 9 模块 maps 扫描，搬进 UI 只读渲染）；
- 最后一次按键时间：`fn-key.log` 尾部 `key press` 行的时间戳。

**约束**：全部只读、打开面板时才查询、不阻塞按键路径；`/tmp` 大目录遍历禁止（maps 扫描有 256 项上限）。

## P2-4 fn-key.log / lens-cs-probe.log 轮转

**现状**：`fn-key.log` 11-19 已到 1.5 MB；`NX_LUT_JOURNAL`（RAM）有 32 KB 截断先例，卡上日志没有。

**设计**：与 `nx_lut_journal` 同款的"保新半"策略，在追加路径执行：

- 追加前 `fstat`；>512 KB 时保留最新 256 KB（按行边界截断：从中间找最后一个 `\n`），`fdatasync`。
- 实现位置：一个共享的 `nx_log_append(file, line)` helper，替换 fn-key.log 各写入点的直接 `>>`（autoexec、panel-actions、lut_engine_shared 的 `nx_lut_card_log`）。截断是 append 前单次检查，不引入定时器。
- 压缩/按天分文件不做：exFAT 上小文件多反而伤写放大；单文件 512 KB 上限足够覆盖数月。
- 验收：人为灌 600 KB 后追加一行，文件回到 ~256 KB 且首行完整、尾行存在。

## 优先级建议

P2-4（轮转）最小且直接降低 1.5 MB 日志的读取成本 → 先做；P2-2 需要先做第 1 步诊断（半小时级）；P2-3 与 P2-1 各自独立，按实机验收反馈排。
