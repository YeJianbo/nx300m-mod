# CI 与 GitHub Release

向 main 推送和提交 Pull Request 会运行宿主机 CI。检查包括 Shell 与 Python 语法、源码 BOM、Markdown 仓库内文件链接、LUT HUD 和准入缓存单测。准入缓存测试用 TMPDIR 存放夹具，临时盘禁止执行时将编译出的测试程序放在工作树内的临时目录，两处目录都在测试结束时清理。

发布仍用当前的本地构建流程产出安装包和签名 APK。公开运行器只验证和发布已上传的附件，原厂构建输入和 Android 签名密钥留在本地。

1. 为包含本工作流的目标提交创建版本标签，准备同名 Release 草稿。
2. 上传同一标签的 Windows、SD 首装及升级 ZIP，以及一个已签名的 NXConnect APK、安装说明和 SHA256SUMS.txt。清单使用 sha256sum 的文件名格式，并包含三份 ZIP 和 APK 的 SHA-256。
3. 打开 GitHub Actions 的 **NX300M CI**，在 main 上运行工作流并填写 release_tag。按该标签跑完 CI、确认标签仍指向已测试的提交，并核对附件摘要之后，工作流会发布草稿。留空只跑 CI。
