package com.nxwa.nxconnect.ui

import android.Manifest
import android.annotation.SuppressLint
import android.app.Activity
import android.content.Context
import android.content.Intent
import android.content.BroadcastReceiver
import android.content.IntentFilter
import android.content.pm.PackageManager
import android.net.Network
import android.net.NetworkCapabilities
import android.net.wifi.WifiManager
import android.net.wifi.WifiNetworkSuggestion
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.widget.EditText
import android.text.InputType
import androidx.activity.result.contract.ActivityResultContracts
import androidx.annotation.RequiresApi
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import androidx.lifecycle.lifecycleScope
import com.nxwa.nxconnect.net.CameraWifi
import com.nxwa.nxconnect.net.CameraDiscovery
import com.nxwa.nxconnect.net.NetworkBinder
import com.nxwa.nxconnect.net.NfcWifiCredential
import com.nxwa.nxconnect.net.identifyCameraService
import com.nxwa.nxconnect.NxApp
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.CancellationException
import com.nxwa.nxconnect.R
import com.nxwa.nxconnect.net.RememberedWifi
import com.nxwa.nxconnect.net.WifiPasswordMemory

private const val STATE_SYSTEM_SAVE_PENDING = "pairing.system_save.pending"
private const val STATE_SYSTEM_SAVE_ATTEMPT = "pairing.system_save.attempt"
private const val STATE_SYSTEM_SAVE_SSID = "pairing.system_save.ssid"
private const val STATE_SYSTEM_SAVE_WPA3 = "pairing.system_save.wpa3"
private const val STATE_SYSTEM_SAVE_FROM_MEMORY = "pairing.system_save.from_memory"
private const val STATE_SYSTEM_SAVE_NEEDS_PASSWORD = "pairing.system_save.needs_password"

class CameraPairing(private val activity: AppCompatActivity,
    private val status: (String)->Unit, private val connected: (CameraDiscovery.Result.Found,Network)->Unit,
    private val failed: ()->Unit = {}, private val savedState: Bundle? = null,
    private val retainedState: Any? = null) {
    private var receiver: BroadcastReceiver?=null
    private val handler=Handler(Looper.getMainLooper())
    private var timeout:Runnable?=null
    private var scanning=false
    private var attempt=0
    private var identification:Job?=null
    private val wifiOwner=Any()
    private val pairPrefs get() = activity.getSharedPreferences("camera_pair", 0)
    private val wifiMemory = WifiPasswordMemory(
        read = { ssid -> pairPrefs.getString("wifi_cred_$ssid", null) },
        write = { ssid, value ->
            val editor = pairPrefs.edit()
            if (value == null) editor.remove("wifi_cred_$ssid") else editor.putString("wifi_cred_$ssid", value)
            editor.apply()
        },
    )
    // Android 11+ saves the camera network through the system add-networks
    // dialog, making it a regular saved WLAN instead of an app-only request.
    private val systemSaveLauncher=activity.registerForActivityResult(
        ActivityResultContracts.StartActivityForResult()) { result ->
        // Per-network results are optional; SUCCESS and ALREADY_EXISTS both
        // leave a usable saved network behind.
        val perNetwork=result.data?.getIntegerArrayListExtra(
            android.provider.Settings.EXTRA_WIFI_NETWORK_RESULT_LIST)
        val ok=result.resultCode==Activity.RESULT_OK &&
            (perNetwork==null || perNetwork.all {
                it==android.provider.Settings.ADD_WIFI_RESULT_SUCCESS ||
                    it==android.provider.Settings.ADD_WIFI_RESULT_ALREADY_EXISTS })
        onSystemSaved(ok)
    }
    private var systemSaveAttempt=0
    private var systemSavePending=false
    /** A pairing dialog is waiting for the user; another tag must not stack a request. */
    private var awaitingInput=false
    private data class SavedJoin(
        val attempt:Int, val ssid:String, val password:String,
        val wpa3:Boolean, val fromMemory:Boolean = false,
        val needsPassword:Boolean = password.isNotEmpty() || wpa3)
    private data class RetainedSystemSave(val pending: SavedJoin)
    private var joinRequest:SavedJoin?=null
    private var systemSaveJoin:SavedJoin?=null
    /** SSID the user added via the system dialog; survives until the Activity dies. */
    var boundSsid: String?=null
        private set
    init {
        val retained = retainedState as? RetainedSystemSave
        if (retained != null) {
            restorePending(retained.pending)
        } else if (savedState?.getBoolean(STATE_SYSTEM_SAVE_PENDING) == true) {
            val ssid = savedState.getString(STATE_SYSTEM_SAVE_SSID)
            if (ssid != null) {
                val fromMemory = savedState.getBoolean(STATE_SYSTEM_SAVE_FROM_MEMORY)
                val rememberedPassword = if (fromMemory) wifiMemory.lookup(ssid)?.password.orEmpty() else ""
                val pending = SavedJoin(
                    attempt = savedState.getInt(STATE_SYSTEM_SAVE_ATTEMPT),
                    ssid = ssid,
                    password = rememberedPassword,
                    wpa3 = savedState.getBoolean(STATE_SYSTEM_SAVE_WPA3),
                    fromMemory = fromMemory,
                    needsPassword = savedState.getBoolean(STATE_SYSTEM_SAVE_NEEDS_PASSWORD),
                )
                restorePending(pending)
            }
        }
    }

    private fun restorePending(pending: SavedJoin) {
        attempt = pending.attempt
        systemSaveAttempt = pending.attempt
        systemSaveJoin = pending
        joinRequest = pending.takeIf { !it.needsPassword || it.password.isNotEmpty() }
        systemSavePending = true
    }

    fun retainedState(): Any? = systemSaveJoin?.let(::RetainedSystemSave)

    fun saveState(outState: Bundle) {
        val pending = systemSaveJoin ?: return
        outState.putBoolean(STATE_SYSTEM_SAVE_PENDING, true)
        outState.putInt(STATE_SYSTEM_SAVE_ATTEMPT, pending.attempt)
        outState.putString(STATE_SYSTEM_SAVE_SSID, pending.ssid)
        outState.putBoolean(STATE_SYSTEM_SAVE_WPA3, pending.wpa3)
        outState.putBoolean(STATE_SYSTEM_SAVE_FROM_MEMORY, pending.fromMemory)
        outState.putBoolean(STATE_SYSTEM_SAVE_NEEDS_PASSWORD, pending.needsPassword)
    }

    val isWorking: Boolean get() = scanning || identification?.isActive == true || systemSavePending || awaitingInput || CameraWifi.isPending(wifiOwner)
    fun dispose(cancelRequest: Boolean = true) {
        attempt++
        identification?.cancel();identification=null
        if (cancelRequest) CameraWifi.cancelPending(activity.applicationContext,wifiOwner)
        timeout?.let { handler.removeCallbacks(it) };timeout=null
        receiver?.let { runCatching { activity.unregisterReceiver(it) } };receiver=null;scanning=false
        systemSavePending=false
        systemSaveJoin=null
        joinRequest=null
        awaitingInput=false
    }
    @SuppressLint("MissingPermission")
    fun start() {
        beginScan("请开启相机无线连接，正在查找相机 WLAN…") { networks ->
            val sorted = networks.distinctBy { it.SSID }.sortedWith(compareByDescending<android.net.wifi.ScanResult> {
                it.SSID.contains("NX",true)||it.SSID.contains("SAMSUNG",true)||it.SSID.startsWith("AP_SSC")
            }.thenByDescending { it.level })
            if(sorted.isEmpty()) {
                failed()
                status("未发现 WLAN，请确认相机无线连接已开启，手机定位服务已打开后重试")
                return@beginScan
            }
            val saved=pairPrefs.getString("ssid",null)
            val savedEntry=sorted.firstOrNull { it.SSID == saved }
            val savedRemembered=savedEntry?.let(::rememberedFor)
            if (savedEntry != null && savedRemembered != null) {
                join(savedEntry.SSID, savedRemembered.password, isWpa3Only(savedEntry.capabilities), fromMemory = true)
                return@beginScan
            }
            val labels=sorted.map { scan ->
                when {
                    scan.SSID == saved -> "${scan.SSID} · 已绑定"
                    rememberedFor(scan) != null -> "${scan.SSID} · 已记住密码"
                    else -> scan.SSID
                }
            }.toTypedArray()
            awaitingInput=true
            NxDialogBuilder(activity).setTitle("选择相机 WLAN").setIcon(R.drawable.ic_wifi).setItems(labels) { _, index->
                awaitingInput=false
                val wifi=sorted[index]
                val stored=rememberedFor(wifi)
                if (stored != null) {
                    join(wifi.SSID, stored.password, isWpa3Only(wifi.capabilities), fromMemory = true)
                    return@setItems
                }
                when (classifyScanSecurity(wifi.capabilities)) {
                    WifiScanSecurity.PERSONAL -> {
                        awaitingInput=true
                        val input=EditText(activity).apply { hint="相机显示的 WLAN 密码";inputType=InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD;setSingleLine() }
                        val dialog=NxDialogBuilder(activity).setTitle(wifi.SSID).setIcon(R.drawable.ic_wifi).setView(input)
                            .setPositiveButton("连接", null)
                            .setNegativeButton("取消") { _,_-> awaitingInput=false;failed();status("已取消 WLAN 连接") }
                            .setOnCancelListener { awaitingInput=false;failed();status("已取消 WLAN 连接") }.create()
                        dialog.setOnShowListener {
                            dialog.getButton(androidx.appcompat.app.AlertDialog.BUTTON_POSITIVE).setOnClickListener {
                                val password=input.text.toString()
                                if(!isValidWpaPassphrase(password)) {
                                    input.error="请输入 8–63 位非空白密码"
                                    return@setOnClickListener
                                }
                                awaitingInput=false
                                dialog.dismiss()
                                join(wifi.SSID,password,isWpa3Only(wifi.capabilities))
                            }
                        }
                        dialog.show()
                    }
                    WifiScanSecurity.OPEN -> join(wifi.SSID,"",false)
                    WifiScanSecurity.UNSUPPORTED -> {
                        failed()
                        status("${wifi.SSID} 使用当前应用不支持的 WLAN 安全类型")
                    }
                }
            }.setNegativeButton("取消") { _,_-> awaitingInput=false;failed();status("已取消 WLAN 选择") }
                .setOnCancelListener { awaitingInput=false;failed();status("已取消 WLAN 选择") }.show()
        }
    }
    /**
     * Shared scan shell: one receiver, one timeout, and no stale results after
     * dispose(). The callback runs exactly once with non-blank SSIDs; callers
     * that need the normal picker dedupe by SSID themselves.
     */
    @SuppressLint("MissingPermission")
    private fun beginScan(statusText: String, onNetworks: (List<android.net.wifi.ScanResult>) -> Unit) {
        if(scanning)return
        val scanPermissions = buildList {
            add(Manifest.permission.ACCESS_FINE_LOCATION)
            if (Build.VERSION.SDK_INT >= 33) add(Manifest.permission.NEARBY_WIFI_DEVICES)
        }
        if(scanPermissions.any { ContextCompat.checkSelfPermission(activity, it) != PackageManager.PERMISSION_GRANTED }) {
            status("缺少附近的 WLAN 权限，请重新点连接并允许扫描")
            failed()
            return
        }
        val manager=activity.applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
        if(!manager.isWifiEnabled) {
            NxDialogBuilder(activity).setTitle("开启 WLAN").setMessage("开启 WLAN 后即可查找相机。")
                .setPositiveButton("开启") { _,_->
                    val action = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                        "android.settings.panel.action.WIFI"
                    } else {
                        android.provider.Settings.ACTION_WIFI_SETTINGS
                    }
                    activity.startActivity(Intent(action))
                }.setNegativeButton("取消",null).show()
            failed()
            return
        }
        scanning=true;status(statusText)
        fun results() {
            if(!scanning)return
            dispose()
            val networks=runCatching { manager.scanResults }.getOrElse {
                status("无法扫描 WLAN：${it.message}")
                failed()
                return
            }
                .filter { it.SSID.isNotBlank() }
            onNetworks(networks)
        }
        val found=object:BroadcastReceiver() { override fun onReceive(ctx:Context?,intent:Intent?) { results() } }
        receiver=found
        ContextCompat.registerReceiver(activity,found,IntentFilter(WifiManager.SCAN_RESULTS_AVAILABLE_ACTION),ContextCompat.RECEIVER_EXPORTED)
        timeout=Runnable { results() }.also { handler.postDelayed(it,6000) }
        try { if(!manager.startScan()) results() } catch(e:Exception) { dispose();status("扫描失败：${e.message}");failed() }
    }
    fun joinCredential(credential: NfcWifiCredential) {
        dispose()
        join(credential.ssid, credential.password, credential.isWpa3)
    }

    /**
     * NX300/NX300M factory tags name an AP but carry no key. Scan for that exact
     * SSID and decide from every matching scan entry: only a single, supported
     * security class may auto-join. Mixed open/encrypted results stay manual.
     */
    fun joinFactoryTag(ssid: String) {
        if(ssid.isBlank())return
        dispose()
        // Already associated with exactly this SSID: identify without another join.
        if(currentNetworks(ssid).isNotEmpty()) { startIdentification(ssid,attempt);return }
        beginScan("正在查找标签指向的相机 WLAN…") { networks ->
            val matches=networks.filter { it.SSID == ssid }
            if(matches.isEmpty()) {
                status("未发现标签指向的相机 WLAN")
                awaitingInput=true
                NxDialogBuilder(activity).setTitle("未发现相机 WLAN").setIcon(R.drawable.ic_wifi)
                    .setMessage("$ssid 不在扫描结果中。\n\n请先在相机上开启无线连接。")
                    .setPositiveButton("重试扫描") { _,_-> awaitingInput=false;joinFactoryTag(ssid) }
                    .setNeutralButton("选择其他 WLAN") { _,_-> awaitingInput=false;start() }
                    .setNegativeButton("关闭") { _,_-> awaitingInput=false;failed() }
                    .setOnCancelListener { awaitingInput=false;failed() }.show()
                return@beginScan
            }
            when(factoryTargetAction(matches.map { it.capabilities })) {
                NfcWifiAction.OPEN -> join(ssid,"",false)
                NfcWifiAction.PASSWORD -> {
                    val wpa3=matches.all { isWpa3Only(it.capabilities) }
                    val stored=wifiMemory.lookup(ssid)?.takeIf { !it.open && isValidWpaPassphrase(it.password) }
                    if (stored != null) join(ssid, stored.password, wpa3, fromMemory = true)
                    else { wifiMemory.forget(ssid); showFactoryPassword(ssid, wpa3) }
                }
                NfcWifiAction.UNSUPPORTED -> {
                    status("该 WLAN 使用暂不支持的安全类型")
                    awaitingInput=true
                    NxDialogBuilder(activity).setTitle("无法自动连接").setIcon(R.drawable.ic_wifi)
                        .setMessage("$ssid 使用 WEP、企业认证或 OWE，当前流程不按开放网络处理。")
                        .setPositiveButton("选择其他 WLAN") { _,_-> awaitingInput=false;start() }
                        .setNegativeButton("关闭") { _,_-> awaitingInput=false;failed() }
                        .setOnCancelListener { awaitingInput=false;failed() }.show()
                }
                NfcWifiAction.AMBIGUOUS -> {
                    status("同一 WLAN 存在开放与加密条目，已停止自动连接")
                    awaitingInput=true
                    NxDialogBuilder(activity).setTitle("WLAN 安全类型冲突").setIcon(R.drawable.ic_wifi)
                        .setMessage("$ssid 同时出现开放与加密条目。请从 WLAN 列表手动选择。")
                        .setPositiveButton("选择其他 WLAN") { _,_-> awaitingInput=false;start() }
                        .setNegativeButton("关闭") { _,_-> awaitingInput=false;failed() }
                        .setOnCancelListener { awaitingInput=false;failed() }.show()
                }
            }
        }
    }

    /** A factory tag has no key; keep the dialog open until the typed key is usable. */
    private fun showFactoryPassword(ssid:String, wpa3:Boolean) {
        awaitingInput=true
        val input=EditText(activity).apply { hint="相机屏幕上显示的 WLAN 密码";inputType=InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD;setSingleLine() }
        val dialog=NxDialogBuilder(activity).setTitle(ssid).setIcon(R.drawable.ic_wifi)
            .setMessage("输入相机屏幕上的 WLAN 密码。")
            .setView(input)
            .setPositiveButton("连接",null)
            .setNegativeButton("取消") { _,_-> awaitingInput=false;failed();status("已取消 WLAN 连接") }
            .setOnCancelListener { awaitingInput=false;failed();status("已取消 WLAN 连接") }
            .create()
        dialog.setOnShowListener {
            dialog.getButton(androidx.appcompat.app.AlertDialog.BUTTON_POSITIVE).setOnClickListener {
                val password=input.text.toString()
                if(!isValidWpaPassphrase(password)) {
                    input.error="请输入 8–63 位非空白密码"
                    return@setOnClickListener
                }
                awaitingInput=false
                dialog.dismiss()
                join(ssid,password,wpa3)
            }
        }
        dialog.show()
    }
    private fun rememberedFor(scan: android.net.wifi.ScanResult): RememberedWifi? {
        val security = classifyScanSecurity(scan.capabilities)
        if (security == WifiScanSecurity.UNSUPPORTED) return null
        val remembered = wifiMemory.lookup(scan.SSID) ?: return null
        val needsPassword = security == WifiScanSecurity.PERSONAL
        if (remembered.open == needsPassword ||
            (!remembered.open && !isValidWpaPassphrase(remembered.password))) {
            wifiMemory.forget(scan.SSID)
            return null
        }
        return remembered
    }
    private fun join(ssid:String,password:String,wpa3:Boolean,fromMemory:Boolean=false) {
        dispose()
        val currentAttempt=attempt
        joinRequest=SavedJoin(currentAttempt,ssid,password,wpa3,fromMemory)
        // The phone is already on this SSID (joined in system settings earlier):
        // identify directly instead of asking to save it again.
        if (currentNetworks(ssid).isNotEmpty()) {
            if (fromMemory) rememberJoin(ssid)
            startIdentification(ssid,currentAttempt); return
        }
        if (Build.VERSION.SDK_INT >= 30 && joinViaSystemSave(ssid,password,wpa3,currentAttempt)) return
        joinViaSpecifier(ssid,password,wpa3,currentAttempt)
    }
    private fun rememberJoin(ssid: String) {
        val req = joinRequest?.takeIf { it.ssid == ssid } ?: return
        wifiMemory.remember(req.ssid, req.password, req.wpa3)
    }
    private fun onWifiJoinFailed(ssid:String, message:String?) {
        val req = joinRequest?.takeIf { it.ssid == ssid }
        if (req != null && req.fromMemory) {
            wifiMemory.forget(ssid)
            joinRequest = null
            failed()
            status("已清除保存的 $ssid 密码，请重新输入")
            repromptRememberedPassword(ssid, req.wpa3,
                "保存的密码无法连接，已清除。请确认相机热点已开启后重新输入。")
            return
        }
        failed()
        status(message ?: "连接失败")
    }
    private fun repromptRememberedPassword(ssid:String, wpa3:Boolean, notice:String) {
        awaitingInput = true
        val input = EditText(activity).apply {
            hint = "相机屏幕上显示的 WLAN 密码"
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_VARIATION_PASSWORD
            setSingleLine()
        }
        val dialog = NxDialogBuilder(activity).setTitle(ssid).setIcon(R.drawable.ic_wifi)
            .setMessage(notice).setView(input)
            .setPositiveButton("连接", null)
            .setNegativeButton("取消") { _,_-> awaitingInput=false;failed();status("已取消 WLAN 连接") }
            .setOnCancelListener { awaitingInput=false;failed();status("已取消 WLAN 连接") }
            .create()
        dialog.setOnShowListener {
            dialog.getButton(androidx.appcompat.app.AlertDialog.BUTTON_POSITIVE).setOnClickListener {
                val password = input.text.toString()
                if (!isValidWpaPassphrase(password)) {
                    input.error = "请输入 8–63 位非空白密码"
                    return@setOnClickListener
                }
                awaitingInput = false
                dialog.dismiss()
                join(ssid, password, wpa3)
            }
        }
        dialog.show()
    }

    /** Match the selected SSID and a usable IPv4 before probing any service. */
    private fun currentNetworks(ssid:String): List<Network> {
        val ctx=activity.applicationContext
        val wifiInfo=runCatching {
            (activity.applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager)
                .connectionInfo
        }.getOrNull()
        val primarySsid=wifiInfo?.ssid?.removeSurrounding("\"")
        val primaryIp=wifiInfo?.ipAddress ?: 0
        val primaryAddress=(0..3).joinToString(".") { ((primaryIp ushr (it*8)) and 255).toString() }
        val cm=NetworkBinder.connectivity(ctx)
        return NetworkBinder.candidateNetworks(ctx).filter { net ->
            val caps=runCatching { cm?.getNetworkCapabilities(net) }.getOrNull()
            if(caps?.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)!=true ||
                caps.hasTransport(NetworkCapabilities.TRANSPORT_VPN)) return@filter false
            val addresses=NetworkBinder.linkProperties(ctx,net)?.linkAddresses.orEmpty()
                .map { it.address }.filterIsInstance<java.net.Inet4Address>()
                .filter { !it.isAnyLocalAddress && !it.isLoopbackAddress && !it.isLinkLocalAddress }
            if(addresses.isEmpty()) return@filter false
            val actualSsid=if(Build.VERSION.SDK_INT>=29)
                (caps.transportInfo as? android.net.wifi.WifiInfo)?.ssid?.removeSurrounding("\"") else null
            (CameraWifi.isCurrent(net) && CameraWifi.ssid==ssid) || actualSsid==ssid ||
                (primarySsid==ssid && primaryIp!=0 && addresses.any { it.hostAddress==primaryAddress })
        }
    }

    /** Returns false when the system add-networks entry is unavailable, falling back to the specifier. */
    @RequiresApi(Build.VERSION_CODES.R)
    private fun joinViaSystemSave(ssid:String,password:String,wpa3:Boolean,currentAttempt:Int): Boolean {
        val suggestion=try {
            WifiNetworkSuggestion.Builder().setSsid(ssid).apply {
                if(password.isNotEmpty()) {
                    if(wpa3) setWpa3Passphrase(password) else setWpa2Passphrase(password)
                }
            }.build()
        } catch(e:IllegalArgumentException) { return false }
        val intent=Intent(android.provider.Settings.ACTION_WIFI_ADD_NETWORKS)
            .putParcelableArrayListExtra(android.provider.Settings.EXTRA_WIFI_NETWORK_LIST, arrayListOf(suggestion))
        systemSaveAttempt=currentAttempt
        systemSaveJoin=SavedJoin(currentAttempt,ssid,password,wpa3,joinRequest?.fromMemory == true)
        systemSavePending=true
        status("请在系统弹窗允许添加并连接 $ssid")
        return try { systemSaveLauncher.launch(intent); true }
        catch(e:Exception) { systemSavePending=false; systemSaveJoin=null; false }
    }

    private fun onSystemSaved(ok:Boolean) {
        val pending=systemSaveJoin ?: return
        systemSaveJoin=null
        systemSavePending=false
        if(systemSaveAttempt!=attempt||activity.isFinishing||activity.isDestroyed)return
        if(!ok) { onWifiJoinFailed(pending.ssid,"未添加相机网络，可重试或在系统 WLAN 设置中手动连接");return }
        NxApp.log("相机 WLAN 已保存，等待实际关联与 IPv4")
        status("相机 WLAN 已保存，正在连接 ${pending.ssid}…")
        identification=activity.lifecycleScope.launch {
            // Saving a WLAN does not ask Android to switch away from a network
            // with internet. Allow an in-flight system switch to finish, then
            // explicitly request the selected WLAN instead of probing the old one.
            repeat(8) {
                if(pending.attempt!=attempt||activity.isFinishing||activity.isDestroyed)return@launch
                if(currentNetworks(pending.ssid).isNotEmpty()) {
                    rememberJoin(pending.ssid)
                    startIdentification(pending.ssid,pending.attempt)
                    return@launch
                }
                delay(250)
            }
            if(pending.attempt!=attempt||activity.isFinishing||activity.isDestroyed)return@launch
            if (pending.needsPassword && pending.password.isEmpty()) {
                failed()
                status("系统没有连接到 ${pending.ssid}，请重新选择 WLAN 并输入密码")
                return@launch
            }
            joinViaSpecifier(pending.ssid,pending.password,pending.wpa3,pending.attempt)
        }
    }

    /**
     * Saved-network identification: the camera's Network is whichever WLAN the
     * system connected, discovered per round instead of one captured request.
     */
    private fun startIdentification(ssid:String,currentAttempt:Int) {
        if(ssid.isNotEmpty()) boundSsid=ssid
        status("正在等待 $ssid 连接并识别相机…")
        identification=activity.lifecycleScope.launch {
            val match=try { withContext(Dispatchers.IO) {
                identifyCameraService(
                    isCurrent = { currentAttempt == attempt && !activity.isFinishing && !activity.isDestroyed },
                    candidates = { savedCandidates(ssid) },
                    probe = { ip ->
                        currentCoroutineContext().ensureActive()
                        probeAcrossNetworks(ip,ssid)
                    },
                )
            } } catch (e: CancellationException) { throw e }
            catch (e: Exception) {
                status("识别失败：${e.message}。请确认手机已连接 $ssid。")
                failed();return@launch
            }
            if(currentAttempt!=attempt||activity.isFinishing||activity.isDestroyed)return@launch
            if(match==null) {
                failed()
                status("暂未找到相机服务，请确认手机已连接 $ssid 后重试，或手动填写相机地址，端口 8781。")
                return@launch
            }
            val network=match.network ?: NetworkBinder.boundNetwork
            if(network==null) {
                failed()
                status("暂未找到相机服务，请确认手机已连接 $ssid 后重试，或手动填写相机地址，端口 8781。")
                return@launch
            }
            rememberJoin(ssid)
            connected(match, network)
        }
    }

    /** Only inspect the selected WLAN, never the home router during a handover. */
    private fun savedCandidates(ssid:String): List<String> {
        val ctx=activity.applicationContext
        val networks=currentNetworks(ssid)
        if(networks.isEmpty()) return emptyList()
        val gateways=LinkedHashSet<String>()
        val locals=LinkedHashSet<String>()
        for(net in networks) {
            val props=NetworkBinder.linkProperties(ctx,net)
            props?.routes.orEmpty().mapNotNull { it.gateway?.hostAddress }
                .filter { it!="0.0.0.0"&&it.contains('.') }.forEach { gateways.add(it) }
            props?.linkAddresses.orEmpty().mapNotNull { (it.address as? java.net.Inet4Address)?.hostAddress }
                .forEach { locals.add(it) }
        }
        val prefs=activity.getSharedPreferences("nx",0)
        return (gateways + locals.map { it.substringBeforeLast('.')+".1" } +
            listOfNotNull(prefs.getString("last_ip",null)) +
            listOf("192.168.107.1","192.168.1.1","192.168.43.1"))
            .filter { it !in locals }
    }

    /** Verify one address on the network whose routes cover it first, then WLAN/ethernet order. */
    private suspend fun probeAcrossNetworks(ip:String,ssid:String): CameraDiscovery.Result.Found? {
        for(net in currentNetworks(ssid)) {
            currentCoroutineContext().ensureActive()
            val found=CameraDiscovery.verify(ip, network=net) as? CameraDiscovery.Result.Found
            if(found!=null && net in currentNetworks(ssid)) return found
        }
        return null
    }

    private fun joinViaSpecifier(ssid:String,password:String,wpa3:Boolean,currentAttempt:Int) {
        NxApp.log("请求系统连接相机 WLAN（等待批准和 IPv4）")
        status("请在系统弹窗允许连接 $ssid")
        try { CameraWifi.join(activity.applicationContext,ssid,password,wpa3,wifiOwner) result@{ network,error->
            if(currentAttempt!=attempt||activity.isFinishing||activity.isDestroyed)return@result
            if(network==null) { onWifiJoinFailed(ssid, error ?: "连接失败");return@result }
            boundSsid=ssid
            rememberJoin(ssid)
            NxApp.log("相机 WLAN 就绪：${NetworkBinder.describe(activity,network)}")
            status("已加入 $ssid，正在识别相机…")
            identification=activity.lifecycleScope.launch {
                val match=try { withContext(Dispatchers.IO) {
                    val prefs=activity.getSharedPreferences("nx",0)
                    identifyCameraService(
                        isCurrent = { currentAttempt == attempt && CameraWifi.isCurrent(network) &&
                            !activity.isFinishing && !activity.isDestroyed },
                        candidates = {
                            val props=NetworkBinder.linkProperties(activity,network)
                            val gateways=props?.routes.orEmpty()
                                .mapNotNull { it.gateway?.hostAddress }.filter { it!="0.0.0.0"&&it.contains('.') }
                            val localAddresses=props?.linkAddresses.orEmpty().mapNotNull {
                                (it.address as? java.net.Inet4Address)?.hostAddress
                            }
                            val subnetHosts=localAddresses.map { it.substringBeforeLast('.')+".1" }
                            (gateways+subnetHosts+listOfNotNull(prefs.getString("last_ip",null))+
                                listOf("192.168.107.1","192.168.1.1","192.168.43.1"))
                                .filter { it !in localAddresses }
                        },
                        probe = { ip ->
                            currentCoroutineContext().ensureActive()
                            CameraDiscovery.verify(ip, network = network) as? CameraDiscovery.Result.Found
                        },
                    )
                } } catch (e: CancellationException) { throw e }
                catch (e: Exception) {
                    status("已保留 $ssid 的 WLAN 连接，识别失败：${e.message}")
                    failed();return@launch
                }
                if(currentAttempt!=attempt||!CameraWifi.isCurrent(network))return@launch
                if(match==null) {
                    failed()
                    status("已保留 $ssid 的 WLAN 连接，暂未找到相机服务。可点自动查找重试，或手动填写相机地址，端口 8781。")
                } else connected(match,network)
            }
        } } catch(e:Exception) { onWifiJoinFailed(ssid, "无法连接：${e.message}") }
    }
}

/** ScanResult capabilities decide whether a password must be requested. */
internal fun requiresWifiPassword(capabilities: String): Boolean =
    classifyScanSecurity(capabilities) == WifiScanSecurity.PERSONAL

internal fun isWpa3Only(capabilities: String): Boolean =
    capabilities.contains("SAE") && !capabilities.contains("WPA2")

/** Security classes the factory-tag path can act on without guessing. */
internal enum class WifiScanSecurity { OPEN, PERSONAL, UNSUPPORTED }

internal enum class NfcWifiAction { OPEN, PASSWORD, UNSUPPORTED, AMBIGUOUS }

/** Only a bare, unambiguous scan entry is open; missing capabilities are unknown. */
internal fun classifyScanSecurity(capabilities: String): WifiScanSecurity {
    if(capabilities.isBlank()) return WifiScanSecurity.UNSUPPORTED
    val value=capabilities.uppercase()
    if(listOf("EAP","8021X","802.1X","ENTERPRISE","SUITE-B","FILS","OWE","OSEN","DPP","WEP").any { it in value })
        return WifiScanSecurity.UNSUPPORTED
    // Only personal WPA2 or WPA3/SAE is actionable. WPA1-only stays unsupported.
    val personal=("WPA2" in value || "RSN" in value || "SAE" in value) &&
        ("PSK" in value || "SAE" in value)
    if(personal) return WifiScanSecurity.PERSONAL
    if(listOf("WPA","PSK","RSN").any { it in value })
        return WifiScanSecurity.UNSUPPORTED
    return if("ESS" in value || "IBSS" in value) WifiScanSecurity.OPEN else WifiScanSecurity.UNSUPPORTED
}

/** Decide from every scan entry for the exact SSID; mixed classes never auto-join. */
internal fun factoryTargetAction(capabilities: List<String>): NfcWifiAction {
    if(capabilities.isEmpty()) return NfcWifiAction.UNSUPPORTED
    val classes=capabilities.map(::classifyScanSecurity).distinct()
    if(classes.size>1) return NfcWifiAction.AMBIGUOUS
    return when(classes.single()) {
        WifiScanSecurity.OPEN -> NfcWifiAction.OPEN
        WifiScanSecurity.PERSONAL -> NfcWifiAction.PASSWORD
        WifiScanSecurity.UNSUPPORTED -> NfcWifiAction.UNSUPPORTED
    }
}

/** WPA2/WPA3 personal passphrase: 8–63 printable ASCII, not whitespace-only. */
internal fun isValidWpaPassphrase(password: String): Boolean =
    password.isNotBlank() && password.length in 8..63 && password.all { it.code in 32..126 }
