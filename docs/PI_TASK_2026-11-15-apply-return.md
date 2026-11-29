# Pi ECNU max：LUT 应用/关闭到取景器的控制事务收尾

用户要求你完成上一轮后立即接别的活。继续使用当前 Pi 原生会话；本轮处理拍摄体验相关的应用/关闭控制链，不重做已完成的 Still 状态发布优化，不做对焦。

## 当前分工

- DeepSeek 任务 `48bd1e12-81e1-492e-8ef6-55cbb46d57b6` 正在分析 RAW 连拍 drive、RAW done、编码和缓冲排空，不重复这部分逆向。
- ZCode 任务 `d6cafd54-e192-4632-ac3f-597b6587a609` 负责 `nxui.c`、`nxui_ximage.h`、`nxui_lut_panel.h`、面板探针和 `nxui.arm`，不得修改这些文件。主线程刚修改 `mod/metol/remote/menu_key.h`，remote 也不在你本轮范围。
- 你负责 `mod/metol/lut_engine.c`、必要的 `mod/deployment/mfw/lut-load.sh`、`smartfilter-live-preview.sh` 及直接关联的控制/恢复探针。不是独占工作区，不覆盖他人改动。共享 LUT 配置头或 RAM loader/runtime 若需要改，先给出具体证据并说明跨界影响，不随手重构。
- 权威工作区由网关提供；根目录无 Git。保留当前起点及 preview.8 冻结附件，不在发布镜像替代开发。
- 只做离线，不读实体卡、不接相机/手机、不写卡、不刷固件、不推送发布。不恢复菜单实时取景，不研究对焦，不改 RAW 图像格式、镜头马达或原厂曝光。
- ZCode 现在优先使用完整 ARM VM；你先做源码、构建、隔离进程/用户态故障夹具。没有明确释放确认，不启动会复用串口/QMP 的完整 VM，不停别人的 VM。不能在共享 WSL mount `/var/run`，使用隔离 mount/PID，所有等待有上限。
- Python 只用 `D:/conda/envs/nx300m-mod/python.exe -X utf8`。只构建本轮受影响 engine/控制产物到独立目录，不跑会覆盖 ZCode 菜单的全量 `build_metol.py`。

## 具体任务

1. 沿 `lut_engine apply/disable/activate` → `service_control()` → RAM 脚本 → launcher/loader → 确认/恢复，整理真正的锁与进程所有者、选择 generation、预览偏好和硬件确认边界。结合现有 `SF_STAGE`、`LUT_CONTROL` 记录，找出应用后回取景器卡住、停在正在应用/关闭的可离线复现入口，不能把“相同设置不会重建”的旧阅读结论重复交付。
2. **重点核实外层 20s 超时、内层 30s+ 恢复之间的窗口**：`service_control()` 超时后不杀子链，engine 锁会随进程退出释放，但内层 worker/guard 尚未完成。构造带明确 PID/开始身份的延迟夹具，用现有预算 override 缩短测试时间，验证这个窗口内另一次 apply/disable/preview sync 是否能错误进入；旧 worker 活跃、恢复已完成、身份变化、写 guard 失败都要区分。复用 `tools/probe_lut_recovery_protocol.py` 的有效覆盖，不用假脚本绕开真实入口。
3. 检查失败后的状态一致性：Still 选择已经 staged 而预览 sync 失败、偏好写入失败、关闭已排空但 Still restore 未确认、调用方重试同值时，返回码/状态应准确，下一次能恢复；不能用 UI 的 saved 字样替代硬件确认，不能提前删 guard，不能恢复运行中的旧 generation。
4. 找出 apply/disable 中有证据的重复目录/文件核验、无效 fork、重复暂停/启动或串行等待；只消掉真正多余的工作，保留 RAM 来源、文件身份、符号链接与失败重试检查。把性能拆为验证/调表/等待原厂/恢复，不以缩短安全超时假装提速。
5. 有可复现反例就做局部根因修复并验证。不能屏蔽相册长按、拦截第二快门、强制关闭预览、删除 Reset/Still IQ/Session/硬件串行或改大缓存来掩盖。Fn 保存当前款并留菜单、OK 保存应用回取景、MENU 草稿、LUT 与预览偏好语义全部保持。

## 验证与交付

- 先构建受影响代码；shell 做 `sh -n`，并对真实控制入口做有限故障注入。至少有正常应用、关闭/再开偏好一致、同值重试、内层 worker 超过外层预算且仍活跃时重入、worker 身份变化和恢复失败后同值重试。保持原厂线程与拍摄入口不受控制台锁误拦。
- 进度写 `docs/PI_WORKLOG_2026-11-15-apply-return.md`；原始日志、候选和 `result.json` 放 `outputs/review/2026-11-15-apply-return/`。包含 checked_at、source_identity、实际改动、故障反例、前后结果、命令/退出码、剩余项及最小实机步骤。离线检查可以继续做，不因没有相机停工。
- 已过检查不盲目重跑；超时/覆盖不足写未验证，不能用 guest exit 0 代替检查。保留失败原始日志，只清理自己确认不再需要的大镜像，不能像上轮那样把失败目录连日志删除。
- 主线程已核对上轮 72 组样本和 157680 个表字，`parent-acceptance.json` 有报告口径修正：只报发布缓存命中时 5 个系统调用变成 1 个 stat，完整 Update 还含三个通道 gettid；没有机身校准，不推算设备几十微秒或称 VM 数字是硬件上界。本轮遵守同一口径。
- 生产改变要有实际缺陷或可测收益；没有收益的实验仅撤回本轮部分。最终报告交付事实，不以任务计划或泛泛审查结束。
