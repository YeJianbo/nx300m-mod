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
package com.nxwa.nxconnect.transfer

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.os.Build
import android.os.IBinder
import android.os.SystemClock
import android.widget.Toast
import androidx.core.app.NotificationCompat
import com.nxwa.nxconnect.NxApp
import com.nxwa.nxconnect.data.MediaEntry
import com.nxwa.nxconnect.net.NxCamera
import com.nxwa.nxconnect.ui.MainActivity
import com.nxwa.nxconnect.ui.PhotoEdits
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import org.json.JSONObject

/**
 * 前台下载服务。
 *
 * 为什么用前台服务：一张 28MP JPG 有 4–8MB，视频往往上百 MB，相机热点下可能耗时数十秒，
 * 批量下载时用户会切走 App，后台普通协程会被系统杀掉。
 */
class DownloadService : Service() {

    private class TaskCancelledException : CancellationException("用户已取消下载")
    private data class ActiveDownload(
        val taskId: String,
        val attempt: Long,
        val target: MediaStoreWriter.Target,
    )

    companion object {
        private const val CHANNEL_ID = "nx_download"
        private const val NOTIF_ID = 4211
        private const val COMPLETE_NOTIF_ID = 4212
        private const val PROGRESS_MAX = 1000
        private const val NOTIFY_MIN_INTERVAL_MS = 650L

        const val ACTION_PROCESS_QUEUE = "com.nxwa.nxconnect.action.PROCESS_QUEUE"
        const val EXTRA_IP = "ip"
        const val EXTRA_FOLDER = "folder"
        const val EXTRA_NAMES = "names"
        const val EXTRA_PATHS = "paths"
        const val EXTRA_SIZES = "sizes"

        fun start(
            ctx: Context,
            ip: String,
            cameraIdentity: String,
            entries: List<MediaEntry>,
            lensMetadata: String? = null,
            groupLabelsByPath: Map<String, String?> = emptyMap(),
        ) {
            if (entries.isEmpty()) return
            val actual = entries.distinctBy { it.relPath }
            val metadataByPath = mutableMapOf<String, String?>()
            if (lensMetadata != null) {
                actual.forEach { metadataByPath[it.relPath] = lensMetadata }
            } else {
                actual.filter { it.ext in setOf("jpg", "jpeg", "srw") }.forEach { entry ->
                    PhotoEdits.get(ctx, entry)?.let { metadataByPath[entry.relPath] = it }
                }
            }
            DownloadQueueState.enqueue(
                ip = ip,
                entries = actual,
                lensMetadataByPath = metadataByPath,
                groupLabelsByPath = groupLabelsByPath,
                cameraIdentity = cameraIdentity,
            )
            startService(ctx, ip)
        }

        fun resume(ctx: Context) {
            if (!DownloadQueueState.hasPendingOrActive()) return
            val ip = NxApp.camera?.ip ?: NxApp.cameraIp ?: ""
            startService(ctx, ip)
        }

        private fun startService(ctx: Context, ip: String) {
            val intent = Intent(ctx, DownloadService::class.java).apply {
                action = ACTION_PROCESS_QUEUE
                putExtra(EXTRA_IP, ip)
            }
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                ctx.startForegroundService(intent)
            } else {
                ctx.startService(intent)
            }
        }
    }

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private val activeDownload = java.util.concurrent.atomic.AtomicReference<ActiveDownload?>()
    private lateinit var nm: NotificationManager
    private var workerJob: Job? = null
    private var latestStartId = 0
    @Volatile
    private var lastNotifyElapsedMs = 0L

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        nm = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        createChannel()
    }

    private fun createChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val ch = NotificationChannel(
                CHANNEL_ID,
                "照片与视频下载",
                NotificationManager.IMPORTANCE_LOW,
            ).apply {
                description = "从相机下载照片与视频到手机相册"
                setSound(null, null)
                enableVibration(false)
                enableLights(false)
                setShowBadge(false)
            }
            nm.createNotificationChannel(ch)
        }
    }

    private fun buildContentIntent(): PendingIntent = PendingIntent.getActivity(
        this,
        0,
        Intent(this, MainActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP or Intent.FLAG_ACTIVITY_SINGLE_TOP),
        PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_IMMUTABLE,
    )

    private fun buildProgressNotification(snap: DownloadQueueSnapshot): Notification {
        val current = snap.currentTask
        val title = when {
            current != null && snap.batchTotalCount > 1 ->
                "正在下载 (${(snap.batchFinishedCount + 1).coerceAtMost(snap.batchTotalCount)}/${snap.batchTotalCount})"
            current != null -> "正在下载 ${current.displayName}"
            snap.pendingCount > 0 -> "准备下载 (${snap.pendingCount} 项)"
            else -> "照片传输队列"
        }

        val text = if (current != null) {
            val speedText = if (snap.currentSpeedBytesPerSec > 0L) {
                " · ${DownloadQueueState.formatSpeed(snap.currentSpeedBytesPerSec)}"
            } else {
                ""
            }
            val progressText = if (current.totalBytes > 0L) {
                "${DownloadQueueState.formatPercent(current.progressPercent)}$speedText"
            } else {
                "已收 ${DownloadQueueState.formatBytes(current.bytesRead)}$speedText"
            }
            if (snap.batchTotalCount > 1) "${current.displayName} · $progressText" else progressText
        } else {
            "正在处理下载队列…"
        }

        val builder = NotificationCompat.Builder(this, CHANNEL_ID)
            .setContentTitle(title)
            .setContentText(text)
            .setSmallIcon(android.R.drawable.stat_sys_download)
            .setOngoing(true)
            .setOnlyAlertOnce(true)
            .setSilent(true)
            .setPriority(NotificationCompat.PRIORITY_LOW)
            .setContentIntent(buildContentIntent())

        if (snap.overallIndeterminate || (current == null && snap.pendingCount > 0)) {
            builder.setProgress(0, 0, true)
        } else {
            builder.setProgress(PROGRESS_MAX, snap.overallPermille.coerceIn(0, PROGRESS_MAX), false)
        }
        return builder.build()
    }

    private fun buildCompletionNotification(summary: String): Notification =
        NotificationCompat.Builder(this, CHANNEL_ID)
            .setContentTitle("下载完成")
            .setContentText(summary)
            .setSmallIcon(android.R.drawable.stat_sys_download_done)
            .setOngoing(false)
            .setOnlyAlertOnce(true)
            .setSilent(true)
            .setAutoCancel(true)
            .setPriority(NotificationCompat.PRIORITY_LOW)
            .setContentIntent(buildContentIntent())
            .setProgress(0, 0, false)
            .build()

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        latestStartId = startId

        // 兼容直接携带 EXTRA_PATHS / EXTRA_NAMES 的调用
        enqueueLegacyIntentIfNeeded(intent)

        val snap = DownloadQueueState.snapshot.value
        startForeground(NOTIF_ID, buildProgressNotification(snap))

        if (!DownloadQueueState.hasPendingOrActive()) {
            stopForeground(STOP_FOREGROUND_REMOVE)
            stopSelfResult(startId)
            return START_NOT_STICKY
        }

        if (workerJob == null || workerJob?.isCompleted == true) {
            workerJob = scope.launch {
                processQueue()
            }
        }

        return START_NOT_STICKY
    }

    private fun enqueueLegacyIntentIfNeeded(intent: Intent?) {
        if (intent == null || intent.action == ACTION_PROCESS_QUEUE) return
        val ip = intent.getStringExtra(EXTRA_IP) ?: return
        val folder = intent.getStringExtra(EXTRA_FOLDER) ?: ""
        val names = intent.getStringArrayExtra(EXTRA_NAMES) ?: emptyArray()
        val paths = intent.getStringArrayExtra(EXTRA_PATHS)
        val sizes = intent.getLongArrayExtra(EXTRA_SIZES) ?: longArrayOf()
        val entries = if (paths != null) {
            paths.mapIndexed { index, path ->
                MediaEntry(path.substringBeforeLast('/', ""), path.substringAfterLast('/'), sizes.getOrElse(index) { -1L })
            }
        } else {
            names.map { MediaEntry(folder, it) }
        }
        if (entries.isEmpty()) return
        val explicitMetadata = intent.getStringExtra("lens_metadata")
        val photoEdits = JSONObject(intent.getStringExtra("photo_edits") ?: "{}")
        val metadataByPath = entries.associate { entry ->
            entry.relPath to (explicitMetadata ?: photoEdits.optString(entry.relPath).takeIf { it.isNotBlank() })
        }
        DownloadQueueState.enqueue(ip, entries, metadataByPath)
    }

    private suspend fun processQueue() {
        while (currentCoroutineContext().isActive) {
            val task = DownloadQueueState.nextPendingTask()
            if (task == null) {
                val shouldContinue = withContext(Dispatchers.Main) {
                    if (DownloadQueueState.hasPendingOrActive()) {
                        true
                    } else {
                        finalizeStopOnMain()
                        false
                    }
                }
                if (shouldContinue) continue else break
            }

            if (task.cameraIdentity == null) {
                DownloadQueueState.markFailed(
                    task.id,
                    "这条下载任务没有相机身份，请从相册重新选择照片",
                    task.attempt,
                )
                maybeNotifyProgress(force = true)
                continue
            }

            val camera = NxApp.camera
            if (camera == null) {
                DownloadQueueState.markFailed(task.id, "相机连接已断开", task.attempt)
                maybeNotifyProgress(force = true)
                continue
            }

            if (camera.downloadIdentity != task.cameraIdentity ||
                !camera.isCurrentConnection() || NxApp.camera !== camera
            ) {
                DownloadQueueState.markFailed(
                    task.id,
                    "当前连接的相机与下载任务不一致，请连接原相机或重新选择照片",
                    task.attempt,
                )
                maybeNotifyProgress(force = true)
                continue
            }

            downloadSingleTask(camera, task)
        }
    }

    private suspend fun downloadSingleTask(camera: NxCamera, task: DownloadTask) {
        val entry = task.entry
        val initialTotal = entry.size.takeIf { it > 0L } ?: -1L
        if (!DownloadQueueState.markDownloading(task.id, initialTotal, task.attempt)) return
        maybeNotifyProgress(force = true)

        val ensureCurrent = {
            if (DownloadQueueState.isCancelRequested(task.id, task.attempt)) {
                throw TaskCancelledException()
            }
            check(task.cameraIdentity != null && camera.downloadIdentity == task.cameraIdentity &&
                camera.isCurrentConnection() && NxApp.camera === camera
            ) { "相机连接已改变，请连接原相机或重新选择照片" }
        }

        try {
            currentCoroutineContext().ensureActive()
            ensureCurrent()
        } catch (e: TaskCancelledException) {
            DownloadQueueState.markCancelled(task.id, task.attempt)
            maybeNotifyProgress(force = true)
            return
        } catch (e: CancellationException) {
            DownloadQueueState.markCancelled(task.id, task.attempt)
            throw e
        } catch (e: Exception) {
            val msg = e.message ?: "相机连接已改变"
            NxApp.log("${entry.name} 下载失败：$msg")
            DownloadQueueState.markFailed(task.id, msg, task.attempt)
            maybeNotifyProgress(force = true)
            return
        }

        val target = try {
            MediaStoreWriter.createImageTarget(this@DownloadService, entry.name)
        } catch (e: Exception) {
            val msg = "创建文件失败：${e.message ?: "未知错误"}"
            NxApp.log("${entry.name} 下载失败 $msg")
            DownloadQueueState.markFailed(task.id, msg, task.attempt)
            maybeNotifyProgress(force = true)
            return
        }

        val active = ActiveDownload(task.id, task.attempt, target)
        activeDownload.set(active)
        try {
            currentCoroutineContext().ensureActive()
            var knownTotal = initialTotal
            val received = camera.downloadMedia(
                entry = entry,
                ensureCurrent = ensureCurrent,
                onProgress = { done, httpTotal ->
                    ensureCurrent()
                    if (httpTotal > 0L) knownTotal = httpTotal
                    DownloadQueueState.updateProgress(task.id, done, knownTotal, task.attempt)
                    maybeNotifyProgress(force = false)
                },
                onChunk = { buf, len ->
                    ensureCurrent()
                    target.output?.write(buf, 0, len)
                },
            )
            ensureCurrent()
            currentCoroutineContext().ensureActive()
            MediaStoreWriter.finish(this@DownloadService, target, task.lensMetadata)
            currentCoroutineContext().ensureActive()
            ensureCurrent()
            activeDownload.compareAndSet(active, null)
            if (!DownloadQueueState.markCompleted(
                    task.id,
                    savedPath = target.displayPath,
                    finalBytes = received,
                    expectedAttempt = task.attempt,
                )
            ) {
                MediaStoreWriter.abort(this@DownloadService, target)
                DownloadQueueState.markCancelled(task.id, task.attempt)
                maybeNotifyProgress(force = true)
                return
            }
            NxApp.log("下载完成 ${entry.name} → ${target.displayPath}")
            maybeNotifyProgress(force = true)
        } catch (e: TaskCancelledException) {
            MediaStoreWriter.abort(this@DownloadService, target)
            DownloadQueueState.markCancelled(task.id, task.attempt)
            NxApp.log("已取消下载 ${entry.name}")
            maybeNotifyProgress(force = true)
        } catch (e: Exception) {
            if (e is CancellationException) {
                MediaStoreWriter.abort(this@DownloadService, target)
                DownloadQueueState.markCancelled(task.id, task.attempt)
                throw e
            }
            val msg = e.message?.take(120) ?: "未知错误"
            NxApp.log("${entry.name} 下载失败：$msg")
            MediaStoreWriter.abort(this@DownloadService, target)
            DownloadQueueState.markFailed(task.id, msg, task.attempt)
            maybeNotifyProgress(force = true)
        } finally {
            activeDownload.compareAndSet(active, null)
        }
    }

    private fun maybeNotifyProgress(force: Boolean) {
        val now = SystemClock.elapsedRealtime()
        if (!force && now - lastNotifyElapsedMs < NOTIFY_MIN_INTERVAL_MS) return
        lastNotifyElapsedMs = now
        val snap = DownloadQueueState.snapshot.value
        if (!snap.hasActive && !force) return
        try {
            nm.notify(NOTIF_ID, buildProgressNotification(snap))
        } catch (_: Exception) {
            // 通知权限被拒时忽略
        }
    }

    private fun finalizeStopOnMain() {
        workerJob = null
        val snap = DownloadQueueState.snapshot.value
        val ok = snap.batchCompletedCount
        val failed = snap.batchFailedCount
        val firstError = snap.firstError

        if (failed > 0 && !firstError.isNullOrBlank()) {
            try {
                Toast.makeText(
                    this@DownloadService,
                    "下载失败：$firstError",
                    Toast.LENGTH_LONG,
                ).show()
            } catch (_: Exception) {
                // 后台线程或部分 ROM 限制弹窗时忽略
            }
        }

        stopForeground(STOP_FOREGROUND_REMOVE)
        if (ok > 0 || failed > 0) {
            val summary = "完成：成功 $ok 个" + if (failed > 0) "，失败 $failed 个" else ""
            try {
                nm.notify(COMPLETE_NOTIF_ID, buildCompletionNotification(summary))
            } catch (_: Exception) {
            }
        }
        stopSelfResult(latestStartId)
    }

    override fun onDestroy() {
        scope.cancel()
        activeDownload.getAndSet(null)?.let { active ->
            val cancelled = DownloadQueueState.cancelTask(active.taskId, active.attempt) ||
                DownloadQueueState.isCancelRequested(active.taskId, active.attempt)
            if (cancelled) MediaStoreWriter.abort(this, active.target)
        }
        super.onDestroy()
    }
}
