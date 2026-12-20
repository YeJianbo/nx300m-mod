// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.data

import java.util.concurrent.atomic.AtomicLong

/** Configuration frozen when the batch starts; later edits in RAW 显影 never leak into a queued batch. */
data class FrozenDevelopRecipe(
    val params: RawRenderParams,
    val lut: CubeLut.Data?,
    val lutLabel: String?,
    val film: CxoFilmChoice?,
    val filmStrength: Int,
    val fullResolution: Boolean,
    val gpsEnabled: Boolean,
    val label: String,
)

enum class BatchItemStatus { PENDING, DOWNLOADING, DEVELOPING, COMPLETED, FAILED, CANCELLED }

data class BatchItem(
    val id: String,
    val entry: MediaEntry,
    val status: BatchItemStatus = BatchItemStatus.PENDING,
    val attempts: Int = 0,
    val errorMessage: String? = null,
    val outputPath: String? = null,
    val gpsApplied: Boolean? = null,
) {
    val isActive: Boolean get() = status in setOf(
        BatchItemStatus.PENDING, BatchItemStatus.DOWNLOADING, BatchItemStatus.DEVELOPING,
    )
    val isTerminal: Boolean get() = !isActive
}

/**
 * Sequential batch queue behind 批量显影. One worker takes items in order; a failed item is
 * isolated (the next item still runs), pause requeues the active item instead of failing it,
 * and cancel only affects items that have not completed.
 */
class BatchDevelopQueueStore {
    private val lock = Any()
    private val idSeq = AtomicLong(0L)
    private val items = mutableListOf<BatchItem>()
    private val cancelRequestedIds = mutableSetOf<String>()
    @Volatile var paused: Boolean = false
        private set
    @Volatile var onChanged: (() -> Unit)? = null

    val frozen: FrozenDevelopRecipe? get() = synchronized(lock) { frozenRecipe }

    @Volatile
    private var frozenRecipe: FrozenDevelopRecipe? = null

    fun enqueue(recipe: FrozenDevelopRecipe, entries: List<MediaEntry>): List<BatchItem> =
        synchronized(lock) {
            if (frozenRecipe == null) frozenRecipe = recipe
            check(frozenRecipe === recipe || frozenRecipe == recipe) { "当前批次已冻结配置" }
            val known = items.mapTo(HashSet()) { it.entry.relPath }
            val added = entries.distinctBy { it.relPath }
                .filter { known.add(it.relPath) }
                .map { entry ->
                    BatchItem(id = "bd-${idSeq.incrementAndGet()}", entry = entry).also(items::add)
                }
            if (added.isNotEmpty()) notifyChangedLocked()
            added
        }

    fun snapshot(): List<BatchItem> = synchronized(lock) { items.toList() }

    fun isPaused(): Boolean = paused

    fun setPaused(value: Boolean) {
        paused = value
        notifyChanged()
    }

    fun nextPending(): BatchItem? = synchronized(lock) {
        items.firstOrNull { it.status == BatchItemStatus.PENDING && it.id !in cancelRequestedIds }
    }

    fun hasActive(): Boolean = synchronized(lock) { items.any(BatchItem::isActive) }

    fun isCancelRequested(itemId: String): Boolean = synchronized(lock) {
        val item = items.firstOrNull { it.id == itemId } ?: return@synchronized true
        itemId in cancelRequestedIds || item.status == BatchItemStatus.CANCELLED
    }

    fun markActive(itemId: String, status: BatchItemStatus): Boolean {
        require(status == BatchItemStatus.DOWNLOADING || status == BatchItemStatus.DEVELOPING)
        return synchronized(lock) {
            val idx = items.indexOfFirst { it.id == itemId }
            if (idx < 0 || itemId in cancelRequestedIds) return@synchronized false
            val existing = items[idx]
            if (!existing.isActive || existing.status == BatchItemStatus.CANCELLED) return@synchronized false
            items[idx] = existing.copy(
                status = status,
                attempts = if (status == BatchItemStatus.DOWNLOADING) existing.attempts + 1 else existing.attempts,
                errorMessage = null,
            )
            notifyChangedLocked()
            true
        }
    }

    fun markCompleted(itemId: String, outputPath: String, gpsApplied: Boolean): Boolean =
        synchronized(lock) {
            val idx = items.indexOfFirst { it.id == itemId }
            if (idx < 0) return@synchronized false
            if (itemId in cancelRequestedIds) {
                // Cancel landed while publishing: settle to CANCELLED so the queue
                // never stays stuck on an active item. The published file remains.
                cancelRequestedIds.remove(itemId)
                items[idx] = items[idx].copy(
                    status = BatchItemStatus.CANCELLED,
                    errorMessage = null,
                    outputPath = null,
                )
                notifyChangedLocked()
                return@synchronized false
            }
            val existing = items[idx]
            if (existing.status != BatchItemStatus.DOWNLOADING &&
                existing.status != BatchItemStatus.DEVELOPING
            ) return@synchronized false
            cancelRequestedIds.remove(itemId)
            items[idx] = existing.copy(
                status = BatchItemStatus.COMPLETED,
                errorMessage = null,
                outputPath = outputPath,
                gpsApplied = gpsApplied,
            )
            notifyChangedLocked()
            true
        }

    fun markFailed(itemId: String, reason: String): Boolean = synchronized(lock) {
        val idx = items.indexOfFirst { it.id == itemId }
        if (idx < 0 || itemId in cancelRequestedIds) return@synchronized false
        val existing = items[idx]
        if (existing.isTerminal) return@synchronized false
        cancelRequestedIds.remove(itemId)
        items[idx] = existing.copy(
            status = BatchItemStatus.FAILED,
            errorMessage = reason.ifBlank { "显影失败" },
            outputPath = null,
        )
        notifyChangedLocked()
        true
    }

    /** Pause/cancel-of-work-surface: the item returns to PENDING (downloaded SRW may be reused). */
    fun requeue(itemId: String): Boolean = synchronized(lock) {
        val idx = items.indexOfFirst { it.id == itemId }
        if (idx < 0 || itemId in cancelRequestedIds) return@synchronized false
        val existing = items[idx]
        if (!existing.isActive) return@synchronized false
        items[idx] = existing.copy(status = BatchItemStatus.PENDING, errorMessage = null)
        notifyChangedLocked()
        true
    }

    fun requestCancel(itemId: String): Boolean = synchronized(lock) {
        val idx = items.indexOfFirst { it.id == itemId }
        if (idx < 0) return@synchronized false
        val existing = items[idx]
        if (existing.isTerminal) return@synchronized false
        if (existing.status == BatchItemStatus.PENDING) {
            items[idx] = existing.copy(status = BatchItemStatus.CANCELLED, errorMessage = null)
        } else {
            cancelRequestedIds.add(itemId)
        }
        notifyChangedLocked()
        true
    }

    fun markCancelled(itemId: String): Boolean = synchronized(lock) {
        val idx = items.indexOfFirst { it.id == itemId }
        if (idx < 0) return@synchronized false
        val existing = items[idx]
        if (existing.status == BatchItemStatus.COMPLETED) return@synchronized false
        cancelRequestedIds.remove(itemId)
        items[idx] = existing.copy(status = BatchItemStatus.CANCELLED, outputPath = null)
        notifyChangedLocked()
        true
    }

    /** Settles active items whose cancel was requested but never consumed; returns their ids. */
    fun settleCancelRequested(): List<String> = synchronized(lock) {
        val settled = mutableListOf<String>()
        for (idx in items.indices) {
            val item = items[idx]
            if (item.isActive && item.id in cancelRequestedIds) {
                cancelRequestedIds.remove(item.id)
                items[idx] = item.copy(status = BatchItemStatus.CANCELLED, errorMessage = null, outputPath = null)
                settled += item.id
            }
        }
        if (settled.isNotEmpty()) notifyChangedLocked()
        settled
    }

    /** Clears a finished batch so a new selection can freeze a fresh recipe. */
    fun reset() {
        synchronized(lock) {
            items.clear()
            cancelRequestedIds.clear()
            frozenRecipe = null
            paused = false
            notifyChangedLocked()
        }
    }

    fun cancelAllRemaining(): Int = synchronized(lock) {
        var count = 0
        for (idx in items.indices) {
            val item = items[idx]
            if (!item.isActive) continue
            if (item.status == BatchItemStatus.PENDING) {
                items[idx] = item.copy(status = BatchItemStatus.CANCELLED)
            } else {
                cancelRequestedIds.add(item.id)
            }
            count++
        }
        if (count > 0) notifyChangedLocked()
        count
    }

    fun retry(itemId: String): Boolean = synchronized(lock) {
        val idx = items.indexOfFirst { it.id == itemId }
        if (idx < 0) return@synchronized false
        val existing = items[idx]
        if (existing.status != BatchItemStatus.FAILED && existing.status != BatchItemStatus.CANCELLED) {
            return@synchronized false
        }
        cancelRequestedIds.remove(itemId)
        paused = false
        items[idx] = existing.copy(
            status = BatchItemStatus.PENDING,
            errorMessage = null,
            outputPath = null,
            gpsApplied = null,
        )
        notifyChangedLocked()
        true
    }

    fun retryAllFailed(): Int = synchronized(lock) {
        var count = 0
        for (idx in items.indices) {
            val item = items[idx]
            if (item.status != BatchItemStatus.FAILED) continue
            cancelRequestedIds.remove(item.id)
            items[idx] = item.copy(status = BatchItemStatus.PENDING, errorMessage = null, outputPath = null)
            count++
        }
        if (count > 0) {
            paused = false
            notifyChangedLocked()
        }
        count
    }

    private fun notifyChanged() = onChanged?.invoke()

    private fun notifyChangedLocked() {
        // The monitor is reentrant: listeners only snapshot state and post to the UI thread.
        onChanged?.invoke()
    }
}
