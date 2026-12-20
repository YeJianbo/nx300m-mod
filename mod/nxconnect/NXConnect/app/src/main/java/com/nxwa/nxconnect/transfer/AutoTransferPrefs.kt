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

import android.content.Context
import java.security.MessageDigest

/** Persisted auto-transfer mode (default OFF) and per-scope watch baselines. */
object AutoTransferPrefs {
    private const val PREFS = "auto_transfer_watch"
    private const val KEY_ENABLED = "enabled"
    private const val KEY_FORMAT = "format"
    private const val KEY_REBASELINE = "rebaseline_pending"
    private const val KEY_INDEX = "state_index"
    private const val MAX_SCOPES = 3
    private val lock = Any()

    /** Enabled format, or OFF. The format choice survives turning the feature off. */
    fun mode(ctx: Context): AutoTransferMode {
        val prefs = ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
        if (!prefs.getBoolean(KEY_ENABLED, false)) return AutoTransferMode.OFF
        return format(ctx)
    }

    fun format(ctx: Context): AutoTransferMode {
        val saved = AutoTransferMode.fromName(
            ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getString(KEY_FORMAT, null))
        return if (saved == AutoTransferMode.OFF) AutoTransferMode.JPEG else saved
    }

    fun setMode(ctx: Context, mode: AutoTransferMode) {
        val edit = ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
        edit.putBoolean(KEY_ENABLED, mode != AutoTransferMode.OFF)
        if (mode != AutoTransferMode.OFF) {
            edit.putString(KEY_FORMAT, mode.name)
            // Explicit enable takes the then-current listing as the new baseline.
            edit.putBoolean(KEY_REBASELINE, true)
        }
        edit.apply()
    }

    fun rebaselinePending(ctx: Context): Boolean =
        ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getBoolean(KEY_REBASELINE, false)

    fun clearRebaselinePending(ctx: Context) {
        ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
            .putBoolean(KEY_REBASELINE, false).apply()
    }

    fun setFormat(ctx: Context, format: AutoTransferMode) {
        if (format == AutoTransferMode.OFF) return
        ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit()
            .putString(KEY_FORMAT, format.name).apply()
    }

    fun loadState(ctx: Context, scopeKey: String): AutoTransferWatchState? =
        AutoTransferWatchState.deserialize(
            ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
                .getString(stateKey(scopeKey), null))

    fun saveState(ctx: Context, scopeKey: String, state: AutoTransferWatchState) {
        // Keep only the few most recently saved scopes; card tokens rotate
        // with service restarts, so unbounded per-scope baselines would pile up.
        synchronized(lock) {
            val prefs = ctx.getSharedPreferences(PREFS, Context.MODE_PRIVATE)
            val key = stateKey(scopeKey)
            val index = prefs.getString(KEY_INDEX, null)
                ?.split(",")?.filter { it.isNotEmpty() }?.toMutableList() ?: mutableListOf()
            index.remove(key)
            index.add(0, key)
            val evicted = index.drop(MAX_SCOPES)
            val edit = prefs.edit()
            edit.putString(key, state.serialize())
            edit.putString(KEY_INDEX, index.take(MAX_SCOPES).joinToString(","))
            evicted.forEach { edit.remove(it) }
            edit.apply()
        }
    }

    private fun stateKey(scopeKey: String): String {
        val digest = MessageDigest.getInstance("SHA-256")
            .digest(scopeKey.toByteArray(Charsets.UTF_8))
        return "state:" + digest.joinToString("") { "%02x".format(it) }
    }
}
