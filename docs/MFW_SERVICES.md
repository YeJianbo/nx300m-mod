# MFW 后台服务与健康接口

使用开放热点时，请在「手机连接」同时开启「连接鉴权」，并在 NXConnect 或浏览器输入连接口令。WPA2 热点密码与 HTTP 连接鉴权分别设置。

MOD 依靠 MFW 固件提供的 SD 卡 `autoexec.sh` 入口开机自启。为了不影响相机拍照片写入存储卡，启动器会将运行清单内的程序和资源暂存到内存盘 `/tmp/nx300m-mfw` 中运行，相册读图时再按需只读读取存储卡。

---

## 启动流程概览

1. SD 卡根目录 `autoexec.sh` 启动，先唤醒无镜头 Wi-Fi 检查补丁（如有开启），再拉起 `nx300m-mod/mfw-service-entry.sh`。
2. 安装包中的 `mfw-ram-stage.sh`（[源码 ram-stage.sh](../mod/deployment/mfw/ram-stage.sh)）把核心运行时拷入 `/tmp/nx300m-mfw`，确认无 `DISABLED` 停用标记后，并行启动两件事：
   - 后台 HTTP/遥控主服务（端口 `8781`，供网页和 NXConnect 使用）；
   - `lut-boot.sh` 开机 LUT 恢复（仅当卡内存在用户已选 LUT 记录时运行：读取全局开关与上次选择的风格、恢复挂接并同步预览，期间通过 `NX_BOOT_SERIALIZE=1` 让延迟网页拷贝和后台预热主动让路，避免单核开机抢占）。

如果已进入机身 Shell，可随时查看或手动拉停服务：

```sh
/bin/sh /mnt/mmc/nx300m-mod/ram-start.sh --service   # 手动拉起后台服务
/bin/sh /mnt/mmc/nx300m-mod/stop.sh                  # 停止服务并清理 RAM 进程
```

---

## 常用 HTTP 诊断接口

连上相机所在网络后，可直接向 `http://<相机IP>:8781` 请求只读诊断信息：

| 接口路径 | 返回什么 |
| --- | --- |
| `GET /api/v1/health` | 服务是否正常存活响应 |
| `GET /api/v1/network/status` | 网卡、IP、UDP 广播开关及发包统计 |
| `GET /api/v1/diagnostics` | 查看后台控制与服务输出日志 |
| `GET /api/v1/storage/status` / `media/status` | 存储占用观察与当前媒体读卡锁状态 |

运行拓扑见 [技术原理与架构](ARCHITECTURE.md)。
