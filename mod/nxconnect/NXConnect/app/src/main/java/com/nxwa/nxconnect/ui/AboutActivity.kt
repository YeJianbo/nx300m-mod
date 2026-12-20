// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.ui

import android.content.ClipData
import android.content.ClipboardManager
import android.os.Bundle
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.repeatOnLifecycle
import com.google.android.material.button.MaterialButton
import com.google.android.material.materialswitch.MaterialSwitch
import com.nxwa.nxconnect.BuildConfig
import com.nxwa.nxconnect.NxApp
import com.nxwa.nxconnect.data.CameraOverview
import com.nxwa.nxconnect.R
import com.nxwa.nxconnect.net.NxCamera
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Job
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.launch

class AboutActivity : OneUiInfoActivity() {
    private lateinit var page: OneUiInfoPage
    private lateinit var heading: TextView
    private lateinit var cameraRows: LinearLayout
    private lateinit var notes: TextView
    private lateinit var syncTime: MaterialButton
    private lateinit var autoSyncTime: MaterialSwitch
    private lateinit var refreshTemperature: MaterialButton
    private lateinit var copyDiagnostics: MaterialButton
    private lateinit var statusCard: LinearLayout
    private var counterJob: Job? = null
    private var connectionSeen = false
    private var lastConnection: NxCamera? = null

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        page = OneUiInfoPage(this, "关于相机")
        val savedModel = getSharedPreferences("camera_pair", 0).getString("model", null)
        heading = page.heading(savedModel ?: "相机")
        val deviceCard = page.card("设备信息")
        cameraRows = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        deviceCard.addView(cameraRows)
        copyDiagnostics = MaterialButton(this, null, com.google.android.material.R.attr.borderlessButtonStyle).apply {
            text = "复制服务诊断"
            isAllCaps = false
            visibility = View.GONE
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                gravity = Gravity.END
                topMargin = page.dp(4)
            }
            setOnClickListener { copyServiceDiagnostics() }
        }
        deviceCard.addView(copyDiagnostics)
        refreshTemperature = MaterialButton(this, null, com.google.android.material.R.attr.borderlessButtonStyle).apply {
            text = "刷新温度"
            isAllCaps = false
            visibility = View.GONE
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
                gravity = Gravity.END
                topMargin = page.dp(4)
            }
            setOnClickListener { refreshCameraTemperature() }
        }
        deviceCard.addView(refreshTemperature)
        notes = page.text("正在读取相机信息…", 13f, secondary = true)
        statusCard = page.card()
        statusCard.addView(notes)
        syncTime = MaterialButton(this).apply {
            text = getString(R.string.sync_time)
            visibility = View.GONE
            setOnClickListener { syncCameraTime() }
        }
        statusCard.addView(syncTime)
        autoSyncTime = MaterialSwitch(this).apply {
            text = "连接时自动校时"
            isChecked = NxApp.autoTimeSyncEnabled()
            visibility = View.GONE
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = page.dp(12) }
            setOnCheckedChangeListener { _, checked -> NxApp.setAutoTimeSyncEnabled(checked) }
        }
        statusCard.addView(autoSyncTime)
        val app = page.card("应用信息")
        page.row(app, "应用名称", getString(R.string.app_name))
        page.row(app, "版本", BuildConfig.VERSION_NAME)
        page.row(app, "版本代码", BuildConfig.VERSION_CODE.toString())
        page.row(app, "构建时间", BuildConfig.BUILD_STAMP)
        loadCameraInfo()
        lifecycleScope.launch {
            repeatOnLifecycle(Lifecycle.State.STARTED) {
                NxApp.connection.collect { current ->
                    updateDiagnosticsVisibility()
                    // A camera switch/disconnect stops the old count wait
                    // immediately and reloads, clearing stale rows instead
                    // of letting the previous camera's values linger (or
                    // land on the new camera). First emission is the state
                    // loadCameraInfo already handled above.
                    if (connectionSeen && current !== lastConnection) {
                        counterJob?.cancel()
                        counterJob = null
                        loadCameraInfo()
                    }
                    connectionSeen = true
                    lastConnection = current
                }
            }
        }
    }

    private fun updateDiagnosticsVisibility() {
        copyDiagnostics.visibility = if (NxApp.camera?.profile?.galleryPreview == true) View.VISIBLE else View.GONE
    }

    private fun loadCameraInfo() {
        counterJob?.cancel()
        counterJob = null
        cameraRows.removeAllViews()
        updateDiagnosticsVisibility()
        val camera = NxApp.camera
        val ip = NxApp.cameraIp
        if (camera == null || ip == null) {
            val saved = getSharedPreferences("camera_pair", 0)
            page.row(cameraRows, "连接状态", "未连接")
            saved.getString("model", null)?.let { page.row(cameraRows, "已保存型号", it) }
            notes.text = "连接相机后可查看型号、固件与设备信息。"
            syncTime.visibility = View.GONE
            autoSyncTime.visibility = View.GONE
            refreshTemperature.visibility = View.GONE
            return
        }
        page.row(cameraRows, "连接状态", "已连接")
        lifecycleScope.launch {
            val overview = camera.readOverview(ip)
            if (NxApp.camera !== camera || NxApp.cameraIp != ip) {
                notes.text = "相机连接已改变，请返回后重新打开。"
                return@launch
            }
            renderDeviceRows(overview, ip)
            // First frame shows everything already known; a pending count
            // sample settles in the background (bounded by the camera's
            // own sampler timeout) and only repaints the rows.
            if (overview.countersPending && camera.profile.bodyStatus) {
                counterJob = lifecycleScope.launch {
                    val settled = camera.awaitBodyCounters() ?: return@launch
                    if (NxApp.camera !== camera || NxApp.cameraIp != ip) return@launch
                    renderDeviceRows(overview.copy(
                        batteryLevel = settled.batteryLevel,
                        batteryPercent = settled.batteryPercent,
                        charging = settled.charging,
                        shutterCount = settled.shutterCount,
                        captureReleaseCount = settled.captureReleaseCount,
                        batteryCapacityRaw = settled.batteryCapacityRaw,
                        temperatureC = settled.temperatureC,
                        dspTemperatureC = settled.dspTemperatureC,
                        voltageMv = settled.voltageMv,
                    ), ip)
                }
            }
            refreshTemperature.visibility = if (camera.profile.bodyStatus) View.VISIBLE else View.GONE
            notes.text = overview.notes.joinToString("\n")
            notes.visibility = if (overview.notes.isEmpty()) View.GONE else View.VISIBLE
            syncTime.visibility = if (camera.profile.timeSync) View.VISIBLE else View.GONE
            autoSyncTime.visibility = if (camera.profile.timeSync) View.VISIBLE else View.GONE
            (statusCard.parent as View).visibility = if (overview.notes.isNotEmpty() || camera.profile.timeSync) View.VISIBLE else View.GONE
            syncTime.text = overview.timeDriftText?.let { "同步相机时间 · $it" } ?: getString(R.string.sync_time)
            updateDiagnosticsVisibility()
        }
    }

    /** Repaint the device rows from already-fetched data only (no network). */
    private fun renderDeviceRows(overview: CameraOverview, ip: String) {
        cameraRows.removeAllViews()
        heading.text = overview.model ?: "相机"
        page.row(cameraRows, "型号", overview.model ?: "未读取")
        page.row(cameraRows, "固件版本", overview.firmware ?: "未读取")
        overview.mac?.let { page.row(cameraRows, "MAC 地址", it) }
        page.row(cameraRows, "相机地址", ip)
        overview.cameraTime?.let { page.row(cameraRows, "相机时间", it) }
        overview.uptime?.let { page.row(cameraRows, "运行时间", it) }
        if (overview.batteryLevel != null || overview.batteryPercent != null) {
            page.row(cameraRows, "电量", overview.batteryText)
        }
        overview.chargingText.takeIf { it.isNotEmpty() }?.let { page.row(cameraRows, "充电状态", it) }
        overview.voltageMv?.let { page.row(cameraRows, "电池电压", "$it mV") }
        overview.shutterCount?.let { page.row(cameraRows, "快门次数", it.toString()) }
        overview.captureReleaseCount?.let { page.row(cameraRows, "拍摄次数", it.toString()) }
        overview.batteryCapacityRaw?.let { page.row(cameraRows, "电池容量原始值", it.toString()) }
        overview.temperatureC?.let { page.row(cameraRows, "传感器温度", "$it℃") }
        overview.dspTemperatureC?.let { page.row(cameraRows, "DSP 温度", "$it℃") }
    }

    private fun refreshCameraTemperature() {
        val camera = NxApp.camera ?: return
        val ip = NxApp.cameraIp ?: return
        if (!camera.profile.bodyStatus || !refreshTemperature.isEnabled) return
        refreshTemperature.isEnabled = false
        refreshTemperature.text = "刷新中…"
        lifecycleScope.launch {
            try {
                camera.refreshBodyTemperature()
                if (NxApp.camera !== camera || NxApp.cameraIp != ip) return@launch
                loadCameraInfo()
            } catch (cancelled: CancellationException) {
                throw cancelled
            } catch (error: Exception) {
                Toast.makeText(this@AboutActivity, "刷新温度失败：${error.message?.take(100) ?: "请重试"}", Toast.LENGTH_LONG).show()
            } finally {
                if (!isDestroyed) {
                    refreshTemperature.text = "刷新温度"
                    refreshTemperature.isEnabled = true
                }
            }
        }
    }

    private fun copyServiceDiagnostics() {
        val camera = NxApp.camera ?: return
        if (!camera.profile.galleryPreview || !copyDiagnostics.isEnabled) return
        copyDiagnostics.isEnabled = false
        copyDiagnostics.text = "正在读取诊断…"
        lifecycleScope.launch {
            try {
                val diagnostics = camera.readServiceDiagnostics()
                coroutineContext.ensureActive()
                if (NxApp.camera !== camera) {
                    Toast.makeText(this@AboutActivity, "相机连接已改变，未复制诊断", Toast.LENGTH_LONG).show()
                    return@launch
                }
                val clipboard = getSystemService(ClipboardManager::class.java) ?: error("手机剪贴板不可用")
                clipboard.setPrimaryClip(ClipData.newPlainText("NXConnect 服务诊断", diagnostics))
                Toast.makeText(this@AboutActivity, "服务诊断已复制到剪贴板", Toast.LENGTH_SHORT).show()
            } catch (cancelled: CancellationException) {
                throw cancelled
            } catch (error: Exception) {
                Toast.makeText(this@AboutActivity, "读取服务诊断失败：${error.message?.take(100) ?: "请重试"}", Toast.LENGTH_LONG).show()
            } finally {
                copyDiagnostics.text = "复制服务诊断"
                copyDiagnostics.isEnabled = true
                updateDiagnosticsVisibility()
            }
        }
    }

    private fun syncCameraTime() {
        val camera = NxApp.camera ?: return
        val ip = NxApp.cameraIp ?: return
        if (!camera.profile.timeSync) return
        syncTime.isEnabled = false
        lifecycleScope.launch {
            if (NxApp.camera !== camera || NxApp.cameraIp != ip) {
                syncTime.isEnabled = true
                return@launch
            }
            val outcome = try {
                camera.syncHttpTime()
            } catch (cancelled: CancellationException) {
                throw cancelled
            } catch (error: Exception) {
                NxCamera.TimeSyncOutcome(NxCamera.TimeSyncOutcome.Status.FAILED,
                    detail = error.message)
            }
            if (NxApp.camera !== camera || NxApp.cameraIp != ip) return@launch
            syncTime.isEnabled = true
            val text = when (outcome.status) {
                NxCamera.TimeSyncOutcome.Status.OK ->
                    "相机时间已同步为 ${outcome.wallclock ?: "手机时间"}"
                NxCamera.TimeSyncOutcome.Status.UNSUPPORTED ->
                    "同步失败：当前相机固件不支持 HTTP 校时，请更新相机端服务"
                NxCamera.TimeSyncOutcome.Status.AUTH_REQUIRED ->
                    "同步失败：相机未开启 HTTP 鉴权，请在相机端开启连接鉴权后重试"
                NxCamera.TimeSyncOutcome.Status.UNAUTHORIZED ->
                    "同步失败：相机鉴权未通过，请重新输入连接密钥"
                NxCamera.TimeSyncOutcome.Status.BUSY ->
                    "同步失败：相机正忙，请稍后重试"
                NxCamera.TimeSyncOutcome.Status.FAILED ->
                    "同步失败：${outcome.detail ?: "请重试"}"
            }
            Toast.makeText(this@AboutActivity, text, Toast.LENGTH_LONG).show()
            if (outcome.ok) loadCameraInfo()
        }
    }
}
