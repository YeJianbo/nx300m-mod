/*
 * Shared format selection; the existing file list and download path are preserved.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
package com.nxwa.nxconnect.ui

import android.content.Context
import com.nxwa.nxconnect.data.MediaEntry
import com.nxwa.nxconnect.data.MediaGroup
import com.nxwa.nxconnect.data.ViewerSessions
import com.nxwa.nxconnect.transfer.CardOrigin
import com.nxwa.nxconnect.transfer.DownloadConnectionTokens
import org.json.JSONObject

/**
 * Metadata is kept per actual file so a JPEG writeback cannot clear pending SRW edits.
 *
 * Edits are scoped to the frozen displayed-list source they were made on:
 * a known card scopes by camera identity + card token, a tokenless source
 * by camera identity + origin + connection instance. The same URL/path/size
 * on another card, camera, or connection is a different file and never
 * claims these edits. Records stored by older versions under URL keys are
 * left untouched in preferences but are not attributed to any source.
 */
object PhotoEdits {
    /** Opaque frozen-source scope; created only by the factories below. */
    class Scope internal constructor(internal val key: String)

    fun scope(
        cameraIdentity: String?,
        cardIdentity: String?,
        cardOrigin: CardOrigin,
        connectionToken: String?,
    ): Scope? {
        if (cameraIdentity.isNullOrBlank()) return null
        if (cardIdentity != null) return Scope("card|$cameraIdentity|$cardIdentity")
        if (connectionToken.isNullOrBlank()) return null
        return when (cardOrigin) {
            CardOrigin.UNSUPPORTED, CardOrigin.TOKENLESS ->
                Scope("conn|$cameraIdentity|${cardOrigin.name}|$connectionToken")
            CardOrigin.BOUND, CardOrigin.UNKNOWN -> null
        }
    }

    fun scope(source: MediaDownloads.DownloadSource): Scope? =
        if (!source.valid) null
        else scope(
            source.cameraIdentity, source.cardIdentity, source.cardOrigin,
            DownloadConnectionTokens.tokenFor(source.camera),
        )

    fun scope(binding: ViewerSessions.Binding): Scope? =
        if (!binding.sourceValid) null
        else scope(
            binding.cameraIdentity, binding.cardIdentity, binding.cardOrigin,
            DownloadConnectionTokens.tokenFor(binding.camera),
        )

    fun supports(entry: MediaEntry) = entry.ext in setOf("jpg", "jpeg", "srw")
    private fun key(entry: MediaEntry, scope: Scope) = "v2|${scope.key}|${entry.relPath}|${entry.size}"
    private fun pendingKey(entry: MediaEntry, scope: Scope) = "v2pending|${scope.key}|${entry.relPath}"
    private fun prefs(ctx: Context) = ctx.getSharedPreferences("photo_edits", Context.MODE_PRIVATE)

    fun get(ctx: Context, entry: MediaEntry, scope: Scope? = null): String? {
        if (scope == null) return null
        return prefs(ctx).let {
            it.getString(pendingKey(entry, scope), null) ?: it.getString(key(entry, scope), null)
        }
    }

    fun update(ctx: Context, entry: MediaEntry, changes: String, scope: Scope? = null) {
        updateEntries(ctx, listOf(entry), changes, scope)
    }

    /** Editing a paired photo updates both its JPEG and SRW export copies. */
    fun update(ctx: Context, group: MediaGroup, changes: String, scope: Scope? = null) {
        // Older app versions stored only the JPEG's edits for paired photos.
        val legacyJpegEdits = group.jpeg?.let { get(ctx, it, scope) }
        updateEntries(ctx, group.files.filter(::supports), changes, scope, legacyJpegEdits)
    }

    private fun updateEntries(
        ctx: Context,
        entries: List<MediaEntry>,
        changes: String,
        scope: Scope?,
        legacyJpegEdits: String? = null,
    ) {
        if (scope == null) return
        val incoming = JSONObject(changes)
        val preferences = prefs(ctx)
        preferences.edit().apply {
            entries.forEach { entry ->
                val prior = get(ctx, entry, scope)
                    ?: legacyJpegEdits.takeIf { entry.ext == "srw" }
                val merged = JSONObject(prior ?: "{}")
                incoming.keys().forEach { tag -> merged.put(tag, incoming.get(tag)) }
                if (preferences.contains(pendingKey(entry, scope))) putString(pendingKey(entry, scope), merged.toString())
                else putString(key(entry, scope), merged.toString())
            }
        }.apply()
    }

    /** A lost write acknowledgement leaves the new byte count unknown across gallery refreshes. */
    fun move(ctx: Context, from: MediaEntry, to: MediaEntry, uncertain: Boolean, scope: Scope? = null) {
        if (scope == null) return
        val edits = get(ctx, from, scope)
        prefs(ctx).edit().apply {
            remove(key(from, scope))
            if (edits != null) {
                if (uncertain) putString(pendingKey(to, scope), edits)
                else putString(key(to, scope), edits)
            }
        }.apply()
    }

    fun clear(ctx: Context, entry: MediaEntry, scope: Scope? = null) {
        if (scope == null) return
        prefs(ctx).edit().remove(key(entry, scope)).remove(pendingKey(entry, scope)).apply()
    }

    fun clear(ctx: Context, group: MediaGroup, scope: Scope? = null) {
        if (scope == null) return
        prefs(ctx).edit().apply {
            group.files.forEach { entry -> remove(key(entry, scope)); remove(pendingKey(entry, scope)) }
        }.apply()
    }
}
