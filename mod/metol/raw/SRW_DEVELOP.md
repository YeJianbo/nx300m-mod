# SRW 显影计算层契约（R02–R06 计算与文件输出）

实现：`srw_develop.h/.c`（管线、缓存、导出）、`srw_jpeg_libjpeg.h/.c`
（libjpeg 文件后端）、`srw_develop_probe.c`（验证探针）。
解码器 `srw.c/h` 未改动。主机验证：`scratch/opt/srw/run_develop_tests.py`
→ `results_develop.json`；ARM 构建：`scratch/opt/srw/build_develop_arm.sh`。

## 颜色路径（预览与成片共用同一函数）

`srw_develop_ctx_apply_display()`，顺序固定：

1. 线性工作值 = 去马赛克（双线性）→ MakerNote 黑位（0xa028）→
   WB 增益（0xa021，RGGB 经 LibRaw RGGB_2_RGBG 映射；增益按绿归一，
   G=1）→ 色彩矩阵（0xa032 ÷256 相机→Adobe RGB，再左乘 LibRaw
   `rgb_aRGB` 得相机→线性 sRGB），除以绿增益与白电平（4095）。
2. 显示曲线：sRGB 传递函数（4097 点表线性插值）。
3. 3D LUT（三通道以同一份不可变 gamma RGB 坐标采样）→ 按
   `strength`（0–100）与未加 LUT 值混合。
4. 七项调整（亮度/对比度/饱和度/色温/色调/阴影/高光，各 −10..10，
   公式与 `lut_tune.h:nx_tune_table` 逐项一致）在 LUT 输出之后施加。

八项 = strength + 七项调整，与现有 tune 存储一致。无 LUT 时
strength 被忽略。`srw_color_info` 的 `has_camera_wb/matrix` 为假时
使用单位增益/单位矩阵回退并可被 UI 警告；0xa021 才是真实相机 WB，
切勿使用 0xa022 自动 WB。11 张真实样片上 WB/矩阵与桌面 LibRaw
`camera_whitebalance/color_matrix` 最大误差 < 1e-6。

LUT 输入域：本管线曲线后是 sRGB 参考值，应使用直接表
`table.d4lut`（由 .cube 编译的 sRGB→sRGB 映射）。`table-stock3d.d4lut`
期望原厂 ISP 的 RGB 码位，本软件路径不复现该码位，传入会跑但颜色
不会与机内直出一致，UI 不要选它。`.cube` 可由
`srw_lut3d_load_cube` 直接加载（≤65³，legacy 全三线性采样到 9³，
与 `tools/cube_to_d4.py` legacy 逐字节一致，已验证）。

## 线性预览缓存（R02）

```c
srw_preview_cache_build(path, 800, 480, cancel, cctx, &cache);
srw_preview_cache_render(&cache, &params, out_rgb16_display);
srw_preview_cache_matches(&cache, path);   // key = path|size|mtime
srw_preview_cache_release(&cache);
```

- 单次 `srw_decode_rows` 全程解码（`rows_decoded == height`），
  按有效区（5536×3696）、方向（EXIF 1–8 已旋转到显示朝向）等比
  整数盒式降采样至屏幕盒内且 ≤2 MiB（NX300M 横片 692×462，
  1 918 224 B；竖片 308×462）。
- 缓存存 WB+矩阵后的线性 RGB16（[0,1]×65535，截断；高光溢出
  在缓存中丢失，导出走全分辨率重算不受影响）。
- 切换 LUT/strength/七项调整只调用 render，不读文件、不重解
  （已验证 `render_no_redecode`）。换片或 key 不匹配才重建；
  退出/换片必须 release。

## 全尺寸条带 JPEG（R04–R06）

```c
srw_develop_params_init(&p);
p.lut_table = table; p.strength = 80; p.tune[...] = ...;
p.crop = SRW_CROP_65_24;              // ORIGINAL/65_24/4_3/1_1
p.band_rows = 128; p.quality = 90; p.chroma_smooth = 1;
p.cancel = my_cancel; p.cancel_ctx = ...;
status = srw_develop_export_jpeg_file(src, dst, &p, NULL, &stats);
```

- 全图单次顺序遍历（`stats.rows_decoded == height`），带高 128/256
  行任意设定结果逐字节一致（已验证）；带边界是 16 行整倍数，
  2×2 色度对不跨带，水平 [1 2 1]/4 色度轻降噪逐行独立，跨带连续
  无接缝（行误差与中位行一致，已验证）。
- `stats.estimated_peak_bytes` 给出预算估算（解码器缓冲 + 去马赛克
  环 + 条带平面，MCU 对齐步幅），默认上限 28 MiB，超限自动缩小
  带高，仍超则返回 `SRW_LIMIT`。主机实测导出 5536×3696 峰值 RSS
  约 5.8 MB、约 1.6 s（ARM 软浮点计时未测，见下）。
- 输出像素为传感器朝向，EXIF Orientation 保留源值，像素尺寸标签
  为输出传感器尺寸；缓存为显示朝向。裁切以显示空间居中计算并
  映射回传感器坐标（65:24 → 5536×2044，4:3 → 4928×3696，
  1:1 → 3696×3696；竖片 4:3 → 传感器 2772×3696 + Orientation 8），
  预览框与导出边界一致。
- EXIF 为据源标签重组的小端 APP1（Make/Model/日期时间/曝光/ISO/
  焦距/闪光/GPS 等白名单标签 + 输出像素尺寸 + Software
  "nx300m-mod srw-develop"；MakerNote 不复制）。Rational 按
  分子/分母各自翻转端序（1/250 已验证）。
- JPEG 后端 `srw_jpeg_libjpeg` 运行时 dlopen `libjpeg.so.8`
  （找不到才试 `jpeg8.dll/libjpeg.so.62`），dlsym 解析符号；
  原厂 `libjpeg.so.8.3.0` 的 10 个符号已核对存在（@@LIBJPEG_8.0）。
  目的地管理器自持 FILE* 写出（回调触发时整缓冲 flush，
  term 时按剩余写入，参照 nv12_jpeg.h）。

## 文件发布（R05）

`srw_develop_export_jpeg_file`：同目录临时名
`<dst>.tmp<pid>[.n]`（O_EXCL 独占创建、非照片后缀）写完、fsync、
校验非空后，在同目录隐藏锁文件 `.nxd-publish.lock` 的互斥下
（POSIX flock，FAT 无 flock 时 O_EXCL 锁文件有界等待；
Windows 主机用 LockFileEx）重新 lstat 目标：仅 ENOENT 可发布，
已有任何条目（文件/目录/符号链接）返回 `SRW_DEV_EXISTS`，
其他错误失败关闭；发布依次试 `renameat2(RENAME_NOREPLACE)`
（1.15 内核无此系统调用）、link+unlink、最后才是对已确认不存在
目标的同卷 rename。绝不创建最终名占位文件，rename 失败绝不删除
`final_path`。取消（`cancel` 回调，每行/每带/每 MCU 组轮询）/
错误/EXISTS 时删除临时文件，最终路径永不出现半成品。
残余限制：写者在本应用锁之外恰在最后间隙创建同名文件，仅
renameat2 能关闭（旧内核没有）；NXD_ 预留命名空间使原厂 SAM_
文件不在竞态对象内。

## 命名（R05/R06，DCF）

原厂 `CSDCFDir::Listup` 要求 8.3 固定长度、后四位数字。
`srw_develop_next_jpeg_path[_ex](dir, prefix4, ...)` 选择同目录内
**任意前缀、任意大小写**均未被占用的最低四位号（JPG/JPEG/SRW/
MP4/MOV 同号共避），默认前缀 `NXD_`（`_ex` 指定恰好 4 字符前缀），
不抢原厂 SAM_ 的下一个名，不把另存片配给原 RAW 号。注意原厂
维护自有文件列表（ASLFileManager），本层只能保证文件合规落盘，
机内回放列表即时可见性由 UI/后续集成处理，不在本文声明内。

## 精度与硬件限制（实测/未验证）

- 双线性去马赛克 ≠ LibRaw AHD：缓存与 Python 同公式对拍
  平均误差 3.8e-6、最大值 <1 LSB（×65535）；与 LibRaw 线性
  输出的块均值差 0.0022（不同去马赛克算法的正常差异）。
  导出与同公式参考块差 0.0014，细线/边缘质量低于机内 ISP 属预期。
- 显示曲线 4097 点插值误差 ≤1.3 LSB（×65535）；LUT 为 9³
  10-bit 三线性，identity 与无 LUT 导出平均差 0.39/255。
- 色度降噪仅 2×2 盒式 + 水平 binomial（`chroma_smooth=0` 可关）。
- ARM：armv7-a softfp 对象编译（-Werror，含原厂 libjpeg
  ABI 断言：版本 80、结构 432B、raw_data_in@0xd0）+ 静态链接
  通过；另以与 nxui 相同的动态构建方式（compat.h、32 位
  time/offset、crt0_arm.S、原厂 libc-2.13/libm/libdl）在
  qemu-arm-static + 原厂 1.15 sysroot 下实跑通过
  （`scratch/opt/srw/arm_fixture/results_arm.json`）：info 的
  WB/矩阵与主机一致，缓存及 identity/LUT 渲染与主机逐值
  一致（0 LSB 差），默认 dlopen 路径加载原厂
  libjpeg.so.8.3.0 导出 5536×3696 成功且与主机导出逐字节
  相同（SHA-256 一致），取消与同名拒绝在 guest 内成立。
  qemu 墙钟：缓存约 19.5 s、全尺寸导出约 122.6 s——这是
  仿真耗时，不代表相机 Cortex-A9 耗时；实机耗时与峰值内存
  仍未测（guest getrusage 为 qemu 宿主进程值，不用）。
  stat 宽度：develop TU 的 off_t/st_size 为 32 位、time_t
  32 位，shim 由 __xstat64 拷贝截断；SRW 文件远小于 2 GiB，
  develop 层仅用 size 做缓存键与零检查，无确证溢出；
  statvfs develop 层不使用，UI 侧乘积已按 64 位计算
  （guest 实测自由空间乘积 1.68e11，32 位乘法确会溢出）。
- 缓存高光在 1.0 处截断（导出重算不受影响）；gamma/矩阵在
  ARM 软浮点为 float32 路径，与主机 float 的差异在 1–2 LSB 内
  （按结构推断，未在 ARM 实测）。

## 给 UI 任务的接线清单

1. 只调 `srw_preview_cache_build/render` 与
   `srw_develop_export_jpeg_file`；不要自带解码或调色。
2. LUT 传 `table.d4lut` 的 2190 字数组或经 `srw_lut3d_load_*`；
   strength/tune 直接填 `srw_develop_params`。
3. 另存时先 `srw_develop_next_jpeg_path` 取 NXD_ 名，再导出；
   串行化同目录导出（本层有发布锁，但 UI 层不要并发发起）。
4. 取消按钮接 `params.cancel`；返回 EXITS/IO/CANCELLED 按上文处理，
   UI 侧再登记/刷新列表（不宣称原厂列表即时更新）。
5. 链接：相机端将 `srw.c/srw_develop.c/srw_jpeg_libjpeg.c` 并入
   现有动态构建并加 `-ldl`（头文件 MJPEG8 ABI 已断言）；
   禁止改共享构建入口的约束下，由 UI 任务在其构建文件内接线。

## nxui 接线（srwui 任务，本轮）

已按上清单接入 `mod/metol/nxui_srw.h`（`mfw_preview==12` 页），
`tools/build_metol.py --menu-only` 链接 `outputs/metol/nxui.arm` 通过：

- 入口：MOD 主菜单末行 `SRW 换色|srw`（`mod/deployment/mfw/gui_mfw.NX300M`）。
  原厂回放内对当前照片直达未打通：面板只在取景（liveview）显示，
  从回放打开面板时先以 XF86Tools 返回取景，拿不到原厂回放的当前文件，
  故本页扫描 `${NX_MEDIA_ROOT:-/mnt/mmc/DCIM}` 一级目录选文件。
- 交互：转盘选 LUT（`recipes` 索引，0=无 LUT）、▲▼ 选行、◄► 调八项
  （字段 0–6 与 `lut_tune.h` 同序同范围，字段 7=强度）、原图对比、
  裁切循环（原始/65:24/4:3/1:1）。首解一次建缓存，切 LUT/微调只 render。
  会话状态只在内存：不调 `choose()`、不写任何 tune/choice 存储，
  取消/返回不落卡，拍摄 LUT 不变（探针已验 tune 跨 LUT 加载不变）。
- 另存：确认页显示 NXD_ 目标名、裁切尺寸、剩余空间（<16 MiB 拒绝启动）；
  fork 工作进程跑 `srw_develop_export_jpeg_file`，进度由取消回调计数
  经管道回报（行级取消返回 SRW_ABORTED 且 `stats.cancelled=1`，工作进程
  两者都映射为已取消），MENU 发 SIGTERM 优雅取消，卡死 8 秒才 SIGKILL
  并删除其 `<dst>.tmp<pid>`。重名由 publish 无覆盖语义拒绝。
- stock glibc 2.13 适配：srw 三源单独 TU 加 `compat.h`、32 位
  TIME/FILE_OFFSET、`-lm`/`-ldl` 链接；plain `stat/lstat` 由
  `nxui_srw.h` 在 ARM 上以 `__xstat64/__lxstat64` 逐字段垫片提供。
- 主机验证：`scratch/opt/srw/run_srwui_tests.py` → `results_srwui.json`
  全过（真实 SAM_4262：扫描排序、单次解码 rows=3714、LUT/微调/对比
  渲染、4:3 导出 4928×3696、重名拒绝、取消无残留、原文件缓存键不变）。
- 未验证：ARM 在原厂 `libjpeg.so.8` 下的实际运行/耗时/内存、机内
  按键与触摸的实机手感、另存后原厂回放列表即时可见性（界面已明示
  未证实）。均需上卡后实测，本轮未打包、未写实体卡。
