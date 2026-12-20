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

/** User-selected auto-transfer kinds. OFF is the default everywhere. */
enum class AutoTransferMode {
    OFF, JPEG, SRW, BOTH;

    fun accepts(entry: MediaEntry): Boolean = acceptsExt(entry.ext)

    fun acceptsExt(ext: String): Boolean = when (this) {
        OFF -> false
        JPEG -> ext == "jpg" || ext == "jpeg"
        SRW -> ext == "srw"
        BOTH -> ext == "jpg" || ext == "jpeg" || ext == "srw"
    }

    companion object {
        fun fromName(name: String?): AutoTransferMode =
            entries.firstOrNull { it.name == name } ?: OFF
    }
}

/** A file the camera reported as closed (IN_CLOSE_WRITE) at this size/mtime. */
data class ClosedSnap(
    val folder: String,
    val name: String,
    val size: Long,
    val mtimeMs: Long,
)

/**
 * Pure baseline/candidate logic for tethered auto-transfer (T01/T02).
 *
 * A watch state belongs to one camera+card scope. The first snapshot for a
 * scope only establishes known hashes -- history is never emitted. Later
 * snapshots emit a file only when it is provably finished writing: either
 * the camera's closed record matches its size+mtime, or size+mtime stayed
 * unchanged across sightings spanning [STABLE_QUIET_MS]. JPEG and SRW are
 * tracked per path, so a JPEG closing first never suppresses its late SRW.
 * Emitted files are settled immediately (and persisted by the caller after
 * enqueueing), so a cancelled download never revives through the watcher.
 */
class AutoTransferWatchState(
    var cardId: String? = null,
) {
    val folderRevs = mutableMapOf<String, String>()
    val knownHashes = mutableSetOf<String>()
    val settledKeys = mutableSetOf<String>()
    /** True when state changed since it was last persisted; idle polls stay clean. */
    var dirty: Boolean = true

    private data class Candidate(val size: Long, val mtimeMs: Long, val firstSeenMs: Long)
    private val candidates = mutableMapOf<String, Candidate>()

    fun establish(folders: Collection<List<MediaEntry>>) {
        for (files in folders) {
            for (entry in files) {
                knownHashes.add(knownHash(entry))
                candidates.remove(entry.relPath)
            }
        }
        dirty = true
    }

    fun putFolderRev(folder: String, rev: String) {
        if (folderRevs[folder] != rev) {
            folderRevs[folder] = rev
            dirty = true
        }
    }

    /** Queue already holds this file (manual download or earlier auto task): never emit it again. */
    fun settleExisting(entries: Collection<MediaEntry>) {
        val settledBefore = settledKeys.size
        val candidatesBefore = candidates.size
        for (entry in entries) {
            settledKeys.add(settledKey(entry))
            candidates.remove(entry.relPath)
        }
        if (settledKeys.size != settledBefore || candidates.size != candidatesBefore) dirty = true
    }

    fun candidateFolders(): Set<String> =
        candidates.keys.mapTo(HashSet()) { it.substringBeforeLast('/') }

    /** Earliest monotonic time a pending candidate can settle by stability alone. */
    fun nextCandidateDueMs(): Long? =
        candidates.values.minOfOrNull { it.firstSeenMs + STABLE_QUIET_MS }

    fun dropFolder(folder: String) {
        val hadRev = folderRevs.remove(folder) != null
        val candidatesBefore = candidates.size
        candidates.keys.removeAll { it.startsWith("$folder/") }
        if (hadRev || candidates.size != candidatesBefore) dirty = true
    }

    fun onFolder(
        folder: String,
        files: List<MediaEntry>,
        closed: List<ClosedSnap>,
        nowMs: Long,
        mode: AutoTransferMode,
    ): List<MediaEntry> {
        val settledBefore = settledKeys.size
        val candidatesBefore = HashMap(candidates)
        val present = files.mapTo(HashSet()) { it.relPath }
        candidates.keys.removeAll { it.startsWith("$folder/") && it !in present }

        val closedByName = closed
            .filter { it.folder == folder }
            .groupBy({ it.name }, { it })
        val emitted = mutableListOf<MediaEntry>()

        for (entry in files) {
            if (entry.ext != "jpg" && entry.ext != "jpeg" && entry.ext != "srw") continue
            if (entry.size <= 0L) {
                candidates.remove(entry.relPath)
                continue
            }
            val key = settledKey(entry)
            if (key in settledKeys || knownHash(entry) in knownHashes) {
                candidates.remove(entry.relPath)
                continue
            }
            val closedMatch = closedByName[entry.name].orEmpty().any { rec ->
                rec.size == entry.size && (rec.mtimeMs < 0L || entry.mtimeMs < 0L || rec.mtimeMs == entry.mtimeMs)
            }
            val candidate = candidates[entry.relPath]
            val unchangedSpanMs = if (candidate != null &&
                candidate.size == entry.size && candidate.mtimeMs == entry.mtimeMs
            ) {
                nowMs - candidate.firstSeenMs
            } else {
                0L
            }
            val stable = closedMatch || unchangedSpanMs >= STABLE_QUIET_MS
            if (stable) {
                settledKeys.add(key)
                candidates.remove(entry.relPath)
                if (mode.accepts(entry)) emitted.add(entry)
            } else if (candidate == null ||
                candidate.size != entry.size || candidate.mtimeMs != entry.mtimeMs ||
                unchangedSpanMs < 0L
            ) {
                candidates[entry.relPath] = Candidate(entry.size, entry.mtimeMs, nowMs)
            }
        }
        if (settledKeys.size != settledBefore || candidates != candidatesBefore) dirty = true
        return emitted.distinctBy { it.relPath }
    }

    fun serialize(): String = buildString {
        append("ATW1\n")
        append("card\t").append(cardId.orEmpty()).append('\n')
        for ((folder, rev) in folderRevs.toSortedMap()) {
            append("rev\t").append(folder).append('\t').append(rev).append('\n')
        }
        for (hash in knownHashes.sorted()) append("known\t").append(hash).append('\n')
        for (key in settledKeys.sorted()) append("settled\t").append(key).append('\n')
        for ((path, cand) in candidates.toSortedMap()) {
            append("cand\t").append(path).append('\t').append(cand.size)
                .append('\t').append(cand.mtimeMs).append('\t').append(cand.firstSeenMs).append('\n')
        }
    }

    companion object {
        /** Unchanged size+mtime must span at least this long without a camera closed record. */
        const val STABLE_QUIET_MS = 3_000L

        fun settledKey(entry: MediaEntry): String =
            "${entry.relPath}|${entry.size}|${entry.mtimeMs}"

        fun knownHash(entry: MediaEntry): String = fnvHex(settledKey(entry))

        fun fnvHex(text: String): String {
            var h = 0xcbf29ce484222325uL.toLong()
            for (b in text.toByteArray(Charsets.UTF_8)) {
                h = h xor (b.toLong() and 0xffL)
                h *= 0x100000001b3L
            }
            return "%016x".format(h)
        }

        fun deserialize(text: String?): AutoTransferWatchState? {
            if (text.isNullOrBlank()) return null
            val lines = text.split('\n')
            if (lines.firstOrNull() != "ATW1") return null
            val state = AutoTransferWatchState()
            for (line in lines.drop(1)) {
                if (line.isEmpty()) continue
                val parts = line.split('\t')
                when (parts[0]) {
                    "card" -> state.cardId = parts.getOrNull(1)?.takeIf { it.isNotEmpty() }
                    "rev" -> if (parts.size == 3) state.folderRevs[parts[1]] = parts[2]
                    "known" -> if (parts.size == 2) state.knownHashes.add(parts[1])
                    "settled" -> if (parts.size == 2) state.settledKeys.add(parts[1])
                    "cand" -> if (parts.size == 5) {
                        val size = parts[2].toLongOrNull()
                        val mtime = parts[3].toLongOrNull()
                        val firstSeen = parts[4].toLongOrNull()
                        if (size != null && mtime != null && firstSeen != null) {
                            state.candidates[parts[1]] = Candidate(size, mtime, firstSeen)
                        }
                    }
                }
            }
            state.dirty = false
            return state
        }
    }
}

enum class CardProbeDecision { ALLOW, MISMATCH, UNRESOLVED }

/**
 * How a download task's card binding was established at selection/enqueue time.
 * BOUND: a card token was frozen from the displayed listing. UNSUPPORTED: the
 * service explicitly offered no media-changes probe (legacy). TOKENLESS: the
 * probe was supported but vouched for no card token. UNKNOWN: no reliable
 * origin (legacy intent entries, tasks queued before origin tracking).
 */
enum class CardOrigin { BOUND, UNSUPPORTED, TOKENLESS, UNKNOWN }

/** Outcome of one fresh media-changes probe, kept apart from failure. */
enum class CardProbeState { SUPPORTED, UNSUPPORTED, FAILED }

object AutoTransferWatch {
    /**
     * Classifies one fresh card probe for a download attempt. A known token
     * must be re-seen by a supported probe. A tokenless origin (legacy
     * unsupported or supported-tokenless) passes only on the very connection
     * it was bound to and only while that probe stays explicitly tokenless:
     * a token appearing later is a changed source and is never adopted, and
     * a reconnect never takes over a tokenless task. A failed probe is
     * UNRESOLVED -- never a pass and never substituted with a cached token.
     */
    fun downloadCardDecision(
        boundCardId: String?,
        origin: CardOrigin,
        seenToken: String?,
        probeState: CardProbeState,
        sameConnection: Boolean,
    ): CardProbeDecision {
        if (probeState == CardProbeState.FAILED) return CardProbeDecision.UNRESOLVED
        if (boundCardId != null) {
            if (probeState != CardProbeState.SUPPORTED) return CardProbeDecision.UNRESOLVED
            return when {
                seenToken == null -> CardProbeDecision.UNRESOLVED
                seenToken == boundCardId -> CardProbeDecision.ALLOW
                else -> CardProbeDecision.MISMATCH
            }
        }
        if (!sameConnection) return CardProbeDecision.UNRESOLVED
        return when (origin) {
            CardOrigin.UNSUPPORTED ->
                if (probeState == CardProbeState.UNSUPPORTED) CardProbeDecision.ALLOW
                else CardProbeDecision.MISMATCH
            CardOrigin.TOKENLESS -> when {
                probeState != CardProbeState.SUPPORTED -> CardProbeDecision.MISMATCH
                seenToken != null -> CardProbeDecision.MISMATCH
                else -> CardProbeDecision.ALLOW
            }
            // BOUND without a token, or UNKNOWN: no verified card basis to allow.
            CardOrigin.BOUND, CardOrigin.UNKNOWN -> CardProbeDecision.UNRESOLVED
        }
    }

    /**
     * Legacy probe classification without origin/connection information: a
     * tokenless task cannot be verified from the probe alone, so it never
     * passes here. Callers that know the origin use [downloadCardDecision].
     */
    fun cardProbeDecision(
        boundCardId: String?,
        seenToken: String?,
        probeFailed: Boolean,
        unsupported: Boolean,
    ): CardProbeDecision = downloadCardDecision(
        boundCardId = boundCardId,
        origin = if (boundCardId != null) CardOrigin.BOUND else CardOrigin.UNKNOWN,
        seenToken = seenToken,
        probeState = when {
            probeFailed -> CardProbeState.FAILED
            unsupported -> CardProbeState.UNSUPPORTED
            else -> CardProbeState.SUPPORTED
        },
        sameConnection = boundCardId != null,
    )

    /**
     * Exact-source match for auto-transfer de-duplication: an emitted file is
     * already queued only when the queued task carries the same camera, the
     * same card token (bound), or -- for tokenless auto sources -- the same
     * origin on the same connection. A null never acts as a wildcard.
     */
    fun autoSourceMatches(
        queuedCameraIdentity: String?,
        queuedCardIdentity: String?,
        queuedOrigin: CardOrigin,
        queuedConnectionToken: String?,
        autoCameraIdentity: String,
        autoCardIdentity: String?,
        autoOrigin: CardOrigin,
        autoConnectionToken: String?,
    ): Boolean {
        if (queuedCameraIdentity != autoCameraIdentity) return false
        if (autoCardIdentity != null) return queuedCardIdentity == autoCardIdentity
        return queuedCardIdentity == null && queuedOrigin == autoOrigin &&
            queuedConnectionToken != null && queuedConnectionToken == autoConnectionToken
    }

    /** Baseline scope: camera identity plus card-session token. IP/paths never scope a baseline. */
    fun scopeKey(cameraIdentity: String, cardId: String?): String =
        cameraIdentity + "|" + (cardId ?: "unknown-card")

    /**
     * Persist only when both halves are stable: a real camera identity (not
     * the per-connection session fallback) and a known card token. Anything
     * else rebuilds its baseline from scratch on each watch start.
     */
    fun isPersistable(cameraIdentity: String, cardId: String?): Boolean =
        !cardId.isNullOrBlank() && !cameraIdentity.startsWith("session:")
}
