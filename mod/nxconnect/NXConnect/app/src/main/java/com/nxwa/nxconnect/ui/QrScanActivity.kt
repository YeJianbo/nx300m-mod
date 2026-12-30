// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.ui

import android.Manifest
import android.content.Intent
import android.content.pm.PackageManager
import android.graphics.SurfaceTexture
import android.media.Image
import android.os.Bundle
import android.view.Surface
import android.view.TextureView
import androidx.activity.result.contract.ActivityResultContracts
import androidx.appcompat.app.AppCompatActivity
import androidx.camera.core.CameraSelector
import androidx.camera.core.ImageAnalysis
import androidx.camera.core.ImageProxy
import androidx.camera.core.Preview
import androidx.camera.lifecycle.ProcessCameraProvider
import androidx.core.content.ContextCompat
import com.google.zxing.BarcodeFormat
import com.google.zxing.BinaryBitmap
import com.google.zxing.DecodeHintType
import com.google.zxing.MultiFormatReader
import com.google.zxing.PlanarYUVLuminanceSource
import com.google.zxing.common.HybridBinarizer
import com.nxwa.nxconnect.databinding.ActivityQrScanBinding
import com.nxwa.nxconnect.net.NfcPayloadParser
import com.nxwa.nxconnect.net.NfcWifiCredential
import com.nxwa.nxconnect.net.QrWifiType
import java.nio.charset.StandardCharsets
import java.util.concurrent.Executors
import java.util.concurrent.atomic.AtomicBoolean

/**
 * 扫码配对：CameraX 只负责预览与取帧，二维码解码由 ZXing 完成。
 *
 * 识别到可用的热点或配对文本后把结果放进 Intent 返回给 MainActivity，
 * 由主界面沿用 NFC 的连接流程（申请 WLAN 权限 → 加入热点 → 识别相机）。
 */
class QrScanActivity : AppCompatActivity(), TextureView.SurfaceTextureListener {

    companion object {
        const val EXTRA_SSID = "ssid"
        const val EXTRA_CAMERA_KEY = "camera_key"
        const val EXTRA_PASSWORD = "password"
        const val EXTRA_WPA3 = "wpa3"
        const val EXTRA_OPEN = "open"
        const val EXTRA_TARGET_SSID = "target_ssid"
    }

    private lateinit var b: ActivityQrScanBinding
    private val analysisExecutor = Executors.newSingleThreadExecutor()
    private val reader = MultiFormatReader().apply {
        setHints(mapOf<DecodeHintType, Any>(
            DecodeHintType.POSSIBLE_FORMATS to listOf(BarcodeFormat.QR_CODE),
            DecodeHintType.TRY_HARDER to true,
        ))
    }
    /** 只接收第一个有效结果；解码线程与主线程都靠它去重。 */
    private val handled = AtomicBoolean(false)
    private var cameraProvider: ProcessCameraProvider? = null
    private var providerLoading = false
    private var previewBound = false
    private var lastRejected: String? = null

    private val cameraPermission = registerForActivityResult(ActivityResultContracts.RequestPermission()) { granted ->
        if (granted) ensureCamera()
        else b.scanStatus.text = "需要相机权限才能扫码，可在系统设置中开启后重试"
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        b = ActivityQrScanBinding.inflate(layoutInflater)
        setContentView(b.root)
        EdgeToEdge.setup(this)
        // 黑底取景：系统栏图标改用浅色，避免深色图标糊在黑背景上
        androidx.core.view.WindowCompat.getInsetsController(window, window.decorView).apply {
            isAppearanceLightStatusBars = false
            isAppearanceLightNavigationBars = false
        }
        EdgeToEdge.marginTop(b.scanHint)
        EdgeToEdge.padBottom(b.bottomBar)
        b.preview.surfaceTextureListener = this
        b.btnCancel.setOnClickListener { finish() }
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED) {
            ensureCamera()
        } else {
            cameraPermission.launch(Manifest.permission.CAMERA)
        }
    }

    override fun onResume() {
        super.onResume()
        if (ContextCompat.checkSelfPermission(this, Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED) {
            ensureCamera()
        }
    }

    override fun onPause() {
        cameraProvider?.unbindAll()
        previewBound = false
        super.onPause()
    }

    override fun onDestroy() {
        cameraProvider?.unbindAll()
        analysisExecutor.shutdownNow()
        super.onDestroy()
    }

    override fun onSurfaceTextureAvailable(surface: SurfaceTexture, width: Int, height: Int) = ensureCamera()

    override fun onSurfaceTextureSizeChanged(surface: SurfaceTexture, width: Int, height: Int) = Unit

    override fun onSurfaceTextureDestroyed(surface: SurfaceTexture): Boolean {
        previewBound = false
        return true
    }

    override fun onSurfaceTextureUpdated(surface: SurfaceTexture) = Unit

    private fun ensureCamera() {
        if (isFinishing || isDestroyed || !b.preview.isAvailable) return
        val provider = cameraProvider
        if (provider != null) {
            bindCamera(provider)
            return
        }
        if (providerLoading) return
        providerLoading = true
        val future = ProcessCameraProvider.getInstance(this)
        future.addListener({
            providerLoading = false
            if (isFinishing || isDestroyed) return@addListener
            cameraProvider = runCatching { future.get() }.getOrNull()
            cameraProvider?.let(::bindCamera)
                ?: run { b.scanStatus.text = "无法启动相机，请返回后重试" }
        }, ContextCompat.getMainExecutor(this))
    }

    private fun bindCamera(provider: ProcessCameraProvider) {
        if (previewBound || !b.preview.isAvailable) return
        val preview = Preview.Builder().build().apply {
            setSurfaceProvider { request ->
                val texture = b.preview.surfaceTexture
                if (texture == null) {
                    request.willNotProvideSurface()
                    return@setSurfaceProvider
                }
                texture.setDefaultBufferSize(request.resolution.width, request.resolution.height)
                val surface = Surface(texture)
                request.provideSurface(surface, ContextCompat.getMainExecutor(this@QrScanActivity)) {
                    surface.release()
                }
            }
        }
        val analysis = ImageAnalysis.Builder()
            .setBackpressureStrategy(ImageAnalysis.STRATEGY_KEEP_ONLY_LATEST)
            .setTargetResolution(android.util.Size(1280, 720))
            .build()
        analysis.setAnalyzer(analysisExecutor, ::analyze)
        try {
            provider.unbindAll()
            provider.bindToLifecycle(this, CameraSelector.DEFAULT_BACK_CAMERA, preview, analysis)
            previewBound = true
        } catch (e: Exception) {
            previewBound = false
            b.scanStatus.text = "无法启动相机：${e.message}"
        }
    }

    private fun analyze(proxy: ImageProxy) {
        try {
            if (handled.get()) return
            val image = proxy.image ?: return
            val frame = luminance(image, proxy.imageInfo.rotationDegrees) ?: return
            val source = PlanarYUVLuminanceSource(
                frame.data, frame.width, frame.height, 0, 0, frame.width, frame.height, false)
            val bitmap = BinaryBitmap(HybridBinarizer(source))
            val text = try { reader.decodeWithState(bitmap)?.text } catch (_: Exception) { null }
            if (text != null) accept(text)
        } finally {
            proxy.close()
        }
    }

    private fun accept(text: String) {
        val wifi = NfcPayloadParser.parseWifiQr(text)
        if (wifi != null) {
            if (wifi.isWep) {
                // Android 10+ 的应用内网络请求不接受 WEP，只能引导用户走系统设置。
                reject("此二维码是 WEP 网络：Android 不允许应用内加入，请在系统 WLAN 设置中连接「${wifi.ssid}」")
                return
            }
            if (!handled.compareAndSet(false, true)) return
            finishWith(Intent()
                .putExtra(EXTRA_SSID, wifi.ssid)
                .putExtra(EXTRA_PASSWORD, wifi.password)
                .putExtra(EXTRA_CAMERA_KEY, wifi.cameraKey)
                .putExtra(EXTRA_WPA3, wifi.wpa3)
                .putExtra(EXTRA_OPEN, wifi.type == QrWifiType.OPEN))
            return
        }
        if (text.startsWith("WIFI:", ignoreCase = true)) {
            reject("二维码中的 Wi-Fi 信息不完整或格式不受支持")
            return
        }
        val credential = NfcPayloadParser.parseUriPayload(text)
        if (credential != null) {
            if (!handled.compareAndSet(false, true)) return
            finishWith(Intent()
                .putExtra(EXTRA_SSID, credential.ssid)
                .putExtra(EXTRA_PASSWORD, credential.password)
                .putExtra(EXTRA_WPA3, credential.isWpa3)
                .putExtra(EXTRA_OPEN, credential.authType == NfcWifiCredential.AUTH_TYPE_OPEN))
            return
        }
        val targetSsid = NfcPayloadParser.parseFactorySsid(text.trim().toByteArray(StandardCharsets.UTF_8))
        if (targetSsid != null) {
            if (!handled.compareAndSet(false, true)) return
            finishWith(Intent().putExtra(EXTRA_TARGET_SSID, targetSsid))
            return
        }
        reject("未识别的二维码，请对准相机上的配对码")
    }

    private fun reject(message: String) {
        if (lastRejected == message) return
        lastRejected = message
        runOnUiThread {
            if (!isFinishing && !isDestroyed) b.scanStatus.text = message
        }
    }

    private fun finishWith(data: Intent) {
        runOnUiThread {
            if (isFinishing || isDestroyed) return@runOnUiThread
            cameraProvider?.unbindAll()
            previewBound = false
            setResult(RESULT_OK, data)
            finish()
        }
    }

    private data class Frame(val data: ByteArray, val width: Int, val height: Int)

    /** 取 Y 平面并按 sensor 旋转角摆正；二维码只认亮度，不做彩色转换。 */
    private fun luminance(image: Image, rotationDegrees: Int): Frame? {
        val plane = image.planes.firstOrNull() ?: return null
        val width = image.width
        val height = image.height
        if (width <= 0 || height <= 0) return null
        val rowStride = plane.rowStride
        val pixelStride = plane.pixelStride
        if (rowStride <= 0 || pixelStride <= 0) return null
        val buffer = plane.buffer.duplicate()
        val raw = ByteArray(width * height)
        val row = ByteArray(rowStride)
        for (y in 0 until height) {
            val start = y * rowStride
            if (start >= buffer.limit()) return null
            buffer.position(start)
            val count = minOf(rowStride, buffer.remaining())
            buffer.get(row, 0, count)
            if (pixelStride == 1) {
                System.arraycopy(row, 0, raw, y * width, minOf(width, count))
            } else {
                for (x in 0 until width) raw[y * width + x] = row[x * pixelStride]
            }
        }
        return when (((rotationDegrees % 360) + 360) % 360) {
            90 -> Frame(rotate90(raw, width, height), height, width)
            180 -> Frame(rotate180(raw, width, height), width, height)
            270 -> Frame(rotate270(raw, width, height), height, width)
            else -> Frame(raw, width, height)
        }
    }

    private fun rotate90(src: ByteArray, w: Int, h: Int): ByteArray {
        val out = ByteArray(w * h)
        for (y in 0 until h) for (x in 0 until w) out[x * h + (h - 1 - y)] = src[y * w + x]
        return out
    }

    private fun rotate180(src: ByteArray, w: Int, h: Int): ByteArray {
        val out = ByteArray(w * h)
        for (y in 0 until h) for (x in 0 until w) out[(h - 1 - y) * w + (w - 1 - x)] = src[y * w + x]
        return out
    }

    private fun rotate270(src: ByteArray, w: Int, h: Int): ByteArray {
        val out = ByteArray(w * h)
        for (y in 0 until h) for (x in 0 until w) out[(w - 1 - x) * h + y] = src[y * w + x]
        return out
    }
}
