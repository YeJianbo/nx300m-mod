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

import com.nxwa.nxconnect.data.MediaEntry
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import java.util.Locale
import java.util.concurrent.atomic.AtomicLong

enum class DownloadTaskStatus {
    PENDING,
    DOWNLOADING,
    COMPLETED,
    FAILED,
    CANCELLED,
}

data class DownloadTask(
    val id: String,
    val batchId: Long,
    val entry: MediaEntry,
    val ip: String,
    val attempt: Long = 0L,
    val cameraIdentity: String? = null,
    val cardIdentity: String? = null,
    /** Card basis frozen at selection/enqueue time; retained across retries. */
    val cardOrigin: CardOrigin = CardOrigin.UNKNOWN,
    /** Per-connection-instance token; only tokenless tasks are bound to it. */
    val connectionToken: String? = null,
    val displayName: String = entry.name,
    val groupLabel: String? = null,
    val lensMetadata: String? = null,
    val status: DownloadTaskStatus = DownloadTaskStatus.PENDING,
    val bytesRead: Long = 0L,
    val totalBytes: Long = entry.size.takeIf { it > 0L } ?: -1L,
    val speedBytesPerSec: Long = 0L,
    val errorMessage: String? = null,
    val savedPath: String? = null,
    val createdAtMs: Long = 0L,
    val startedAtMs: Long? = null,
    val finishedAtMs: Long? = null,
) {
    val hasKnownTotal: Boolean get() = totalBytes > 0L

    val isActive: Boolean
        get() = status == DownloadTaskStatus.PENDING || status == DownloadTaskStatus.DOWNLOADING

    val isIndeterminate: Boolean
        get() = status == DownloadTaskStatus.DOWNLOADING && totalBytes <= 0L

    val progressFraction: Float
        get() = when {
            status == DownloadTaskStatus.COMPLETED -> 1f
            totalBytes > 0L -> (bytesRead.toDouble() / totalBytes.toDouble()).coerceIn(0.0, 1.0).toFloat()
            else -> 0f
        }

    val progressPercent: Double
        get() = when {
            status == DownloadTaskStatus.COMPLETED -> 100.0
            totalBytes > 0L -> ((bytesRead.toDouble() * 100.0) / totalBytes.toDouble()).coerceIn(0.0, 100.0)
            else -> 0.0
        }

    val progressPercentInt: Int
        get() = when {
            status == DownloadTaskStatus.COMPLETED -> 100
            totalBytes > 0L -> progressPercent.toInt().coerceIn(0, 100)
            else -> 0
        }

    val progressPermille: Int
        get() = when {
            status == DownloadTaskStatus.COMPLETED -> 1000
            totalBytes > 0L -> ((bytesRead.toDouble() * 1000.0) / totalBytes.toDouble()).toInt().coerceIn(0, 1000)
            else -> -1
        }
}

data class DownloadQueueSnapshot(
    val tasks: List<DownloadTask> = emptyList(),
    val currentBatchId: Long = 0L,
    val currentTask: DownloadTask? = null,
    val pendingCount: Int = 0,
    val downloadingCount: Int = 0,
    val completedCount: Int = 0,
    val failedCount: Int = 0,
    val cancelledCount: Int = 0,
    val activeCount: Int = 0,
    val batchTotalCount: Int = 0,
    val batchFinishedCount: Int = 0,
    val batchCompletedCount: Int = 0,
    val batchFailedCount: Int = 0,
    val batchBytesDone: Long = 0L,
    val batchBytesTotal: Long = 0L,
    val overallIndeterminate: Boolean = false,
    val overallPermille: Int = 0,
    val overallPercent: Double = 0.0,
    val overallPercentInt: Int = 0,
    val currentSpeedBytesPerSec: Long = 0L,
    val firstError: String? = null,
) {
    val hasActive: Boolean get() = activeCount > 0
}

/**
 * 纯 JVM 线程安全下载队列状态仓库。
 *
 * 追踪每个下载任务的状态、逐字节平滑进度（0..100% / 0..1000 千分比）
 * 与基于滑动时间窗口/节流的实时下载速率。
 */
open class DownloadQueueStore(
    private val nowMs: () -> Long = System::currentTimeMillis,
) {
    private data class SpeedSample(val timestampMs: Long, val bytesRead: Long)

    private val lock = Any()
    private val idSeq = AtomicLong(0L)
    private var batchSeq = 0L
    private val tasks = mutableListOf<DownloadTask>()
    private val cancelRequestedIds = mutableSetOf<String>()

    private var speedTaskId: String? = null
    private val speedSamples = ArrayDeque<SpeedSample>()
    private var lastSpeedCalcMs = 0L
    private var lastCalculatedSpeed = 0L

    private val _snapshot = MutableStateFlow(DownloadQueueSnapshot())
    val snapshot: StateFlow<DownloadQueueSnapshot> = _snapshot.asStateFlow()

    fun enqueue(
        ip: String,
        entries: List<MediaEntry>,
        lensMetadataByPath: Map<String, String?> = emptyMap(),
        groupLabelsByPath: Map<String, String?> = emptyMap(),
        cameraIdentity: String? = null,
        cardIdentity: String? = null,
        cardOrigin: CardOrigin = CardOrigin.UNKNOWN,
        connectionToken: String? = null,
    ): List<DownloadTask> {
        if (entries.isEmpty()) return emptyList()
        synchronized(lock) {
            val now = nowMs()
            val hasActive = tasks.any { it.isActive }
            if (!hasActive || batchSeq == 0L) {
                batchSeq++
            }
            // De-duplication is per source: a bound task keys on its card token;
            // a tokenless task keys on its origin plus connection instance, so
            // the same path from another card/connection/origin never collides.
            fun sourceKey(
                identity: String?, taskIp: String, card: String?,
                origin: CardOrigin, conn: String?,
            ): String = (identity ?: ("ip:" + taskIp)) + "|" +
                if (card != null) "card:$card"
                else "origin:${origin.name}|conn:${conn.orEmpty()}"
            val activeKeys = tasks.filter { it.isActive }
                .map { sourceKey(it.cameraIdentity, it.ip, it.cardIdentity, it.cardOrigin, it.connectionToken) to it.entry.relPath }
                .toMutableSet()
            val added = mutableListOf<DownloadTask>()
            for (entry in entries.distinctBy { it.relPath }) {
                if (!activeKeys.add(sourceKey(cameraIdentity, ip, cardIdentity, cardOrigin, connectionToken) to entry.relPath)) continue
                val task = DownloadTask(
                    id = "dl-${idSeq.incrementAndGet()}",
                    batchId = batchSeq,
                    entry = entry,
                    ip = ip,
                    cameraIdentity = cameraIdentity,
                    cardIdentity = cardIdentity,
                    cardOrigin = cardOrigin,
                    connectionToken = connectionToken,
                    displayName = entry.name,
                    groupLabel = groupLabelsByPath[entry.relPath],
                    lensMetadata = lensMetadataByPath[entry.relPath],
                    status = DownloadTaskStatus.PENDING,
                    bytesRead = 0L,
                    totalBytes = entry.size.takeIf { it > 0L } ?: -1L,
                    createdAtMs = now,
                )
                tasks.add(task)
                added.add(task)
            }
            if (added.isNotEmpty()) {
                publishLocked()
            }
            return added
        }
    }

    /** Binds a task queued without a card token to the card seen at its first attempt. */
    fun bindCardIdentity(taskId: String, cardId: String, expectedAttempt: Long? = null): Boolean =
        synchronized(lock) {
            val idx = tasks.indexOfFirst { it.id == taskId }
            if (idx < 0 || cardId.isBlank()) return@synchronized false
            val existing = tasks[idx]
            if (existing.cardIdentity != null ||
                (expectedAttempt != null && existing.attempt != expectedAttempt) ||
                !existing.isActive || taskId in cancelRequestedIds
            ) return@synchronized false
            tasks[idx] = existing.copy(cardIdentity = cardId, cardOrigin = CardOrigin.BOUND)
            publishLocked()
            true
        }

    fun nextPendingTask(): DownloadTask? = synchronized(lock) {
        tasks.firstOrNull { it.status == DownloadTaskStatus.PENDING && it.id !in cancelRequestedIds }
    }

    fun hasPendingOrActive(): Boolean = synchronized(lock) {
        tasks.any { it.isActive }
    }

    fun isCancelRequested(taskId: String, expectedAttempt: Long? = null): Boolean = synchronized(lock) {
        val task = tasks.firstOrNull { it.id == taskId } ?: return@synchronized true
        (expectedAttempt != null && task.attempt != expectedAttempt) ||
            taskId in cancelRequestedIds || task.status == DownloadTaskStatus.CANCELLED
    }

    fun markDownloading(taskId: String, totalBytes: Long = -1L, expectedAttempt: Long? = null): Boolean =
        synchronized(lock) {
            val idx = tasks.indexOfFirst { it.id == taskId }
            if (idx < 0) return@synchronized false
            val existing = tasks[idx]
            if ((expectedAttempt != null && existing.attempt != expectedAttempt) ||
                existing.id in cancelRequestedIds || existing.status != DownloadTaskStatus.PENDING
            ) return@synchronized false
            val now = nowMs()
            resetSpeedWindowLocked(taskId, now)
            val resolvedTotal = when {
                totalBytes > 0L -> totalBytes
                existing.totalBytes > 0L -> existing.totalBytes
                else -> -1L
            }
            tasks[idx] = existing.copy(
                status = DownloadTaskStatus.DOWNLOADING,
                bytesRead = 0L,
                totalBytes = resolvedTotal,
                speedBytesPerSec = 0L,
                errorMessage = null,
                startedAtMs = now,
                finishedAtMs = null,
            )
            publishLocked()
            true
        }

    fun updateProgress(
        taskId: String,
        bytesRead: Long,
        httpTotalBytes: Long = -1L,
        expectedAttempt: Long? = null,
    ) {
        synchronized(lock) {
            val idx = tasks.indexOfFirst { it.id == taskId }
            if (idx < 0) return
            val existing = tasks[idx]
            if ((expectedAttempt != null && existing.attempt != expectedAttempt) ||
                existing.status != DownloadTaskStatus.DOWNLOADING || existing.id in cancelRequestedIds
            ) return

            val now = nowMs()
            val clampedRead = bytesRead.coerceAtLeast(existing.bytesRead)
            val resolvedTotal = when {
                httpTotalBytes > 0L -> httpTotalBytes
                existing.totalBytes > 0L -> existing.totalBytes
                else -> -1L
            }
            val speed = updateSpeedWindowLocked(taskId, now, clampedRead)
            tasks[idx] = existing.copy(
                bytesRead = clampedRead,
                totalBytes = resolvedTotal,
                speedBytesPerSec = speed,
            )
            publishLocked()
        }
    }

    fun markCompleted(
        taskId: String,
        savedPath: String? = null,
        finalBytes: Long? = null,
        expectedAttempt: Long? = null,
    ): Boolean = synchronized(lock) {
            val idx = tasks.indexOfFirst { it.id == taskId }
            if (idx < 0) return@synchronized false
            val existing = tasks[idx]
            if ((expectedAttempt != null && existing.attempt != expectedAttempt) ||
                existing.status != DownloadTaskStatus.DOWNLOADING || taskId in cancelRequestedIds
            ) return@synchronized false
            val now = nowMs()
            clearSpeedWindowIfMatchesLocked(taskId)
            cancelRequestedIds.remove(taskId)
            val resolvedTotal = when {
                existing.totalBytes > 0L -> existing.totalBytes
                finalBytes != null && finalBytes > 0L -> finalBytes
                else -> -1L
            }
            val resolvedRead = when {
                finalBytes != null && finalBytes >= 0L -> finalBytes
                resolvedTotal > 0L -> maxOf(existing.bytesRead, resolvedTotal)
                else -> existing.bytesRead
            }
            tasks[idx] = existing.copy(
                status = DownloadTaskStatus.COMPLETED,
                bytesRead = resolvedRead,
                totalBytes = resolvedTotal,
                speedBytesPerSec = 0L,
                errorMessage = null,
                savedPath = savedPath,
                finishedAtMs = now,
            )
            publishLocked()
            true
        }

    fun markFailed(taskId: String, reason: String, expectedAttempt: Long? = null) {
        synchronized(lock) {
            val idx = tasks.indexOfFirst { it.id == taskId }
            if (idx < 0) return
            val existing = tasks[idx]
            if ((expectedAttempt != null && existing.attempt != expectedAttempt) ||
                existing.status == DownloadTaskStatus.CANCELLED || taskId in cancelRequestedIds
            ) return
            val now = nowMs()
            clearSpeedWindowIfMatchesLocked(taskId)
            cancelRequestedIds.remove(taskId)
            tasks[idx] = existing.copy(
                status = DownloadTaskStatus.FAILED,
                speedBytesPerSec = 0L,
                errorMessage = reason.ifBlank { "未知错误" },
                finishedAtMs = now,
            )
            publishLocked()
        }
    }

    fun markCancelled(taskId: String, expectedAttempt: Long? = null) {
        synchronized(lock) {
            val idx = tasks.indexOfFirst { it.id == taskId }
            if (idx < 0) return
            val existing = tasks[idx]
            if (expectedAttempt != null && existing.attempt != expectedAttempt) return
            cancelRequestedIds.remove(taskId)
            clearSpeedWindowIfMatchesLocked(taskId)
            tasks[idx] = existing.copy(
                status = DownloadTaskStatus.CANCELLED,
                speedBytesPerSec = 0L,
                finishedAtMs = existing.finishedAtMs ?: nowMs(),
            )
            publishLocked()
        }
    }

    fun cancelTask(taskId: String, expectedAttempt: Long? = null): Boolean = synchronized(lock) {
        val idx = tasks.indexOfFirst { it.id == taskId }
        if (idx < 0) return@synchronized false
        val existing = tasks[idx]
        if (expectedAttempt != null && existing.attempt != expectedAttempt) return@synchronized false
        if (!existing.isActive) return@synchronized false

        if (existing.status == DownloadTaskStatus.DOWNLOADING) {
            cancelRequestedIds.add(taskId)
            clearSpeedWindowIfMatchesLocked(taskId)
        }
        tasks[idx] = existing.copy(
            status = DownloadTaskStatus.CANCELLED,
            speedBytesPerSec = 0L,
            finishedAtMs = nowMs(),
        )
        publishLocked()
        true
    }

    fun cancelAllActive(): Int = synchronized(lock) {
        val now = nowMs()
        var count = 0
        for (i in tasks.indices) {
            val task = tasks[i]
            if (task.isActive) {
                if (task.status == DownloadTaskStatus.DOWNLOADING) {
                    cancelRequestedIds.add(task.id)
                    clearSpeedWindowIfMatchesLocked(task.id)
                }
                tasks[i] = task.copy(
                    status = DownloadTaskStatus.CANCELLED,
                    speedBytesPerSec = 0L,
                    finishedAtMs = now,
                )
                count++
            }
        }
        if (count > 0) publishLocked()
        count
    }

    fun retryTask(taskId: String): DownloadTask? = synchronized(lock) {
        val idx = tasks.indexOfFirst { it.id == taskId }
        if (idx < 0) return@synchronized null
        val existing = tasks[idx]
        if (existing.status != DownloadTaskStatus.FAILED && existing.status != DownloadTaskStatus.CANCELLED) {
            return@synchronized null
        }
        if (tasks.none { it.isActive } || batchSeq == 0L) {
            batchSeq++
        }
        cancelRequestedIds.remove(taskId)
        val retried = existing.copy(
            batchId = batchSeq,
            attempt = existing.attempt + 1L,
            status = DownloadTaskStatus.PENDING,
            bytesRead = 0L,
            speedBytesPerSec = 0L,
            errorMessage = null,
            savedPath = null,
            startedAtMs = null,
            finishedAtMs = null,
        )
        tasks[idx] = retried
        publishLocked()
        retried
    }

    fun retryAllFailed(): List<DownloadTask> = synchronized(lock) {
        val failedIndices = tasks.indices.filter { tasks[it].status == DownloadTaskStatus.FAILED }
        if (failedIndices.isEmpty()) return@synchronized emptyList()
        if (tasks.none { it.isActive } || batchSeq == 0L) {
            batchSeq++
        }
        val retried = mutableListOf<DownloadTask>()
        for (idx in failedIndices) {
            val existing = tasks[idx]
            cancelRequestedIds.remove(existing.id)
            val updated = existing.copy(
                batchId = batchSeq,
                attempt = existing.attempt + 1L,
                status = DownloadTaskStatus.PENDING,
                bytesRead = 0L,
                speedBytesPerSec = 0L,
                errorMessage = null,
                savedPath = null,
                startedAtMs = null,
                finishedAtMs = null,
            )
            tasks[idx] = updated
            retried.add(updated)
        }
        publishLocked()
        retried
    }

    fun removeTask(taskId: String): Boolean = synchronized(lock) {
        val idx = tasks.indexOfFirst { it.id == taskId }
        if (idx < 0 || tasks[idx].isActive) return@synchronized false
        tasks.removeAt(idx)
        publishLocked()
        true
    }

    fun clearCompleted(includeCancelled: Boolean = false): Int = synchronized(lock) {
        val before = tasks.size
        tasks.removeAll {
            it.status == DownloadTaskStatus.COMPLETED ||
                (includeCancelled && it.status == DownloadTaskStatus.CANCELLED)
        }
        val removed = before - tasks.size
        if (removed > 0) publishLocked()
        removed
    }

    fun clearFinished(): Int = clearCompleted(includeCancelled = true)

    fun resetForTest() {
        synchronized(lock) {
            tasks.clear()
            cancelRequestedIds.clear()
            speedTaskId = null
            speedSamples.clear()
            lastSpeedCalcMs = 0L
            lastCalculatedSpeed = 0L
            batchSeq = 0L
            publishLocked()
        }
    }

    private fun resetSpeedWindowLocked(taskId: String, now: Long) {
        speedTaskId = taskId
        speedSamples.clear()
        speedSamples.addLast(SpeedSample(now, 0L))
        lastSpeedCalcMs = now
        lastCalculatedSpeed = 0L
    }

    private fun clearSpeedWindowIfMatchesLocked(taskId: String) {
        if (speedTaskId == taskId) {
            speedTaskId = null
            speedSamples.clear()
            lastSpeedCalcMs = 0L
            lastCalculatedSpeed = 0L
        }
    }

    private fun updateSpeedWindowLocked(taskId: String, now: Long, bytesRead: Long): Long {
        if (speedTaskId != taskId) {
            resetSpeedWindowLocked(taskId, now)
        }
        val last = speedSamples.lastOrNull()
        if (last != null && last.timestampMs == now) {
            speedSamples.removeLast()
        }
        speedSamples.addLast(SpeedSample(now, bytesRead))

        val cutoff = now - SPEED_WINDOW_MS
        while (speedSamples.size > 2 && speedSamples.elementAt(1).timestampMs <= cutoff) {
            speedSamples.removeFirst()
        }

        val oldest = speedSamples.first()
        val dtMs = now - oldest.timestampMs
        if (dtMs < SPEED_MIN_SPAN_MS) {
            return lastCalculatedSpeed
        }
        if (lastCalculatedSpeed > 0L && now - lastSpeedCalcMs < SPEED_RECALC_THROTTLE_MS) {
            return lastCalculatedSpeed
        }

        val deltaBytes = (bytesRead - oldest.bytesRead).coerceAtLeast(0L)
        val windowSpeed = (deltaBytes * 1000.0 / dtMs.toDouble()).toLong().coerceAtLeast(0L)
        lastCalculatedSpeed = if (lastCalculatedSpeed > 0L) {
            (lastCalculatedSpeed * 0.35 + windowSpeed * 0.65).toLong()
        } else {
            windowSpeed
        }
        lastSpeedCalcMs = now
        return lastCalculatedSpeed
    }

    private fun publishLocked() {
        val copy = tasks.toList()
        val current = copy.firstOrNull { it.status == DownloadTaskStatus.DOWNLOADING }
        val pendingCount = copy.count { it.status == DownloadTaskStatus.PENDING }
        val downloadingCount = copy.count { it.status == DownloadTaskStatus.DOWNLOADING }
        val completedCount = copy.count { it.status == DownloadTaskStatus.COMPLETED }
        val failedCount = copy.count { it.status == DownloadTaskStatus.FAILED }
        val cancelledCount = copy.count { it.status == DownloadTaskStatus.CANCELLED }

        val batchTasks = copy.filter {
            it.batchId == batchSeq && it.status != DownloadTaskStatus.CANCELLED
        }
        val batchTotalCount = batchTasks.size
        val batchCompletedCount = batchTasks.count { it.status == DownloadTaskStatus.COMPLETED }
        val batchFailedCount = batchTasks.count { it.status == DownloadTaskStatus.FAILED }
        val batchFinishedCount = batchCompletedCount + batchFailedCount
        val firstError = batchTasks.firstOrNull { it.status == DownloadTaskStatus.FAILED }?.errorMessage
            ?: copy.lastOrNull { it.status == DownloadTaskStatus.FAILED }?.errorMessage

        var batchBytesDone = 0L
        var batchBytesTotal = 0L
        var overallIndeterminate = false
        var overallPermille = 0
        var overallPercent = 0.0

        if (batchTasks.isNotEmpty()) {
            val allKnownTotal = batchTasks.all { it.totalBytes > 0L }
            if (allKnownTotal) {
                batchBytesTotal = batchTasks.sumOf { it.totalBytes }
                batchBytesDone = batchTasks.sumOf { task ->
                    when (task.status) {
                        DownloadTaskStatus.COMPLETED, DownloadTaskStatus.FAILED -> task.totalBytes
                        else -> task.bytesRead.coerceIn(0L, task.totalBytes)
                    }
                }
                overallPercent = if (batchBytesTotal > 0L) {
                    ((batchBytesDone.toDouble() * 100.0) / batchBytesTotal.toDouble()).coerceIn(0.0, 100.0)
                } else 0.0
                overallPermille = if (batchBytesTotal > 0L) {
                    ((batchBytesDone.toDouble() * 1000.0) / batchBytesTotal.toDouble()).toInt().coerceIn(0, 1000)
                } else 0
                overallIndeterminate = false
            } else {
                batchBytesTotal = -1L
                batchBytesDone = batchTasks.sumOf { it.bytesRead.coerceAtLeast(0L) }
                when {
                    current != null && current.totalBytes <= 0L -> {
                        overallIndeterminate = true
                        overallPermille = -1
                        overallPercent = 0.0
                    }
                    current != null && current.totalBytes > 0L -> {
                        val fractionSum = batchFinishedCount.toDouble() + current.progressFraction.toDouble()
                        overallPercent = ((fractionSum * 100.0) / batchTasks.size.toDouble()).coerceIn(0.0, 100.0)
                        overallPermille = ((fractionSum * 1000.0) / batchTasks.size.toDouble()).toInt().coerceIn(0, 1000)
                        overallIndeterminate = false
                    }
                    batchTasks.any { it.status == DownloadTaskStatus.PENDING } -> {
                        overallIndeterminate = true
                        overallPermille = -1
                        overallPercent = 0.0
                    }
                    else -> {
                        overallIndeterminate = false
                        overallPermille = 1000
                        overallPercent = 100.0
                    }
                }
            }
        }

        _snapshot.value = DownloadQueueSnapshot(
            tasks = copy,
            currentBatchId = batchSeq,
            currentTask = current,
            pendingCount = pendingCount,
            downloadingCount = downloadingCount,
            completedCount = completedCount,
            failedCount = failedCount,
            cancelledCount = cancelledCount,
            activeCount = pendingCount + downloadingCount,
            batchTotalCount = batchTotalCount,
            batchFinishedCount = batchFinishedCount,
            batchCompletedCount = batchCompletedCount,
            batchFailedCount = batchFailedCount,
            batchBytesDone = batchBytesDone,
            batchBytesTotal = batchBytesTotal,
            overallIndeterminate = overallIndeterminate,
            overallPermille = overallPermille,
            overallPercent = overallPercent,
            overallPercentInt = if (overallIndeterminate) 0 else overallPercent.toInt().coerceIn(0, 100),
            currentSpeedBytesPerSec = current?.speedBytesPerSec ?: 0L,
            firstError = firstError,
        )
    }

    companion object {
        const val SPEED_WINDOW_MS = 2_500L
        const val SPEED_MIN_SPAN_MS = 200L
        const val SPEED_RECALC_THROTTLE_MS = 200L
    }
}

/**
 * Stable per-connection-instance tokens. One token per camera instance for
 * the life of that instance; a reconnect (new instance) gets a new token.
 * Used only to keep tokenless tasks on their originating connection.
 */
object DownloadConnectionTokens {
    private val tokens = java.util.WeakHashMap<Any, String>()

    @Synchronized
    fun tokenFor(connection: Any): String =
        tokens.getOrPut(connection) { "conn:" + java.util.UUID.randomUUID().toString() }
}

object DownloadQueueState : DownloadQueueStore() {
    fun formatSpeed(bytesPerSec: Long): String = when {
        bytesPerSec <= 0L -> "0 B/s"
        bytesPerSec >= 1024L * 1024L -> String.format(Locale.US, "%.2f MB/s", bytesPerSec / (1024.0 * 1024.0))
        bytesPerSec >= 1024L -> String.format(Locale.US, "%.1f KB/s", bytesPerSec / 1024.0)
        else -> "$bytesPerSec B/s"
    }

    fun formatBytes(bytes: Long): String = when {
        bytes < 0L -> "大小未知"
        bytes >= 1024L * 1024L * 1024L -> String.format(Locale.US, "%.2f GB", bytes / (1024.0 * 1024.0 * 1024.0))
        bytes >= 1024L * 1024L -> String.format(Locale.US, "%.1f MB", bytes / (1024.0 * 1024.0))
        bytes >= 1024L -> String.format(Locale.US, "%.1f KB", bytes / 1024.0)
        else -> "$bytes B"
    }

    fun formatPercent(percent: Double): String = when {
        percent >= 100.0 -> "100%"
        percent <= 0.0 -> "0%"
        else -> String.format(Locale.US, "%.1f%%", percent)
    }
}
