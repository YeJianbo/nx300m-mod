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
import android.os.PowerManager
import android.os.SystemClock
import android.widget.Toast
import androidx.core.app.NotificationCompat
import com.nxwa.nxconnect.NxApp
import com.nxwa.nxconnect.data.MediaEntry
import com.nxwa.nxconnect.data.MediaGroup
import com.nxwa.nxconnect.net.NxCamera
import com.nxwa.nxconnect.net.NxException
import com.nxwa.nxconnect.ui.MainActivity
import com.nxwa.nxconnect.ui.MediaDownloads
import com.nxwa.nxconnect.ui.PhotoEdits
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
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
    /** Collected watcher data must not be committed (card/session changed mid-cycle). */
    private class WatchAbortException(message: String) : Exception(message)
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
        private const val WATCH_POLL_MS = 3_000L
        private const val WATCH_POLL_BUSY_MS = 5_000L
        private const val WATCH_POLL_FALLBACK_MS = 10_000L
        private const val WATCH_FULL_SCAN_MS = 60_000L

        const val ACTION_PROCESS_QUEUE = "com.nxwa.nxconnect.action.PROCESS_QUEUE"
        const val ACTION_START_WATCH = "com.nxwa.nxconnect.action.START_WATCH"
        const val ACTION_STOP_WATCH = "com.nxwa.nxconnect.action.STOP_WATCH"
        const val EXTRA_CAMERA_IDENTITY = "camera_identity"
        const val EXTRA_FORCE_REBASELINE = "force_rebaseline"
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
            cardIdentity: String? = null,
            cardOrigin: CardOrigin = CardOrigin.UNKNOWN,
            connectionToken: String? = null,
        ): Boolean {
            if (entries.isEmpty()) return false
            val actual = entries.distinctBy { it.relPath }
            // Local edits apply only under the task's frozen source scope.
            val editScope = PhotoEdits.scope(cameraIdentity, cardIdentity, cardOrigin, connectionToken)
            val metadataByPath = mutableMapOf<String, String?>()
            if (lensMetadata != null) {
                actual.forEach { metadataByPath[it.relPath] = lensMetadata }
            } else {
                actual.filter { it.ext in setOf("jpg", "jpeg", "srw") }.forEach { entry ->
                    PhotoEdits.get(ctx, entry, editScope)?.let { metadataByPath[entry.relPath] = it }
                }
            }
            val added = DownloadQueueState.enqueue(
                ip = ip,
                entries = actual,
                lensMetadataByPath = metadataByPath,
                groupLabelsByPath = groupLabelsByPath,
                cameraIdentity = cameraIdentity,
                cardIdentity = cardIdentity,
                cardOrigin = cardOrigin,
                connectionToken = connectionToken,
            )
            // Fully de-duplicated enqueues added nothing: report failure and
            // do not (re)start the service for work that is not new.
            if (added.isEmpty()) return false
            startService(ctx, ip)
            return true
        }

        /** Starts the tethered watcher when the user enabled it and a camera is connected. */
        fun startWatcherIfEnabled(ctx: Context) {
            if (AutoTransferPrefs.mode(ctx) == AutoTransferMode.OFF) return
            val camera = NxApp.camera ?: return
            startWatch(ctx, camera, AutoTransferPrefs.rebaselinePending(ctx))
        }

        fun startWatch(ctx: Context, camera: NxCamera, forceRebaseline: Boolean = false) {
            val intent = Intent(ctx, DownloadService::class.java).apply {
                action = ACTION_START_WATCH
                putExtra(EXTRA_IP, camera.ip)
                putExtra(EXTRA_CAMERA_IDENTITY, camera.downloadIdentity)
                putExtra(EXTRA_FORCE_REBASELINE, forceRebaseline)
            }
            try {
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                    ctx.startForegroundService(intent)
                } else {
                    ctx.startService(intent)
                }
            } catch (_: Exception) {
                // Background-start limits: the next user-visible connect retries.
            }
        }

        /** Disconnect path: skip service startup entirely when never enabled. */
        fun stopWatcher(ctx: Context) {
            if (AutoTransferPrefs.mode(ctx) == AutoTransferMode.OFF) return
            stopWatcherNow(ctx)
        }

        /** Explicit user close: always deliver STOP, even though mode is already OFF. */
        fun stopWatcherNow(ctx: Context) {
            try {
                ctx.startService(Intent(ctx, DownloadService::class.java).apply {
                    action = ACTION_STOP_WATCH
                })
            } catch (_: Exception) {
            }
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
    private var watchJob: Job? = null
    private val watchSession = java.util.concurrent.atomic.AtomicLong(0L)
    @Volatile
    private var watchedIdentity: String? = null
    private var watchState: AutoTransferWatchState? = null
    private var watchScopeKey: String? = null
    private var watchCardId: String? = null
    private var watchEstablished = false
    private var watchForceRebaseline = false
    private var lastFullScanMs = 0L
    private var lastWatchOverflow = -1L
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
        if (!snap.hasActive && watchedIdentity != null) {
            return NotificationCompat.Builder(this, CHANNEL_ID)
                .setContentTitle("边拍边传")
                .setContentText("等待新照片")
                .setSmallIcon(android.R.drawable.stat_sys_download)
                .setOngoing(true)
                .setOnlyAlertOnce(true)
                .setSilent(true)
                .setPriority(NotificationCompat.PRIORITY_LOW)
                .setContentIntent(buildContentIntent())
                .setProgress(0, 0, true)
                .build()
        }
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

        if (intent?.action == ACTION_STOP_WATCH) {
            watchSession.incrementAndGet()
            watchJob?.cancel()
            watchJob = null
            watchedIdentity = null
            watchState = null
            watchScopeKey = null
            watchEstablished = false
            if (!DownloadQueueState.hasPendingOrActive()) {
                stopForeground(STOP_FOREGROUND_REMOVE)
                stopSelfResult(startId)
            }
            return START_NOT_STICKY
        }

        // 兼容直接携带 EXTRA_PATHS / EXTRA_NAMES 的调用
        enqueueLegacyIntentIfNeeded(intent)

        val snap = DownloadQueueState.snapshot.value
        startForeground(NOTIF_ID, buildProgressNotification(snap))

        if (intent?.action == ACTION_START_WATCH) {
            val identity = intent.getStringExtra(EXTRA_CAMERA_IDENTITY)
                ?: NxApp.camera?.downloadIdentity
            val camera = NxApp.camera
            if (identity != null && camera != null && camera.downloadIdentity == identity) {
                val session = watchSession.incrementAndGet()
                // Pending-rebaseline marker clears only after a new baseline is established.
                watchForceRebaseline = intent.getBooleanExtra(EXTRA_FORCE_REBASELINE, false)
                watchJob?.cancel()
                watchedIdentity = identity
                watchState = null
                watchScopeKey = null
                watchCardId = null
                watchEstablished = false
                lastFullScanMs = 0L
                lastWatchOverflow = -1L
                watchJob = scope.launch { watchLoop(identity, session) }
            }
        }

        if (!DownloadQueueState.hasPendingOrActive() && watchJob?.isActive != true) {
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
                    } else if (watchJob?.isActive == true) {
                        try {
                            nm.notify(NOTIF_ID, buildProgressNotification(DownloadQueueState.snapshot.value))
                        } catch (_: Exception) {
                        }
                        false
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

            val cardProblem = verifyTaskCard(camera, task)
            if (cardProblem != null) {
                DownloadQueueState.markFailed(task.id, cardProblem, task.attempt)
                maybeNotifyProgress(force = true)
                continue
            }

            downloadSingleTask(camera, task)
        }
    }

    /**
     * Re-checks the card session immediately before the GET for this attempt:
     * a same-camera card swap after queueing (or retry) must fail the task
     * instead of fetching a same-path file from the wrong card. The task's
     * frozen origin is never upgraded here: a tokenless task is claimed by
     * no newly seen token, and a reconnect never adopts a tokenless task.
     */
    private suspend fun verifyTaskCard(camera: NxCamera, task: DownloadTask): String? {
        // Fresh probe this attempt, with bounded cancellable retries on transient
        // failure (e.g. 503 while a card swap is in flight). A probe failure is
        // UNRESOLVED -- never treated as a pass, and never substituted with a
        // stale cached token. Tokenless tasks pass only on their originating
        // connection while the probe stays explicitly tokenless.
        val bound = task.cardIdentity
        val origin = if (bound != null) CardOrigin.BOUND else task.cardOrigin
        val sameConnection = task.connectionToken != null &&
            task.connectionToken == DownloadConnectionTokens.tokenFor(camera)
        val retryDelaysMs = longArrayOf(400L, 1_200L)
        for (attempt in 0..retryDelaysMs.size) {
            if (attempt > 0) {
                if (DownloadQueueState.isCancelRequested(task.id, task.attempt)) return "已取消下载"
                delay(retryDelaysMs[attempt - 1])
                currentCoroutineContext().ensureActive()
            }
            val snapshot = try {
                camera.mediaChanges()
            } catch (e: CancellationException) {
                throw e
            } catch (_: Exception) {
                continue
            }
            val decision = AutoTransferWatch.downloadCardDecision(
                boundCardId = bound,
                origin = origin,
                seenToken = snapshot?.cardId,
                probeState = if (snapshot == null) CardProbeState.UNSUPPORTED else CardProbeState.SUPPORTED,
                sameConnection = sameConnection,
            )
            return when (decision) {
                CardProbeDecision.ALLOW -> null
                CardProbeDecision.MISMATCH ->
                    "当前连接的卡与下载任务不一致，请连接原卡或重新选择照片"
                CardProbeDecision.UNRESOLVED -> "无法核对当前卡，下载未执行，请稍后重试"
            }
        }
        // Transient failures exhausted: refuse the attempt (caller aborts any
        // target and does not publish). A retry by the user re-probes fresh.
        return "无法核对当前卡，下载未执行，请稍后重试"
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
            val currentTask = DownloadQueueState.snapshot.value.tasks
                .firstOrNull { it.id == task.id } ?: task
            val boundCard = currentTask.cardIdentity
            check(task.cameraIdentity != null && camera.downloadIdentity == task.cameraIdentity &&
                camera.isCurrentConnection() && NxApp.camera === camera
            ) { "相机连接已改变，请连接原相机或重新选择照片" }
            if (boundCard != null) {
                // The mutable cache is only an early-abort signal mid-transfer;
                // the fresh probes bracketing GET/publish are authoritative.
                check(camera.cardIdentity == null || camera.cardIdentity == boundCard) {
                    "相机连接已改变，请连接原相机或重新选择照片"
                }
            } else {
                // Tokenless origins stay on their connection and tokenless:
                // a token appearing mid-transfer is a changed source.
                check(camera.cardIdentity == null && currentTask.connectionToken != null &&
                    currentTask.connectionToken == DownloadConnectionTokens.tokenFor(camera)
                ) { "相机连接已改变，请连接原相机或重新选择照片" }
            }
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
            val currentTask = DownloadQueueState.snapshot.value.tasks
                .firstOrNull { it.id == task.id } ?: task
            val cardProblem = verifyTaskCard(camera, currentTask)
            if (cardProblem != null) {
                MediaStoreWriter.abort(this@DownloadService, target)
                DownloadQueueState.markFailed(task.id, cardProblem, task.attempt)
                maybeNotifyProgress(force = true)
                return
            }
            ensureCurrent()
            // 照片定位开启时按拍摄时间匹配记录写入 JPEG 副本；无匹配留空，SRW 原文件不改。
            val geoPoint = if (entry.ext in setOf("jpg", "jpeg")) geoPointFor(entry, target, camera) else null
            ensureCurrent()
            MediaStoreWriter.finish(this@DownloadService, target, task.lensMetadata, geoPoint = geoPoint)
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

    private fun geoPointFor(entry: MediaEntry, target: MediaStoreWriter.Target, camera: NxCamera): com.nxwa.nxconnect.data.GeoPoint? {
        // Capture time comes only from the downloaded file's own EXIF; the listing
        // mtime is the card file's modification time and copy-heavy cards rewrite
        // it, so it must never place an old photo at today's location.
        val captureExif = runCatching {
            target.closeOutput()
            if (target.uri != null) {
                contentResolver.openFileDescriptor(target.uri, "r")?.use { fd ->
                    com.nxwa.nxconnect.data.GeoTagging.captureExif(
                        androidx.exifinterface.media.ExifInterface(fd.fileDescriptor),
                    )
                }
            } else {
                com.nxwa.nxconnect.data.GeoTagging.captureExif(
                    androidx.exifinterface.media.ExifInterface(target.displayPath),
                )
            }
        }.getOrNull() ?: com.nxwa.nxconnect.data.CaptureExif()
        // Explicit EXIF offset wins; offset-less originals use this connection's
        // verified time-sync basis (post-sync photos only), never mtime/timezone guesses.
        val captureMs = com.nxwa.nxconnect.data.CaptureTime.resolveForGps(captureExif, camera.syncedClockBasis)
        return com.nxwa.nxconnect.data.GeoTagging.geoPointFor(this@DownloadService, captureMs)
    }

    private suspend fun watchLoop(identity: String, session: Long) {
        val wakeLock = (getSystemService(Context.POWER_SERVICE) as? PowerManager)
            ?.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "nxconnect:auto-transfer")
            ?.apply { setReferenceCounted(false) }
        try {
            while (currentCoroutineContext().isActive) {
                val camera = NxApp.camera
                val mode = AutoTransferPrefs.mode(this@DownloadService)
                if (mode == AutoTransferMode.OFF || camera == null ||
                    camera.downloadIdentity != identity || !camera.isCurrentConnection() ||
                    watchedIdentity != identity || watchSession.get() != session
                ) break
                val delayMs = try {
                    try {
                        wakeLock?.acquire(15_000L)
                        watchCycle(camera, identity, mode, session)
                    } finally {
                        if (wakeLock?.isHeld == true) wakeLock.release()
                    }
                } catch (e: CancellationException) {
                    throw e
                } catch (e: WatchAbortException) {
                    NxApp.log("边拍边传本轮跳过：${e.message ?: "卡已变更"}")
                    3_000L
                } catch (e: Exception) {
                    NxApp.log("边拍边传轮询失败：${e.message ?: "未知错误"}")
                    5_000L
                }
                delay(delayMs)
            }
        } finally {
            // Only the current session may clear watcher state: a superseded
            // loop (rapid off/on, camera switch) must not kill its successor.
            if (watchSession.get() == session) {
                watchJob = null
                watchState = null
                watchScopeKey = null
                watchEstablished = false
                watchedIdentity = null
                try {
                    withContext(Dispatchers.Main) {
                        if (!DownloadQueueState.hasPendingOrActive()) {
                            stopForeground(STOP_FOREGROUND_REMOVE)
                            stopSelf()
                        } else {
                            maybeNotifyProgress(force = true)
                        }
                    }
                } catch (_: CancellationException) {
                }
            }
        }
    }

    private fun ensureWatchSession(session: Long) {
        if (watchSession.get() != session) throw CancellationException("watch superseded")
    }

    /**
     * Fresh card recheck before committing data collected across several
     * requests in one cycle. Only called when the cycle actually read
     * directories, so idle cycles cost no extra request. Any doubt
     * (instance/session/card changed, probe unsupported or failing)
     * aborts the cycle without committing collected data.
     */
    private suspend fun recheckWatchCard(
        camera: NxCamera,
        session: Long,
        expectedCardId: String?,
    ) {
        ensureWatchSession(session)
        if (NxApp.camera !== camera) throw WatchAbortException("camera changed")
        val fresh = try {
            camera.mediaChanges()
        } catch (e: CancellationException) {
            throw e
        } catch (_: Exception) {
            throw WatchAbortException("card recheck failed")
        }
        ensureWatchSession(session)
        if (NxApp.camera !== camera) throw WatchAbortException("camera changed")
        if (fresh == null || fresh.cardId != expectedCardId) {
            throw WatchAbortException("card changed")
        }
    }

    private suspend fun watchCycle(
        camera: NxCamera,
        identity: String,
        mode: AutoTransferMode,
        session: Long,
    ): Long {
        val now = SystemClock.elapsedRealtime()
        val downloading = DownloadQueueState.snapshot.value.currentTask != null
        val changes = camera.mediaChanges()
        ensureWatchSession(session)
        if (changes == null) {
            return fallbackCycle(camera, identity, mode, now, downloading, session)
        }
        val cardId = changes.cardId
        val scope = AutoTransferWatch.scopeKey(identity, cardId)
        if (scope != watchScopeKey) {
            watchScopeKey = scope
            watchCardId = cardId
            watchEstablished = false
            lastFullScanMs = 0L
            lastWatchOverflow = -1L
            watchState = if (AutoTransferWatch.isPersistable(identity, cardId)) {
                AutoTransferPrefs.loadState(this@DownloadService, scope)
            } else {
                null
            }
            if (watchState != null) {
                watchState!!.cardId = cardId
                watchEstablished = true
            }
        }
        if (watchForceRebaseline && watchState != null) {
            // Explicit off->on: discard the resumed baseline, rebuild from now.
            watchState = null
            watchEstablished = false
        }
        val state = watchState
        if (state == null) {
            // First sight of this camera+card: snapshot everything, emit nothing.
            val rootListing = camera.listDir("")
            ensureWatchSession(session)
            if (!rootListing.ok) throw NxException("读取 DCIM 失败：${rootListing.err}")
            val rootDirs = rootListing.dirs
            val folders = (changes.folders.map { it.name } + rootDirs).distinct()
            val snaps = folders.map { folder ->
                val files = camera.listMedia(folder)
                ensureWatchSession(session)
                folder to files
            }
            recheckWatchCard(camera, session, cardId)
            val fresh = AutoTransferWatchState(cardId)
            fresh.establish(snaps.map { it.second })
            changes.folders.forEach { fresh.putFolderRev(it.name, it.rev) }
            watchState = fresh
            watchEstablished = true
            watchForceRebaseline = false
            AutoTransferPrefs.clearRebaselinePending(this@DownloadService)
            lastFullScanMs = now
            lastWatchOverflow = changes.watchOverflow
            persistWatchState(session)
            NxApp.log("边拍边传已建立基线（${snaps.sumOf { it.second.size }} 个文件）")
            return WATCH_POLL_MS
        }
        if (downloading) return WATCH_POLL_BUSY_MS

        val overflowChanged = changes.watchOverflow != lastWatchOverflow
        val full = overflowChanged || now - lastFullScanMs >= WATCH_FULL_SCAN_MS
        val currentNames = changes.folders.mapTo(HashSet()) { it.name }
        // Applied only at commit time, after the fresh card recheck.
        val droppedFolders = state.folderRevs.keys.filter { it !in currentNames }.toSet()

        val candidateDueMs = state.nextCandidateDueMs()
        val candidateFolders = if (candidateDueMs != null && now >= candidateDueMs) {
            state.candidateFolders().filterTo(HashSet()) { it !in droppedFolders }
        } else {
            emptySet()
        }
        val toFetch = mutableListOf<Pair<String, List<ClosedSnap>>>()
        for (rev in changes.folders) {
            if (full || state.folderRevs[rev.name] != rev.rev || rev.name in candidateFolders) {
                toFetch.add(rev.name to rev.closed.map {
                    ClosedSnap(rev.name, it.name, it.size, it.mtimeMs)
                })
            }
        }
        if (full) {
            val known = toFetch.mapTo(HashSet()) { it.first }
            for (dir in camera.listDir("").dirs) {
                if (dir !in known) toFetch.add(dir to emptyList())
            }
        }
        for (folder in candidateFolders) {
            if (folder !in currentNames && toFetch.none { it.first == folder }) {
                toFetch.add(folder to emptyList())
            }
        }
        var didReadDirectories = toFetch.isNotEmpty()
        val collected = mutableListOf<Triple<String, List<MediaEntry>, List<ClosedSnap>>>()
        for ((folder, closed) in toFetch) {
            val files = try {
                camera.listMedia(folder)
            } catch (e: CancellationException) {
                throw e
            } catch (_: Exception) {
                continue
            }
            ensureWatchSession(session)
            collected.add(Triple(folder, files, closed))
        }
        if (full) didReadDirectories = true
        if (didReadDirectories) recheckWatchCard(camera, session, cardId)
        // Commit point: everything below derives from the initial probe verified just now.
        lastWatchOverflow = changes.watchOverflow
        droppedFolders.forEach { state.dropFolder(it) }
        val emitted = mutableListOf<MediaEntry>()
        for ((folder, files, closed) in collected) {
            emitted.addAll(state.onFolder(folder, files, closed, now, mode))
            val revNow = changes.folders.firstOrNull { it.name == folder }?.rev
            if (revNow != null) state.putFolderRev(folder, revNow)
        }
        if (full) lastFullScanMs = now
        ensureWatchSession(session)
        if (emitted.isNotEmpty()) enqueueAuto(
            camera, identity, cardId,
            if (cardId != null) CardOrigin.BOUND else CardOrigin.TOKENLESS,
            emitted, state, session,
        )
        persistWatchState(session)
        val nextDue = state.nextCandidateDueMs()
        return if (nextDue != null) {
            minOf(WATCH_POLL_MS, (nextDue - now).coerceIn(500L, WATCH_POLL_MS))
        } else {
            WATCH_POLL_MS
        }
    }

    /** Unsupported-probe path: dirlist polling only, per-connection baseline, never persisted. */
    private suspend fun fallbackCycle(
        camera: NxCamera,
        identity: String,
        mode: AutoTransferMode,
        now: Long,
        downloading: Boolean,
        session: Long,
    ): Long {
        if (downloading && watchEstablished) return WATCH_POLL_FALLBACK_MS
        val root = camera.listDir("")
        ensureWatchSession(session)
        if (!root.ok) throw NxException("读取 DCIM 失败：${root.err}")
        val folders = (root.dirs + (watchState?.folderRevs?.keys ?: emptySet())).distinct()
        val state = watchState ?: AutoTransferWatchState(null).also { fresh ->
            val snaps = folders.map { folder ->
                val files = camera.listMedia(folder)
                ensureWatchSession(session)
                files
            }
            ensureWatchSession(session)
            if (NxApp.camera !== camera) throw WatchAbortException("camera changed")
            fresh.establish(snaps)
            watchState = fresh
            watchScopeKey = "fallback:$identity"
            watchCardId = null
            watchEstablished = true
            watchForceRebaseline = false
            AutoTransferPrefs.clearRebaselinePending(this@DownloadService)
            NxApp.log("边拍边传已建立基线（无卡会话识别，本次连接不拉历史）")
        }
        val collected = mutableListOf<Pair<String, List<MediaEntry>>>()
        for (folder in folders) {
            val files = try {
                camera.listMedia(folder)
            } catch (e: CancellationException) {
                throw e
            } catch (_: Exception) {
                continue
            }
            ensureWatchSession(session)
            collected.add(folder to files)
        }
        ensureWatchSession(session)
        if (NxApp.camera !== camera) throw WatchAbortException("camera changed")
        val emitted = mutableListOf<MediaEntry>()
        for ((folder, files) in collected) {
            emitted.addAll(state.onFolder(folder, files, emptyList(), now, mode))
        }
        ensureWatchSession(session)
        if (emitted.isNotEmpty()) enqueueAuto(camera, identity, null, CardOrigin.UNSUPPORTED, emitted, state, session)
        return WATCH_POLL_FALLBACK_MS
    }

    private fun enqueueAuto(
        camera: NxCamera,
        identity: String,
        cardId: String?,
        cardOrigin: CardOrigin,
        emitted: List<MediaEntry>,
        state: AutoTransferWatchState,
        session: Long,
    ) {
        if (NxApp.camera !== camera || watchSession.get() != session) return
        // Exact-source de-duplication only: a same-path task from another
        // card, another origin, or another connection never swallows this
        // source's newly emitted file (and is never settled by it).
        val connectionToken = DownloadConnectionTokens.tokenFor(camera)
        val queued = DownloadQueueState.snapshot.value.tasks.filter { task ->
            AutoTransferWatch.autoSourceMatches(
                queuedCameraIdentity = task.cameraIdentity,
                queuedCardIdentity = task.cardIdentity,
                queuedOrigin = task.cardOrigin,
                queuedConnectionToken = task.connectionToken,
                autoCameraIdentity = identity,
                autoCardIdentity = cardId,
                autoOrigin = cardOrigin,
                autoConnectionToken = connectionToken,
            ) && emitted.any { it.relPath == task.entry.relPath }
        }
        if (queued.isNotEmpty()) state.settleExisting(queued.map { it.entry })
        val queuedPaths = queued.mapTo(HashSet()) { it.entry.relPath }
        val fresh = emitted.filter { it.relPath !in queuedPaths }
        if (fresh.isEmpty() || NxApp.camera !== camera || watchSession.get() != session) return
        start(
            this@DownloadService,
            camera.ip,
            identity,
            fresh,
            groupLabelsByPath = MediaDownloads.buildGroupLabels(fresh, MediaGroup.group(fresh)),
            cardIdentity = cardId,
            cardOrigin = cardOrigin,
            connectionToken = connectionToken,
        )
    }

    private fun persistWatchState(session: Long) {
        if (watchSession.get() != session) return
        val scope = watchScopeKey ?: return
        val identity = watchedIdentity ?: return
        val state = watchState ?: return
        if (!state.dirty) return
        if (AutoTransferWatch.isPersistable(identity, watchCardId)) {
            AutoTransferPrefs.saveState(this@DownloadService, scope, state)
            state.dirty = false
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
