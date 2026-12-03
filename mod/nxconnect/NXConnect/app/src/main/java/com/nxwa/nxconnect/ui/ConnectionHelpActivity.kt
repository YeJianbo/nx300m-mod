// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.ui

import android.os.Bundle

class ConnectionHelpActivity : OneUiInfoActivity() {
    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        val page = OneUiInfoPage(this, "连接帮助")
        page.card("连接相机").addView(page.text(
            "NX300M 插入配套 SD 卡并正常开机，等待遥控服务启动。相机菜单（长按机身 Custom 键 → 手机连接）里打开“开机自动开启热点”，或在当次开机时手动“开启 MOD 热点”。手机会看到 NX300M 开头的热点，密码在同一页“显示热点密码”读取；加入后相机地址是 192.168.0.1。\n\n连接成功后首页显示“已连接”，取景、快门、机身按键、相册都通过 MOD 服务（8781 端口）完成，不再需要相机进入原厂“遥控取景器”模式，也不会在开机时自动向机身申请原厂遥控会话。\n\n如果已经用相机菜单开了 MOD 热点，也可以在应用首页“连接”里选择该 WLAN；Android 11 及以上会在系统弹窗中询问“添加网络”，允许后热点成为系统已保存的 WLAN。相机热点没有互联网是正常情况，请保持连接。", secondary = true))
        page.card("原厂遥控（备用）").addView(page.text(
            "MOD 取景与按键不可用时，仍可把相机拨盘转到 Wi-Fi 并选择原厂“遥控取景器”，然后在遥控页菜单里打开“原厂遥控（备用）”，按相机提示允许这台手机连接。原厂会话只提供取景与拍摄，界面会临时让出 MOD 按键，断开后恢复。\n\n原厂配对不再自动发起；首页“更多”里可以手动连接或断开。关闭已启动的原厂取景可能结束相机热点，需要重新连接相机 WLAN。", secondary = true))
        page.card("NFC 碰一碰").addView(page.text(
            "在手机开启 NFC 和 WLAN，保持 NXConnect 首页在前台，再靠近相机的 NFC 标识。读到兼容的配对信息后，按系统提示加入相机 WLAN，识别相机服务后打开相册，无需连接路由器。\n\n如果提示标签尚不兼容，可先用“连接”加入相机 WLAN。NFC 负责读取配对信息，照片和遥控通过 WLAN 传输；相机无线连接与配套服务仍需开启。", secondary = true))
        page.card("通过 Samsung Link 联网").addView(page.text(
            "也可在相机的 Samsung Link 中加入已有 WLAN，让手机连接同一个 WLAN，再回到首页点“自动查找”。需要路由器允许设备互访；访客网络或设备隔离可能阻止连接。\n\n手动连接时填写相机分配到的地址，控制与相册端口均为 8781。这个模式下路由器网关不是相机地址。建立 WLAN 连接后仍需相机端 MOD 服务在运行；本机的 Samsung Link 路径尚待实测。", secondary = true))
        page.card("手动连接").addView(page.text(
            "手机连上相机热点后，在首页打开“手动连接”，输入相机地址。配套 NX300M 服务的控制端口与相册端口均为 8781。相机自建热点时，可在手机 WLAN 详情中查看网关地址，作为相机地址的候选。\n\n如果使用其它遥控服务，端口以该服务的实际配置为准。", secondary = true))
        page.card("连接失败时").addView(page.text(
            "确认相机无线连接已开启、手机仍在相机所在的 WLAN，并允许应用请求的 WLAN 或位置权限。\n\n如果提示相机端遥控服务没有响应，检查配套 SD 卡是否插入、相机端服务是否已启动，以及手动连接中的地址和端口。仅开启原厂 WLAN 不会自动安装或启动 Mod。", secondary = true))
        page.card("手动镜头信息").addView(page.text(
            "在首页选择“手动镜头信息”，选中 JPEG 照片后填写镜头信息。应用会保存带有镜头信息的副本。", secondary = true))
    }
}
