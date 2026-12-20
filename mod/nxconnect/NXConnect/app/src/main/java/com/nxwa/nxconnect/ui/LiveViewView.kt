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

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.RectF
import android.os.SystemClock
import android.util.AttributeSet
import android.view.View
import com.nxwa.nxconnect.NxApp
import com.nxwa.nxconnect.media.Nv12Decoder
import com.nxwa.nxconnect.net.MjpegStream
import com.nxwa.nxconnect.net.NxCamera
import java.util.Locale
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/** 取景器对外可见的状态；只描述客户端看到的东西，不伪装成相机状态。 */
enum class ViewfinderState {
    CONNECTING,
    WAITING_FIRST_FRAME,
    STREAMING,
    RECONNECTING,
    STOPPED,
}

/**
 * 取景状态机（纯 JVM，可单测）。
 *
 * 之前黑屏最难排查的地方是“没有帧”和“帧是黑的”在界面上完全一样。这里把
 * “已连接但还没出帧”“已出帧但流断了”“连续失败停止”分开，LiveViewView
 * 在还没有任何帧时把当前状态直接画在黑底上。
 */
class ViewfinderStatusTracker {
    var state: ViewfinderState = ViewfinderState.CONNECTING
        private set
    var message: String = "正在连接取景…"
        private set
    var hasFrame: Boolean = false
        private set

    fun onStart(keepFrame: Boolean = false) {
        hasFrame = keepFrame && hasFrame
        state = if (hasFrame) ViewfinderState.RECONNECTING else ViewfinderState.CONNECTING
        message = if (hasFrame) "正在重新连接取景流…（保留上一帧）" else "正在连接取景…"
    }

    fun onOpened() {
        if (hasFrame) {
            state = ViewfinderState.STREAMING
            message = "取景流已连接，等待新帧（保留上一帧）"
        } else {
            state = ViewfinderState.WAITING_FIRST_FRAME
            message = "已连接取景流，等待相机出帧…"
        }
    }

    fun onFrame(width: Int, height: Int) {
        hasFrame = true
        state = ViewfinderState.STREAMING
        message = "${width}×${height}"
    }

    fun onFrameRate(text: String) {
        if (hasFrame) message = text
    }

    fun onWaitingForData() {
        message = if (hasFrame) "取景暂不可用，保留上一帧" else "取景暂不可用，等待相机出流…"
    }

    fun onDecodeFailure(bytes: Int) {
        message = if (hasFrame) "取景帧解码失败（${bytes} 字节），保留上一帧"
        else "收到 ${bytes} 字节取景数据，但无法解码为 JPEG"
    }

    fun onRetry(attempt: Int, max: Int) {
        state = ViewfinderState.RECONNECTING
        message = if (hasFrame) "取景请求失败，重试 $attempt/$max（保留上一帧）"
        else "取景请求失败，重试 $attempt/$max"
    }

    fun onDropped() {
        state = ViewfinderState.RECONNECTING
        message = if (hasFrame) "取景流已断开，正在重连…（保留上一帧）"
        else "取景流已断开，正在重连…"
    }

    fun onReconnect(reason: String, retrySeconds: Int) {
        state = ViewfinderState.RECONNECTING
        message = if (hasFrame) {
            "取景流中断：$reason；${retrySeconds}s 后重连（保留上一帧）"
        } else {
            "取景流中断：$reason；${retrySeconds}s 后重连"
        }
    }

    fun onStopped(reason: String) {
        state = ViewfinderState.STOPPED
        message = reason
    }
}

/** 与 Android 无关的显示矩形，便于单测取景比例计算。 */
data class FitRect(
    val left: Float,
    val top: Float,
    val right: Float,
    val bottom: Float,
) {
    val width: Float get() = right - left
    val height: Float get() = bottom - top
    val isEmpty: Boolean get() = width <= 0f || height <= 0f
}

/** 按源比例居中缩放到可用区域；非法尺寸返回空矩形。 */
fun fitViewport(
    sourceWidth: Int,
    sourceHeight: Int,
    availableWidth: Float,
    availableHeight: Float,
): FitRect {
    if (sourceWidth <= 0 || sourceHeight <= 0 ||
        !availableWidth.isFinite() || !availableHeight.isFinite() ||
        availableWidth <= 0f || availableHeight <= 0f
    ) {
        return FitRect(0f, 0f, 0f, 0f)
    }
    val scale = minOf(availableWidth / sourceWidth, availableHeight / sourceHeight)
    val width = sourceWidth * scale
    val height = sourceHeight * scale
    val left = (availableWidth - width) / 2f
    val top = (availableHeight - height) / 2f
    return FitRect(left, top, left + width, top + height)
}

/**
 * NV12 实时取景底图，继续复用已有 Nv12Decoder。
 * 每路最多一个请求；画质和请求起点间隔可在运行时改变，不 stop/start。
 * 正常模式保留原来的 40ms 下限；叠加模式由 Activity 设置低画质和 500ms 下限。
 *
 * 取景流没有首帧时，onDraw 会把当前状态直接画在黑底上，避免“永久黑屏但
 * 不知道是没连上、鉴权失败还是相机端没有视频源”。
 */
class LiveViewView @JvmOverloads constructor(
    context: Context,
    attrs: AttributeSet? = null,
    defStyle: Int = 0,
) : View(context, attrs, defStyle) {

    companion object {
        private const val MAX_CONSECUTIVE_FAILURES = 6
        private const val MAX_MJPEG_FAILURES = 12
    }

    var osdGeometry = com.nxwa.nxconnect.net.OsdGeometry.NX500
        set(value) { field = value; updateViewport() }

    @Volatile
    var lowQuality: Boolean = false

    /** 请求起点的最小间隔，是限速上限而非保证帧率；已有请求从不因调速而取消。 */
    @Volatile
    var minFrameIntervalMs: Long = 40L
        set(value) {
            require(value >= 0L)
            field = value
        }

    var onStatus: ((String) -> Unit)? = null
    var onStopped: ((String) -> Unit)? = null

    /** 坐标属于本 View；兄弟 OsdView 使用相同布局尺寸和位置。回调始终在 Main。 */
    var onViewportChanged: ((RectF, Boolean) -> Unit)? = null
        set(value) {
            field = value
            updateViewport()
        }

    private var scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
    private val closeScope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private var job: Job? = null

    /** 当前 MJPEG 连接；stop/切换画质时从任意线程断开阻塞读取。 */
    @Volatile
    private var mjpeg: MjpegStream? = null
    private var bitmap: Bitmap? = null
    private var pixels: IntArray? = null
    private val paint = Paint(Paint.FILTER_BITMAP_FLAG)
    private val destination = RectF()

    /** 没有帧时直接画在黑底上的提示；已出帧后保持为空。 */
    private var overlayText: String? = null
    private val overlayTextPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.WHITE
        textAlign = Paint.Align.CENTER
    }
    private val overlayBackgroundPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = 0xCC000000.toInt()
    }
    private val overlayRect = RectF()

    private val status = ViewfinderStatusTracker()

    val isRunning: Boolean get() = job?.isActive == true

    /** 当前是否至少显示过一帧；只在主线程读取。 */
    val hasFrame: Boolean get() = status.hasFrame

    /**
     * 最近一次统计出的取景帧率。
     *
     * 用途：叠加模式下需要**同时**看到取景和 OSD 两路各自的真实帧率，
     * 才能判断帧率是被限速器卡住还是真的慢。
     * 只在帧循环所在的 Main 线程写入/读取。
     */
    var liveFps: Double = 0.0
        private set

    /**
     * 走服务端 `/liveview.mjpg` 长连接，而不是逐帧 `/api/v1/liveview/get`。
     * 只影响取景来源；OSD 仍是独立的增量通道。
     */
    @Volatile
    var streamMode: Boolean = false

    fun start() {
        if (isRunning) return
        status.onStart(keepFrame = bitmap?.isRecycled == false)
        publishStatus(showOnBlack = true)
        val previous = job
        job = scope.launch {
            // cancel 不代表阻塞 HTTP 已返回；重启本路前等旧请求退出。
            previous?.join()
            val camera = NxApp.camera
            if (camera == null) {
                stop("相机未连接")
                return@launch
            }
            if (streamMode && camera.profile.hasModLiveview) {
                runMjpeg(camera)
            } else {
                runPolling(camera)
            }
        }
    }

    /**
     * 重新打开取景流。MJPEG 的 downsample 和编码参数在建立连接时固定，
     * 切换画质必须换一条连接；OSD 循环不受影响。
     */
    fun restartStream() {
        if (!isRunning) {
            start()
            return
        }
        stop()
        start()
    }

    /**
     * MJPEG 长连接：服务端按自己的出图节奏推帧，客户端只解码最新一帧。
     * 断线后按 1s→5s 退避重连；用户停止时取消协程并关闭连接。
     */
    private suspend fun CoroutineScope.runMjpeg(camera: NxCamera) {
        var failures = 0
        var frames = 0
        var lastFpsAt = SystemClock.elapsedRealtime()
        var retryDelay = 1_000L
        val decoderOptions = BitmapFactory.Options().apply { inPreferredConfig = Bitmap.Config.ARGB_8888 }
        try {
            while (isActive) {
                check(NxApp.camera === camera) { "相机连接已改变，请重新开启取景" }
                val wantLow = lowQuality
                // The backend fixes the connection's downsample at open time.
                val stream = MjpegStream(camera.baseUrl, camera.httpBinder, downsample = wantLow)
                mjpeg = stream
                try {
                    stream.readFrames(
                        onOpened = {
                            withContext(Dispatchers.Main) {
                                status.onOpened()
                                publishStatus(showOnBlack = true)
                            }
                        },
                    ) { frame ->
                        if (!isActive || NxApp.camera !== camera) return@readFrames false
                        val decoded = try {
                            BitmapFactory.decodeByteArray(frame.jpeg, 0, frame.jpeg.size, decoderOptions)
                        } catch (e: Exception) {
                            null
                        }
                        if (decoded == null) {
                            withContext(Dispatchers.Main) {
                                status.onDecodeFailure(frame.jpeg.size)
                                publishStatus(showOnBlack = true)
                            }
                            return@readFrames true
                        }
                        // A frame that actually decoded proves the stream works;
                        // do not let earlier transient failures permanently stop it.
                        failures = 0
                        retryDelay = 1_000L
                        frames++
                        val now = SystemClock.elapsedRealtime()
                        val window = now - lastFpsAt
                        withContext(Dispatchers.Main) {
                            val firstFrame = !status.hasFrame
                            postFrame(decoded, wantLow)
                            status.onFrame(decoded.width, decoded.height)
                            if (window >= 1_500L) {
                                val fps = frames * 1000.0 / window.coerceAtLeast(1L)
                                liveFps = fps
                                status.onFrameRate(
                                    "${decoded.width}×${decoded.height} · " +
                                        (if (wantLow) "低画质" else "高画质") +
                                        " · " + String.format(Locale.US, "%.1ffps", fps),
                                )
                                publishStatus(showOnBlack = false)
                                frames = 0
                                lastFpsAt = now
                            } else if (firstFrame) {
                                publishStatus(showOnBlack = false)
                            }
                        }
                        true
                    }
                    // EOF without cancellation: treat as a dropped stream and reconnect.
                    if (!isActive) return
                    withContext(Dispatchers.Main) {
                        status.onDropped()
                        publishStatus(showOnBlack = true)
                    }
                } catch (e: CancellationException) {
                    throw e
                } catch (e: Exception) {
                    if (!isActive) return
                    failures++
                    val reason = e.message ?: e.javaClass.simpleName
                    NxApp.log("取景流中断：$reason")
                    withContext(Dispatchers.Main) {
                        status.onReconnect(reason, (retryDelay / 1000).toInt())
                        publishStatus(showOnBlack = true)
                    }
                    if (failures >= MAX_MJPEG_FAILURES) {
                        stop("取景流连续失败：$reason")
                        return
                    }
                } finally {
                    if (mjpeg === stream) mjpeg = null
                }
                if (!isActive) return
                delay(retryDelay)
                retryDelay = (retryDelay * 2).coerceAtMost(5_000L)
            }
        } catch (e: CancellationException) {
            throw e
        } catch (t: Throwable) {
            NxApp.log("取景线程异常：${t.javaClass.simpleName}: ${t.message}")
            try {
                com.nxwa.nxconnect.CrashLog.record(NxApp.ctx(), "LiveViewView 取景循环", t)
            } catch (ignored: Throwable) {
                // 记录失败也不能再次抛出。
            }
            stop("取景异常已停止：${t.javaClass.simpleName}（详情见崩溃日志）")
        }
    }

    /**
     * 把解码好的 Bitmap 换成 View 的当前帧；旧 Bitmap 交给 GC。只在主线程调用。
     *
     * 不做 inBitmap 池：本 View 由硬件加速 Canvas 绘制，display list 在 RenderThread
     * 上异步执行，框架没有“该位图已离开渲染”的完成回调。复用旧帧的像素会覆盖可能
     * 仍在显示的图像，recycle 更会直接崩溃；因此保留逐帧分配，旧帧只交给 GC。
     * 有界池须在实机上记录分配率、GC 和帧间隔，并检查换帧撕裂后再启用。
     */
    private fun postFrame(decoded: Bitmap, wantLow: Boolean) {
        val old = bitmap
        bitmap = decoded
        pixels = null
        val needNew = old == null || old.isRecycled ||
            old.width != decoded.width || old.height != decoded.height
        if (needNew) updateViewport()
        invalidate()
        if (needNew) {
            val q = if (wantLow) "低画质" else "高画质"
            status.onFrameRate("${decoded.width}×${decoded.height} · $q · 等待帧率统计")
        }
    }

    private suspend fun CoroutineScope.runPolling(camera: NxCamera) {
        var frames = 0
        var lastFpsAt = SystemClock.elapsedRealtime()
        var failures = 0
        var waitingForData = false
        try {
            while (isActive) {
                check(NxApp.camera === camera) { "相机连接已改变，请重新开启取景" }
                val started = SystemClock.elapsedRealtime()
                val wantLow = lowQuality
                val data = try {
                    withContext(Dispatchers.IO) { camera.liveView(low = wantLow) }
                } catch (e: CancellationException) {
                    throw e
                } catch (e: Exception) {
                    failures++
                    val reason = "取景请求失败：${e.message ?: e.javaClass.simpleName}"
                    if (failures >= MAX_CONSECUTIVE_FAILURES) {
                        stop(reason)
                        return
                    }
                    status.onRetry(failures, MAX_CONSECUTIVE_FAILURES)
                    publishStatus(showOnBlack = true)
                    NxApp.log(reason)
                    pace(started, 300L)
                    continue
                }
                coroutineContext.ensureActive()
                check(NxApp.camera === camera) { "相机连接已改变，请重新开启取景" }

                if (data.isEmpty()) {
                    // 出流时偶发空体、空转时稳定空体，均不是网络/解码失败。
                    failures = 0
                    waitingForData = true
                    status.onWaitingForData()
                    publishStatus(showOnBlack = true)
                    pace(started, 300L)
                    continue
                }
                val decoded = withContext(Dispatchers.Default) {
                    Nv12Decoder.decode(data, pixels)
                }
                if (decoded == null) {
                    failures++
                    val reason = "无法识别的取景帧（${data.size} 字节）"
                    if (failures >= MAX_CONSECUTIVE_FAILURES) {
                        stop(reason)
                        return
                    }
                    status.onDecodeFailure(data.size)
                    publishStatus(showOnBlack = true)
                    pace(started, 200L)
                    continue
                }
                failures = 0
                pixels = decoded.pixels
                val old = bitmap
                val needNew = old == null || old.isRecycled ||
                    old.width != decoded.width || old.height != decoded.height
                val bmp = if (needNew) {
                    // 旧 Bitmap 可能仍被硬件 display list 使用，不立即 recycle。
                    Bitmap.createBitmap(decoded.width, decoded.height, Bitmap.Config.ARGB_8888)
                        .apply { density = Bitmap.DENSITY_NONE }
                        .also { bitmap = it }
                } else {
                    checkNotNull(old)
                }
                bmp.setPixels(decoded.pixels, 0, decoded.width, 0, 0, decoded.width, decoded.height)
                if (needNew) updateViewport()
                invalidate()
                status.onFrame(decoded.width, decoded.height)

                frames++
                val now = SystemClock.elapsedRealtime()
                val window = now - lastFpsAt
                if (needNew || waitingForData || window >= 1500L) {
                    val fps = frames * 1000.0 / window.coerceAtLeast(1L)
                    liveFps = fps
                    status.onFrameRate(
                        "${decoded.width}×${decoded.height} · " +
                            (if (wantLow) "低画质" else "高画质") +
                            " · " + String.format(Locale.US, "%.1ffps", fps),
                    )
                    frames = 0
                    lastFpsAt = now
                    waitingForData = false
                    publishStatus(showOnBlack = false)
                }
                pace(started)
            }
        } catch (e: CancellationException) {
            throw e
        } catch (t: Throwable) {
            NxApp.log("取景线程异常：${t.javaClass.simpleName}: ${t.message}")
            try {
                com.nxwa.nxconnect.CrashLog.record(NxApp.ctx(), "LiveViewView 取景循环", t)
            } catch (ignored: Throwable) {
                // 记录失败也不能再次抛出。
            }
            stop("取景异常已停止：${t.javaClass.simpleName}（详情见崩溃日志）")
        }
    }

    private suspend fun pace(started: Long, retryDelay: Long = 0L) {
        val wait = maxOf(retryDelay, minFrameIntervalMs - (SystemClock.elapsedRealtime() - started))
        if (wait > 0L) delay(wait)
    }

    fun stop(reason: String? = null) {
        val stream = mjpeg
        mjpeg = null
        if (stream != null) {
            if (android.os.Looper.myLooper() == android.os.Looper.getMainLooper()) {
                closeScope.launch { runCatching { stream.close() } }
            } else {
                runCatching { stream.close() }
            }
        }
        job?.cancel()
        // 保留 Job，供下一次 start / stopAndJoin 等待阻塞请求退出。
        if (reason != null) {
            status.onStopped(reason)
            publishStatus(showOnBlack = true)
            onStopped?.invoke(reason)
        }
    }

    suspend fun stopAndJoin() {
        val previous = job
        stop()
        previous?.join()
        if (job === previous) job = null
    }

    private fun publishStatus(showOnBlack: Boolean = !status.hasFrame) {
        overlayText = if (showOnBlack) status.message else null
        invalidate()
        onStatus?.invoke(status.message)
    }

    private fun updateViewport() {
        val sourceW = bitmap?.width ?: osdGeometry.width
        val sourceH = bitmap?.height ?: osdGeometry.height
        val availableW = width - paddingLeft - paddingRight
        val availableH = height - paddingTop - paddingBottom
        val fitted = fitViewport(
            sourceW,
            sourceH,
            availableW.toFloat(),
            availableH.toFloat(),
        )
        if (fitted.isEmpty) {
            destination.setEmpty()
        } else {
            val left = paddingLeft + fitted.left
            val top = paddingTop + fitted.top
            destination.set(left, top, left + fitted.width, top + fitted.height)
        }
        // 附件还提到 720×404 等取景尺寸，其与 OSD 的坐标关系未验证，不能擅自拉伸。
        val compatible = sourceW.toLong() * osdGeometry.height == sourceH.toLong() * osdGeometry.width
        onViewportChanged?.invoke(RectF(destination), compatible)
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        updateViewport()
    }

    override fun onAttachedToWindow() {
        super.onAttachedToWindow()
        if (!scope.isActive) scope = CoroutineScope(SupervisorJob() + Dispatchers.Main.immediate)
        updateViewport()
    }

    override fun onDraw(canvas: Canvas) {
        canvas.drawColor(Color.BLACK)
        val bmp = bitmap
        if (bmp != null && !bmp.isRecycled && !destination.isEmpty) {
            canvas.drawBitmap(bmp, null, destination, paint)
        }
        val message = overlayText
        if (message != null && (bmp == null || bmp.isRecycled)) {
            drawOverlay(canvas, message)
        }
    }

    private fun drawOverlay(canvas: Canvas, message: String) {
        val density = resources.displayMetrics.density
        val textSize = 13f * resources.displayMetrics.scaledDensity
        val padding = 12f * density
        overlayTextPaint.textSize = textSize
        val maxWidth = (width - padding * 2).coerceAtLeast(1f)
        val lines = wrapOverlayText(message, maxWidth)
        if (lines.isEmpty()) return
        val lineHeight = textSize * 1.35f
        val textWidth = lines.maxOf { overlayTextPaint.measureText(it) }
        val boxWidth = (textWidth + padding * 2).coerceAtMost(width.toFloat())
        val boxHeight = lineHeight * lines.size + padding * 2
        val left = (width - boxWidth) / 2f
        val top = (height - boxHeight) / 2f
        overlayRect.set(left, top, left + boxWidth, top + boxHeight)
        canvas.drawRoundRect(overlayRect, 8f * density, 8f * density, overlayBackgroundPaint)
        var baseline = top + padding + textSize
        for (line in lines) {
            canvas.drawText(line, width / 2f, baseline, overlayTextPaint)
            baseline += lineHeight
        }
    }

    private fun wrapOverlayText(message: String, maxWidth: Float): List<String> {
        val lines = mutableListOf<String>()
        for (paragraph in message.split('\n')) {
            if (paragraph.isEmpty()) continue
            val current = StringBuilder()
            for (char in paragraph) {
                val candidate = current.toString() + char
                if (current.isNotEmpty() && overlayTextPaint.measureText(candidate) > maxWidth) {
                    lines += current.toString()
                    current.setLength(0)
                }
                current.append(char)
            }
            if (current.isNotEmpty()) lines += current.toString()
        }
        return lines
    }

    override fun onDetachedFromWindow() {
        stop()
        scope.cancel()
        mjpeg = null
        bitmap = null // 硬件 Canvas 可能仍持有旧图，交给 GC。
        pixels = null
        overlayText = null
        super.onDetachedFromWindow()
    }
}
