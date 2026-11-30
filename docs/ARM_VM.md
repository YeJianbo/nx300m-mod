# 隔离 ARM Linux 测试虚拟机

`tools/arm_vm.py` 会在工作区本地拉起一个完整的 `qemu-system-arm` Debian armhf 内核 + 自建 initramfs，直接在真实 ARM Linux 内核里跑原厂 NX300M 1.15 的 BusyBox、shell 与加载器（不依赖 `qemu-user` 或修改系统 `binfmt`）。

> 适用边界：这是一个通用 ARM Linux 用户态验证环境，硬件寄存器和相机进程由夹具模拟，能验证 ARM 编译产物、libc ABI、内存映射、进程互斥、锁与 `ptrace` 逻辑，不能替代真机的传感器成像、ISP 色彩和真实开机扫卡时序。

---

## 常用指令

全部在项目 Conda 环境下跑，文件与下载包隔离保存在 `work/arm-vm/` 与 `outputs/arm-vm/`：

```powershell
conda activate nx300m-mod

python tools/arm_vm.py host       # 准备 QEMU 等宿主依赖（首次）
python tools/arm_vm.py prepare    # 构建含原厂 BusyBox/库的基础 initramfs
python tools/arm_vm.py start      # 启动后台 QEMU VM（可带 --memory-mib 1024）
python tools/arm_vm.py probe      # 验证原厂 ARM /bin/sh 执行与真实进程身份
python tools/arm_vm.py exec 'uname -a; readlink /proc/1/exe'
python tools/arm_vm.py stop       # 经 QMP 安全关闭 VM
```

- **内存建议**：基础空镜像用默认 `512 MiB` 即可；如果叠加了 Xvfb 等 Debian ARM 包（`--deb-overlay`），请传 `--memory-mib 1024` 防止 initramfs 解包写满报错。
- **叠加自定义服务**：通过 `prepare --overlay <目录>` 把本地目录注入 guest，可在里面放 `/arm-vm/post-boot.sh` 让初始化完自动执行（如带 Xvfb 的菜单 UI 回归测试）。

---

## 常用业务 VM 回归脚本

| 测试脚本 | 测试目标 |
| --- | --- |
| `tools/probe_lut_lifecycle_vm.py` | 开机 LUT 恢复、串联预热、暂停保存偏好与关机释放全周期 |
| `tools/probe_lut_hot_swap_vm.py` | ABI7 帧边界 Mailbox CAS、连续热切换 `0` 停窗、捕获让路与 B 链耗时 |
| `tools/probe_sync_reject_vm.py` | 原生 `--sync` 前置异常拦截与 `0400` 只读诊断文件安全同步 |
| `tools/probe_lut_off_vm.py` | 多轮开启/关闭预览（检查无残留挂接与 `admission-prewarm` 缓存复用） |
| `tools/test_loader_signal_resilience_vm.py` | `ptrace SIGTRAP` 期间高密度异步信号抢占恢复与 `SigCgt` 防误杀检查 |
