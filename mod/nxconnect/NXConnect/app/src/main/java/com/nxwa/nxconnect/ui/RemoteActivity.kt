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

import android.os.Bundle
import android.os.SystemClock
import android.view.MotionEvent
import android.view.View
import android.view.ViewGroup
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.ProgressBar
import android.widget.TextView
import android.widget.Toast
import androidx.appcompat.app.AppCompatActivity
import androidx.appcompat.widget.SwitchCompat
import androidx.core.content.ContextCompat
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.repeatOnLifecycle
import com.nxwa.nxconnect.NxApp
import com.nxwa.nxconnect.R
import com.nxwa.nxconnect.databinding.ActivityRemoteBinding
import com.nxwa.nxconnect.net.NxCamera
import com.nxwa.nxconnect.net.StockRvfClient
import com.nxwa.nxconnect.net.StockRvfConnection
import com.nxwa.nxconnect.remote.KeyMap
import java.io.IOException
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.delay
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull

/**
 * 遥控面板：实时取景 + 对焦/快门 + 按键注入。
 *
 * NX300/M 复用 App 持有的原厂 RVF 控制连接；取景视频只在本页启动。
 * 支持的机身扩展通过 Mod daemon 控制，两路输入与预览互相隔离。
 */
class RemoteActivity : AppCompatActivity() {

    companion object {
        /**
         * 退出清理专用作用域：页面销毁后仍要把 S2/S1 松开和相机屏幕恢复发出去。
         * lifecycleScope 在 onDestroy 时已取消，主线程也不能再用 runBlocking 等网络，
         * 否则断 Wi-Fi 或相机关机时退出会卡住。
         */
        private val exitCleanupScope = CoroutineScope(SupervisorJob() + Dispatchers.IO)

        /** 清理序列本身（逐条重查连接归属、每条带自己的请求时限）。 */
        private val exitCleanup = CameraExitCleanup(exitCleanupScope, ::logExitCleanup)

        private fun logExitCleanup(message: String) {
            NxApp.log(message)
        }

        /** S1 按下后到 S2 之间的等待：让相机进入“半按对焦”状态 */
        private const val AF_PRESS_WAIT_MS = 450L

        /** S2 触发后的等待：等相机完成一次曝光与写卡 */
        private const val SHUTTER_WAIT_MS = 2500L

        /** 一次拍摄后的冷却：防止连点被相机理解成连拍 */
        private const val SHOT_COOLDOWN_MS = 1200L

        // 以下是 App 的调度策略，不是改写相机实测耗时。
        //
        // ★ 关键实测（用户 v0.13.4 截图）：间隔 400ms 时实测正好 2.5fps，
        //   而 OSD 只花 12~20ms、prep 1ms、sub 0ms —— 说明**帧率就是被这个限速器压住的**，
        //   相机当时还有余量（用户不开 OSD 时实测 6fps）。
        //
        //   限速器的由来是我和接手方为"省请求预算"设的，但后来已实测证明：
        //   ① OSD 对 liveview 的真实代价只有约 17%（A/B/A 同会话对照）；
        //   ② 请求预算不守恒（合计请求/秒随 OSD 加密反而上升）。
        //   所以这个限速器没有依据，改成"只防请求堆积"的 150ms 下限，
        //   让相机自己的出图速度决定帧率 —— 相机慢下来时它自然就慢，不会堆请求。

        /** 叠加模式下 liveview 的请求间隔：只防堆积，不人为压帧率 */
        private const val LIVE_OVERLAY_INTERVAL_MS = 150L

        /** 有按键待观察时 liveview 的请求间隔（与空闲相同，两路对称） */
        private const val LIVE_INPUT_INTERVAL_MS = 150L

        /** OSD 空闲轮询间隔：画面静止时它没什么可报的 */
        private const val OSD_IDLE_INTERVAL_MS = 2000L

        /** OSD 突发轮询间隔：按键后短时间内密集观察画面变化 */
        private const val OSD_ACTIVE_INTERVAL_MS = 300L

        /** NX300M 的整屏与视频共用 OSD 通道，不能按静态菜单每两秒刷新。 */
        private const val SCREEN_INTERVAL_MS = 300L

        private const val INPUT_OBSERVE_WINDOW_MS = 2500L
    }

    private lateinit var b: ActivityRemoteBinding
    private var lowQuality = false
    private var monitorExpanded = false
    private var smoothMonitor = true
    private var extraKeysExpanded = false
    private var stockRvfClient: StockRvfClient? = null
    private var stockRvfSession: StockRvfClient.Session? = null
    private var stockRvfCamera: NxCamera? = null
    private var stockPairingJob: Job? = null
    private var stockActionJob: Job? = null
    private var stockShotToken: Any? = null
    private var stockVideoStarted = false
    private var stockVideoRequested = false
    private var stockPageForeground = false
    private lateinit var stockVideo: StockRvfVideoView
    private var stockVideoStatus = "原厂取景未启动"

    private enum class PreviewMode { OFF, LIVE, OVERLAY }
    private var previewMode = PreviewMode.OFF
    private var previewGeneration = 0
    private var previewSwitchJob: Job? = null
    private var osdJob: Job? = null
    private var screenSourceJob: Job? = null
    private var screenSourceText = "正在检查画面来源…"
    private var screenCameraAtPause: NxCamera? = null
    private var previewModeAtPause = PreviewMode.OFF
    private var changingPreview = false
    private var updatingOsdSwitch = false
    private lateinit var osdView: OsdView
    private lateinit var osdSwitch: SwitchCompat
    private lateinit var osdNavigation: LinearLayout
    private lateinit var osdFeedback: TextView
    private lateinit var osdProgress: ProgressBar
    private lateinit var markShootingButton: android.widget.Button
    private val osdWake = Channel<Unit>(Channel.CONFLATED)
    private data class HeldInput(val camera: NxCamera, val def: KeyMap.KeyDef, val down: Boolean)
    private val heldInputQueue = Channel<HeldInput>(Channel.UNLIMITED)
    private val heldTouches = mutableMapOf<String, HeldInput>()
    private val heldButtons = mutableMapOf<String, android.widget.Button>()
    private class ScreenGesture(val camera: NxCamera, val pointerId: Int, val first: android.graphics.Point) {
        var last = first
        var pendingMove: android.graphics.Point? = null
        var moveQueued = false
        var cancelled = false
    }
    private sealed class ScreenCommand {
        data class Down(val gesture: ScreenGesture) : ScreenCommand()
        data class Move(val gesture: ScreenGesture) : ScreenCommand()
        data class Up(val gesture: ScreenGesture, val point: android.graphics.Point) : ScreenCommand()
    }
    private val screenInputQueue = Channel<ScreenCommand>(Channel.UNLIMITED)
    private val pendingScreenGestures = mutableSetOf<ScreenGesture>()
    private var screenGesture: ScreenGesture? = null
    private var feedbackTicker: Job? = null
    private var liveStatusText = "取景未启动"
    private var osdStatusText = "等待首帧"

    private var previewNotice: String? = null
    private var videoSourceNotice: String? = null
    private var overlayGeometryOk = true
    private var osdRequestStartedAt: Long? = null
    private var burstUntil = 0L

    // 哈希和变化块数不包含页面语义；这些是推测，不能伪装成相机状态读回。
    private enum class CameraUi { UNKNOWN, SHOOTING, MENU, PANEL }
    private var cameraUi = CameraUi.UNKNOWN
    private var menuDepth: Int? = null
    private var stateBasis = "未识别"
    private var shootingReference: String? = null
    private var inputFeedback = "等待相机屏幕"
    private var inputSequence = 0L
    private val activeInputs = mutableSetOf<Long>()
    private var pendingInput: PendingInput? = null

    private data class PendingInput(
        val id: Long,
        val generation: Int,
        val label: String,
        val startedAt: Long,
        var acknowledgedAt: Long? = null,
        var ambiguous: Boolean = false,
    )

    /** 拍摄进行中标志，用于把连点挡掉（连点会被相机当成连拍） */
    @Volatile
    private var shooting = false

    /** 静音快门开关：影响下一次拍摄时设的 ADJUSTSHUTTERTYPE */
    private val profile get() = NxApp.camera?.profile ?: com.nxwa.nxconnect.net.CameraProfile()
    private val nx300Body get() = profile.geometry == com.nxwa.nxconnect.net.OsdGeometry.NX300M
    private val backKey get() = if (nx300Body) KeyMap.MENU else "Escape"
    private val stockIsoKey get() = if (nx300Body) KeyMap.DOWN else KeyMap.ISO
    private var silentMode = false

    // ---- B 门状态 ----
    /** 是否正在长曝光（S2 已按下未松开） */
    @Volatile
    private var bulbRunning = false

    /** 本次 B 门开始时刻，用于显示已曝光时长 */
    private var bulbStartedAt = 0L

    /** 计时刷新任务，停曝光时取消 */
    private var bulbTicker: Job? = null

    /**
     * B 门期间是否自动关掉**相机**屏幕。
     *
     * 注意这里和「手机屏幕常亮」是**两件事、两个设备**，不会冲突：
     *  - 本开关管的是相机那块 LCD（走 `/api/v1/lcd/off`），目的是省电、避免屏幕漏光影响长曝光
     *  - 手机屏幕常亮是 Window flag，管的是手机自己，让用户能看着计时
     * 两者同时生效正是想要的效果：手机亮着看计时，相机黑着省电。
     */
    private var bulbLcdOff = true

    /** 相机 LCD 当前是否被我们关掉了（用于判断需不需要恢复） */
    @Volatile
    private var cameraLcdOffed = false

    /**
     * 本次曝光绑定的连接：松键必须回到按下时那条，而不是退出时可能已换掉的那条。
     */
    private var bulbCamera: NxCamera? = null

    /** 关掉相机屏幕时用的连接：恢复屏幕必须回到同一条。 */
    private var lcdCamera: NxCamera? = null

    /** 正在进行或已完成的松键任务；恢复屏幕要排在它之后。 */
    private var bulbReleaseJob: Job? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        stockVideoRequested = intent.getBooleanExtra("start_stock_video", false)
        b = ActivityRemoteBinding.inflate(layoutInflater)
        setContentView(b.root)

        if (!NxApp.isConnected) {
            toast("尚未连接相机")
            finish()
            return
        }
        startHeldInputs()
        startScreenInputs()
        b.previewFrame.screenRatio = profile.geometry.width.toFloat() / profile.geometry.height

        b.toolbar.setNavigationOnClickListener { if (monitorExpanded) toggleMonitor() else finish() }
        b.toolbar.menu.add("全屏监看").apply {
            setShowAsAction(android.view.MenuItem.SHOW_AS_ACTION_IF_ROOM)
            setOnMenuItemClickListener { toggleMonitor(); title = if (monitorExpanded) "退出全屏" else "全屏监看"; true }
        }
        b.toolbar.menu.add("拍摄").setOnMenuItemClickListener { fireShutter(silentMode); true }
        b.toolbar.menu.add("长曝光与屏幕诊断").setOnMenuItemClickListener {
            if (monitorExpanded) toggleMonitor()
            val show = b.advancedControls.visibility != View.VISIBLE
            // Keep the stop control reachable for the whole exposure.
            b.advancedControls.visibility = if (show || bulbRunning) View.VISIBLE else View.GONE
            if (show) b.controlScroll.post {
                b.controlScroll.smoothScrollTo(0, b.advancedControls.top)
            }
            true
        }
        if (profile.hasBodySettings && profile.silentShutter) {
            b.toolbar.menu.add("机身设置").setOnMenuItemClickListener {
                openBodySettings()
                true
            }
        }
        b.toolbar.menu.add("锐利显示").apply {
            setOnMenuItemClickListener {
                smoothMonitor = !smoothMonitor
                osdView.setSmoothScaling(smoothMonitor)
                title = if (smoothMonitor) "锐利显示" else "平滑显示"
                true
            }
        }
        // 标题带上版本号：遥控页是最常用来验证行为的地方，一眼确认装的是哪个包
        b.toolbar.title = getString(R.string.remote_title)

        // ---- 状态栏适配：改用系统自动 inset（最稳、跨版本一致）----
        //
        // ★ 这里改过三次，记录清楚免得再犯：
        //   v1 `padTop(toolbar)`      -> 用户实测"顶栏被挡住了一点"
        //   v2 `marginTop(root)`      -> 更糟，顶栏被推到取景区下面（叠加了下移量）
        //   两次都是在没有实测依据的情况下改 inset 处理，所以改不对。
        //
        // 现在改用系统 inset 直接给**根布局**加内边距：
        //   - 内容是**正常流程布局**（标题栏在上、取景区在下），不需要边到边
        //   - 系统自动把内容放到状态栏下方，不依赖任何视图对 padding 的解释
        //   - 跨 Android 版本行为一致（本项目 compileSdk 35 / Android 15 强制边到边，
        //     手动处理 inset 在各设备上差异大）
        // 代价：放弃"内容延伸到状态栏下方"的边到边观感 —— 但工具栏本来就该在状态栏下面，
        // 所以这个代价对当前界面结构没有实际损失。
        // 深色状态栏外观（setup 只负责边到边标志与图标亮暗，不再用于加内边距）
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

        // 遥控期间让**手机**屏幕保持常亮：长曝光时用户要盯着计时，
        // 息屏会让人以为 App 卡住了。这与「B 门关相机屏幕」互不影响（见 bulbLcdOff 注释）。
        window.addFlags(android.view.WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)

        // 恢复用户对「B 门时是否关相机屏」的选择
        bulbLcdOff = getSharedPreferences("nx", MODE_PRIVATE).getBoolean("bulb_lcd_off", true)
        updateBulbLcdButton()

        buildOsdControls()
        stockVideo = StockRvfVideoView(this).apply { visibility = View.GONE }
        (b.liveView.parent as FrameLayout).addView(stockVideo, FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT))
        b.stockRvfPanel.visibility = if (nx300Body && !profile.hasModLiveview) View.VISIBLE else View.GONE
        b.btnStockRvf.setOnClickListener {
            if (stockRvfClient != null) stopStockRvf("原厂遥控已断开") else connectStockRvf()
        }
        b.btnStockFocus.setOnClickListener { stockFocus() }
        b.liveView.streamMode = profile.hasModLiveview
        if (nx300Body && profile.hasModLiveview) {
            b.toolbar.menu.add("原厂遥控（备用）").setOnMenuItemClickListener {
                b.stockRvfPanel.visibility =
                    if (b.stockRvfPanel.visibility == View.VISIBLE) View.GONE else View.VISIBLE
                true
            }
        }
        lifecycleScope.launch {
            repeatOnLifecycle(Lifecycle.State.STARTED) {
                NxApp.stockRvf.state.collect { renderStockRvf(it) }
            }
        }
        osdView.configure(profile.geometry)
        if (nx300Body) {
            osdView.isClickable = true
            osdView.contentDescription = "相机屏幕，点击或滑动进行遥控"
            osdView.setOnTouchListener { _, event -> handleScreenTouch(event) }
        }
        b.liveView.osdGeometry = profile.geometry
        b.btnSilentToggle.isEnabled = profile.silentShutter || profile.hasBodySettings
        if (!profile.silentShutter) {
            b.btnSilentToggle.text = "机身设置"
            b.btnSilentToggle.visibility = if (profile.hasBodySettings) View.VISIBLE else View.GONE
        }
        b.btnBulbLcd.isEnabled = profile.lcdControl
        b.btnBulbLcd.visibility = if (profile.lcdControl) View.VISIBLE else View.GONE
        if (!profile.lcdControl) bulbLcdOff = false
        updateBulbLcdButton()
        b.liveView.onViewportChanged = { rect, compatible ->
            overlayGeometryOk = compatible
            osdView.setViewport(rect, compatible)
            renderPreviewStatus()
        }
        b.liveView.onStatus = { text ->
            if (b.liveView.hasFrame) videoSourceNotice = null
            liveStatusText = text
            renderPreviewStatus()
        }
        b.liveView.onStopped = { reason ->
            liveStatusText = if (b.liveView.hasFrame) {
                "$reason（最后画面已保留）"
            } else {
                "$reason（没有收到取景画面）"
            }
            if (previewMode == PreviewMode.LIVE) previewMode = PreviewMode.OFF
            // OSD 可以继续显示菜单；底图故障不连带清空 OSD 或增量哈希。
            updatePreviewUi()
            renderPreviewStatus()
        }

        b.btnLive.setOnClickListener { toggleLive() }
        b.btnQuality.setOnClickListener {
            lowQuality = !lowQuality
            if (stockRvfSession != null) {
                if (stockVideoStarted) invalidateStockVideo("画质已切换，原厂取景已停止，请重新连接原厂遥控")
                updatePreviewUi()
                return@setOnClickListener
            }
            configureLiveView()
            // MJPEG 的 downsample 在连接建立时固定；切换画质必须重开取景流。
            // 不能用 selectPreview：它只会在“未运行”时 start，正在运行的流不会重开。
            if (profile.hasModLiveview && b.liveView.isRunning && previewMode != PreviewMode.OFF) {
                b.liveView.restartStream()
            }
            updatePreviewUi()
            NxApp.log("取景画质切换为 " + if (lowQuality) "低画质" else "高画质")
        }

        b.btnShutter.setOnClickListener { fireShutter(silent = silentMode) }

        b.btnSilentToggle.setOnClickListener {
            if (profile.silentShutter) {
                silentMode = !silentMode
                b.btnSilentToggle.setText(if (silentMode) R.string.silent_on else R.string.silent_off)
                NxApp.log("静音快门：" + if (silentMode) "开" else "关")
            } else openBodySettings()
        }

        b.btnPlayback.setOnClickListener { sendKey("播放/拍摄切换", KeyMap.PB) }

        b.btnKeysToggle.setOnClickListener { toggleKeyPanel() }
        b.btnBulbLcd.setOnClickListener { toggleBulbLcdOff() }

        buildKeyPanel()
        unifyToggleRow()

        // B 门：点一次开始长曝光，再点一次结束
        b.btnBulb.setOnClickListener {
            if (bulbRunning) stopBulb() else startBulb()
        }
        if (nx300Body) {
            b.bulbInfo.text = getString(R.string.bulb_prerequisite_nx300)
        }

        loadStatus()
        probeVideoSource()
        if (profile.keepAlive) startKeepAlive()
        if (savedInstanceState == null && (profile.hasModLiveview || profile.sensorLiveview) &&
            profile.screenMirroring) {
            // 进入遥控页即出画面；MJPEG 是长连接，不需要用户先点“开启取景”。
            b.root.post { if (!isFinishing && !isDestroyed) selectPreview(PreviewMode.OVERLAY) }
        }
        if (savedInstanceState == null && intent.getBooleanExtra("open_stock_iso", false) && profile.keyInput) {
            b.root.post { sendKey("ISO", stockIsoKey) }
        }
    }

    private fun renderStockRvf(state: StockRvfConnection.State) {
        val cam = NxApp.camera
        val relevant = state.camera === cam && cam != null
        val client = if (relevant) NxApp.stockRvf.clientFor(cam) else null
        if (stockRvfClient !== client) {
            stockPairingJob?.cancel(); stockPairingJob = null
            stockActionJob?.cancel(); stockActionJob = null
            if (stockShotToken != null) {
                stockShotToken = null
                shooting = false
                b.btnShutter.setText(R.string.shutter)
            }
            closeStockVideo()
            stockRvfClient = client
            stockRvfCamera = if (relevant) cam else null
            if (client != null) {
                releaseHeldInputs()
                selectPreview(PreviewMode.OFF)
            }
        }
        stockRvfSession = state.session.takeIf { relevant && state.phase == StockRvfConnection.Phase.CONNECTED }
        b.btnStockRvf.isEnabled = cam != null
        b.btnStockRvf.text = when {
            client != null && stockRvfSession == null -> "取消连接"
            stockRvfSession != null -> "断开原厂遥控"
            else -> "连接原厂遥控"
        }
        b.stockRvfStatus.text = if (relevant) {
            when {
                stockRvfSession != null && stockVideoStarted -> "原厂遥控 · $stockVideoStatus"
                client != null && !stockVideoRequested && intent.getBooleanExtra("show_camera_screen", false) ->
                    "${state.message}。操作原厂菜单前，请先断开原厂遥控"
                else -> state.message
            }
        } else "相机连接已断开"
        updateCaptureControls()
        updatePreviewUi()
        if (stockVideoRequested && stockPageForeground && stockRvfSession != null && !stockVideoStarted && !isFinishing &&
            lifecycle.currentState.isAtLeast(Lifecycle.State.STARTED)) startStockVideo()
    }

    private fun updateCaptureControls() {
        val cam = NxApp.camera
        val stockReady = cam != null && stockRvfClient != null &&
            stockRvfClient === NxApp.stockRvf.clientFor(cam) && stockRvfSession != null
        b.btnStockFocus.isEnabled = stockReady && !shooting &&
            "MULTIAF" in stockRvfSession?.supportedActions.orEmpty()
        val stockShotReady = stockReady && "Shot" in stockRvfSession?.supportedActions.orEmpty()
        b.btnShutter.isEnabled = cam != null && !shooting && !bulbRunning &&
            if (nx300Body) stockShotReady || (profile.keyInput && stockRvfClient == null)
            else profile.keyInput && stockRvfClient == null
        b.btnBulb.isEnabled = cam != null && !nx300Body && stockRvfClient == null && !shooting
    }

    /** Explicit retry only; opening this page never replays a failed/cancelled handshake. */
    private fun connectStockRvf() {
        val cam = NxApp.camera ?: return
        if (!nx300Body || stockRvfClient != null || shooting || bulbRunning) return
        if (activeInputs.isNotEmpty() || heldTouches.isNotEmpty() || pendingScreenGestures.isNotEmpty()) {
            toast("请先松开机身按键，等待相机响应后再连接")
            return
        }
        stockVideoRequested = true
        selectPreview(PreviewMode.OFF)
        stockPairingJob?.cancel()
        stockPairingJob = lifecycleScope.launch {
            val drained = withTimeoutOrNull(6_000) { previewSwitchJob?.join(); true } == true
            if (!drained) { b.stockRvfStatus.text = "相机屏幕尚未响应，请稍后重试"; return@launch }
            stockPairingJob = null
            if (NxApp.camera === cam) {
                NxApp.stockRvf.request(cam, explicitRetry = true)
                renderStockRvf(NxApp.stockRvf.state.value)
            }
        }
    }

    private fun startStockVideo() {
        val session = stockRvfSession ?: return
        val client = stockRvfClient ?: return
        val cam = stockRvfCamera ?: return
        if (!stockPageForeground || stockVideoStarted || stockPairingJob?.isActive == true) return
        if (shooting || bulbRunning || activeInputs.isNotEmpty() || heldTouches.isNotEmpty()) {
            b.stockRvfStatus.text = "原厂已连接，请先结束拍摄并松开机身按键，再开启取景"
            return
        }
        val url = if (lowQuality) session.lowQualityUrl ?: session.highQualityUrl
            else session.highQualityUrl ?: session.lowQualityUrl
        if (url == null) {
            b.stockRvfStatus.text = "原厂遥控已连接，相机未提供取景地址"
            return
        }
        selectPreview(PreviewMode.OFF)
        stockPairingJob = lifecycleScope.launch {
            val drained = withTimeoutOrNull(6_000) { previewSwitchJob?.join(); true } == true
            if (!drained) { b.stockRvfStatus.text = "原厂取景未就绪：相机屏幕尚未响应"; return@launch }
            if (NxApp.stockRvf.clientFor(cam) !== client || stockRvfClient !== client ||
                !lifecycle.currentState.isAtLeast(Lifecycle.State.STARTED)) return@launch
            stockVideoStarted = true
            b.liveView.visibility = View.INVISIBLE
            osdView.visibility = View.INVISIBLE
            stockVideo.visibility = View.VISIBLE
            stockVideoStatus = "原厂取景连接中…"
            stockVideo.httpBinder = cam.httpBinder
            stockVideo.onStreamClosed = { reason ->
                if (stockVideoStarted && stockRvfClient === client && NxApp.stockRvf.clientFor(cam) === client)
                    invalidateStockVideo("$reason，请重新连接原厂遥控")
            }
            stockVideo.start(url) { text ->
                if (stockVideoStarted && stockRvfClient === client && NxApp.stockRvf.clientFor(cam) === client) {
                    stockVideoStatus = text
                    b.stockRvfStatus.text = "原厂遥控 · $text"
                    renderPreviewStatus()
                }
            }
            updatePreviewUi()
        }
    }

    private fun closeStockVideo() {
        stockVideoStarted = false
        if (::stockVideo.isInitialized) {
            stockVideo.onStreamClosed = null
            stockVideo.stop()
            stockVideo.visibility = View.GONE
        }
    }

    private fun invalidateStockVideo(message: String) {
        NxApp.log(message)
        val cam = stockRvfCamera
        val client = stockRvfClient
        closeStockVideo()
        if (cam != null && client != null) NxApp.stockRvf.videoClosed(cam, client, message)
        renderStockRvf(NxApp.stockRvf.state.value)
    }

    private fun stopStockRvf(message: String) {
        val cam = stockRvfCamera ?: NxApp.camera ?: return
        closeStockVideo()
        NxApp.stockRvf.cancel(cam, message)
        renderStockRvf(NxApp.stockRvf.state.value)
    }

    private fun stockFocus() {
        val client = stockRvfClient ?: return
        if (stockActionJob?.isActive == true || shooting) return
        b.btnStockFocus.isEnabled = false
        stockActionJob = lifecycleScope.launch {
            try {
                client.focus()
                if (stockRvfClient === client) toast("相机已返回对焦响应")
            } catch (e: CancellationException) { throw e }
            catch (e: Exception) { if (stockRvfClient === client) toast("对焦失败：${e.message}") }
            finally { if (stockRvfClient === client) b.btnStockFocus.isEnabled = true }
        }
    }

    private fun stockShot() {
        val client = stockRvfClient ?: return
        val cam = stockRvfCamera ?: return
        if (NxApp.stockRvf.clientFor(cam) !== client) return
        if (shooting || stockActionJob?.isActive == true) return
        if ("Shot" !in stockRvfSession?.supportedActions.orEmpty()) {
            toast("相机未提供原厂拍摄接口"); return
        }
        shooting = true
        val token = Any().also { stockShotToken = it }
        updateCaptureControls()
        b.btnShutter.text = "正在拍摄…"
        stockVideo.setCaptureInProgress(true)
        stockActionJob = lifecycleScope.launch {
            try {
                val result = NxApp.stockRvf.shot(cam, client)
                if (stockRvfClient === client) {
                    toast("相机已返回拍摄响应")
                    NxApp.log("原厂拍摄响应，照片地址：${result.photoUrl ?: "未提供"}")
                    osdWake.trySend(Unit)
                }
            } catch (e: CancellationException) { throw e }
            catch (e: Exception) {
                NxApp.log("原厂 Shot 未完成：${e.message}")
                if (stockRvfClient === client) {
                    val message = if (e is StockRvfClient.ProtocolException && e.faultCode != null)
                        e.message ?: "相机拒绝拍摄"
                    else "拍摄结果未确认，请检查相机回放后再试"
                    toast(message)
                }
            }
            finally {
                if (stockShotToken === token) {
                    stockShotToken = null
                    stockVideo.setCaptureInProgress(false)
                    shooting = false
                    b.btnShutter.setText(R.string.shutter)
                    updateCaptureControls()
                }
            }
        }
    }

    private fun openBodySettings() {
        if (!allowModInput()) return
        releaseHeldInputs()
        NxApp.camera?.let { camera ->
            ExposureSettingsDialog(this, camera) { sendKey("ISO", stockIsoKey) }
                .show(ExposureSettingsDialog.Section.CONTROLS)
        }
    }

    /** 两个同尺寸兄弟 View；不修改布局资源，不遮挡现有预览按钮。 */
    private fun buildOsdControls() {
        val previewContainer = b.liveView.parent as FrameLayout
        osdView = OsdView(this).apply {
            visibility = View.INVISIBLE
            layoutParams = FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.MATCH_PARENT,
            )
        }
        previewContainer.addView(osdView, previewContainer.indexOfChild(b.liveView) + 1)
        osdSwitch = SwitchCompat(this).apply {
            text = "屏幕"
            textSize = 12f
            contentDescription = "把相机界面叠加在实时取景上"
            setTextColor(ContextCompat.getColor(this@RemoteActivity, R.color.nx_on_surface))
            setPadding(dp(8), 0, 0, 0)
        }
        osdNavigation = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        val keys = listOf(KeyMap.UP, KeyMap.DOWN, KeyMap.LEFT, KeyMap.RIGHT,
            KeyMap.OK, KeyMap.MENU, KeyMap.FN)
        if (!nx300Body) {
            val definitions = keys.map { key -> KeyMap.GROUP_NAV.first { it.keysym == key } } +
                KeyMap.KeyDef("返回", backKey)
            fillRows(osdNavigation, definitions, 4)
        }

        val feedbackRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = android.view.Gravity.CENTER_VERTICAL
            setPadding(dp(4), dp(6), dp(4), dp(6))
        }
        osdProgress = ProgressBar(this).apply {
            isIndeterminate = true
            visibility = View.INVISIBLE
        }
        osdFeedback = TextView(this).apply {
            setTextColor(ContextCompat.getColor(this@RemoteActivity, R.color.nx_on_surface))
            textSize = 12f
            setPadding(dp(8), 0, 0, 0)
        }
        feedbackRow.addView(osdProgress, LinearLayout.LayoutParams(dp(20), dp(20)))
        feedbackRow.addView(osdFeedback, LinearLayout.LayoutParams(0,
            ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
        osdNavigation.addView(feedbackRow)
        markShootingButton = android.widget.Button(this).apply {
            text = "标记当前为拍摄界面"
            isAllCaps = false
            textSize = 12f
            setOnClickListener { markShootingReference() }
        }
        applyKeyButtonLook(markShootingButton,
            ContextCompat.getColor(this, R.color.nx_outline_variant), R.color.nx_on_surface)
        osdNavigation.addView(markShootingButton, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
        b.previewTools.addView(osdSwitch, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT, dp(44)))
        b.advancedControls.addView(osdNavigation, 0, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT))
        osdSwitch.setOnCheckedChangeListener { _, checked ->
            if (!updatingOsdSwitch) {
                // 关 OSD 后保留取景；「停止取景」停止两路。
                val live = profile.sensorLiveview || profile.hasModLiveview
                selectPreview(if (checked) PreviewMode.OVERLAY else if (live) PreviewMode.LIVE else PreviewMode.OFF)
            }
        }
        updatePreviewUi()
    }

    private fun toggleMonitor() {
        releaseHeldInputs()
        monitorExpanded = !monitorExpanded
        b.controlScroll.visibility = if (monitorExpanded) View.GONE else View.VISIBLE
        b.previewTools.visibility = if (monitorExpanded) View.GONE else View.VISIBLE
        b.previewFrame.expanded = monitorExpanded
        b.toolbar.subtitle = if (monitorExpanded) "菜单中可触发快门" else null
    }

    private fun toggleLive() {
        if (stockRvfClient != null && stockRvfSession == null) return
        if (stockRvfSession != null) {
            if (stockVideoStarted) {
                invalidateStockVideo("原厂取景已停止，请重新连接原厂遥控")
            } else {
                stockVideoRequested = true
                startStockVideo()
            }
            updatePreviewUi()
            return
        }
        if (profile.screenOnly) {
            selectPreview(if (previewMode == PreviewMode.OFF) PreviewMode.OVERLAY else PreviewMode.OFF)
            return
        }
        if (previewMode == PreviewMode.OVERLAY && !b.liveView.isRunning) {
            // 只重启失败的底图，不能因此重置正常 OSD 的画布和哈希。
            liveStatusText = "取景重试中…"
            configureLiveView()
            b.liveView.start()
            updatePreviewUi()
            renderPreviewStatus()
            return
        }
        selectPreview(if (previewMode == PreviewMode.OFF) PreviewMode.LIVE else PreviewMode.OFF)
    }

    private fun configureLiveView() {
        val overlay = previewMode == PreviewMode.OVERLAY
        b.liveView.lowQuality = lowQuality
        b.liveView.minFrameIntervalMs = when {
            !overlay -> 40L
            pendingInput != null -> LIVE_INPUT_INTERVAL_MS
            else -> LIVE_OVERLAY_INTERVAL_MS
        }
    }

    private fun updatePreviewUi() {
        if (!::osdView.isInitialized) return
        val overlay = previewMode == PreviewMode.OVERLAY
        updatingOsdSwitch = true
        try {
            osdSwitch.isChecked = overlay
        } finally {
            updatingOsdSwitch = false
        }
        osdView.visibility = if (overlay) View.VISIBLE else View.INVISIBLE
        b.liveView.visibility = View.VISIBLE
        osdNavigation.visibility = if (overlay) View.VISIBLE else View.GONE
        osdSwitch.isEnabled = profile.screenMirroring && !changingPreview && stockRvfClient == null
        b.btnLive.isEnabled = !changingPreview && (stockRvfClient == null || stockRvfSession != null)
        listOf(b.btnPlayback, b.btnSilentToggle).forEach { it.isEnabled = stockRvfClient == null }
        if (stockRvfClient != null) b.btnBulb.isEnabled = false
        b.btnQuality.isEnabled = (profile.sensorLiveview || profile.hasModLiveview) && !changingPreview
        b.btnQuality.visibility = if (profile.sensorLiveview || profile.hasModLiveview) View.VISIBLE else View.GONE
        b.btnLive.visibility = if (profile.screenOnly) View.GONE else View.VISIBLE
        osdSwitch.contentDescription = if (profile.screenOnly) "显示相机屏幕镜像" else "把相机界面叠加在实时取景上"
        b.btnQuality.setText(if (lowQuality) R.string.quality_lq else R.string.quality_hq)
        b.btnLive.setText(if (previewMode != PreviewMode.OFF && b.liveView.isRunning)
            R.string.liveview_stop else R.string.liveview_start)
        if (profile.screenOnly) {
            b.btnLive.text = if (overlay) "停止屏幕镜像" else "开启屏幕镜像"
        } else if (overlay && !b.liveView.isRunning && !changingPreview) b.btnLive.text = "重试取景"
        if (stockRvfSession != null) {
            b.btnLive.visibility = View.VISIBLE
            b.btnLive.text = if (stockVideoStarted) "停止取景" else "开启取景"
            b.btnQuality.visibility = View.VISIBLE
            b.btnQuality.isEnabled = stockRvfSession?.highQualityUrl != null && stockRvfSession?.lowQualityUrl != null
            osdSwitch.visibility = View.GONE
        } else osdSwitch.visibility = View.VISIBLE
    }

    private fun renderPreviewStatus() {
        if (!::osdView.isInitialized) return
        b.liveStatus.visibility = View.VISIBLE
        val base = when {
            stockRvfSession != null && ::stockVideo.isInitialized && stockVideo.visibility == View.VISIBLE -> stockVideoStatus
            profile.screenOnly && previewMode == PreviewMode.OFF && previewNotice == null -> "屏幕镜像未开启"
            profile.screenOnly && previewMode == PreviewMode.OVERLAY -> screenSourceText
            previewMode == PreviewMode.OVERLAY -> buildString {
                append(liveStatusText)
                if (!overlayGeometryOk) {
                    append("\n取景比例与相机屏幕不一致，叠加暂不可用")
                }
                previewNotice?.let { append('\n').append(it) }
            }
            previewNotice != null -> "$liveStatusText\n$previewNotice"
            else -> liveStatusText
        }
        b.liveStatus.text = videoSourceNotice?.let { "$base\n$it" } ?: base
        b.liveStatus.contentDescription = "${b.liveStatus.text}；OSD $osdStatusText"
    }

    /** 只等待本路旧请求；LIVE ⇄ OVERLAY 不停止正常的取景流。 */
    private fun selectPreview(target: PreviewMode) {
        if (target != PreviewMode.OFF && stockRvfClient != null) return
        val generation = ++previewGeneration
        previewSwitchJob?.cancel()
        val previousOsd = osdJob
        previousOsd?.cancel()
        screenSourceJob?.cancel()
        if (target != PreviewMode.OVERLAY) releaseScreenTouch(cancelled = true)
        feedbackTicker?.cancel()
        previewMode = target
        previewNotice = null
        changingPreview = true
        resetUiTracking()
        configureLiveView()
        if (target == PreviewMode.OFF) b.liveView.stop()
        updatePreviewUi()
        previewSwitchJob = lifecycleScope.launch {
            try {
                if (target == PreviewMode.OFF) {
                    b.liveView.stopAndJoin()
                } else if (profile.sensorLiveview || profile.hasModLiveview) {
                    // Start the base image before waiting for a previous OSD request.
                    // Otherwise OSD is already visible while the video stream has not
                    // even been opened yet, which looks exactly like a black viewfinder.
                    coroutineContext.ensureActive()
                    if (generation != previewGeneration) return@launch
                    if (!b.liveView.isRunning) liveStatusText = "取景启动中…"
                    b.liveView.start() // 正在运行时直接返回，内部保证旧取景请求先退出。
                }
                previousOsd?.join()
                coroutineContext.ensureActive()
                if (generation != previewGeneration) return@launch
                if (osdJob === previousOsd) osdJob = null
                when (target) {
                    PreviewMode.OVERLAY -> {
                        val cam = NxApp.camera ?: error("相机未连接")
                        osdView.reset()
                        osdStatusText = "等待首帧"
                        startOsdLoop(cam, generation)
                        if (cam.profile.screenOnly) startScreenSourceLoop(cam, generation)
                        feedbackTicker = lifecycleScope.launch {
                            while (isActive && generation == previewGeneration) {
                                refreshOsdFeedback()
                                delay(100L)
                            }
                        }
                    }
                    PreviewMode.LIVE -> Unit
                    PreviewMode.OFF -> liveStatusText = getString(R.string.liveview_stopped_hint)
                }
            } catch (e: CancellationException) {
                throw e
            } catch (t: Throwable) {
                if (generation == previewGeneration) failOsd(t)
            } finally {
                if (generation == previewGeneration) {
                    changingPreview = false
                    updatePreviewUi()
                    renderPreviewStatus()
                }
            }
        }
    }

    private fun startOsdLoop(cam: NxCamera, generation: Int) {
        // MJPEG 底图已含视频层；OSD 必须请求纯叠层，否则视频会被合成两次。
        val pureOverlay = cam.profile.hasModLiveview && cam.profile.osdOverlay
        if (cam.profile.hasModLiveview && !pureOverlay) {
            osdStatusText = "当前服务不支持纯 OSD 叠层"
            return
        }
        osdJob = lifecycleScope.launch {
            var failures = 0
            try {
                // 底层 liveview 循环本身负责激活出流，不再额外发第三路预热请求。
                while (isActive && generation == previewGeneration) {
                    check(NxApp.camera === cam) { "相机连接已改变，请重新开启相机屏幕" }
                    val started = SystemClock.elapsedRealtime()
                    val requestInputSequence = inputSequence
                    val requestedAfterKeys = activeInputs.isEmpty()
                    val hashs = osdView.hashsParam()
                    osdRequestStartedAt = started
                    val raw = try {
                        withContext(Dispatchers.IO) { cam.osd(hashs, overlay = pureOverlay) }
                    } catch (e: CancellationException) {
                        throw e
                    } catch (e: IOException) {
                        failures++
                        if (failures >= 6) throw e
                        osdStatusText = "请求重试 $failures/6，保留上一帧"
                        renderPreviewStatus()
                        NxApp.log("OSD 请求重试 $failures/6：${e.message}")
                        delay(500L)
                        continue
                    } finally {
                        osdRequestStartedAt = null
                    }
                    coroutineContext.ensureActive()
                    if (generation != previewGeneration) return@launch
                    check(NxApp.camera === cam) { "相机连接已改变，请重新开启相机屏幕" }
                    val requestMs = SystemClock.elapsedRealtime() - started
                    failures = 0
                    if (raw.isEmpty()) {
                        osdStatusText = "暂不可用，等待相机出流"
                        renderPreviewStatus()
                        // 0 字节 != 合法的 12 字节零块帧；两者都不清空画布/哈希。
                        waitForOsdPoll(started, unavailable = true)
                        continue
                    }
                    val prepared = withContext(Dispatchers.Default) {
                        OsdView.prepareFrame(OsdView.parseResponse(raw, cam.profile.geometry),
                            cam.profile.geometry,
                            blackKey = !cam.profile.screenOnly && !pureOverlay,
                            serverAlpha = pureOverlay)
                    }
                    val prepMs = SystemClock.elapsedRealtime() - started - requestMs
                    val submitStart = SystemClock.elapsedRealtime()
                    osdView.submitPrepared(prepared)
                    val submitMs = SystemClock.elapsedRealtime() - submitStart
                    val count = prepared.changedBlockCount
                    if (pureOverlay && osdView.lastFrameFullyOpaque && b.liveView.hasFrame &&
                        previewNotice == null) {
                        previewNotice = "相机屏幕层整帧不透明，可能遮住实时画面；如取景全黑请关闭“屏幕”叠层"
                    }
                    // ★ 诊断用：把三段耗时都显示出来，定位 App 侧瓶颈。
                    //   net = HTTP 往返（相机端实测中位约 200ms）
                    //   prep = 键控 + 块拷贝（在 Dispatchers.Default）
                    //   submit = 主线程合成 + 失效
                    //   若 net+prep+submit 远小于实际帧间隔，说明瓶颈在渲染合成而非这些阶段。
                    osdStatusText = if (count == 0) "无变化 · net ${requestMs}ms prep ${prepMs}ms sub ${submitMs}ms"
                        else "更新 $count 块 · net ${requestMs}ms prep ${prepMs}ms sub ${submitMs}ms"
                    // 诊断用，放在状态串里不是给用户看的重点；详见 renderPreviewStatus 的拼装。
                    observeOsdFrame(count, requestInputSequence, requestedAfterKeys)
                    renderPreviewStatus()
                    refreshOsdFeedback()
                    waitForOsdPoll(started)
                }
            } catch (e: CancellationException) {
                throw e
            } catch (t: Throwable) {
                if (generation == previewGeneration) failOsd(t)
            }
        }
    }

    private fun startScreenSourceLoop(cam: NxCamera, generation: Int) {
        screenSourceText = "正在检查画面来源…"
        screenSourceJob = lifecycleScope.launch {
            while (isActive && generation == previewGeneration && NxApp.camera === cam) {
                val source = try {
                    withContext(Dispatchers.IO) { cam.screenVideoSource() }
                } catch (e: CancellationException) {
                    throw e
                } catch (_: Exception) {
                    null
                }
                if (generation != previewGeneration || NxApp.camera !== cam) return@launch
                screenSourceText = when (source) {
                    "none" -> "仅界面叠层 · 实时取景未接入"
                    "stock-lcd-observer" -> "检测到 LCD 采集记录 · 画面完整性待核验"
                    "laboratory-lcd-backend" -> "测试画面源 · 非真实取景"
                    else -> "屏幕镜像 · 画面来源未知"
                }
                renderPreviewStatus()
                delay(5_000L)
            }
        }
    }

    /** 输入只唤醒延时，不取消 HTTP；按请求起点节流，慢帧不会再额外加 200ms。 */
    private suspend fun waitForOsdPoll(started: Long, unavailable: Boolean = false) {
        while (true) {
            val now = SystemClock.elapsedRealtime()
            // NX300M 的整屏与视频共用 OSD 通道：MJPEG 模式只是把视频层
            // 移出 OSD，菜单仍要按整屏刷新节奏跟踪。
            val screenLike = profile.screenOnly || profile.hasModLiveview
            val interval = if (!unavailable && screenLike) SCREEN_INTERVAL_MS
                else if (!unavailable && (pendingInput != null || now < burstUntil))
                OSD_ACTIVE_INTERVAL_MS else OSD_IDLE_INTERVAL_MS
            val wait = interval - (now - started)
            if (wait <= 0L) return
            withTimeoutOrNull(wait) { osdWake.receive() }
        }
    }

    private fun failOsd(t: Throwable) {
        NxApp.log("OSD 已停止：${t.javaClass.simpleName}: ${t.message}")
        try {
            com.nxwa.nxconnect.CrashLog.record(NxApp.ctx(), "OSD 叠加层", t)
        } catch (ignored: Throwable) {
            // 原异常已上报，日志失败不能再次导致崩溃。
        }
        feedbackTicker?.cancel()
        screenSourceJob?.cancel()
        releaseScreenTouch(cancelled = true)
        previewMode = if (b.liveView.isRunning) PreviewMode.LIVE else PreviewMode.OFF
        previewNotice = "相机屏幕已停止：${t.message ?: t.javaClass.simpleName}"
        resetUiTracking()
        configureLiveView()
        updatePreviewUi()
        renderPreviewStatus()
        toast(previewNotice ?: "相机屏幕已停止")
    }

    private fun stopPreviewForLifecycle() {
        ++previewGeneration
        previewSwitchJob?.cancel()
        osdJob?.cancel()
        screenSourceJob?.cancel()
        releaseScreenTouch(cancelled = true)
        feedbackTicker?.cancel()
        b.liveView.stop()
        previewMode = PreviewMode.OFF
        changingPreview = false
        previewNotice = null
        resetUiTracking()
        updatePreviewUi()
        liveStatusText = getString(R.string.liveview_stopped_hint)
        renderPreviewStatus()
    }

    private fun resetUiTracking() {
        pendingInput = null
        activeInputs.clear()
        cameraUi = CameraUi.UNKNOWN
        menuDepth = null
        stateBasis = "未识别"
        shootingReference = null
        inputFeedback = "首帧可能需要约 0.6–0.8 秒"
        burstUntil = 0L
        osdRequestStartedAt = null
        while (osdWake.tryReceive().isSuccess) { /* 丢弃上一会话的唤醒事件。 */ }
    }

    /** 只观察现有发送过程，不加锁、不等待、不改变 sendKey/holdKey 的调用顺序。 */
    private fun beginUiInput(label: String, keysym: String): PendingInput? {
        if (previewMode != PreviewMode.OVERLAY) return null
        val now = SystemClock.elapsedRealtime()
        val overlapping = activeInputs.isNotEmpty()
        val input = PendingInput(++inputSequence, previewGeneration, label, now,
            ambiguous = overlapping)
        activeInputs.add(input.id)
        pendingInput = input
        when (keysym) {
            // 已验证 Menu 会打开菜单，但没有验证它总会回到某个固定层级。
            KeyMap.MENU -> { cameraUi = CameraUi.MENU; menuDepth = null }
            KeyMap.FN -> { cameraUi = CameraUi.PANEL; menuDepth = null }
            KeyMap.OK -> {
                // OK 可能进入子菜单，也可能只应用数值；不能盲目 depth++。
                if (cameraUi != CameraUi.MENU) cameraUi = CameraUi.UNKNOWN
                menuDepth = null
            }
            backKey, KeyMap.PB -> { cameraUi = CameraUi.UNKNOWN; menuDepth = null }
            KeyMap.UP, KeyMap.DOWN, KeyMap.LEFT, KeyMap.RIGHT -> {
                // 拍摄界面上的方向键也可能打开功能面板，不能沿用“拍摄”判断。
                if (cameraUi == CameraUi.SHOOTING) {
                    cameraUi = CameraUi.UNKNOWN
                    menuDepth = null
                }
            }
            else -> { cameraUi = CameraUi.UNKNOWN; menuDepth = null }
        }
        if (overlapping) { cameraUi = CameraUi.UNKNOWN; menuDepth = null }
        stateBasis = "按键推测，待画面"
        burstUntil = now + INPUT_OBSERVE_WINDOW_MS
        osdWake.trySend(Unit)
        configureLiveView()
        refreshOsdFeedback()
        return input
    }

    private fun finishUiInput(input: PendingInput?, succeeded: Boolean) {
        if (input == null || input.generation != previewGeneration ||
            previewMode != PreviewMode.OVERLAY) return
        activeInputs.remove(input.id)
        val pending = pendingInput
        if (pending == null || pending.id != input.id) {
            // 并行按键返回顺序不可靠，不能据此拼出菜单层级。
            pending?.ambiguous = true
            cameraUi = CameraUi.UNKNOWN
            menuDepth = null
            stateBasis = "有重叠按键，层级未知"
        } else if (!succeeded) {
            pendingInput = null
            cameraUi = CameraUi.UNKNOWN
            menuDepth = null
            stateBasis = "按键请求失败，结果未知"
            inputFeedback = "“${input.label}”请求失败，未自动重发"
        } else {
            // 只表示现有 HTTP 调用已返回，绝不是相机已执行的确认。
            pending.acknowledgedAt = SystemClock.elapsedRealtime()
            pending.ambiguous = pending.ambiguous || activeInputs.isNotEmpty()
        }
        burstUntil = SystemClock.elapsedRealtime() + INPUT_OBSERVE_WINDOW_MS
        osdWake.trySend(Unit)
        configureLiveView()
        refreshOsdFeedback()
    }

    private fun observeOsdFrame(changed: Int, requestSequence: Long, requestedAfterKeys: Boolean) {
        val current = requestedAfterKeys && activeInputs.isEmpty() && requestSequence == inputSequence
        val pending = pendingInput
        if (pending != null && current && pending.acknowledgedAt != null && changed > 0) {
            pendingInput = null
            inputFeedback = "已收到“${pending.label}”后的变化画面（$changed 块），请核对结果"
            stateBasis = "按键推测；后续画面已更新"
            if (pending.ambiguous) {
                cameraUi = CameraUi.UNKNOWN
                menuDepth = null
                stateBasis = "有重叠按键，层级未知"
            }
        } else if (pending == null && changed >= 54) {
            // 半屏只是“可能换页”的启发式；外部操作/参数变化也会大量重绘。
            cameraUi = CameraUi.UNKNOWN
            menuDepth = null
            stateBasis = "画面大幅变化，需重新识别"
        }
        // 唯一自动恢复：与用户刚才标记的完整拍摄画面服务端哈希逐项一致。
        // 不生成图像哈希，不把全黑帧、块数或 OK 次数当作页面分类器。
        if (current && pendingInput == null && changed > 0 &&
            osdView.hasCompleteFrame && osdView.hasVisibleContent &&
            shootingReference != null && osdView.hashsParam() == shootingReference) {
            cameraUi = CameraUi.SHOOTING
            menuDepth = 0
            stateBasis = "与手动参考一致"
        }
        configureLiveView()
    }

    private fun markShootingReference() {
        if (previewMode != PreviewMode.OVERLAY || pendingInput != null ||
            activeInputs.isNotEmpty() || !overlayGeometryOk ||
            !osdView.hasCompleteFrame || !osdView.hasVisibleContent) return
        shootingReference = osdView.hashsParam()
        cameraUi = CameraUi.SHOOTING
        menuDepth = 0
        stateBasis = "手动标记"
        inputFeedback = "已记住当前拍摄画面；参数变化后可能需要重新标记"
        refreshOsdFeedback()
    }

    private fun refreshOsdFeedback() {
        if (previewMode != PreviewMode.OVERLAY || !::osdFeedback.isInitialized) return
        val now = SystemClock.elapsedRealtime()
        val pending = pendingInput
        if (pending != null) {
            val elapsed = String.format(java.util.Locale.US, "%.1f", (now - pending.startedAt) / 1000.0)
            val acknowledged = pending.acknowledgedAt
            if (acknowledged != null && now - acknowledged >= INPUT_OBSERVE_WINDOW_MS) {
                pendingInput = null
                cameraUi = CameraUi.UNKNOWN
                menuDepth = null
                stateBasis = "操作结果未确认"
                inputFeedback = "“${pending.label}”后尚未观察到变化；没有自动重发"
                configureLiveView()
            } else {
                inputFeedback = if (acknowledged == null) "正在发送“${pending.label}” · ${elapsed}s"
                    else "等待“${pending.label}”后的画面 · ${elapsed}s"
            }
        }
        val state = when (cameraUi) {
            CameraUi.SHOOTING -> "拍摄界面"
            CameraUi.MENU -> menuDepth?.let { "菜单第 $it 层（估计）" } ?: "菜单（估计），层级未知"
            CameraUi.PANEL -> "参数面板（估计）"
            CameraUi.UNKNOWN -> "当前界面 / 层级未知"
        }
        val inFlight = osdRequestStartedAt
        val loading = pendingInput != null || !osdView.hasCompleteFrame ||
            (inFlight != null && now - inFlight >= 200L)
        osdProgress.visibility = if (loading) View.VISIBLE else View.INVISIBLE
        val visibleFeedback = if (profile.screenOnly && inputFeedback.startsWith("首帧可能")) "" else inputFeedback
        val feedback = listOf("$state · $stateBasis", visibleFeedback).filter { it.isNotBlank() }.joinToString("\n")
        if (osdFeedback.text.toString() != feedback) osdFeedback.text = feedback
        markShootingButton.isEnabled = pendingInput == null && activeInputs.isEmpty() &&
            overlayGeometryOk && osdView.hasCompleteFrame && osdView.hasVisibleContent
    }

    /**
     * 触发一次拍摄。
     *
     * 真机实测（2026-10-14，NX500/1.12，脚本化逐种时序验证）：
     *
     * | 时序 | 结果 |
     * |---|---|
     * | 仅 S2 单击 | 没反应 |
     * | S1 短按并松手 → S2 | 没反应 |
     * | **S1 按住不放 + S2 单击** | **✅ 拍到** |
     * | 仅 S2 按下 200ms | 没反应 |
     * | S1 长按 1 秒松手 → S2 | 没反应 |
     *
     * ★ 关键：**S1 必须与 S2 重叠**。这是机械快门两段行程的物理语义——
     *   手指同时压着半按和全按两段；一旦松开 S1，相机就退回待机，随后的 S2 无效。
     *   第一版"松 S1 再发 S2"因此只会对焦，这正是用户实测到的现象。
     *
     * 另注：相机一次拍摄会写 **2 个文件**（`SAM_xxxx.JPG` + `SAM_xxxx.SRW`），
     * 所以"文件数 +2"就是单张，不是连拍。
     *
     * @param silent 先设静音（电子）快门类型
     * @param skipAf true 时跳过 S1（实测相机会因缺少半按而对不上焦，仅作备用）
     */
    private fun fireShutter(silent: Boolean, skipAf: Boolean = false) {
        if (nx300Body) {
            if (stockRvfSession != null) { stockShot(); return }
            if (stockRvfClient != null || stockPairingJob?.isActive == true) {
                toast("原厂遥控正在连接，请稍候"); return
            }
            fireModShutter(silent, skipAf)
            return
        }
        if (stockRvfSession != null) { stockShot(); return }
        if (NxApp.stockRvf.clientFor(NxApp.camera) != null || stockPairingJob?.isActive == true) {
            toast("请先在相机上确认遥控连接"); return
        }
        fireModShutter(silent, skipAf)
    }

    /** MOD 路径：S1 半按保持 + S2 单击 + 松 S1，全程走 /api/v1/input/inject。 */
    private fun fireModShutter(silent: Boolean, skipAf: Boolean) {
        if (!profile.keyInput) { toast("当前连接未提供拍摄按键"); return }
        if (bulbRunning) { toast("B 门曝光中，请先结束曝光"); return }
        if (heldTouches.isNotEmpty() || activeInputs.isNotEmpty() || pendingScreenGestures.isNotEmpty()) {
            toast("请先松开屏幕和机身按键"); return
        }
        if (shooting) {
            NxApp.log("上一次拍摄还在进行，忽略本次点击（避免变成连拍）")
            return
        }
        shooting = true
        b.btnShutter.isEnabled = false
        b.btnShutter.text = "正在触发快门…"
        b.btnShutter.performHapticFeedback(android.view.HapticFeedbackConstants.VIRTUAL_KEY)
        lifecycleScope.launch {
            val cam = NxApp.camera ?: run { shooting = false; b.btnShutter.isEnabled = true; b.btnShutter.setText(R.string.shutter); return@launch }
            try {
                // 1) 设快门类型（仅 NX500 有意义）
                try {
                    if (cam.profile.silentShutter) withContext(Dispatchers.IO) { cam.shutter(silent = silent) }
                } catch (e: Exception) {
                    NxApp.log("设置快门类型失败（继续拍摄）：${e.message}")
                }

                withContext(Dispatchers.IO) {
                    // 2) 半按：按下后**保持不放**
                    if (!skipAf) {
                        cam.keyDown(KeyMap.S1)
                        delay(AF_PRESS_WAIT_MS)
                    }

                    // 3) 在半按保持状态下触发全按（单次点击语义，不要按太久，
                    //    否则会被相机当成连续全按 → 连拍）
                    cam.sendKey(KeyMap.S2)
                    delay(SHUTTER_WAIT_MS)

                    // 半按在 finally 中释放，网络失败或页面关闭也执行。
                }

                NxApp.log(
                    "拍摄按键已发送：S1按住→S2单击→松S1" + if (silent) "（静音快门类型）" else "",
                )
                toast(if (nx300Body) "已发送拍摄按键，请在相机确认结果" else "已发送拍摄按键")
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                toast(if (nx300Body) "拍摄结果未确认，请先检查相机回放" else "拍摄失败：${e.message}")
                NxApp.log("拍摄失败：${e.message}")
            } finally {
                withContext(kotlinx.coroutines.NonCancellable + Dispatchers.IO) {
                    if (!skipAf) try { cam.keyUp(KeyMap.S1) } catch (e: Exception) { NxApp.log("释放半按失败：${e.message}") }
                }
                shooting = false
                b.btnShutter.setText(R.string.shutter)
                updateCaptureControls()
            }
        }
    }

    private fun sendKey(label: String, keysym: String) {
        if (!allowModInput(keysym)) return
        lifecycleScope.launch {
            val cam = NxApp.camera ?: return@launch
            val input = beginUiInput(label, keysym)
            try {
                withContext(Dispatchers.IO) { cam.sendKey(keysym) }
                finishUiInput(input, succeeded = true)
                NxApp.log("按键 $label → $keysym")
            } catch (e: CancellationException) {
                finishUiInput(input, succeeded = false)
                throw e
            } catch (e: Exception) {
                finishUiInput(input, succeeded = false)
                toast("按键失败：${e.message}")
            }
        }
    }

    // ==================== A/B/C 组按键面板 ====================

    /**
     * 按键面板的三个网格。
     *
     * 为什么不走 `b.xxx`：面板是用 `<include layout="@layout/view_remote_keys">` 嵌进来的，
     * 而 ViewBinding 对 include **不会**把子布局里的 id 展开进父绑定
     * （实测父绑定里根本没有 keyPanel/grid* 字段）。所以这里自己 findViewById 一次，
     * 用 lazy 缓存住。
     */
    private val gridExposure: LinearLayout by lazy { findViewById(R.id.gridExposure) }
    private val gridMode: LinearLayout by lazy { findViewById(R.id.gridMode) }
    private val gridNav: LinearLayout by lazy { findViewById(R.id.gridNav) }

    private fun toggleKeyPanel() {
        val show = !extraKeysExpanded
        if (!show) releaseHeldInputs()
        extraKeysExpanded = show
        listOf(R.id.keyBodyTitle, R.id.gridExposure, R.id.keyModeTitle,
            R.id.gridMode, R.id.keyHoldHint).forEach { id ->
            findViewById<View>(id).visibility = if (show) View.VISIBLE else View.GONE
        }
        b.btnKeysToggle.text = if (show) "收起按键" else "更多按键"
    }

    /** 生成三组按键。布局在 view_remote_keys.xml，按钮在这里动态建（要支持按住语义）。 */
    private fun buildKeyPanel() {
        if (nx300Body) {
            findViewById<TextView>(R.id.keyNavTitle).text = "机背按键"
            findViewById<TextView>(R.id.keyBodyTitle).text = "机身按键与拨轮"
            findViewById<TextView>(R.id.keyModeTitle).text = "模式拨盘"
            findViewById<TextView>(R.id.keyHoldHint).text =
                "方向键在拍摄界面打开对应功能，在菜单中移动选项。曝光补偿与半按对焦按住生效，松手释放。"
            // Place the frequently used body keys in the unused D-pad corners.
            // All definitions keep their existing keysym and hold semantics.
            val navKeys = KeyMap.NX300_DPAD.toMutableList()
            val cornerKeys = listOf(KeyMap.MENU, KeyMap.FN, KeyMap.EV_NX500, KeyMap.S1)
            listOf(0, 2, 6, 8).zip(cornerKeys).forEach { (position, key) ->
                navKeys[position] = KeyMap.NX300_BODY.first { it.keysym == key }
            }
            fillRows(gridNav, navKeys, columns = 3)
            fillRows(gridExposure, KeyMap.NX300_BODY.filter {
                it.keysym != KeyMap.PB && it.keysym !in cornerKeys
            }, columns = 2)
            val dialRows = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
            fillRows(dialRows, KeyMap.NX300_DIALS, columns = 2)
            gridExposure.addView(dialRows)
            fillRows(gridMode, KeyMap.NX300_MODES, columns = 4)
        } else {
            fillRows(gridExposure, KeyMap.GROUP_EXPOSURE, columns = 2)
            fillRows(gridMode, KeyMap.GROUP_MODE, columns = 3)
            fillRows(gridNav, KeyMap.GROUP_NAV, columns = 4)
        }
        listOf(R.id.keyBodyTitle, R.id.gridExposure, R.id.keyModeTitle,
            R.id.gridMode, R.id.keyHoldHint).forEach { id ->
            findViewById<View>(id).visibility = View.GONE
        }
    }

    /**
     * 按固定列数把按键铺成多行。
     *
     * ★ 这里**故意不用 GridLayout**：它的 `weight` 语义与 LinearLayout 不同
     *   （LinearLayout 的 weight 会先给 0 宽的子视图分配宽度，GridLayout 是按剩余空间比例分），
     *   配合 `width = 0` 的子视图会让按钮宽度塌成 0 —— 表现出来就是"分组标题在、按钮全不见"。
     *   改成手写「每行一个水平 LinearLayout + 子按钮 weight=1」，行为完全可预测。
     *
     * @param columns 每行放几个
     */
    private fun fillRows(container: LinearLayout, defs: List<KeyMap.KeyDef?>, columns: Int) {
        container.removeAllViews()
        if (columns <= 0) return
        val gap = dp(4)

        defs.chunked(columns).forEach { rowDefs ->
            val row = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                layoutParams = LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                )
            }
            rowDefs.forEach { def ->
                val btn = def?.let { buildKeyButton(it) } ?: View(this)
                val lp = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
                lp.setMargins(gap, gap, gap, gap)
                btn.layoutParams = lp
                row.addView(btn)
            }
            // 补齐空位，保证最后一行不足时按钮宽度与其他行一致
            repeat(columns - rowDefs.size) {
                row.addView(View(this).apply {
                    layoutParams = LinearLayout.LayoutParams(0, 1, 1f)
                })
            }
            container.addView(row)
        }
    }

    private fun buildKeyButton(def: KeyMap.KeyDef): android.widget.Button {
        // 「按住生效」的键：主色描边 + 主色文字（主色本身够亮，对比度没问题）
        // 其余键：弱描边 + 亮色文字。两者一眼能区分操作方式。
        val isHold = def.hold
        val stroke = ContextCompat.getColor(
            this,
            if (isHold) R.color.nx_primary else R.color.nx_outline_variant,
        )
        val btn = android.widget.Button(this)
        btn.text = def.label
        btn.contentDescription = def.label + if (def.hold) "，按住生效，松手释放" else ""
        btn.isEnabled = profile.keyInput
        btn.isAllCaps = false
        btn.setTextSize(android.util.TypedValue.COMPLEX_UNIT_SP, 13f)
        btn.typeface = android.graphics.Typeface.DEFAULT
        btn.setPadding(dp(4), dp(6), dp(4), dp(6))
        btn.minimumWidth = 0
        btn.minimumHeight = dp(44)
        btn.stateListAnimator = null
        btn.elevation = 0f
        btn.maxLines = 2
        btn.ellipsize = android.text.TextUtils.TruncateAt.END
        applyKeyButtonLook(btn, stroke, if (isHold) R.color.nx_primary else R.color.nx_on_surface)

        if (def.hold) {
            heldButtons[def.keysym] = btn
            btn.setOnClickListener {
                // Keyboard and accessibility clicks toggle a hold; direct
                // touch below retains physical press/release behavior.
                holdKey(def, down = !heldTouches.containsKey(def.keysym))
            }
            // 「按住生效」的键：按下/松开映射到 keydown/keyup，
            // 这样才和机身上"按住 EV 再转拨盘"的手感一致；单击会立刻松开，配合转盘无效。
            btn.setOnTouchListener { v, ev ->
                when (ev.actionMasked) {
                    MotionEvent.ACTION_DOWN -> {
                        v.parent.requestDisallowInterceptTouchEvent(true)
                        holdKey(def, down = true)
                        v.isPressed = true
                        true
                    }

                    MotionEvent.ACTION_UP,
                    MotionEvent.ACTION_CANCEL,
                    -> {
                        v.parent.requestDisallowInterceptTouchEvent(false)
                        holdKey(def, down = false)
                        v.isPressed = false
                        true
                    }

                    else -> false
                }
            }
        } else {
            if (!nx300Body && def.keysym == KeyMap.ISO && profile.hasBodySettings) {
                btn.text = "机身设置"
                btn.setOnClickListener {
                    val camera = NxApp.camera ?: return@setOnClickListener
                    ExposureSettingsDialog(this, camera) { sendKey(def.label, def.keysym) }
                        .show(ExposureSettingsDialog.Section.CONTROLS)
                }
            } else btn.setOnClickListener { sendKey(def.label, def.keysym) }
        }
        return btn
    }

    /**
     * 给代码里动态创建的按钮统一外观。
     *
     * ★ 必须用**状态列表**（ColorStateList）而不是单个颜色。
     *   踩过的坑：主题的 `buttonStyle` 指向 Material3 填充按钮，它的 `?attr/colorOnSurface`
     *   是**半透明**的灰（设计上配合填充底色使用）。我把它直接当文字色画在
     *   "深色底 + 仅描边"的按钮上，结果所有按键看起来都是灰的、像被禁用了。
     *   现在改成：正常态用高对比亮色，按下态变暗，禁用态才用灰。
     */
    private fun applyKeyButtonLook(btn: android.widget.Button, stroke: Int, textColorRes: Int) {
        val normal = ContextCompat.getColor(this, textColorRes)
        val pressed = ContextCompat.getColor(this, R.color.nx_text_dim)
        val disabled = ContextCompat.getColor(this, R.color.nx_text_note)
        val fill = ContextCompat.getColor(this, R.color.nx_surface_container_high)
        val fillPressed = ContextCompat.getColor(this, R.color.nx_surface_container_highest)

        btn.setTextColor(
            android.content.res.ColorStateList(
                arrayOf(
                    intArrayOf(-android.R.attr.state_enabled),   // 禁用
                    intArrayOf(android.R.attr.state_pressed),      // 按下
                    intArrayOf(),                                  // 正常
                ),
                intArrayOf(disabled, pressed, normal),
            ),
        )
        btn.background = android.graphics.drawable.StateListDrawable().apply {
            addState(
                intArrayOf(android.R.attr.state_activated),
                roundedFill(fillPressed, stroke),
            )
            addState(
                intArrayOf(android.R.attr.state_pressed),
                roundedFill(fillPressed, stroke),
            )
            addState(intArrayOf(), roundedFill(fill, stroke))
        }
    }

    private fun roundedFill(fill: Int, stroke: Int): android.graphics.drawable.GradientDrawable =
        android.graphics.drawable.GradientDrawable().apply {
            cornerRadius = dp(12).toFloat()
            setColor(fill)
            setStroke(dp(1), stroke)
        }

    /** Text actions stay compact; physical keys below retain their press/release states. */
    private fun unifyToggleRow() {
        listOf(b.btnSilentToggle, b.btnPlayback, b.btnKeysToggle).forEach { btn ->
            btn.setTextSize(android.util.TypedValue.COMPLEX_UNIT_SP, 12f)
            btn.maxLines = 1
            btn.setSingleLine(true)
            btn.ellipsize = android.text.TextUtils.TruncateAt.END
            btn.setPadding(dp(4), 0, dp(4), 0)
            btn.isAllCaps = false
        }
    }
    /** A release belongs to the camera pressed, even if the active connection changes. */
    private fun holdKey(def: KeyMap.KeyDef, down: Boolean) {
        if (down && !allowModInput(def.keysym)) return
        val command = if (down) {
            if (heldTouches.containsKey(def.keysym)) return
            HeldInput(NxApp.camera ?: return, def, true).also { heldTouches[def.keysym] = it }
        } else {
            heldTouches.remove(def.keysym)?.copy(down = false) ?: return
        }
        heldButtons[def.keysym]?.let { button ->
            button.isActivated = down
            if (!down) button.isPressed = false
            androidx.core.view.ViewCompat.setStateDescription(button, if (down) "已按住" else "已松开")
        }
        heldInputQueue.trySend(command)
    }

    private fun releaseHeldInputs() {
        heldTouches.values.toList().forEach { holdKey(it.def, false) }
    }

    private fun startHeldInputs() {
        lifecycleScope.launch {
            val possiblyHeld = linkedMapOf<Pair<NxCamera, String>, KeyMap.KeyDef>()
            try {
                // Serial delivery prevents a fast tap's keyup overtaking keydown.
                for (command in heldInputQueue) {
                    val (cam, def, down) = command
                    if (down && stockRvfClient != null) continue
                    val key = cam to def.keysym
                    if (down) possiblyHeld[key] = def
                    val input = beginUiInput("${def.label}${if (down) "按下" else "松开"}", def.keysym)
                    try {
                        withContext(Dispatchers.IO) {
                            if (down) cam.keyDown(def.keysym) else cam.keyUp(def.keysym)
                        }
                        if (!down) possiblyHeld.remove(key)
                        finishUiInput(input, succeeded = true)
                        NxApp.log("按键 ${def.label} ${if (down) "按下" else "松开"} → ${def.keysym}")
                    } catch (e: CancellationException) {
                        finishUiInput(input, succeeded = false)
                        throw e
                    } catch (e: Exception) {
                        finishUiInput(input, succeeded = false)
                        if (down) {
                            if (heldTouches[def.keysym] === command) {
                                heldButtons[def.keysym]?.let {
                                    it.isActivated = false
                                    it.isPressed = false
                                    androidx.core.view.ViewCompat.setStateDescription(it, "按下未确认")
                                }
                            }
                            // An HTTP timeout may follow a successful keydown.
                            // Best-effort release uses the captured camera.
                            val released = withContext(NonCancellable + Dispatchers.IO) {
                                runCatching { cam.keyUp(def.keysym) }.isSuccess
                            }
                            if (released) {
                                possiblyHeld.remove(key)
                                if (heldTouches[def.keysym] === command) heldTouches.remove(def.keysym)
                            }
                            toast("${def.label} 按下未确认，请重试")
                        } else toast("${def.label} 松开失败，可能仍处于按住状态")
                        NxApp.log("按键 ${def.label}失败：${e.message}")
                    }
                }
            } finally {
                withContext(NonCancellable + Dispatchers.IO) {
                    possiblyHeld.forEach { (key, def) ->
                        runCatching { key.first.keyUp(key.second) }
                            .onFailure { NxApp.log("退出遥控时释放${def.label}失败：${it.message}") }
                    }
                }
            }
        }
    }

    private fun handleScreenTouch(event: MotionEvent): Boolean {
        when (event.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                if (previewMode != PreviewMode.OVERLAY || !profile.keyInput || !osdView.hasCompleteFrame || shooting) return false
                if (!allowModInput()) return true
                val point = osdView.cameraPoint(event.x, event.y) ?: return false
                val camera = NxApp.camera ?: return false
                if (screenGesture != null) releaseScreenTouch(cancelled = true)
                if (pendingScreenGestures.size >= 2) return true
                val gesture = ScreenGesture(camera, event.getPointerId(0), point)
                screenGesture = gesture
                pendingScreenGestures.add(gesture)
                screenInputQueue.trySend(ScreenCommand.Down(gesture))
                osdView.parent?.requestDisallowInterceptTouchEvent(true)
                return true
            }
            MotionEvent.ACTION_MOVE -> {
                val gesture = screenGesture ?: return true
                val index = event.findPointerIndex(gesture.pointerId)
                if (index < 0) { releaseScreenTouch(cancelled = true); return true }
                val point = osdView.cameraPoint(event.getX(index), event.getY(index), clamp = true) ?: return true
                gesture.last = point
                gesture.pendingMove = point
                if (!gesture.moveQueued) {
                    gesture.moveQueued = true
                    screenInputQueue.trySend(ScreenCommand.Move(gesture))
                }
                return true
            }
            MotionEvent.ACTION_UP -> {
                val gesture = screenGesture ?: return true
                val index = event.findPointerIndex(gesture.pointerId)
                if (index >= 0) osdView.cameraPoint(event.getX(index), event.getY(index), clamp = true)?.let { gesture.last = it }
                releaseScreenTouch(cancelled = false)
                return true
            }
            MotionEvent.ACTION_CANCEL, MotionEvent.ACTION_POINTER_DOWN, MotionEvent.ACTION_POINTER_UP -> {
                releaseScreenTouch(cancelled = true)
                return true
            }
        }
        return screenGesture != null
    }

    private fun releaseScreenTouch(cancelled: Boolean) {
        if (cancelled) pendingScreenGestures.forEach { it.cancelled = true; it.pendingMove = null }
        val gesture = screenGesture ?: return
        screenGesture = null
        gesture.cancelled = gesture.cancelled || cancelled
        gesture.pendingMove = null
        screenInputQueue.trySend(ScreenCommand.Up(gesture, gesture.last))
        osdView.parent?.requestDisallowInterceptTouchEvent(false)
    }

    private fun startScreenInputs() {
        lifecycleScope.launch {
            var pressed: ScreenGesture? = null
            var keepAlive: Job? = null
            suspend fun release(gesture: ScreenGesture): Boolean {
                keepAlive?.cancel()
                keepAlive = null
                return withContext(NonCancellable + Dispatchers.IO) {
                    runCatching { gesture.camera.mouseUp() }
                        .onFailure { NxApp.log("释放屏幕触控失败：${it.message}") }.isSuccess
                }
            }
            try {
                for (command in screenInputQueue) {
                    when (command) {
                        is ScreenCommand.Down -> {
                            val gesture = command.gesture
                            if (gesture.cancelled || NxApp.camera !== gesture.camera || stockRvfClient != null ||
                                stockPairingJob?.isActive == true) continue
                            val previous = pressed
                            if (previous != null) {
                                if (!release(previous)) { toast("上次触控尚未松开，请检查连接"); continue }
                                pressed = null
                            }
                            try {
                                withContext(Dispatchers.IO) { gesture.camera.mouseMove(gesture.first.x, gesture.first.y) }
                                if (gesture.cancelled || NxApp.camera !== gesture.camera || stockRvfClient != null) continue
                                // A timeout may occur after the camera received the press.
                                pressed = gesture
                                withContext(Dispatchers.IO) { gesture.camera.mouseDown() }
                                if (gesture.camera.profile.keepAlive) keepAlive = launch {
                                    while (isActive && pressed === gesture && !gesture.cancelled) {
                                        delay(2_000L)
                                        if (pressed !== gesture || gesture.cancelled) break
                                        try { gesture.camera.keepAlive() }
                                        catch (e: CancellationException) { throw e }
                                        catch (e: Exception) { NxApp.log("屏幕触控保活失败：${e.message}") }
                                    }
                                }
                            } catch (e: CancellationException) {
                                throw e
                            } catch (e: Exception) {
                                if (pressed === gesture && release(gesture)) pressed = null
                                NxApp.log("屏幕触控按下未确认：${e.message}")
                                toast("触控未确认，请检查连接")
                            }
                        }
                        is ScreenCommand.Move -> {
                            val gesture = command.gesture
                            gesture.moveQueued = false
                            val point = gesture.pendingMove
                            gesture.pendingMove = null
                            if (pressed !== gesture || gesture.cancelled || point == null) continue
                            try {
                                withContext(Dispatchers.IO) { gesture.camera.mouseMove(point.x, point.y) }
                            } catch (e: CancellationException) {
                                throw e
                            } catch (e: Exception) {
                                NxApp.log("屏幕触控移动未确认：${e.message}")
                            }
                        }
                        is ScreenCommand.Up -> {
                            val gesture = command.gesture
                            if (pressed === gesture) {
                                if (!gesture.cancelled) {
                                    try {
                                        withContext(Dispatchers.IO) { gesture.camera.mouseMove(command.point.x, command.point.y) }
                                    } catch (e: CancellationException) {
                                        throw e
                                    } catch (e: Exception) {
                                        NxApp.log("屏幕触控终点未确认：${e.message}")
                                    }
                                }
                                if (release(gesture)) pressed = null
                                else toast("触控松开未确认，请检查连接")
                            }
                            pendingScreenGestures.remove(gesture)
                            osdWake.trySend(Unit)
                        }
                    }
                }
            } finally {
                pressed?.let { release(it) }
            }
        }
    }

    private fun dp(v: Int): Int = (resources.displayMetrics.density * v).toInt()

    // ==================== B 门（长时间曝光）====================

    /**
     * 启动 B 门曝光。
     *
     * 与普通快门的关键差别：**S2 要一直按住，不能点一下就松**。
     * 普通拍摄时"按住 S2 太久会被相机当成连续全按 → 连拍"，所以那时是单击；
     * 而 B 门的语义正是"全按持续期间快门保持开启"，所以这里必须保持按下。
     *
     * 时序沿用已实测可行的重叠关系（S1 与 S2 必须重叠）：
     * ```
     * keyDown(S1) → 等 450ms → keyDown(S2) → [保持，等用户点结束] → keyUp(S2) → keyUp(S1)
     * ```
     * 注意松开的顺序**先 S2 后 S1**：反过来会先退出半按、
     * 让相机在半按释放时就结束曝光，长曝光时间会不受控。
     *
     * 相机必须先选择 Bulb；NX300M 在 M 档设置快门，App 仅控制按下持续时间。
     */
    private fun startBulb() {
        if (nx300Body) { toast("原厂遥控不提供 B 门控制"); return }
        if (!allowModInput()) return
        if (bulbRunning || shooting) return
        b.advancedControls.visibility = View.VISIBLE
        bulbRunning = true
        bulbStartedAt = System.currentTimeMillis()
        b.btnShutter.isEnabled = false
        b.bulbInfo.visibility = View.VISIBLE
        lifecycleScope.launch {
            val cam = NxApp.camera ?: run { endBulbUi(); return@launch }
            // 松键绑定到真正按下快门的那条连接。
            bulbCamera = cam
            try {
                withContext(Dispatchers.IO) {
                    cam.keyDown(KeyMap.S1)
                    delay(AF_PRESS_WAIT_MS)
                    cam.keyDown(KeyMap.S2)
                }
                NxApp.log("B 门开始：S1 按住 → S2 按住（等待结束指令）")
                startBulbTicker()
                // 相机屏幕在长曝光期间没用了，关掉省电、也避免屏幕漏光。
                // 只动相机那块 LCD，手机屏幕靠 FLAG_KEEP_SCREEN_ON 保持常亮，两者不冲突。
                if (bulbLcdOff) {
                    try {
                        withContext(Dispatchers.IO) { cam.lcd(on = false) }
                        cameraLcdOffed = true
                        lcdCamera = cam
                        NxApp.log("B 门：已关闭相机屏幕")
                    } catch (e: Exception) {
                        NxApp.log("关闭相机屏幕失败（不影响曝光）：${e.message}")
                    }
                }
            } catch (e: Exception) {
                NxApp.log("B 门启动失败：${e.message}")
                toast(getString(R.string.bulb_failed, e.message ?: "未知错误"))
                // 失败也要把可能已按下的键松开，避免相机停在半按状态。
                // 走同一个应用级清理：页面刚好在这时被销毁也不会丢松键。
                bulbReleaseJob = exitCleanup.run(
                    shutterCam = cam,
                    releaseShutter = true,
                    lcdCam = null,
                    restoreLcd = false,
                    isCurrent = { isExitConnectionCurrent(it) },
                )
                endBulbUi()
            }
        }
    }

    /** 结束 B 门曝光：先松 S2（结束曝光），再松 S1 */
    private fun stopBulb() {
        if (!bulbRunning) return
        bulbRunning = false
        val elapsed = System.currentTimeMillis() - bulbStartedAt
        // 松键与屏幕恢复交给应用级作用域：页面刚好在这时被销毁时，
        // lifecycleScope 会被取消，未发出的 S1/S2 会连同任务一起丢掉，快门就停在按下状态。
        // 这里用 job.join() 只等完成信号来更新界面，等待期间不阻塞主线程。
        val shutterCam = bulbCamera ?: NxApp.camera
        // lcdCamera 在关屏成功后才会写入；个别旧状态（例如上一次版本留下的
        // cameraLcdOffed=true）没有它时，回退到同一曝光连接，避免关掉的屏幕没人恢复。
        val lcdCam = lcdCamera ?: shutterCam
        val restoreLcd = cameraLcdOffed
        cameraLcdOffed = false
        bulbCamera = null
        lcdCamera = null
        val job = exitCleanup.run(
            shutterCam = shutterCam,
            releaseShutter = shutterCam != null,
            lcdCam = lcdCam,
            restoreLcd = restoreLcd,
            isCurrent = { isExitConnectionCurrent(it) },
        )
        bulbReleaseJob = job
        lifecycleScope.launch {
            // 页面销毁会取消这里，但不会取消应用级作用域里的松键序列。
            job.join()
            NxApp.log("B 门结束：S2 松开 → S1 松开，曝光 ${formatDuration(elapsed)}")
            toast(getString(R.string.bulb_done, formatDuration(elapsed)))
            endBulbUi()
        }
    }

    /** 切换「B 门时是否关相机屏幕」，选择记进 SharedPreferences */
    private fun toggleBulbLcdOff() {
        if (!profile.lcdControl) return
        bulbLcdOff = !bulbLcdOff
        getSharedPreferences("nx", MODE_PRIVATE).edit()
            .putBoolean("bulb_lcd_off", bulbLcdOff).apply()
        updateBulbLcdButton()
    }

    private fun updateBulbLcdButton() {
        b.btnBulbLcd.setText(
            if (bulbLcdOff) R.string.bulb_lcd_off_on else R.string.bulb_lcd_off_off,
        )
    }

    /** 计时刷新：每 100ms 更新一次已曝光时长 */
    private fun startBulbTicker() {
        bulbTicker?.cancel()
        bulbTicker = lifecycleScope.launch {
            while (isActive && bulbRunning) {
                val elapsed = System.currentTimeMillis() - bulbStartedAt
                b.btnBulb.text = getString(R.string.bulb_stop, formatDuration(elapsed))
                b.bulbInfo.text = getString(R.string.bulb_running, formatDuration(elapsed))
                delay(100)
            }
        }
    }

    private fun endBulbUi() {
        bulbRunning = false
        bulbTicker?.cancel()
        bulbTicker = null
        updateCaptureControls()
        b.btnBulb.setText(R.string.bulb_start)
        b.bulbInfo.setText(if (nx300Body) R.string.bulb_prerequisite_nx300 else R.string.bulb_prerequisite)
    }

    /** 毫秒 → `12.3s` / `1m05s` */
    private fun formatDuration(ms: Long): String {
        val sec = ms / 1000.0
        return if (sec < 60) {
            "%.1fs".format(sec)
        } else {
            val m = (sec / 60).toInt()
            val s = (sec % 60).toInt()
            "%dm%02ds".format(m, s)
        }
    }

    override fun onDestroy() {
        stockPairingJob?.cancel()
        stockActionJob?.cancel()
        closeStockVideo()
        stopPreviewForLifecycle()
        // 页面被销毁时若还在长曝光，必须把快门松开，否则相机会一直开着快门；
        // 相机屏幕若还关着也要恢复。两件事都交给应用级作用域：
        // 断 Wi-Fi 或相机已关机时页面必须立即退出，不能像 runBlocking 那样卡住主线程；
        // 网络正常时命令仍会完整发出（S2 松开 → 120ms → S1 松开 → 屏幕恢复）。
        val releaseBulb = bulbRunning
        val restoreLcd = cameraLcdOffed
        val shutterCam = bulbCamera ?: NxApp.camera
        val lcdCam = lcdCamera ?: shutterCam
        bulbRunning = false
        bulbTicker?.cancel()
        bulbTicker = null
        cameraLcdOffed = false
        bulbCamera = null
        lcdCamera = null
        exitCleanup.run(
            shutterCam = shutterCam,
            releaseShutter = releaseBulb,
            lcdCam = lcdCam,
            restoreLcd = restoreLcd,
            isCurrent = { isExitConnectionCurrent(it) },
            // 若 stopBulb 刚发起松键，LCD 恢复要排在它后面，不能和 S1 抢跑。
            after = bulbReleaseJob,
        )
        super.onDestroy()
    }

    /** 退出清理是否仍属于当前连接；连接已更换时旧会话的松键/恢复不再发送。 */
    private fun isExitConnectionCurrent(cam: NxCamera): Boolean =
        NxApp.camera === cam && cam.isCurrentConnection()

    private fun loadStatus() {
        lifecycleScope.launch {
            val cam = NxApp.camera ?: return@launch
            try {
                val s = withContext(Dispatchers.IO) { cam.status() }
                if (NxApp.camera !== cam) return@launch
                val parts: List<String> = buildList {
                    s.mode?.takeIf { it != "UNKNOWN" }?.let { this.add("模式 $it") }
                    s.drive?.takeIf { it != "UNKNOWN" }?.let { this.add("驱动 $it") }
                }
                b.toolbar.subtitle = CameraBatteryIcon.label(this@RemoteActivity, parts.joinToString(" · "),
                    s.batteryPercent, s.batteryLevel, s.charging)
            } catch (e: Exception) {
                NxApp.log("读取状态失败：${e.message}")
            }
        }
    }

    /**
     * 读取相机端自己报告的 `video_source`。`/liveview.mjpg` 只读 LCD 视频层，
     * 它缺失时 OSD（X11）仍能显示，界面就只剩“相机 UI + 黑底”。先把原因
     * 写进状态栏，不再让用户面对一块没有解释的黑屏。
     */
    private fun probeVideoSource() {
        if (!profile.hasModLiveview) return
        lifecycleScope.launch {
            val cam = NxApp.camera ?: return@launch
            val source = try {
                withContext(Dispatchers.IO) { cam.screenVideoSource() }
            } catch (e: CancellationException) {
                throw e
            } catch (_: Exception) {
                null
            }
            if (NxApp.camera !== cam) return@launch
            if (source == "none" && videoSourceNotice == null && !b.liveView.hasFrame) {
                videoSourceNotice = "相机端未提供 LCD 视频层（video_source=none）；取景流会没有画面。" +
                    "请确认已部署 lcd-capture.so，或改用工具栏「原厂遥控（备用）」"
                toast("相机端未提供 LCD 视频层，实时取景将没有画面")
                renderPreviewStatus()
            }
        }
    }

    /** 相机长时间无操作会休眠；遥控期间每 30s 保活一次 */
    private fun startKeepAlive() {
        lifecycleScope.launch {
            while (isActive) {
                delay(30_000)
                if (!lifecycle.currentState.isAtLeast(Lifecycle.State.STARTED) || stockRvfClient != null) continue
                val cam = NxApp.camera ?: continue
                try {
                    withContext(Dispatchers.IO) { cam.keepAlive() }
                } catch (e: Exception) {
                    // 保活失败不打扰用户
                }
            }
        }
    }

    override fun onResume() {
        super.onResume()
        stockPageForeground = true
        if (::stockVideo.isInitialized) renderStockRvf(NxApp.stockRvf.state.value)
        val screenCamera = screenCameraAtPause
        screenCameraAtPause = null
        if (screenCamera != null && screenCamera === NxApp.camera && stockRvfClient == null) {
            selectPreview(previewModeAtPause)
        }
    }

    override fun onPause() {
        stockPageForeground = false
        previewModeAtPause = previewMode
        screenCameraAtPause = NxApp.camera.takeIf {
            previewMode != PreviewMode.OFF && (nx300Body || profile.hasModLiveview)
        }
        super.onPause()
        releaseHeldInputs()
        // 停止后台请求；返回时恢复此前开启的 NX300M 屏幕镜像。
        stopPreviewForLifecycle()
        stockPairingJob?.cancel(); stockPairingJob = null
        if (stockVideoStarted) invalidateStockVideo("原厂取景已关闭，原厂连接需重新建立")
        stockActionJob?.cancel(); stockActionJob = null
    }

    override fun onStop() {
        // A pending or video-free App control session survives leaving this page.
        if (stockVideoStarted) invalidateStockVideo("原厂取景已关闭，原厂连接需重新建立")
        super.onStop()
    }

    private fun allowModInput(keysym: String? = null): Boolean {
        if ((keysym == KeyMap.S1 || keysym == KeyMap.S2) && (shooting || bulbRunning)) {
            toast("拍摄进行中，请稍候")
            return false
        }
        if (NxApp.stockRvf.clientFor(NxApp.camera) == null && stockPairingJob?.isActive != true) return true
        toast("请先断开原厂遥控，再操作相机屏幕和机身按键")
        return false
    }

    private fun toast(msg: String) = Toast.makeText(this, msg, Toast.LENGTH_SHORT).show()
}
