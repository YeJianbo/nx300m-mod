# ECNU max：LUT 缓存可靠性与 NXConnect 高位深显影

用户已授权执行刚才审查提出的修复，并明确 ECNU 额度耗尽后由 Pi DeepSeek 接续。先完成 A，再做 B，不以计划结项。若遇额度错误，保存已改文件与准确命令/证据，写本任务 worklog 的 checkpoint，停止当前轮，由父线程切换模型；不要自行调用付费替代。

## 所有权

- A：mod/metol/lut_table_cache.h 与直接对应的已有缓存探针。主线程处理 remote HTTP 鉴权、NxHttp/连接配对，不动你的缓存头。ZCode 处理 nxui.c/nxui_ximage.h/nxui_lut_panel.h 及菜单候选，不修改这些文件。
- B：NXConnect 的 data/NxRawDecoder.kt、data/RawRenderPipeline.kt、直接关联的 RAW 编辑页面/数据模型、必要的 JNI 高位深实现。主线程拥有 net/NxHttp.kt、net/NxCamera.kt、ui/MainActivity.kt、NxApp 连接鉴权逻辑，不能改这些；确需跨界先交具体接口给父线程。其他 DeepSeek 正在做原厂 RAW 连拍逆向，与手机显影分开。
- 不是独占工作区，保留他人修改。只离线，不读实体卡、不连相机/手机、不写卡、不刷机、不推送发布。保留 preview.8 归档与所有生产拍摄时序、Reset、Still IQ、Session、硬件串行、RAW 格式、LCD DMA。对焦不做。
- Python 只能 D:/conda/envs/nx300m-mod/python.exe -X utf8；完整 ARM VM 归 ZCode，本轮用本机构建与隔离用户态，禁止共享 WSL mount /var/run。

## A：LUT 缓存

1. nx_table_cache_load 查找遇第一个空槽就 break，会漏掉后面已有命中项。改为完成命中/身份失效查找，再选空槽或 LRU。不得产生同路径重复槽。
2. read 后、close 前再次 fstat，与打开时身份对比，失败/改变不入缓存也不向调用方返回部分表；保持错误重试。不要声称 metadata 比较等同并发原子快照，时间粒度内重写仍需写方不可变/发布协议。
3. 找清现有各写方是否原地覆盖、rename 或唯一内容路径；只改本轮缓存能准确保证的范围，跨界写方列具体路径给父线程，不扩大为所有持久化重构。
4. 先受影响编译；复用已有探针，针对空槽在命中前、读中原地改变/替换、失败不污染缓存、下一次重试成功增加有限反例。不要依赖线程随机竞态，能注入到真实read/fstat边界更好。同时验证循环缓存读次数确实下降，字节结果一致。

## B：手机 RAW 显影

1. 当前 NxRawDecoder setOutputBps(8)+ARGB_8888 是精度瓶颈；RawRenderPipeline 虽从sRGB解码成线性float做曝光等，输入已量化。先复用现有 LibRaw.setUserMul/setHighlightMode/16bit/RGBA_F16 能力，不自己重写去马赛克。
2. 实现高位深解码到处理/导出的贯通路径，不能只把8改16随后又getPixels(IntArray)量化回8位。白平衡优先在LibRaw显影阶段；对曝光、高光、阴影保持线性高位深，最后LUT/显示和JPEG再量化；标明输入输出色域/传递函数，避免重复gamma或把F16当线性。原始文件不覆盖。
3. 先定位现有调用点和内存模型，预览与导出区分尺寸；避免全尺寸多份float数组堆积，复用/分块现有机制，取消与资源释放必须保留。不把大范围未接线代码当已完成功能。若完整RAW白平衡重处理需要UI接口，提供明确接口并完成能独立落地部分，不能静默改变已有参数含义。
4. 构建Android受影响产物；复用现有RAW样片和已有检查，验证中间精度确实高于8bit、默认颜色/亮度正确、高光/白平衡调整生效、取消/失败释放、半尺寸预览和全尺寸导出。没设备就据实写离线结果，不能以无手机停工。若构建工具缺失列原始错误，不声称通过。

## 交付

docs/PI_WORKLOG_2026-11-15-cache-raw.md 持续记录 checkpoint；原始日志与result.json放 outputs/review/2026-11-15-cache-raw/。包含逐项状态、源码身份、实际构建/检查退出码、证据、内存/耗时条件、remaining。A完成先通报父线程再B，避免父线程久等。任何额度错误准确上报，交接足够让DeepSeek不重复已完成工作。
