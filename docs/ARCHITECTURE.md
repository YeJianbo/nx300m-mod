# NX300M 技术架构与固件逆向

本文对应 Samsung NX300M 原厂 1.15 和 MFW 的 SD 启动路径。函数名用于对应原厂调用链。静态分析依据包括 ARM 反汇编、ELF 重定位和 C++ 虚表，运行证据分为 ARM 夹具和实体相机记录。

## 1. 进程拓扑与状态边界

```mermaid
flowchart LR
    SD["SD · autoexec.sh、风格库、用户偏好"] --> STAGE["MFW 启动与 RAM 暂存"]
    STAGE --> UI["nxui · 本机面板"]
    STAGE --> REMOTE["nx-remote-controller · HTTP"]
    STAGE --> BOOT["lut-boot · 恢复上次选择"]
    UI --> ENGINE["lut_engine · 选择、微调、确认"]
    REMOTE --> ENGINE
    BOOT --> ENGINE
    ENGINE --> LOAD["Still / SmartFilter 加载器"]
    LOAD --> STOCK["di-camera-app · 原厂拍摄、取景与编码"]
    STOCK --> LCD["LCD 视频层导出 · RAM"]
    LCD --> REMOTE
    X11["X11 图形层"] --> REMOTE
    REMOTE --> CLIENT["浏览器 / NXConnect"]
```

- **SD 持久数据**。启动入口、风格目录和用户 `.state` 位于 SD，用风格 ID 关联收藏、微调与当前选择。图库从 SD 按需只读读取。
- **RAM 运行目录**。`ram-stage.sh` 按运行清单把程序和资源暂存并校验到 `/tmp/nx300m-mfw`，再启动服务。服务与面板可使用不同资源根，用户偏好指向同一个 SD 数据根。
- **跨进程文件与进程内邮箱**。`/var/run` 保存同一次启动期间的跨进程状态、临时预览表、准入缓存和 LCD 导出描述，供独立进程交换状态。加载器再把风格请求与有效负载写入原厂进程内的 SmartFilter 邮箱，由取景回调在**帧边界**校验并切换。`/var/run` RAM 文件与进程内邮箱是两段传递，各自承担进程间状态与单帧同步。
- **原厂相机进程**。曝光、传感器、ISP、图像缓冲、成片保存和状态机仍由 `di-camera-app-nx300` 负责。MOD 进程维护界面、控制请求和网络服务，通过已核验的原厂路径提交相机操作。

源码见 [RAM 暂存](../mod/deployment/mfw/ram-stage.sh)、[开机恢复](../mod/deployment/mfw/lut-boot.sh) 和 [LUT 引擎](../mod/metol/lut_engine.c)。

## 2. RAM 加载与恢复模型

加载器将运行扩展放进当前原厂进程的 RAM，重启后随进程生命周期结束。MFW 提供 SD 启动入口。每次接入先对照当前进程与已知原厂 ELF，之后才进入目标线程同步和内存更新阶段。

### 文件身份与共享准入

- 对原厂 ELF 做 SHA-256 校验，再结合映射和当前进程身份对照接入点。库名相同或进程已出现只提供定位线索。
- 同一次启动内，已核验的文件身份可以从 RAM 准入缓存复用。键包含 boot ID、规范化路径、设备号、inode、模式、大小、mtime、ctime、期望摘要和记录版本。文件或启动身份变化后重新校验。
- 开机预热与后续控制共用核验证据，减少在单核相机上反复读取、哈希同一批 ELF。缓存只复用文件身份，线程停点和当前内存状态仍在实际接入时核对。

### 线程上下文与恢复

`live_loader_core.h` 中的 ARM 后端以 `ptrace` 协调短期借用线程，所需内存操作由纯系统调用完成。它不调用目标进程的 libc，也不写目标栈、信号掩码或 VFP 寄存器。ARM 通用寄存器在阶段结束后恢复并回读。异步信号进入延后和重放流程，恢复步骤需要与线程停点相匹配。

超时后，加载器等待真实的 ptrace 停点才恢复上下文。恢复失败进入 `RECOVERY_PENDING`，事务被标为不可继续。这个条件关系到能否安全释放线程，因为线程在借用状态下继续运行可能带着被更改的寄存器返回原始代码。

源码见 [ARM 加载核心](../runtime/live_loader_core.h)、[共享准入缓存](../runtime/smartfilter_admission_cache.h) 和 [Still 加载器](../runtime/lut_live_loader.c)。

## 3. 原厂取景链与 S2 三维 LUT

### 反汇编确认的 SmartFilter 调用链

原厂 Capture 库的取景路径创建器根据拍摄模式编排节点。普通取景在 Bayer 转 YCC 之后构建后续路径。原厂智能滤镜启用时，节点注册和 worker 执行走以下链路。

```text
CLiveviewPathListLiveview::Create
  → setLiveviewNormalPathSmartFilter
  → setLiveviewPathSmartFilter → 注册 SmartFilter 节点
  → CLiveviewNodeSmartFilter::Execute → 投递缓冲与完成回调
  → SmartFilter::t_Main → 标记 buffer lock 和 node busy
  → execute → 效果处理
  → 释放缓冲和节点标记 → 成功分支发回调 → 下游继续取景
```

虚表与重定位确认创建链，队列生产端和线程消费端确认帧与回调的所有权。普通原厂取景关闭智能滤镜时可以跳过该节点。反汇编还显示，通用 `BringDown` 返回后 worker 可能仍持有帧，部分 `Execute` 早退也未投递完成回调。停窗、停止接收新帧和旧帧退出是三个条件，恢复流程要分别处理。

原厂部分 SmartFilter 效果调用 `ADE_ProcessLut`，该函数使用一维查表。三维色彩路径来自另一条原厂接口：

```text
ADE_Ipcs_Ycc_correct_Param_SET
  → ipcs_ycc_correction_to_ycc_operation
  → 配置 RGB3D_LUT_SW、提交并等待各分块
```

反汇编中的 GOT 访问、包装器赋值和驱动用户态库对同一字段的读取确认了开关传递。写表由 `ipcs_3d_lut` 承担。MOD 的 S2 取景路径在 SmartFilter 异步节点内桥接这条 YCC 接口，并明确处理输入／输出缓存交接。原厂 Open 会重置相关状态，会话复用时要维护表、矩阵、曲线和当前硬件所有权。历史显示端方案是在 `CDisplayLCD::Draw` 前处理 YCC，接入位置与 S2 不同。

### 怎样从 ARM 代码核对调用链

动态库之间的调用先经过 PLT。分析时先用 ELF 重定位将跳板还原为实际导入符号，避免凭相邻地址猜函数。C++ 虚调用则对照对象构造时写入的虚表、表项重定位和有名的实现。节点注册、请求发送和回调消费是三处独立交叉点，任一处缺失都可能把两条相似的路径误认成一条。

| 核对对象 | 交叉依据 |
| --- | --- |
| 普通取景的 SmartFilter 节点 | 路径创建器中的模式比较、插入节点的虚调用、节点注册参数和 `Execute` 中的消息投递一致 |
| 三维表是否真正启用 | ADE 包装器读取开关，填入 YCC 操作结构，用户态驱动读回同一字段，最终调用三维表开关函数。单看包装器函数名无法得到这一结论 |
| 处理成功后能否继续取景 | 顺序检查标忙、处理、解除占用、完成回调四个阶段，并沿 `BringDown` 和错误出口复核。隔离 ARM 实验向原厂处理路径注入失败返回，触发原厂断言 |

### 帧所有权与跨子系统交接

取景和成片可能共用 IPCS 硬件。取景持有的 session 引用、电源引用与某一帧的 buffer lock 作用不同。会话可复用硬件状态，单帧仍需归还缓冲并发出完成回调。拍摄期间稳定保持既有取景路径时，风格切换可以继续使用邮箱。遇到拓扑变化，后台接受请求时再检查编码状态，避免在排队期间与新一张照片的编码重叠。

### D4 表和热切换

| 项目 | 实现 |
| --- | --- |
| 表布局 | 9×9×9 网格，R、G、B 三平面。每平面 729 个 10 位值加一个填充字，以小端 16 位写入，整表 4,380 字节 |
| 直出表 | 目标映射 `L(x)` 采样到原生 D4 网格 |
| 原厂组合表 | 目标映射为 `C(x) = L(factory(x))`，编译时再采样和量化。按 Still 当前符合的原厂上下文选择 |
| 成片与取景 | Still 在原厂参数更新中使用成片表，JPEG 经过原厂编码。S2 在取景中使用独立配置。SRW 的 Bayer 数据留在原厂 RAW 路径 |

S2 首次启用可能要建立原厂取景拓扑。已有兼容节点时，改变风格可以只发邮箱，保持取景窗口运行。

1. 面板把当前表与微调草稿暂存在 RAM，最后一次操作后等待约 150 ms，再合并提交预览。确认保存才更新相应的用户选择或微调。
2. 加载器将表、身份、强度等组成带校验的请求写入进程内 SmartFilter 邮箱。取景线程在帧边界先校验一致性和有效负载，再发布 generation，消费端只读取稳定的一代。
3. 已有拓扑且只改风格时复用 IPCS 会话（ARM 夹具记录到兼容风格切换 `stop_windows=0`）。若进入新拓扑或拍摄切换，则由控制线程重建，编码忙态在投递及消费侧各自核对。
4. 缓存留存常用表和当前分组的邻近表。命中时取景配置复用 RAM 字节，源表缺失或第一次载入才回读 SD。暂存免去每帧读卡。

早期实体分段记录在 119 个样本中测到历史取景路径 P50 为 19.583 ms，其中 `ipcs_open` P50 为 11.659 ms。反汇编把其中约 10 ms 对应到 IPCS 引用首次从零升起时的两段上电忙等。数据采自会话复用之前，可用于解释重复 Open 的成本。

源码见 [S2 帧回调](../runtime/smartfilter_ram.c)、[IPCS 会话](../runtime/ipcs_session.c)、[桥接](../runtime/smartfilter_lut_bridge.c) 和 [表缓存](../mod/metol/lut_table_cache.h)。

## 4. 原厂快门、编码与写卡

反汇编跨了 Capture、`libmm-photo.so` 和 `libsif.so` 三个库。后端 QView 和 Still 分流，编码完成与文件保存完成由 `SIFListener` 的不同事件通知。

```text
快门 → 曝光与传感器读出 → CBackEndController
  ├─ DoQView：回看画面
  └─ DoStill：主图 → GetEncType / ConvertEncType → JPEG / SRW
       ├─ EncodeComplete → 归还 RAW 与 YCC 缓冲
       └─ SaveExifImage → DscFileHandler → 刷盘与 UI 保存通知
```

| 反汇编交叉点 | 可核实的行为 |
| --- | --- |
| `createQViewRecipe` 与 `IsBurst` | 150 ms 等待属于专用 Burst 的后续帧。普通 Continuous 通过另一分支走低速档定时门控，约 333 ms |
| `DoQView` 与 `SendMessage` | 四个回看槽满后转消息队列。异步入队减少直接占槽等待，底层队列真正填满时仍能形成反压 |
| `GetEncType`、`ConvertEncType` 与 `DscSrw::EncodeImages` | Pure RAW 一轮 SRW 打包，内部包含三次 JPEG 编码和一次 RAW 压缩。RAW+JPEG 先独立 JPG，再作 SRW，缓冲归还发生在编码完成事件 |
| `SaveExifImage`、`SpeedUp` 与 `ChangeSpeed` | 常态 1 MiB 分块保存。回放切换时原厂提高写线程优先级、转整块写并暂缓全局同步，单张回放入口再在 UI 线程调用 `TryToSync()` |
| `RunFromCapture` | 200 ms 循环在存储检查或取文件名失败后轮询排空，正常照片保存走成功路径 |

快门到写卡灯之间至少经过曝光读出、编码入队和保存调度。连拍中缓存释放与实际写盘各有自己的时间线。

### 从分支和事件区分快与慢

`createQViewRecipe` 的条件跳转连接到 `CRecipeStillSetting::IsBurst` 的 PLT 项，随后 `CTransferProcess` 只在对应路径和非首帧条件成立时进入睡眠。普通 `CDriveContinuous` 通过定时器和 RAW 缓冲归还回调决定下一拍。这个区分比单独搜索 150 ms 常量更可靠。

`GetEncType` 决定输出数据集及循环次数，`ConvertEncType` 决定每轮进入的编码器。独立 JPG 与 SRW 的部分输入描述相同，六对实机文件的 160×120 缩略图逐字节相同，5472×3648 大图的码流和解码像素均不同。缩略图是这批样本支持的复用候选。位于 `SIFListener` 的两类事件分别归还编码缓冲和通知保存，写卡灯亮的时间不能用编码完成直接替代。

回放路径切换前后，`DscFileHandler` 的块大小、调度优先级与刷盘策略会一起变。实体对照时应把这三项分开测。反汇编另发现等待循环有计数初始化、比较与睡眠，循环体缺少递减指令。它暴露了等待状态异常后的长期阻塞条件，达到该条件的普通实拍频率尚未确认。

## 5. 无线 MJPEG 与分层 OSD

### 视频面

`CDisplayLCD::Draw` 会向真实帧缓冲设备提交描述或新地址。反汇编显示，应用侧随后更新内部状态，并不以该状态代表驱动提交成功。LCD 观察模块以实际提交结果为导出依据，在 RAM 发布窗口描述和 YCC 帧。读取侧检查帧几何与描述一致性。

MJPEG 路径面向 NV12 的 Y 与交错 UV 两个平面。同原厂环境的 `libjpeg.so.8` 接收 `raw_data_in`，编码器按 iMCU 行组织数据并拆分色度，不需要先转成 RGB。输入缓冲、编码器和输出空间可复用。帧时间戳、尺寸、质量和降采样选项相同时，多个连接可共用编码结果。

服务把 JPEG 作为 `multipart/x-mixed-replace` 的一部分封进 HTTP chunk。先预留发送缓冲容量，再依次写入头部、JPEG 数据和尾部，省掉独立的整帧拼接缓冲。编码数据直接复制进连接发送缓冲。慢连接在积压时跳过本轮。浏览器可直接用 `img` 元素显示取景。

### 图形面（OSD）

OSD 工作进程优先用 `XShmGetImage` 读取 X11 图形层，首批读取与 `XGetImage` 交叉检查并保留回退。工作进程将 80×40 分块直接写入与服务共享的映射，通知到达后服务直接读取，省掉“抓图进程 → 整帧 IPC 缓冲 → 服务进程”的两段整帧中转拷贝。服务按块哈希筛掉未变化区域，透明叠加模式在客户端与 MJPEG 合成。

源码见 [LCD 观察器](../runtime/lcd_capture.c)、[JPEG 编码](../mod/metol/remote/nv12_jpeg.h)、[共享内存抓图](../mod/metol/remote/xshm_capture.h) 和 [远程服务](../mod/metol/remote/remote.c)。

## 6. 实机约束与处理方法

| 现象与证据 | 对应处理 |
| --- | --- |
| **原厂 exFAT 的覆盖重命名（真机个案）**。实体卡日志轮转后观察到多个同名目录项，随后同名日志追加失败。 | 对受影响的卡上路径先写临时文件，移除原目录项，再改名。这个序列存在间隔，选择和收藏等关键状态用两个固定槽，回读校验、按 generation 选择最新有效记录。 |
| **X.Org 1.9.3 的局部上传（真机个案）**。真机窗口映射后的局部 `XShmPutImage` 曾出现按键高亮不刷新，同一操作在 ARM VM 的 Xvfb 夹具下正常。 | 本机面板在该设备上使用 `XPutImage` 提交。远程 OSD 用的是反向读取 `XShmGetImage`，保留与 `XGetImage` 的像素一致性检查及失败回退。 |
| **取下电池后的冷启**。卡日志记录到原厂主线程在初始化、扫卡与计算可拍张数期间持续运行，叠加恢复后的首次界面卡顿约 7 秒。 | `boot_idle_wait` 在重型恢复前做有界的只读观察，默认预算 4 秒、上限 8 秒。就绪后优先使用已校验的文件身份。4 秒是让路预算，7 秒是历史现象的量级。 |
| **拍后回到取景仍可能定格**。触摸与参数能继续变化时，UI 及视频层的进度可以不同。 | 分开观察编码忙态、节点占用、回调和新 LCD 提交。保持帧所有权直到回调完成，重建只在合适的原厂窗口内发起。 |

源码见 [开机让路](../mod/deployment/mfw/lut-boot.sh)、[面板 X11 上传](../mod/metol/nxui_ximage.h)、[选择双槽](../mod/metol/lut_choice_store.h) 与 [收藏双槽](../mod/metol/nx_favorites_store.h)。

## 7. 证据的使用范围

- **静态确认**覆盖原厂调度、格式和分支，适合先判断“潜在耗时发生在哪一段”。
- **ARM 夹具**覆盖加载器恢复、邮箱切换、拍摄忙态和发送帧一致性，用于验证实际执行分支与输出一致性。
- **实体相机**记录了旧版 IPCS 冷开、exFAT 同名目录项、X.Org 1.9.3 局部 `XShmPutImage` 失效与换电池启动现象。当前版本的 RAW+JPEG 连拍吞吐、拍后回放阻塞和长时间无线取景仍需独立实机测量。

相机操作见 [LUT 面板](LUT_PANEL.md)、[MFW 服务](MFW_SERVICES.md) 和 [网页遥控](REMOTE.md)。
