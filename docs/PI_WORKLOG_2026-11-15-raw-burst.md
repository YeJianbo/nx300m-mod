# PI Worklog 2026-11-15：RAW 连拍与缓存排空离线定位

## 范围与边界

只做原厂 1.15 的离线静态分析。未接相机或手机，未读/写 H: 卡，未刷固件，未安装 runtime，未开完整 ARM VM，未覆盖 preview.8 或发布产物，未修改 ECNU 的 Still Hook/SmartFilter/IPCS 文件，未改原厂 ELF。对焦、AF、马达、镜头不在范围内。

原厂 rootfs：`//wsl.localhost/Debian/opt/nx300m-lab/stock-1.15`。主要输入：

- `usr/lib/libcapture-fw-slpcam-nx300.so`
- `usr/lib/libmm-photo.so`
- `usr/lib/libsif.so`
- `usr/lib/libasl.so`
- `usr/bin/di-camera-app-nx300`

## 复用的既有结论

- `tools/inspect_capture_save.py` 已固定 `DscFileHandler::WriteChunks`、`DscOsalFile::Make/Create/Write/Close` 的地址和调用点；本轮直接复用这些地址，不重复逆向。
- `docs/CAPTURE_TASKS.md` 和 `runtime/capture_status.h` 已明确 `photo_completion_proven=false`；本轮保留该语义，没有把 work_end 快照当落盘证明。
- `tools/pipeline_state.py` 的静态对象/调用点解析方式用于组织本轮的符号、vtable 和调用边证据。

## 已完成

### 1. 入口与连拍 drive

- `CCmdCaptureBurst::handlerBody @0x2424d0`：`setOTStatusCapture`，`CInformationBureau::SetJob(eCAP_TYPE=4)`，`CDriveMode::StartCapture(1, ctx)`。
- drive 表 index 1 为 `CDriveBurst`；`CDriveBurst::startExposure @0x24d65c` 读取 `getRawMaxCount()`，在 `i=1; i<rawMax` 的循环里调 `increaseTotalWorkCounter`，然后 `CFrontEndInterface::burstCapture(shot, rawMax, framerate)`。反汇编的循环从 1 开始，静态上不能把 `rawMax` 直接当实际帧数；它是运行时值。
- `CDriveBurst::allocateBuffers @0x24d5f4` 是空实现，返回 0；连拍没有 drive 私有缓冲池，使用前段/全局路径。
- `CDriveBurst` 未覆盖 `OnRawBufferVacant`；vtable 该槽位仍指向 `CDriveBase::OnRawBufferVacant @0x24843c`，该函数为空返回 0。连拍不是逐帧等待 raw buffer vacant 的 host-paced 模式。

### 2. RAW done 与计数

- 前段完成回调 `CCallbackListener::OnFrontEndDone @0x236558` 调 `increaseRawWorkDoneCounter @0x2365c0` 和 `increaseQviewCounter @0x2365d0`。
- `CDriveBurst::OnRawCaptureDone @0x24cf4c` 读取 `YccMaxCount`、`CParameterBox::Back()`；首张复用 Back 参数，后续 `Clone()` 后 `PushBack()`，再通过 controller vtable +0x8 调 `CBackEndController::DoBackEnd`。
- `CCaptureCounter` 的 `.text` 调用点扫描结果：total=5、raw_done=3、ycc_done=1、qview_done=1；PP/PP done/ENC done 均为 0。本库中 PP/ENC work_end 不能作为连拍完成门。
- `CResBackEnd::onCompletion @0x23f7d8` 在 completion arg 为 0 时增 `YccWorkDoneCounter`，然后调 `CDriveMode::BackEndCompletion`。
- `CDriveBurst::OnBackEndCompletion @0x24d368` 在 `YccWorkDoneEnd && !RawCapturing` 时取 `YccMaxCount` 并 `PopFront` 对应条数；只有 `YccWorkEnd && QviewEnd` 时才 `clearAllCounter()`。raw/ycc 的增减与各自 max 比较存在；total 是独立计数器，反汇编循环边界不等于帧数。没有发现可删除的重复计数等待。

### 3. 后端槽位与队列

- `CBackEndController` 构造函数创建 still 槽 0..9（`cmp r3,#9`）和 QView 槽 0..3（`cmp r3,#3`）；`getFreeStillPosition`/`getFreeQViewPosition` 的搜索边界相同。
- `DoBackEnd @0x198778` 先处理 path list 1（QView，`DoQView`），再处理 path list 0（still，`DoStill`）。
- `DoStill` 找到空闲 still 槽就直接执行；没有空闲槽时调 `CBackEndStillProcessor::SendMessage @0x18b2a0`，复制 `CCapStillShot` 并投递消息。
- `CParameterBox` 底层是 `std::list`，`MaxSize()` 返回 `list::max_size`，没有固定环形容量；因此“10 个 still 槽都忙”之后才会进入无界参数队列。连拍长度仍受 `rawMax`/前段缓冲约束，不能把队列当作无损无限缓存。

### 4. RAW/JPEG 与存储链

- `CImageGenerator::CaptureDataReceiver @0x3c3bc` 把 image set 复制进 vector，push 到全局队列，增加 capture-called 计数，`SendSignalFromCapture` 唤醒 worker；不在接收回调里直接写卡。
- `CImageGenerator::RunFromCapture @0x3dab0` 对 dataset type 2/3 设 `numImages=2`；第一张 enc type 0，最后一张 type 1（RAW 分支）或 type 3→internal 2（RAW+JPEG 分支）。
- `DscSrw::EncodeImages @0x3fd74` 自己调用 `DscJfif::EncodeJfif` 三次（0x400f4、0x4029c、0x40440）和 `DscJfif::RawCompress` 一次（0x40694）。所以 RAW 输出不是 JPEG-free；RAW 容器内本身就有主图/屏幕图/缩略图 JPEG。
- 第一张 host JPEG pass 可能是内嵌预览来源，也可能是独立 sidecar；静态分支只能确认它存在，不能确认最终文件落点。不能在没有实机文件集对照时删除。
- `CImageGenerator::RunFromCapture` 在 `0x3e3ec` 调 `DscImage::SaveExifImage`，之后 `0x3e4b4/0x3e4c4` 调 `SIFListener`。
- `DscFileHandler::TaskMain @0x27048` 调 `WriteChunks @0x274a4`；`WriteChunks` 内 `0x279cc` 写、`0x27a48` 关闭。`DscFileHandler` 是单例，所有 still 文件写入共用这个 writer。

### 5. 完成语义

静态链：

1. `CImageGenerator::SIFListener @0x3f46c` 的 save case 先执行 `sync()`（`0x3f4dc`），再 `g_idle_add`（`0x3f59c`）投递 `CaptureSaveDone @0x3d4c8`。
2. APP 在 `0x1ae4d8` 注册 `mm_photo_capture_callback`：enum 2 用 `0xca`，enum 1 用 `0xcb`；回调都是 `UI_Set_Photo_Captue_Callback_FnllPv @0x1953c0`。`mm_photo_capture_callback @0x29f14` 转给 `CaptureNotify @0x3d284`；enum 1 分支存 save-done 回调。
3. `CaptureSaveDone` 取出 `0xcb`、storage state 和文件名，调用注册的 APP 回调；APP 在 `0x19548c` 比较 `0xcb` 后进 `Ui_Callback_File_Writel @0x20e5d0`。`0xca` 走 `Ui_Callback_File_Write_Start`（写起始 LED）。`Ui_Callback_File_Write` 只做 `UI_Set_Value`/vconf 状态更新，不写块设备。
4. `CBackEndProcessorBase::OnNotifyCompletion @0x187f1c` 把通知经 vtable +0x50（`sendMessage`）投递给处理器消息循环。
5. `onEventFinalize @0x188780` 调 `CCapStillShot::exeInternalCallback`；`CDriveBurst::OnRawCaptureDone` 在 `0x24d020` 安装的回调是 `CCallbackListener::OnBackEndDone @0x23663c`。
6. `OnBackEndDone` 用 ID 7 调 `CCaptureController`；`CResBackEnd::Run @0x23f680` 的 ID 7 分支进 `onCompletion`。
7. `onCompletion` → `CDriveMode::BackEndCompletion @0x24c320` → drive vtable +0x2c → `CDriveBurst::OnBackEndCompletion @0x24d368`。

后端 path 节点本身由 `CBackEndProcessorBase::executeNode @0x18886c` 取当前 node 的 `getPathValue()`，再交 `CBackEndProcessFactory`。NX300 的 `GetBackEndProcess @0x29b9e4` jump table（`0x29ba10`）把 `0x13` 映射到 `CRawProcess`、`0x12` 到 `CLdcsProcess`、`0x11` 到 `CLdcmProcess`、`0x32/0x33/0x37/0x38` 到 `CTransferProcess`。`CTransferProcess::onEventExecute @0x2a2250` 只等 `fx_eventflag`，不是 still 文件写入者；文件写入仍在 libmm-photo 的 `DscFileHandler`。

结论：drive 完成回调在 backend path finalize 之后，不在 capture 请求之后，也不依赖 `DscFileHandler::Stop()`。`sync()` 在 save-done 之前执行，save-done 随后变成 APP 的 UI 状态通知；这证明通知绑定，但不证明 SD 卡已把缓存刷到介质。

## 关键发现

1. **主要静态瓶颈是单写者 + 每图全局 `sync()`**。RAW/JPEG 输出共用 `DscFileHandler`，每个 SIF save callback 都执行 `sync()`。这不是可安全删除的“无效等待”：去掉会改变崩溃一致性。可做的是实机测量 `sync()` 占比，验证是否能在连拍结束批量 sync；本轮不改生产代码。
2. **RAW 不是 JPEG-free**。`DscSrw::EncodeImages` 固定生成 3 个 JPEG；dataset type 2/3 还走两张 host 循环。删除第一张 JPEG pass 需要实机证明它不是内嵌预览来源/独立 sidecar。
3. **没有发现 drive 层可删除的重复计数或等待**。raw/ycc/qview 的增减路径和 max 比较存在；PP/ENC 在本库没有调用点，不能拿它们的 work_end 当完成条件。total 是独立计数器，不能把 start 循环次数直接当帧数。
4. **`DscFileHandler::Stop()` 不是连拍排空屏障**。它最多等 1000×1 ms；超时后把状态清 0 并返回 0。APP 只在删除文件路径（`0x1c240c`）调 `ASLFileManager_stopFileSave`，正常连拍结束不靠它；删除路径还会无视返回值继续 `deleteFile`（`0x1c2410`），因此不能把“Stop 返回”当“文件已停止写入”。
5. **MOD 未 hook drive**。生产 `runtime/`、`mod/` 没有 `CDriveBurst`/`OnRawCaptureDone`/`OnBackEndCompletion` 的写入；只有诊断 observer/probe 引用 `DscFileHandler::WriteChunks`，且不是生产 hook。
6. **可选 ABI5 session 有 750 ms drain**。`runtime/smartfilter_session.inc` 的 `nx_sfr_b2y_open` 和 `nx_sfr_stop` 各有 `nx_ips_drain(...,750)`，由 `nx_sfr_config.session_mode` 门控；默认零初始化，ABI5 实验显式开启时才生效。若该配置在实机开启，可能给 still/preview open/stop 增加有界延迟，需单独测量。ECNU 拥有该文件，本轮未改。
7. **save-done 通知已绑定到 APP UI 回调，不是 SD 刷盘证明**。APP 注册 enum 1/`0xcb` 到 `UI_Set_Photo_Captue_Callback_FnllPv`；`CaptureSaveDone` 调它，APP 再进 `Ui_Callback_File_Writel`，后者只做 UI 状态/vconf 更新。`sync()` 仍是静态链中唯一的块层提示；`photo_completion_proven` 继续为 false。
8. **path value 到后处理类的映射已解出**。`executeNode` 取当前 node 的 path value，查 NX300 工厂表；`0x13`→`CRawProcess`、`0x12`→`CLdcsProcess`、`0x11`→`CLdcmProcess`、`0x32/0x33/0x37/0x38`→`CTransferProcess`。`CTransferProcess::onEventExecute` 做传输/事件标志等待（含一次 150 ms sleep），不是 still 文件写入者；backend 完成仍不等于 SD 排空。

## 实际运行命令与退出码

```text
D:/conda/envs/nx300m-mod/python.exe -X utf8 tools/inspect_raw_burst.py --check
# exit 0
# {"ok": true, "version": "1.15", "files": 5, "symbols": 60, "imports": 5, "checked_calls": 33, "findings": 9}

D:/conda/envs/nx300m-mod/python.exe -X utf8 tools/inspect_raw_burst.py --emit
# exit 0
# {"ok": true, "output": "outputs/review/2026-11-15-raw-burst", "findings": 9, "checked_calls": 33, "photo_completion_proven": false}
```

`--check` 和 `--emit` 都校验 5 个 ELF 的 SHA-256、60 个符号、5 个 APP PLT 导入、33 条调用边、6 个 vtable 槽、16 条指令锚点和 6 个字符串。源文件哈希不匹配时工具返回非 0，不生成结果。

## 未确认 / 剩余

- `rawMax`、前段实际帧率、单次 burst 实际张数：运行时值，静态代码不给出数字。
- 第一张 host JPEG 是内嵌预览还是 sidecar：需要实机文件集对照。
- `CaptureSaveDone` 到 APP 的绑定已解出（enum 1/`0xcb` → `UI_Set_Photo_Captue_Callback_FnllPv` → `Ui_Callback_File_Writel`）；但该回调只更新 UI 状态，物理 SD 卡是否已刷缓存仍未证明。
- path node 的精确顺序：`DoBackEnd` 先 QView list 1 后 still list 0 已确认；每个 list 内部的 recipe 插入顺序未逐节点展开。`executeNode` 的 path value→process 映射已解出，见 `result.json` 的 `path_process_map`。
- 真实 SD 写/读吞吐、松手后排空耗时：本轮无卡、无设备，未测量。
- `CCmdCaptureContinuous`（drive 表 index 4）路径未深入；该入口 `@0x23b598` 设 job 0x13、`StartCapture(4)`，与 burst 的 job 4/drive 1 不同。本报告覆盖 `CCmdCaptureBurst` 和 drive index 1。若实机 UI 选的是 continuous 4，需要另走一遍。
- ABI5 session 是否在目标机开启：未读设备配置。

## 最小实机采样方案（本轮未执行）

准备：一张已知卡并先备份；MF、固定光圈/快门/ISO/手动白平衡；关闭自动回放；同一比较组保持相同 LUT/预览状态；记录相机时钟和外部快门/声音参考。写入期间不拔卡、不断电。

分组：

- RAW-only，10 张 burst，3 次，LUT/预览关闭。
- RAW-only，10 张 burst，3 次，正常预览/LUT。
- RAW+JPEG，10 张 burst，3 次，同曝光、同卡。
- 可选：换慢卡重复 RAW-only，暴露 writer/sync 差异；不要换场景。

记录：

- 按下/松开快门时间、实际张数、降速或卡顿、松手到最后一个文件出现的时间。
- 只读复制全部文件，记录文件名、大小、mtime、SHA-256；解码每张 SRW/JPEG，检查 EXIF、尺寸、截断和每组文件数。
- 用 RAW-only 与 RAW+JPEG 的文件集差异判断是否存在独立 JPEG sidecar。
- 帧间隔优先用外部快门/声音计时；文件 mtime 只作粗代理。报告“松手到最后一个文件”而不是由静态/VM 时间推算 fps。
- 卡吞吐可在 PC 上单独测，但必须标为卡吞吐，不是机身连拍速度。

不要：根据本静态报告删除 `sync()`、跳过 RAW 完成、强制关预览或拒绝第二快门。

## 交付路径

- `tools/inspect_raw_burst.py`
- `outputs/review/2026-11-15-raw-burst/result.json`
- `outputs/review/2026-11-15-raw-burst/verification.json`
- `outputs/review/2026-11-15-raw-burst/key-functions.asm`
- `outputs/review/2026-11-15-raw-burst/README.md`
- 本文件
