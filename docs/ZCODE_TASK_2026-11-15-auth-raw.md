# ZCode 接手：可选鉴权收尾，然后高位深 RAW

用户最新要求「让 ZCODE 做吧 卡住了好像」。ECNU 任务 b4d3e2f2-2ba7-4764-bf76-c82a93decd7a 已由网关确认 interrupted，父线程停止源码写入，本轮由你接手以下完整范围。主线程仅跟踪和验收，不同时改你的文件。模型沿用 Start Plan GLM-5.3-Flash / max。

## 当前真实进度

- ECNU 已完成 LUT 缓存修复：mod/metol/lut_table_cache.h；真实 baseline 复现空槽漏命中/同路径重复槽/读取中修改被接受，candidate 对应检查通过。证据 outputs/review/2026-11-15-cache-raw/report.json，工作记录 docs/PI_WORKLOG_2026-11-15-cache-raw.md。保留修复，读取必要证据，不重复整轮。
- ECNU 的手机高位深 RAW 仍停在分析和设计；截至移交 NxRawDecoder.kt/RawRenderPipeline.kt 没改。不要把草稿设计当成已实现。是否出现 RawHighBitDepth.kt 请查磁盘，不按总结假定。
- 你刚完成面板匹配对照，已撤 clear-skip。保留这个结果，不恢复背景预扫描或 x-outer 转置。父线程随后在 nxui.c 白名单加入 remote-auth-on/off/key，不要再次把文件恢复到旧 hash；nxui_feature_pages.h 也有鉴权入口。
- DeepSeek 48bd1e12-81e1-492e-8ef6-55cbb46d57b6 正做原厂 RAW 连拍逆向，和手机显影分开，不改它的工具/证据。

## A：优先交付鉴权开关

用户硬要求：**默认关闭，兼容旧版 App；可在相机菜单开启/关闭。** 不强制所有用户升级。

父线程已落地：
- mod/metol/remote/http_auth.h：可选 HTTP Basic（账户 nxmod，随机16位hex密钥），.state/remote-auth.enabled 缺失默认关，显式损坏则私有路由 fail closed；密钥文件 remote-auth.key 只初次创建。启动读取，SIGHUP 请求重载；key 仅本地CLI显示。
- remote.c：--http-auth on/off/status 本地设置；启用后 GET health/camera-info 可供发现，其余路由（含原图/屏幕/控制/写回）要凭证；完整header接收后先鉴权拒绝，handler再次检查；相机info/health宣告http_auth；没有远程开关接口。
- mfw/panel-actions.sh：remote-auth-on/off/key，使用现有PID/boot/exe身份记录精确发HUP，有限等候runtime remote-auth.status确认；输出 password= 字段沿用 nxui.c 已有日志脱敏。
- nxui.c 三项白名单 + nxui_feature_pages.h 手机连接页入口「连接鉴权」「显示连接密钥」。
- Android net/CameraAuthBinder.kt、NxCamera.kt、CameraProfile.kt、NxApp.kt、ui/MainActivity.kt：发现http_auth=true才输入/验证密钥并保存，凭证绑定明确主机端口，不沿重定向外发；默认/旧server无http_auth不发送密钥；浏览器用原生Basic登录。
- NxHttp.kt 去掉强制 instanceFollowRedirects=true，以保留auth binder的false；普通未鉴权连接保持HttpURLConnection原有默认。
- 新测试 CameraAuthBinderTest.kt：选定端点、其他host/port/scheme不泄漏、旧profile、非法密钥。

已实际完成的构建/检查：
- tools/build_remote.py --backend-only 两次退出0（第二次已去掉本轮header警告，vendor原有警告仍有）。
- tools/build_metol.py --menu-only 退出0（带鉴权入口，不是你之前8414快照）。
- tools/build_nxconnect.py --low-memory 退出0；outputs/nxconnect/NXConnect-NX300M-debug.apk，66034953 bytes，日志outputs/nxconnect/build.log。这是开发产物，不是Release。
- scratch/http-auth-check.sh：生产http_auth.h + 真实Mongoose解析/发包，AUTH_VERDICT checks=30 failures=0；默认旧客户端、开启后各私有路由401、正确key、Origin、关闭恢复旧版、坏配置/符号链接失败均已检查。原始证据 outputs/review/2026-11-15-http-auth/。脚本已修复管道吞退出码，fixture直接执行、记录rc后再脱敏日志。
- 父线程的定向 JVM 检查**还在运行/待读取**：工具session29640；磁盘输出 outputs/review/2026-11-15-http-auth/app-test.log。命令为 :app:testDebugUnitTest --tests ...CameraAuthBinderTest --tests ...CameraJsonParsingTest --tests ...GalleryWritebackTest --no-daemon --max-workers=2，768MiB，in-process Kotlin。不要杀共享Gradle，先读尾部/检查进程，等这一个有界完成，避免并发Gradle构建。

你需要实际完成：
1. 读取定向检查终态，若失败按具体报错修，不以App能构建替代测试。检查默认关闭兼容、开/关后现有连接的下一请求、错误key、跨主机/重定向不泄漏、上传头阶段鉴权，有限验证真实入口，不扩大成全套网络重写。
2. 检查并修本轮真实缺口：菜单目前按持久化flag显示开/关，daemon未确认时应显示待确认或配置异常，不能伪报已启用；坏runtime status不应吞为成功。开关配置目标若是异常文件/符号链接要拒绝并保留，不能用rename覆盖异常目标。fsync不确认/服务不运行也应准确显示状态。
3. MainActivity等候输入密钥的return会进入finally清掉pendingNfcLaunch，决定并修正保持NFC连接意图直到成功/取消的状态；取消应清理意图。不要增加无关UI。
4. 必要处先受影响编译，只跑上述有失败信号/新风险的有限检查。完成A先写证据并汇报，不要被B拖成一直“在想”。

## B：贯通手机高位深显影

沿用 docs/PI_TASK_2026-11-15-cache-raw.md 的B部分，A完成后继续实际实施：保留LibRaw去马赛克和颜色矩阵，高位深中间结果不能又经IntArray/getPixels降成8bit再处理；白平衡/高光能前移则前移；明确线性/编码sRGB与F16转换，预览/导出分尺寸、分块，保留取消和资源释放。先核对JNI现有copy16的真实缩放/gamma和API24兼容，不照抄ECNU未完成设计，也不擅自加未经验证的半浮点编码器。原始RAW不覆盖。

所有权：鉴权相关上述文件、RAW decoder/pipeline/activity/JNI必要文件、缓存头若确有本轮必要修复。其他人已有改动保留；不动拍摄runtime、Reset、Still IQ、Session、仲裁、RAW格式和LCD DMA。对焦不做。

## 边界与交付

全程离线，不读实体卡、不连接设备、不写卡、不刷机、不推送发布、不改preview.8归档。Python只用 D:/conda/envs/nx300m-mod/python.exe -X utf8；无需求不开完整VM。状态/构建/测试按日志，不把计划当完成，失败保留原始证据。

A结果放 outputs/review/2026-11-15-http-auth/result.json；B结果放 outputs/review/2026-11-15-cache-raw/result.json，并保留既有A缓存report。工作记录 docs/ZCODE_WORKLOG_2026-11-15-auth-raw.md，逐项写完成/剩余/命令退出码/候选，不生成重复大目录。若环境报错先给明确stderr和可继续的checkpoint。

父线程补充：session29640已实际退出0，app-test.log末尾BUILD SUCCESSFUL in 2m 2s；上述三个定向JVM测试组已通过。现在没有父线程Gradle占用，可执行你本轮必要构建。不要无修改重复跑已通过检查。
