/*
 * NXConnectForNX500 — 三星 NX500 相机的照片传输与遥控 App
 * Copyright (C) 2026 Katsiy and contributors
 *
 * 本程序是自由软件：你可以依据 GNU Affero 通用公共许可证第 3 版
 * （或任何更新版本）的条款重新分发和/或修改它。
 * 本程序按"有用"的目的分发，但不提供任何担保。
 * 详见随附的 LICENSE 文件，或 <https://www.gnu.org/licenses/>。
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
package com.nxwa.nxconnect.ui

import android.Manifest
import android.content.Intent
import android.content.pm.PackageManager
import android.nfc.NfcAdapter
import android.nfc.Tag
import android.os.Build
import android.os.Bundle
import android.view.View
import android.view.ViewGroup
import android.view.MenuItem
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.repeatOnLifecycle
import androidx.recyclerview.widget.LinearLayoutManager
import androidx.recyclerview.widget.RecyclerView
import com.nxwa.nxconnect.NxApp
import com.nxwa.nxconnect.R
import com.nxwa.nxconnect.data.CameraOverview
import com.nxwa.nxconnect.databinding.ActivityMainBinding
import com.nxwa.nxconnect.databinding.HomeContentBinding
import com.nxwa.nxconnect.databinding.DialogManualConnectionBinding
import com.nxwa.nxconnect.net.CameraDiscovery
import com.nxwa.nxconnect.net.NfcWifiCredential
import com.nxwa.nxconnect.net.NfcTagInspection
import com.nxwa.nxconnect.net.NxCamera
import com.nxwa.nxconnect.net.StockRvfConnection
import com.nxwa.nxconnect.net.WifiPasswordMemory
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Job
import kotlinx.coroutines.TimeoutCancellationException
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeout

class MainActivity : AppCompatActivity() {

    private val photoPicker = registerForActivityResult(ActivityResultContracts.OpenMultipleDocuments()) { uris ->
        LensMetadata.editCopies(this, uris)
    }

    private lateinit var b: ActivityMainBinding
    private lateinit var home: HomeContentBinding
    private lateinit var pairing: CameraPairing
    private var pendingNfcLaunch = false
    private var pendingNfcCredential: NfcWifiCredential? = null
    /** Factory tag SSID: confirmed by the user, then scanned for exactly. */
    private var pendingNfcTargetSsid: String? = null
    /* A connection-auth prompt pauses the same connect intent instead of
     * ending it: while this dialog is up the connect coroutine has returned
     * with established=false, and the finally block below must not treat the
     * wait as a failure that cancels the NFC auto-launch. */
    private var pendingKeyDialog = false
    private var nfcReadJob: Job? = null
    private var nfcDialog: androidx.appcompat.app.AlertDialog? = null
    private var nfcScanDialog: androidx.appcompat.app.AlertDialog? = null
    private var connectionBusy = false
    private var connectionJob: Job? = null
    private var connectionAttempt = 0
    private var overviewJob: Job? = null
    private var renderedConnectionIp: String? = null
    private var renderedCamera: NxCamera? = null
    private var connectionUiInitialized = false
    private var headerBatteryPercent: Int? = null
    private var headerBatteryLevel: Int? = null
    private var headerBatteryCharging: Boolean? = null
    private lateinit var manual: DialogManualConnectionBinding
    private var manualDialog: androidx.appcompat.app.AlertDialog? = null
    private var wifiPasswordDialog: androidx.appcompat.app.AlertDialog? = null
    private var connectionKeyDialog: androidx.appcompat.app.AlertDialog? = null
    private lateinit var homeHeader: OneUiHeader

    /** 按 SSID 记住的相机热点密码；扫码与「连接」按钮共用。 */
    private lateinit var wifiMemory: WifiPasswordMemory
    /** 本次配对使用的热点凭据；连接成功后写回本地。 */
    private var joiningCredential: NfcWifiCredential? = null
    /** 已保存密码的凭据；来自本地记忆时，失败会触发清除与重新输入。 */
    private var autoCredential: NfcWifiCredential? = null
    /** 应用启动时的自动重连：相机可能没开，先确认热点扫得到再复用密码。 */
    private var pairingFromLaunch = false
    /** 本次手动输入的连接密钥，校验通过后才落盘。 */
    private var typedAuthKey: String? = null
    private var typedAuthKeyIp: String? = null

    private val qrScan = registerForActivityResult(ActivityResultContracts.StartActivityForResult()) { result ->
        if (result.resultCode != android.app.Activity.RESULT_OK) return@registerForActivityResult
        val data = result.data ?: return@registerForActivityResult
        val target = data.getStringExtra(QrScanActivity.EXTRA_TARGET_SSID)
        val ssid = data.getStringExtra(QrScanActivity.EXTRA_SSID)
        when {
            target != null -> beginQrPairing(targetSsid = target)
            ssid != null -> beginQrPairing(credential = NfcWifiCredential(
                ssid = ssid,
                password = data.getStringExtra(QrScanActivity.EXTRA_PASSWORD).orEmpty(),
                authType = if (data.getBooleanExtra(QrScanActivity.EXTRA_OPEN, false))
                    NfcWifiCredential.AUTH_TYPE_OPEN else NfcWifiCredential.AUTH_TYPE_WPA2_PSK,
                isWpa3 = data.getBooleanExtra(QrScanActivity.EXTRA_WPA3, false),
            ))
        }
    }

    private val wifiPermissions = registerForActivityResult(ActivityResultContracts.RequestMultiplePermissions()) { grants ->
        if (grants.values.all { it }) startPairing() else {
            pairingFromLaunch = false
            pendingNfcCredential = null
            pendingNfcTargetSsid = null
            pendingNfcLaunch = false
            status("需要 WLAN / 位置权限才能在应用内查找相机", R.color.nx_warn)
        }
    }

    private fun startPairing() {
        val credential = pendingNfcCredential
        val targetSsid = pendingNfcTargetSsid
        val fromLaunch = pairingFromLaunch
        pairingFromLaunch = false
        pendingNfcCredential = null
        pendingNfcTargetSsid = null
        when {
            credential != null -> {
                joiningCredential = credential
                autoCredential = null
                pairing.joinCredential(credential)
            }
            targetSsid != null -> startTargetSsid(targetSsid)
            else -> {
                // 本地记过这个热点就直接复用，不再扫 WLAN、不再弹密码框。
                // 启动时相机可能没开：扫不到热点就退回正常查找，避免误清密码。
                val remembered = rememberedCameraCredential()
                if (remembered != null && (!fromLaunch || isWifiVisible(remembered.ssid))) {
                    joiningCredential = remembered
                    autoCredential = remembered
                    pairing.joinCredential(remembered)
                } else {
                    pairing.start()
                }
            }
        }
    }

    /** 当前是否已经/仍然扫得到这个热点；没有定位权限时按“未知”处理。 */
    private fun isWifiVisible(ssid: String): Boolean {
        if (com.nxwa.nxconnect.net.CameraWifi.ssid == ssid) return true
        val manager = applicationContext.getSystemService(android.content.Context.WIFI_SERVICE)
            as? android.net.wifi.WifiManager ?: return false
        return runCatching { manager.scanResults.any { it.SSID == ssid } }.getOrDefault(false)
    }

    /** 系统当前是否就关联在这个 SSID 上。 */
    private fun isWifiConnected(ssid: String): Boolean {
        val manager = applicationContext.getSystemService(android.content.Context.WIFI_SERVICE)
            as? android.net.wifi.WifiManager ?: return false
        val name = runCatching { manager.connectionInfo?.ssid }.getOrNull()?.removeSurrounding("\"")
        return name == ssid
    }

    /** 原厂标签/二维码只给出 SSID；本地存过密码时直接连接，否则交给配对流程询问。 */
    private fun startTargetSsid(ssid: String) {
        val remembered = credentialForStoredWifi(ssid)
        if (remembered != null) {
            joiningCredential = remembered
            autoCredential = remembered
            pairing.joinCredential(remembered)
        } else {
            joiningCredential = null
            autoCredential = null
            pairing.joinFactoryTag(ssid)
        }
    }

    private fun pairCamera(fromLaunch: Boolean = false) {
        if (pairing.isWorking) {
            status("正在连接相机，请完成当前 WLAN 请求后再试")
            return
        }
        val permissions = mutableListOf<String>()
        // NFC credentials do not need a WLAN scan on Android 13+.
        if (pendingNfcCredential == null || Build.VERSION.SDK_INT < 33)
            permissions.add(Manifest.permission.ACCESS_FINE_LOCATION)
        if (Build.VERSION.SDK_INT >= 33) permissions.add(Manifest.permission.NEARBY_WIFI_DEVICES)
        pairingFromLaunch = fromLaunch
        if (permissions.all { ContextCompat.checkSelfPermission(this, it) == PackageManager.PERMISSION_GRANTED }) startPairing()
        else wifiPermissions.launch(permissions.toTypedArray())
    }

    override fun onDestroy() {
        connectionAttempt++
        connectionJob?.cancel()
        connectionJob = null
        nfcDialog?.dismiss()
        nfcScanDialog?.dismiss()
        manualDialog?.dismiss()
        wifiPasswordDialog?.dismiss()
        connectionKeyDialog?.dismiss()
        // Granted WLAN requests are app-owned and survive dispose(). Pending
        // requests still target this Activity and must not outlive its callbacks.
        if (::pairing.isInitialized) pairing.dispose()
        super.onDestroy()
    }

    override fun onRetainCustomNonConfigurationInstance(): Any? =
        if (::pairing.isInitialized) pairing.retainedState() else null

    private val notifPermission = registerForActivityResult(
        ActivityResultContracts.RequestPermission(),
    ) { /* 拒绝也不影响核心功能 */ }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        b = ActivityMainBinding.inflate(layoutInflater)
        manual = DialogManualConnectionBinding.inflate(layoutInflater)
        b.scroll.layoutManager = LinearLayoutManager(this)
        home = HomeContentBinding.inflate(layoutInflater, b.scroll, false)
        b.scroll.itemAnimator = null
        // The compact dashboard remains one static item; RecyclerView owns nested scrolling
        // and fling cancellation just as it does in the gallery.
        b.scroll.adapter = object : RecyclerView.Adapter<RecyclerView.ViewHolder>() {
            override fun getItemCount() = 1
            override fun onCreateViewHolder(parent: ViewGroup, viewType: Int) =
                object : RecyclerView.ViewHolder(home.root) {}
            override fun onBindViewHolder(holder: RecyclerView.ViewHolder, position: Int) = Unit
        }
        setContentView(b.root)
        homeHeader = OneUiHeader(b.root, b.homeAppBar, b.header, b.homeToolbar, expandedHeightDp = 336) { b.deviceName.text }
        b.homeActions.menu.add(0, 1, 0, "查找相机").apply {
            setIcon(R.drawable.ic_search)
            icon?.setTint(ContextCompat.getColor(this@MainActivity, R.color.nx_on_surface))
            setShowAsAction(MenuItem.SHOW_AS_ACTION_ALWAYS)
        }
        b.homeActions.menu.add(0, 2, 1, "更多").apply {
            setIcon(R.drawable.ic_gallery_more)
            setShowAsAction(MenuItem.SHOW_AS_ACTION_ALWAYS)
        }
        b.homeActions.setOnMenuItemClickListener { item ->
            when (item.itemId) {
                1 -> { if (!connectionBusy) detect(); true }
                2 -> { showConnectionMenu(); true }
                else -> false
            }
        }
        wifiMemory = WifiPasswordMemory(
            read = { ssid -> getSharedPreferences("camera_pair", 0).getString(wifiKey(ssid), null) },
            write = { ssid, value ->
                val editor = getSharedPreferences("camera_pair", 0).edit()
                if (value == null) editor.remove(wifiKey(ssid)) else editor.putString(wifiKey(ssid), value)
                editor.apply()
            },
        )
        pairing = CameraPairing(this, { status(it) }, { found, network ->
            connectDiscovered(found, network)
        }, failed = {
            pendingNfcLaunch = false
            onPairingFailed()
        }, savedState = savedInstanceState, retainedState = lastCustomNonConfigurationInstance)
        home.btnPair.setOnClickListener {
            pendingNfcLaunch = false
            pendingNfcCredential = null
            pendingNfcTargetSsid = null
            pairCamera()
        }
        home.btnNfc.setOnClickListener { showNfcPairing() }
        home.btnScan.setOnClickListener { openQrScanner() }
        NxMotion.touchBounce(home.btnNfc)
        NxMotion.touchBounce(home.btnScan)
        home.btnPair.setOnLongClickListener {
            val prefs = getSharedPreferences("camera_pair", 0)
            val saved = prefs.getString("ssid", null)
            if (saved != null) NxDialogBuilder(this)
                .setTitle("解除相机绑定")
                .setMessage("$saved\n\n同时清除该热点保存的 WLAN 密码。")
                .setPositiveButton("解除并清除") { _, _ ->
                    val ip = prefs.getString("ip", null)
                    val port = prefs.getInt("port", NxCamera.PORT)
                    prefs.edit().remove("ssid").remove("model").remove("ip").remove("port").apply()
                    wifiMemory.forget(saved)
                    forgetAuthForCamera(null, saved, ip, port)
                    home.btnPair.text = "连接"
                    updateSavedDevice()
                    updateSavedHint()
                }.setNegativeButton("取消", null).show()
            true
        }
        home.btnManual.setOnClickListener {
            showManualConnection()
        }

        NxMotion.touchBounce(home.btnPair)
        NxMotion.touchBounce(home.btnGallery)
        NxMotion.touchBounce(home.btnRemote)
        NxMotion.touchBounce(manual.btnConnect)
        NxMotion.touchBounce(manual.btnDetect)
        NxMotion.touchBounce(manual.btnSimulator)
        getSharedPreferences("camera_pair", 0).getString("ssid", null)?.let {
            home.btnPair.text = "连接"
            if (savedInstanceState == null && !NxApp.isConnected) b.root.post { pairCamera(fromLaunch = true) }
        }
        updateSavedDevice()
        updateSavedHint()
        home.btnConnectionHelp.setOnClickListener { OneUiTransitions.open(this, Intent(this, ConnectionHelpActivity::class.java)) }
        home.btnAbout.setOnClickListener { OneUiTransitions.open(this, Intent(this, AboutActivity::class.java)) }
        home.btnLutLibrary.setOnClickListener { OneUiTransitions.open(this, Intent(this, LutLibraryActivity::class.java)) }
        home.btnRawDevelop.setOnClickListener { OneUiTransitions.open(this, Intent(this, RawDevelopmentActivity::class.java)) }
        home.btnModManager.setOnClickListener { OneUiTransitions.open(this, Intent(this, ModManagerActivity::class.java)) }
        home.btnLensMetadata.setOnClickListener { photoPicker.launch(arrayOf("image/jpeg", "image/x-samsung-srw", "application/octet-stream")) }
        val modes = intArrayOf(-1, 1, 2)
        val labels = arrayOf("跟随系统", "浅色", "深色")
        val initialMode = getSharedPreferences("appearance", 0).getInt("mode", -1)
        home.btnAppearance.text = "外观 · " + labels[modes.indexOf(initialMode).coerceAtLeast(0)]
        home.btnAppearance.setOnClickListener {
            val mode = getSharedPreferences("appearance", 0).getInt("mode", -1)
            NxDialogBuilder(this)
                .setTitle("外观")
                .setSingleChoiceItems(labels, modes.indexOf(mode).coerceAtLeast(0)) { dialog, which ->
                    val selectedMode = modes[which]
                    getSharedPreferences("appearance", 0).edit().putInt("mode", selectedMode).apply()
                    home.btnAppearance.text = "外观 · " + labels[which]
                    dialog.dismiss()
                    androidx.appcompat.app.AppCompatDelegate.setDefaultNightMode(selectedMode)
                }.setNegativeButton("取消", null).show()
        }
        manual.btnSimulator.visibility = if (Build.FINGERPRINT.contains("generic") || Build.MODEL.contains("Emulator") || Build.MODEL.contains("sdk_gphone")) View.VISIBLE else View.GONE
        manual.ipInput.setOnEditorActionListener { _, action, _ ->
            if (action == android.view.inputmethod.EditorInfo.IME_ACTION_DONE && manual.btnConnect.isEnabled) {
                connect(manual.ipInput.text?.toString().orEmpty()); true
            } else false
        }
        refreshManualAddress()

        EdgeToEdge.setup(this)
        androidx.core.view.ViewCompat.setOnApplyWindowInsetsListener(b.root) { v, insets ->
            val top = insets.getInsets(
                androidx.core.view.WindowInsetsCompat.Type.statusBars() or
                    androidx.core.view.WindowInsetsCompat.Type.displayCutout(),
            ).top
            val bottom = insets.getInsets(
                androidx.core.view.WindowInsetsCompat.Type.navigationBars(),
            ).bottom
            v.setPadding(v.paddingLeft, top, v.paddingRight, bottom)
            androidx.core.view.WindowInsetsCompat.CONSUMED
        }
        androidx.core.view.ViewCompat.requestApplyInsets(b.root)

        // 恢复上次连接的 IP 与端口
        val prefs = getSharedPreferences("nx", MODE_PRIVATE)
        prefs.getString("last_ip", null)?.let { manual.ipInput.setText(it) }
        manual.portInput.setText(prefs.getInt("daemon_port", NxCamera.PORT).toString())
        manual.cgiPortInput.setText(prefs.getInt("cgi_port", NxCamera.CGI_PORT).toString())
        savedInstanceState?.getString("manual_ip")?.let { manual.ipInput.setText(it) }
        savedInstanceState?.getString("manual_port")?.let { manual.portInput.setText(it) }
        savedInstanceState?.getString("manual_cgi_port")?.let { manual.cgiPortInput.setText(it) }
        if (savedInstanceState?.getBoolean("manual_open") == true) b.root.post { showManualConnection() }
        NxApp.cameraIp?.let {
            manual.ipInput.setText(it)
            refreshConnectedUi()
        }

        manual.btnSimulator.setOnClickListener {
            manual.ipInput.setText("10.0.2.2")
            manual.portInput.setText("8765")
            manual.cgiPortInput.setText("8765")
            connect("10.0.2.2")
        }

        manual.btnDetect.setOnClickListener { detect() }
        manual.btnConnect.setOnClickListener { connect(manual.ipInput.text?.toString().orEmpty()) }
        home.btnGallery.setOnClickListener {
            OneUiTransitions.open(this, Intent(this, GalleryActivity::class.java))
        }
        home.btnRemote.setOnClickListener {
            OneUiTransitions.open(this, Intent(this, RemoteActivity::class.java))
        }
        home.btnCameraSettings.setOnClickListener {
            val camera = NxApp.camera ?: return@setOnClickListener
            if (!NxApp.isConnected || !camera.profile.hasCameraSettings) return@setOnClickListener
            OneUiTransitions.open(this, Intent(this, CameraSettingsActivity::class.java))
        }

        askNotificationPermission()
        showCrashReportIfAny()
        if (savedInstanceState == null) handleNfcIntent(intent)
        lifecycleScope.launch {
            repeatOnLifecycle(Lifecycle.State.STARTED) {
                launch { NxApp.connection.collect { refreshConnectedUi() } }
                launch { NxApp.stockRvf.state.collect { refreshHeaderStatus() } }
            }
        }
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        setIntent(intent)
        handleNfcIntent(intent)
    }

    override fun onSaveInstanceState(outState: Bundle) {
        outState.putString("manual_ip", manual.ipInput.text?.toString())
        outState.putString("manual_port", manual.portInput.text?.toString())
        outState.putString("manual_cgi_port", manual.cgiPortInput.text?.toString())
        outState.putBoolean("manual_open", manualDialog?.isShowing == true)
        if (::pairing.isInitialized) pairing.saveState(outState)
        super.onSaveInstanceState(outState)
    }

    private fun updateSavedDevice() {
        val saved = getSharedPreferences("camera_pair", 0)
        if (!NxApp.isConnected) b.deviceName.text = saved.getString("model", null) ?: "NX300M"
        homeHeader.refresh()
    }

    private fun updateSavedHint() {
        val saved = getSharedPreferences("camera_pair", 0).getString("ssid", null)
        val remembered = saved?.let { wifiMemory.lookup(it) }
        home.savedHint.text = when {
            remembered?.open == true -> "已记住「$saved」是免密热点 · 长按连接可清除"
            remembered != null -> "已记住「$saved」的 WLAN 密码 · 长按连接可清除"
            saved != null -> "已绑定「$saved」 · 长按连接可解除"
            else -> "扫码或连接后会记住相机热点密码"
        }
    }

    private fun wifiKey(ssid: String): String = WIFI_KEY_PREFIX + ssid

    /** 本地存过这个 SSID 就直接用；密码格式失效的记录顺手清掉。 */
    private fun credentialForStoredWifi(ssid: String): NfcWifiCredential? {
        val remembered = wifiMemory.lookup(ssid) ?: return null
        if (!remembered.open && !isValidWpaPassphrase(remembered.password)) {
            wifiMemory.forget(ssid)
            return null
        }
        return NfcWifiCredential(
            ssid = ssid,
            password = remembered.password,
            authType = if (remembered.open) NfcWifiCredential.AUTH_TYPE_OPEN
            else NfcWifiCredential.AUTH_TYPE_WPA2_PSK,
            isWpa3 = remembered.wpa3,
        )
    }

    private fun rememberedCameraCredential(): NfcWifiCredential? {
        val saved = getSharedPreferences("camera_pair", 0).getString("ssid", null) ?: return null
        return credentialForStoredWifi(saved)
    }

    /** 已在相机确认链路后调用：此时密码被实际接受，值得记下来。 */
    private fun saveWifiCredential(credential: NfcWifiCredential) {
        wifiMemory.remember(credential.ssid, credential.password, credential.isWpa3)
        getSharedPreferences("camera_pair", 0).edit().putString("ssid", credential.ssid).apply()
        updateSavedHint()
    }

    /**
     * 配对失败回调。只有「用记忆里的密码去连、而且没连上热点」才按密码失效处理：
     * 清除记录并让用户重新输入；已经关联成功只是没找到相机服务时保留密码。
     */
    private fun onPairingFailed() {
        val auto = autoCredential ?: return
        autoCredential = null
        val associated = auto.ssid == com.nxwa.nxconnect.net.CameraWifi.ssid || isWifiConnected(auto.ssid)
        if (associated) {
            saveWifiCredential(auto)
            return
        }
        wifiMemory.forget(auto.ssid)
        joiningCredential = null
        updateSavedHint()
        if (auto.authType == NfcWifiCredential.AUTH_TYPE_OPEN) {
            status("已忘记 ${auto.ssid} 的免密记录，请重新选择相机 WLAN")
            return
        }
        promptWifiPassword(auto.ssid, auto.isWpa3,
            "已清除保存的密码。请确认相机热点已开启，再输入相机屏幕上的 WLAN 密码。")
    }

    private fun promptWifiPassword(ssid: String, wpa3: Boolean, notice: String) {
        if (isFinishing || isDestroyed) return
        wifiPasswordDialog?.dismiss()
        val input = android.widget.EditText(this).apply {
            hint = "相机显示的 WLAN 密码"
            setSingleLine()
            inputType = android.text.InputType.TYPE_CLASS_TEXT or
                android.text.InputType.TYPE_TEXT_VARIATION_PASSWORD
        }
        val dialog = NxDialogBuilder(this)
            .setTitle(ssid)
            .setIcon(R.drawable.ic_wifi)
            .setMessage(notice)
            .setView(input)
            .setPositiveButton("连接", null)
            .setNegativeButton("取消", null)
            .create()
        wifiPasswordDialog = dialog
        dialog.setOnDismissListener {
            if (wifiPasswordDialog === dialog) wifiPasswordDialog = null
        }
        dialog.setOnShowListener {
            dialog.getButton(androidx.appcompat.app.AlertDialog.BUTTON_POSITIVE).setOnClickListener {
                val password = input.text.toString()
                if (!isValidWpaPassphrase(password)) {
                    input.error = "请输入 8–63 位非空白密码"
                    return@setOnClickListener
                }
                dialog.dismiss()
                val credential = NfcWifiCredential(
                    ssid = ssid,
                    password = password,
                    authType = NfcWifiCredential.AUTH_TYPE_WPA2_PSK,
                    isWpa3 = wpa3,
                )
                joiningCredential = credential
                autoCredential = null
                pendingNfcCredential = credential
                pendingNfcTargetSsid = null
                pairing.dispose()
                pairCamera()
            }
        }
        dialog.show()
    }

    private fun openQrScanner() {
        if (connectionBusy || pairing.isWorking) {
            status("正在连接相机，请完成当前连接后再扫码")
            return
        }
        qrScan.launch(Intent(this, QrScanActivity::class.java))
    }

    /** 扫码成功后直接走连接流程，不再弹确认框。 */
    private fun beginQrPairing(credential: NfcWifiCredential? = null, targetSsid: String? = null) {
        if (isFinishing || isDestroyed) return
        if (connectionBusy || pairing.isWorking) {
            status("正在连接相机，请完成当前连接后再扫码")
            return
        }
        pairing.dispose()
        if (NxApp.isConnected) {
            NxApp.disconnect()
            refreshConnectedUi()
        }
        pendingNfcCredential = credential
        pendingNfcTargetSsid = targetSsid
        pendingNfcLaunch = false
        pairCamera()
    }

    private fun confirmClearSavedPasswords() {
        NxDialogBuilder(this)
            .setTitle("清除已保存密码")
            .setMessage("会清除所有已记住的 WLAN 密码与相机连接密钥，下次连接需要重新输入。")
            .setPositiveButton("清除") { _, _ ->
                val prefs = getSharedPreferences("camera_pair", 0)
                val editor = prefs.edit()
                prefs.all.keys.filter { it.startsWith(WIFI_KEY_PREFIX) }.forEach { editor.remove(it) }
                editor.apply()
                getSharedPreferences(PREFS_AUTH, MODE_PRIVATE).edit().clear().apply()
                getSharedPreferences(PREFS_AUTH_IDS, MODE_PRIVATE).edit().clear().apply()
                updateSavedHint()
                toast("已清除保存的密码")
            }
            .setNegativeButton("取消", null)
            .show()
    }

    private fun authKeys(mac: String?, ssid: String?, ip: String?): List<String> = buildList {
        mac?.trim()?.takeIf { it.isNotEmpty() }?.let { add("mac:" + it.lowercase(java.util.Locale.ROOT)) }
        ssid?.takeIf { it.isNotBlank() }?.let { add("ssid:$it") }
        ip?.takeIf { it.isNotBlank() }?.let { add("host:$it") }
    }

    /** 先按相机身份（MAC/SSID/主机）找，再兼容旧版本按 ip:port 存下的密钥。 */
    private fun rememberedAuthKey(mac: String?, ssid: String?, ip: String, port: Int): String? {
        val ids = getSharedPreferences(PREFS_AUTH_IDS, MODE_PRIVATE)
        for (key in authKeys(mac, ssid, ip)) ids.getString(key, null)?.let { return it }
        return getSharedPreferences(PREFS_AUTH, MODE_PRIVATE).getString("$ip:$port", null)
    }

    private fun saveAuthKey(mac: String?, ssid: String?, ip: String, port: Int, key: String) {
        val editor = getSharedPreferences(PREFS_AUTH_IDS, MODE_PRIVATE).edit()
        authKeys(mac, ssid, ip).forEach { editor.putString(it, key) }
        editor.apply()
        // NxApp.connect 仍按 ip:port 读取这个文件，先写入才能让整条会话带上鉴权
        getSharedPreferences(PREFS_AUTH, MODE_PRIVATE).edit().putString("$ip:$port", key).apply()
    }

    private fun forgetAuthForCamera(mac: String?, ssid: String?, ip: String?, port: Int) {
        if (ip != null) {
            getSharedPreferences(PREFS_AUTH, MODE_PRIVATE).edit().remove("$ip:$port").apply()
        }
        val editor = getSharedPreferences(PREFS_AUTH_IDS, MODE_PRIVATE).edit()
        authKeys(mac, ssid, ip).forEach { editor.remove(it) }
        editor.apply()
    }

    private fun showConnectionMenu() {
        val items = mutableListOf<Pair<String, () -> Unit>>(
            "扫码连接" to { openQrScanner() },
            "NFC 碰一碰" to { showNfcPairing() },
            "连接帮助" to { OneUiTransitions.open(this, Intent(this, ConnectionHelpActivity::class.java)) },
        )
        if (!connectionBusy) {
            items.add(0, "手动连接" to { showManualConnection() })
            items.add("选择相机 WLAN" to {
                pairing.dispose()
                pairing.start()
            })
            items.add("清除已保存密码" to { confirmClearSavedPasswords() })
            val cam = NxApp.camera
            val stock = NxApp.stockRvf.state.value
            if (cam != null && stock.camera === cam && stock.phase != StockRvfConnection.Phase.UNAVAILABLE) {
                when (stock.phase) {
                    StockRvfConnection.Phase.PAIRING -> items.add("取消原厂连接" to { NxApp.stockRvf.cancel(cam) })
                    StockRvfConnection.Phase.CONNECTED -> items.add("断开原厂遥控" to {
                        NxApp.stockRvf.cancel(cam, "原厂遥控已断开，可手动重试")
                    })
                    StockRvfConnection.Phase.IDLE -> items.add("连接原厂遥控（备用）" to {
                        NxApp.stockRvf.request(cam, explicitRetry = true)
                    })
                    else -> items.add("重试原厂连接" to { NxApp.stockRvf.request(cam, explicitRetry = true) })
                }
            }
            if (NxApp.isConnected || com.nxwa.nxconnect.net.CameraWifi.currentNetwork != null) items.add("断开连接" to {
                // The menu can remain open while an NFC request starts connecting.
                if (!connectionBusy) {
                    pairing.dispose()
                    pendingNfcCredential = null
                    pendingNfcTargetSsid = null
                    pendingNfcLaunch = false
                    NxApp.disconnect()
                    refreshConnectedUi()
                    toast("已断开连接")
                }
            })
        }
        val anchor = b.homeActions.getChildAt(1) ?: b.homeActions
        GalleryChrome.menu(this, anchor, items)
    }

    /** RVF 是可选备用路径；IDLE 只表示可用，不应占据首页状态行。 */
    private val StockRvfConnection.State.isActiveSession: Boolean
        get() = phase == StockRvfConnection.Phase.PAIRING ||
            phase == StockRvfConnection.Phase.CONNECTED

    private fun refreshHeaderStatus() {
        val connected = NxApp.isConnected
        val stock = NxApp.stockRvf.state.value.takeIf {
            connected && it.camera === NxApp.camera && it.isActiveSession
        }
        b.statusLine.setCompoundDrawablesRelativeWithIntrinsicBounds(if (connected) R.drawable.ic_connected else 0, 0, 0, 0)
        b.statusLine.text = when {
            stock != null -> "原厂遥控 · 已连接"
            connected -> "已连接"
            connectionBusy -> "正在连接…"
            else -> "未连接"
        }
        b.statusLine.setTextColor(ContextCompat.getColor(this, if (connected) R.color.nx_ok else R.color.nx_on_surface_variant))
        b.headerBattery.visibility = if (connected) View.VISIBLE else View.GONE
        b.statusBatteryDivider.visibility = if (connected) View.VISIBLE else View.GONE
        b.headerBattery.setImageDrawable(CameraBatteryIcon(this, headerBatteryPercent, headerBatteryLevel, headerBatteryCharging))
        b.headerBattery.contentDescription = CameraBatteryIcon.description(headerBatteryPercent, headerBatteryLevel, headerBatteryCharging)
        // All status stays inside the pull-down area; the compact bar only names the camera.
        b.cameraStateText.visibility = if (connected) View.VISIBLE else View.INVISIBLE
        b.autoStatus.visibility = if (!connected || stock != null) View.VISIBLE else View.INVISIBLE
        if (stock != null) b.autoStatus.text = stock.message
        homeHeader.subtitle = null
        homeHeader.refresh()
    }

    private fun showManualConnection() {
        refreshManualAddress()
        if (manualDialog?.isShowing == true) return
        (manual.root.parent as? android.view.ViewGroup)?.removeView(manual.root)
        manual.btnClose.setOnClickListener { manualDialog?.dismiss() }
        manualDialog = NxDialogBuilder(this)
            .setTitle("手动连接")
            .setIcon(R.drawable.ic_wifi)
            .setView(manual.root)
            .show()
    }

    private fun refreshManualAddress() {
        manual.deviceLine.text = "WLAN 地址：" + (
            com.nxwa.nxconnect.net.NetworkBinder.localIpv4(this, manual.ipInput.text?.toString())
                ?: "未获取到局域网地址")
    }

    private fun handleNfcIntent(intent: Intent?) {
        val action = intent?.action ?: return
        if (action !in listOf(NfcAdapter.ACTION_NDEF_DISCOVERED, NfcAdapter.ACTION_TAG_DISCOVERED,
                NfcAdapter.ACTION_TECH_DISCOVERED)) return
        // A configuration change must not replay a previous tap and open a second Wi-Fi request.
        setIntent(Intent(this, MainActivity::class.java))
        readNfc { com.nxwa.nxconnect.net.NfcPayloadParser.inspect(intent) }
    }

    private fun showNfcPairing() {
        if (connectionBusy || pairing.isWorking || pendingNfcCredential != null || pendingNfcTargetSsid != null) {
            status("正在连接相机，请完成当前连接后再碰一碰")
            return
        }
        val adapter = NfcAdapter.getDefaultAdapter(this)
        if (adapter == null) {
            NxDialogBuilder(this).setTitle("此手机不支持 NFC").setIcon(R.drawable.ic_oneui_nfc)
                .setMessage("可以用 WLAN 连接或自动查找相机。")
                .setPositiveButton("连接 WLAN") { _, _ -> pairCamera() }.setNegativeButton("关闭", null).show()
            return
        }
        if (!adapter.isEnabled) {
            NxDialogBuilder(this).setTitle("开启 NFC").setIcon(R.drawable.ic_oneui_nfc)
                .setMessage("开启手机 NFC 后，回到此页面靠近相机的 NFC 标识。")
                .setPositiveButton("去设置") { _, _ -> startActivity(Intent(android.provider.Settings.ACTION_NFC_SETTINGS)) }
                .setNegativeButton("取消", null).show()
            return
        }
        if (nfcScanDialog?.isShowing == true) return
        nfcScanDialog = NxDialogBuilder(this).setTitle("NFC 碰一碰").setIcon(R.drawable.ic_oneui_nfc)
            .setMessage("先开启相机无线，再靠近 NFC 标识。")
            .setNegativeButton("取消", null).show()
    }

    private fun readNfc(parse: () -> NfcTagInspection) {
        if (nfcReadJob?.isActive == true || nfcDialog?.isShowing == true) return
        // A confirmed request may still be waiting for permissions or the
        // system WLAN sheet; another tap must not stack a second request.
        if (connectionBusy || pairing.isWorking || pendingNfcCredential != null || pendingNfcTargetSsid != null) {
            status("正在连接相机，请完成当前连接后再碰一碰")
            return
        }
        nfcReadJob = lifecycleScope.launch {
            val inspection = try { withContext(Dispatchers.IO) { parse() } }
            catch (e: CancellationException) { throw e }
            catch (_: Exception) {
                status("未能读取 NFC 标签，请保持手机贴近标签后重试", R.color.nx_warn)
                return@launch
            }
            if (isFinishing || isDestroyed) return@launch
            nfcScanDialog?.dismiss()
            val credential = inspection.credential
            val targetSsid = inspection.targetSsid
            if (credential == null && targetSsid != null) {
                NxApp.log("NFC 读取：原厂标签提供待确认的相机 WLAN")
                status("已读取 NFC，确认后连接相机 WLAN")
                nfcDialog = NxDialogBuilder(this@MainActivity).setTitle("通过 NFC 连接").setIcon(R.drawable.ic_oneui_nfc)
                    .setMessage("目标 WLAN：$targetSsid\n" +
                        if (NxApp.isConnected) "加密网络需输入密码；继续会断开当前相机。"
                        else "加密网络需输入相机屏幕上的密码。")
                    .setPositiveButton("连接") { _, _ ->
                        pairing.dispose()
                        NxApp.disconnect()
                        refreshConnectedUi()
                        pendingNfcCredential = null
                        pendingNfcTargetSsid = targetSsid
                        pendingNfcLaunch = true
                        pairCamera()
                    }.setNeutralButton("选择其他 WLAN") { _, _ ->
                        pendingNfcCredential = null
                        pendingNfcTargetSsid = null
                        pendingNfcLaunch = true
                        pairCamera()
                    }.setNegativeButton("取消", null).show()
                return@launch
            }
            if (credential == null) {
                val hints = inspection.hints.joinToString("\n") { hint ->
                    listOfNotNull(hint.model?.let { "型号：$it" }, hint.macSuffix?.let { "MAC 末六位：$it" }).joinToString(" · ")
                }.take(400)
                val records = inspection.records.joinToString("、") { "${it.type.take(60)}（${it.payloadBytes} 字节）" }.take(300)
                NxApp.log("NFC 读取：${inspection.records.size} 项记录；WLAN 凭据不可用")
                status("已读取 NFC，尚不能识别其中的相机连接信息", R.color.nx_warn)
                nfcDialog = NxDialogBuilder(this@MainActivity).setTitle("已读取 NFC 标签").setIcon(R.drawable.ic_oneui_nfc)
                    .setMessage(buildString {
                        append("标签中没有可用的 WLAN 凭据。可开启相机无线后选择对应的 WLAN。")
                        if (hints.isNotBlank()) append("\n\n标签标注（未验证）：\n$hints")
                        append(if (records.isNotBlank()) "\n\n标签记录：$records" else "\n\n未读取到 NDEF 记录。")
                    })
                    .setPositiveButton("查找相机") { _, _ ->
                        pendingNfcCredential = null
                        pendingNfcTargetSsid = null
                        pendingNfcLaunch = false
                        pairCamera()
                    }.setNegativeButton("关闭", null).show()
                return@launch
            }
            nfcDialog = NxDialogBuilder(this@MainActivity).setTitle("通过 NFC 连接").setIcon(R.drawable.ic_oneui_nfc)
                .setMessage("连接 WLAN：${credential.ssid}\n\n继续后请在 Android 系统弹窗允许添加该网络。连接成功后会识别相机服务并进入相册。" +
                    if (NxApp.isConnected) "\n\n当前相机连接将断开。" else "")
                .setPositiveButton("连接") { _, _ ->
                    pairing.dispose()
                    NxApp.disconnect()
                    refreshConnectedUi()
                    pendingNfcCredential = credential
                    pendingNfcTargetSsid = null
                    pendingNfcLaunch = true
                    pairCamera()
                }.setNegativeButton("取消", null).show()
        }
    }

    private fun showCrashReportIfAny() {
        val report = com.nxwa.nxconnect.CrashLog.readLast(this) ?: return
        NxDialogBuilder(this)
            .setTitle("上次运行时崩溃了")
            .setMessage(
                "把下面这段截图发给开发者即可定位。\n\n" +
                    report.take(3000) +
                    if (report.length > 3000) "\n\n…（已截断）" else "",
            )
            .setPositiveButton("知道了") { _, _ -> com.nxwa.nxconnect.CrashLog.clear(this) }
            .setNeutralButton("保留") { _, _ -> }
            .show()
    }

    override fun onResume() {
        super.onResume()
        refreshManualAddress()
        runCatching {
            NfcAdapter.getDefaultAdapter(this)?.enableReaderMode(this, { tag: Tag ->
                runOnUiThread { readNfc { com.nxwa.nxconnect.net.NfcPayloadParser.inspect(tag) } }
            }, NfcAdapter.FLAG_READER_NFC_A or NfcAdapter.FLAG_READER_NFC_B or
                NfcAdapter.FLAG_READER_NFC_F or NfcAdapter.FLAG_READER_NFC_V, null)
        }
        refreshConnectedUi()
    }

    override fun onPause() {
        nfcReadJob?.cancel()
        runCatching { NfcAdapter.getDefaultAdapter(this)?.disableReaderMode(this) }
        super.onPause()
    }

    override fun onRestart() {
        super.onRestart()
        if (NxApp.isConnected) loadOverview()
    }

    override fun onStop() {
        overviewJob?.cancel()
        overviewJob = null
        super.onStop()
    }

    private fun askNotificationPermission() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            if (ContextCompat.checkSelfPermission(this, Manifest.permission.POST_NOTIFICATIONS)
                != PackageManager.PERMISSION_GRANTED
            ) {
                notifPermission.launch(Manifest.permission.POST_NOTIFICATIONS)
            }
        }
    }

    private fun setBusy(busy: Boolean, text: String? = null) {
        connectionBusy = busy
        b.progress.visibility = if (busy) View.VISIBLE else View.INVISIBLE
        home.btnPair.isEnabled = !busy
        home.btnNfc.isEnabled = !busy
        home.btnScan.isEnabled = !busy
        manual.btnConnect.isEnabled = !busy
        manual.btnDetect.isEnabled = !busy
        manual.btnSimulator.isEnabled = !busy
        manual.ipInput.isEnabled = !busy
        manual.portInput.isEnabled = !busy
        manual.cgiPortInput.isEnabled = !busy
        manual.btnConnect.text = if (busy) "连接中…" else "连接"
        home.hubCard.visibility = if (!NxApp.isConnected || busy) View.VISIBLE else View.GONE
        if (text != null) status(text)
        else refreshHeaderStatus()
    }

    private fun status(text: String, colorRes: Int = R.color.nx_text_dim) {
        refreshHeaderStatus()
        b.statusLine.text = when {
            NxApp.isConnected -> "Mod 已连接"
            colorRes == R.color.nx_err || colorRes == R.color.nx_error -> "连接失败"
            colorRes == R.color.nx_warn -> "连接待处理"
            connectionBusy -> "正在连接…"
            else -> "未连接"
        }
        val stock = NxApp.stockRvf.state.value
        b.autoStatus.text = if (NxApp.isConnected && stock.camera === NxApp.camera && stock.isActiveSession)
            stock.message else if (text == getString(R.string.status_not_connected)) "连接相机后显示拍摄状态" else text
        b.statusLine.contentDescription = "${b.statusLine.text}，$text"
        if (NxApp.isConnected && !connectionBusy && colorRes in listOf(R.color.nx_warn, R.color.nx_err, R.color.nx_error)) {
            toast(text)
        }
    }

    private fun refreshConnectedUi() {
        val connected = NxApp.isConnected
        val ip = NxApp.cameraIp.takeIf { connected }
        val changed = !connectionUiInitialized || renderedConnectionIp != ip || renderedCamera !== NxApp.camera
        // 页面内容由布局测量，连接切换不持有旧高度、绝对位置或透明度。
        listOf(home.hubCard).forEach { view ->
            view.animate().setListener(null)
            view.animate().cancel()
            view.alpha = 1f
            view.translationY = 0f
            view.layoutParams.height = android.view.ViewGroup.LayoutParams.WRAP_CONTENT
        }
        home.actionRow.visibility = View.VISIBLE
        home.btnGallery.isEnabled = connected
        home.btnRemote.isEnabled = connected
        home.btnGallery.alpha = if (connected) 1f else .38f
        home.btnRemote.alpha = if (connected) 1f else .38f
        refreshCameraSettingsEntry()
        home.hubCard.visibility = if (!connected || connectionBusy) View.VISIBLE else View.GONE
        home.manualGroup.visibility = if (connected) View.GONE else View.VISIBLE
        home.btnPair.visibility = if (connected) View.GONE else View.VISIBLE
        home.btnNfc.visibility = if (connected) View.GONE else View.VISIBLE
        if (changed) {
            headerBatteryPercent = null
            headerBatteryLevel = null
            headerBatteryCharging = null
            b.cameraStateText.text = ""
        }
        refreshHeaderStatus()
        if (connected) {
            if (changed) {
                status("已连接相机。", R.color.nx_ok)
                manualDialog?.dismiss()
                loadOverview()
            }
        } else if (changed) {
            status(NxApp.lastDisconnectReason ?: getString(R.string.status_not_connected))
            b.cameraStateText.text = ""
        }
        updateSavedDevice()
        updateSavedHint()
        renderedConnectionIp = ip
        renderedCamera = NxApp.camera
        connectionUiInitialized = true
        if (changed) b.scroll.post {
            b.scroll.scrollToPosition(0)
            b.homeAppBar.setExpanded(true, false)
        }
    }

    private fun refreshCameraSettingsEntry() {
        val connected = NxApp.isConnected
        val profile = NxApp.camera?.profile
        val supported = connected && profile?.hasCameraSettings == true
        home.btnCameraSettings.isEnabled = supported
        home.btnCameraSettings.alpha = if (supported) 1f else .5f
        home.cameraSettingsSummary.text = when {
            !connected -> "连接相机后可设置"
            !supported -> "当前相机未提供设置能力"
            profile?.hasBodySettings == true -> "原厂菜单与机身扩展"
            else -> "通过相机屏幕调整原厂菜单"
        }
    }

    private fun loadOverview() {
        val cam = NxApp.camera ?: return
        val ip = NxApp.cameraIp ?: return
        overviewJob?.cancel()
        b.cameraStateText.text = "正在读取相机状态…"
        overviewJob = lifecycleScope.launch {
            try {
                // Home only needs the HTTP model/battery/mode fields. System
                // queries and clock writes remain explicit actions in About.
                val overview = withTimeout(10_000) { cam.readOverview(ip, includeShell = false) }
                if (NxApp.camera !== cam || NxApp.cameraIp != ip) return@launch
                renderOverview(overview)
            } catch (_: TimeoutCancellationException) {
                if (NxApp.camera === cam) b.cameraStateText.text = "暂未获取相机状态"
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                if (NxApp.camera === cam) b.cameraStateText.text = "暂未获取相机状态"
                NxApp.log("读取首页状态失败：${e.message}")
            }
        }
    }

    private fun renderOverview(o: CameraOverview) {
        o.model?.takeIf { it.isNotBlank() }?.let { b.deviceName.text = it }
        headerBatteryPercent = o.batteryPercent
        headerBatteryLevel = o.batteryLevel
        headerBatteryCharging = o.charging
        refreshHeaderStatus()
        fun known(value: String?) = value?.trim()?.takeIf { it.isNotEmpty() && !it.equals("unknown", ignoreCase = true) }
        val rows = buildList {
            known(o.mode)?.let { add("拍摄模式 $it") }
            known(o.drive)?.let { add("拍摄方式 $it") }
            known(o.sdFreeText)?.let { add("存储空间 $it 可用") }
        }
        b.cameraStateText.text = rows.joinToString("\n").ifBlank { "暂未获取拍摄与存储状态" }
    }
    private fun dp(v: Int): Int = (resources.displayMetrics.density * v).toInt()

    private fun detect() {
        if (connectionBusy || pairing.isWorking) {
            status("正在连接相机，请完成当前 WLAN 请求后再试")
            return
        }
        val attempt = ++connectionAttempt
        setBusy(true, "开始探测…")
        connectionJob = lifecycleScope.launch {
            var discovered: CameraDiscovery.Result.Found? = null
            try {
                val result = withTimeout(45_000) {
                    CameraDiscovery.discover(this@MainActivity) { msg ->
                        runOnUiThread {
                            if (connectionAttempt == attempt && !isDestroyed) status(msg)
                        }
                    }
                }
                when (result) {
                is CameraDiscovery.Result.Found -> {
                    status("发现相机 ${result.ip}:${result.daemonPort}", R.color.nx_ok)
                    discovered = result
                }

                is CameraDiscovery.Result.CameraWithoutDaemon -> {
                    status("${result.ip}：${result.hint}", R.color.nx_warn)
                    toast("连上了设备，但相机端遥控服务没有响应。请确认相机无线连接与 SD 卡服务已启动。")
                }

                is CameraDiscovery.Result.NotFound -> {
                    status("未找到相机（${result.reason}）", R.color.nx_err)
                }
                }
            } catch (_: TimeoutCancellationException) {
                status("查找相机超时。WLAN 连接已保留，可重新查找或手动填写相机地址", R.color.nx_warn)
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                status("查找相机失败：${e.message}", R.color.nx_err)
            } finally {
                if (connectionAttempt == attempt) {
                    connectionJob = null
                    setBusy(false)
                }
            }
            currentCoroutineContext().ensureActive()
            if (connectionAttempt == attempt) discovered?.let { connectDiscovered(it) }
        }
    }

    private fun connectDiscovered(found: CameraDiscovery.Result.Found, network: android.net.Network? = null) {
        manual.ipInput.setText(found.ip)
        manual.portInput.setText(found.daemonPort.toString())
        manual.cgiPortInput.setText(found.cgiPort.toString())
        connect(found.ip, network ?: found.network, found)
    }

    private fun requestCameraKey(found: CameraDiscovery.Result.Found, network: android.net.Network?) {
        connectionKeyDialog?.dismiss()
        val input = android.widget.EditText(this).apply {
            hint = "连接密钥"
            setSingleLine()
            inputType = android.text.InputType.TYPE_CLASS_TEXT or android.text.InputType.TYPE_TEXT_VARIATION_VISIBLE_PASSWORD
            filters = arrayOf(android.text.InputFilter.LengthFilter(16))
        }
        val dialog = NxDialogBuilder(this)
            .setTitle("连接鉴权")
            .setMessage("查看相机「手机连接 → 显示连接密钥」，验证通过后会为这台相机记住。")
            .setView(input)
            .setNegativeButton("取消", null)
            .setPositiveButton("连接", null)
            .create()
        connectionKeyDialog = dialog
        dialog.setOnShowListener {
            dialog.getButton(android.content.DialogInterface.BUTTON_POSITIVE).setOnClickListener {
                val key = input.text.toString().trim().lowercase(java.util.Locale.ROOT)
                if (!key.matches(Regex("[0-9a-f]{16}"))) {
                    input.error = "输入 16 位连接密钥"
                    return@setOnClickListener
                }
                // 先交给 connect 校验；服务端返回 200 才写入偏好存储
                typedAuthKey = key
                typedAuthKeyIp = found.ip
                pendingKeyDialog = false
                dialog.dismiss()
                connect(found.ip, network, found)
            }
        }
        /* Cancel and every other dismissal path (back press, outside tap)
         * clear the paused connect intent: the user abandoned the NFC
         * auto-launch on purpose. */
        dialog.setOnDismissListener {
            if (connectionKeyDialog === dialog) connectionKeyDialog = null
            if (pendingKeyDialog) {
                pendingKeyDialog = false
                typedAuthKey = null
                typedAuthKeyIp = null
                pendingNfcLaunch = false
                pendingNfcCredential = null
            }
        }
        dialog.show()
    }

    private fun connect(ipRaw: String, selectedNetwork: android.net.Network? = null,
                        discovered: CameraDiscovery.Result.Found? = null) {
        val ip = ipRaw.trim().removePrefix("http://").removePrefix("https://").substringBefore('/')
        if (ip.isBlank()) {
            toast("请先填写相机 IP，或点“自动查找”")
            return
        }
        val daemonPort = discovered?.daemonPort ?: manual.portInput.text?.toString()?.toIntOrNull()?.takeIf { it in 1..65535 }
            ?: NxCamera.PORT
        val cgiPort = discovered?.cgiPort ?: manual.cgiPortInput.text?.toString()?.toIntOrNull()?.takeIf { it in 1..65535 }
            ?: NxCamera.CGI_PORT

        (getSystemService(INPUT_METHOD_SERVICE) as android.view.inputmethod.InputMethodManager)
            .hideSoftInputFromWindow(manual.ipInput.windowToken, 0)
        manual.ipInput.clearFocus()
        connectionJob?.cancel()
        val attempt = ++connectionAttempt
        setBusy(true, "正在连接 $ip …")
        connectionJob = lifecycleScope.launch {
            var established = false
            try {
                val route = withContext(Dispatchers.IO) {
                    val isLocalOrLoopback = ip == "10.0.2.2" || ip == "127.0.0.1" || ip == "localhost"
                    if (isLocalOrLoopback) {
                        com.nxwa.nxconnect.net.NetworkBinder.unbind()
                        null
                    } else {
                        val selected = selectedNetwork
                            ?: com.nxwa.nxconnect.net.NetworkBinder.networkForAddress(this@MainActivity, ip)
                        com.nxwa.nxconnect.net.NetworkBinder.bindTo(selected)
                        selected
                    }
                }
                val verify = discovered ?: withTimeout(12_000) {
                    // Stored 80/8781 entries predate the native service. Probe
                    // both standard ports; keep explicitly entered custom ports.
                    val probePort = daemonPort.takeUnless { it == NxCamera.PORT || it == 8781 }
                    CameraDiscovery.verify(ip, probePort, network = route, onDiagnostic = NxApp::log)
                }
                currentCoroutineContext().ensureActive()
                if (connectionAttempt != attempt) return@launch
                when (verify) {
                    is CameraDiscovery.Result.Found -> {
                        val connectedPort = verify.daemonPort
                        val connectedCgiPort = if (discovered != null || cgiPort == NxCamera.CGI_PORT)
                            verify.cgiPort else cgiPort
                        val cameraInfo = com.nxwa.nxconnect.data.MiniJson.parseObject(verify.info.raw)
                        if (com.nxwa.nxconnect.data.MiniJson.bool(cameraInfo, "pairing_required") == true) {
                            typedAuthKey = null
                            typedAuthKeyIp = null
                            status("请在相机「手机连接」中开启连接鉴权，再重新连接", R.color.nx_warn)
                            return@launch
                        }
                        val authRequired = com.nxwa.nxconnect.data.MiniJson.bool(cameraInfo, "http_auth") == true
                        if (authRequired) {
                            // 同一台相机换 IP 也要能找回密钥：先按 MAC/SSID/主机找，再兼容旧 ip:port
                            val ssid = com.nxwa.nxconnect.net.CameraWifi.ssid ?: pairing.boundSsid
                            val key = typedAuthKey.takeIf { typedAuthKeyIp == ip }
                                ?: rememberedAuthKey(verify.info.mac, ssid, ip, connectedPort)
                            if (key == null) {
                                pendingKeyDialog = true
                                requestCameraKey(verify, verify.network ?: route)
                                return@launch
                            }
                            val response = com.nxwa.nxconnect.net.NxHttp.getBytes(
                                "http://$ip:$connectedPort/api/v1/auth/status", 3_000,
                                com.nxwa.nxconnect.net.CameraAuthBinder(
                                    com.nxwa.nxconnect.net.AndroidHttpBinder(verify.network ?: route),
                                    ip, setOf(connectedPort), key))
                            if (response.code == 401) {
                                // 密码错或相机换了密钥：清掉旧记录，请用户重新输入
                                forgetAuthForCamera(verify.info.mac, ssid, ip, connectedPort)
                                typedAuthKey = null
                                typedAuthKeyIp = null
                                status("连接密钥已失效，请重新输入", R.color.nx_warn)
                                pendingKeyDialog = true
                                requestCameraKey(verify, verify.network ?: route)
                                return@launch
                            }
                            if (response.code != 200) throw com.nxwa.nxconnect.net.NxException("连接鉴权失败：HTTP ${response.code}")
                            // 只有服务端确认通过才落盘
                            typedAuthKey = null
                            typedAuthKeyIp = null
                            saveAuthKey(verify.info.mac, ssid, ip, connectedPort, key)
                        }
                        NxApp.connect(ip, connectedPort, connectedCgiPort,
                            com.nxwa.nxconnect.net.CameraProfile.fromInfo(verify.info.raw),
                            network = verify.network ?: route,
                            cameraIdentity = verify.info.downloadIdentity)
                        established = true
                        manual.portInput.setText(connectedPort.toString())
                        manual.cgiPortInput.setText(connectedCgiPort.toString())
                        getSharedPreferences("nx", MODE_PRIVATE).edit()
                            .putString("last_ip", ip)
                            .putInt("daemon_port", connectedPort)
                            .putInt("cgi_port", connectedCgiPort)
                            .apply()
                        (com.nxwa.nxconnect.net.CameraWifi.ssid ?: pairing.boundSsid)?.let { ssid ->
                            getSharedPreferences("camera_pair", 0).edit().putString("ssid", ssid)
                                .putString("model", verify.info.model).putString("ip", ip).putInt("port", connectedPort).apply()
                            home.btnPair.text = "连接"
                        }
                        // 链路已建立，这时保存的 WLAN 密码才是被相机实际接受的
                        joiningCredential?.takeIf {
                            it.ssid == (com.nxwa.nxconnect.net.CameraWifi.ssid ?: pairing.boundSsid)
                        }?.let { saveWifiCredential(it) }
                        joiningCredential = null
                        autoCredential = null
                        val info = verify.info
                        val detail = listOfNotNull(
                            info.model?.let { "机型 $it" },
                            info.firmware?.let { "固件 $it" },
                            info.mac?.let { "MAC $it" },
                        ).joinToString(" · ")
                        status("已连接 $ip" + if (detail.isNotEmpty()) "（$detail）" else "", R.color.nx_ok)
                        refreshConnectedUi()

                        // The verified info already advertises the profile.
                        // Do not scan folders and decode thumbnails as part of
                        // connecting; those reads belong to opening the gallery.

                        // 若是 NFC 碰一碰触发，自动直达三星相册
                        if (pendingNfcLaunch) {
                            pendingNfcLaunch = false
                            OneUiTransitions.open(this@MainActivity, Intent(this@MainActivity, GalleryActivity::class.java))
                        }
                    }

                    is CameraDiscovery.Result.CameraWithoutDaemon -> {
                        status("$ip 可访问，但相机端遥控服务未响应", R.color.nx_warn)
                        toast(verify.hint)
                    }

                    is CameraDiscovery.Result.NotFound -> {
                        status("连接失败：${verify.reason}", R.color.nx_err)
                    }
                }
            } catch (_: TimeoutCancellationException) {
                status("识别相机服务超时。WLAN 连接已保留，可稍后重试", R.color.nx_warn)
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                status("连接出错：${e.message}", R.color.nx_err)
            } finally {
                if (connectionAttempt == attempt) {
                    connectionJob = null
                    /* Waiting for the connection key pauses the NFC intent
                     * instead of cancelling it; the key dialog itself clears
                     * the intent on cancel/dismiss. */
                    if (!established && !pendingKeyDialog) pendingNfcLaunch = false
                    setBusy(false)
                }
            }
        }
    }

    private fun toast(msg: String) = Toast.makeText(this, msg, Toast.LENGTH_LONG).show()

    private companion object {
        /** camera_pair 里按 SSID 保存密码的键前缀。 */
        const val WIFI_KEY_PREFIX = "wifi_cred_"
        const val PREFS_AUTH = "camera_auth"
        const val PREFS_AUTH_IDS = "camera_auth_ids"
    }
}
