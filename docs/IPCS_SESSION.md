# IPCS Session 预览与无停窗热切换架构

这里介绍取景实时 LUT 预览（ABI7 Session，当前生产默认启用）的核心设计：如何在不断开取景流的前提下实现帧边界切换、并发安全与异常自愈。

---

## 一、为什么采用 ABI7 Session

早期的实验方案每帧都要重新申请或等待原厂重构整条显示管线，甚至切一次风格需要相机拍一张照片才生效。ABI7 通过 `smartfilter_loader.arm`（20 个校验 GOT 钩子点）直接接入 `SmartFilter` 与 `CDDWrapperIPCS_B2Y`：

1. **Session 引用保持**：由固定所有者线程成对管理额外的原厂 `ipcs_open` / `ipcs_close`，在连续预览帧之间保活一个安全引用，每帧仍完整保留原厂的 `Reset (ipcs_init)` 与 `Still IQ` 参数恢复，不破坏拍照中断。
2. **帧边界无缝热切换（Mailbox CAS）**：开启预览后再次切风格或调强度，不再发全线程暂停 (`ptrace`) 重建节点，而是直接向 `smartfilter_ram.bin` 的 RAM 邮箱写入新表与代次（seqlock）；渲染帧在安全边界原子 CAS 读走新参数，下一帧立刻变色，`stop_windows=0`。
3. **自动唤醒（不必拍照触发）**：Hook 了原厂停流完成回调 `changeStopCallbackProcess`——当系统因模块启停进入等待内存匹配的 `state=20` 时，自动向控制线程投递一次唤醒，调用原厂 `changeMemoryAreaRestartProcess(0)` 完成节点重挂（拍照/B2Y 忙窗口自动延后，绝不抢锁）。

---

## 二、故障隔离与按需恢复

为了防止硬件状态卡死拖垮正常拍照，所有 IPCS 错误都有明确边界：

- **故障阻断**：当发生 `stop` 超时（留下 `.uncertain` 标志）、帧记账异常或 Open 次数打满时，模块会进入安全拒绝状态，优先放行原厂拍照通道，不强行跳过。
- **有限按需恢复**：反汇编原厂 `libudd.so.3.1` 确认失败的 `ipcs_open` 不会改写寄存器，而冗余 `ipcs_close` 可安全清掉悬挂计数。因此当出现短暂 `FAILED (held==2)` 且有新预览请求、距离上次失败超过 2 秒时，所有者线程最多尝试 3 次 `close + reopen` 自动恢复（每次重启清零）；超过 3 次仍失败则保持阻断，等待关机重启进程清理。

---

## 三、性能与调用边界

- 日常运行默认开启 `IPCS_SESSION_PREVIEW=1` 并关闭逐帧高精度采样与 calltrace（离线 ARM VM 实测开启采样会把单对包装耗时从 `22 µs` 拉到 `586 µs`）。
- 完整诊断和生命周期回归见 `tools/probe_ipcs_session_vm.py` 与 `tools/probe_lut_hot_swap_vm.py`。
