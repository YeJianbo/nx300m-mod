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
package com.nxwa.nxconnect.net

import com.nxwa.nxconnect.data.CameraInfo
import com.nxwa.nxconnect.data.CameraOverview
import com.nxwa.nxconnect.data.CameraStatus
import com.nxwa.nxconnect.data.CubeLut
import com.nxwa.nxconnect.data.DirListing
import com.nxwa.nxconnect.data.MediaEntry
import com.nxwa.nxconnect.data.MiniJson
import com.nxwa.nxconnect.data.SyncedClockBasis
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.delay
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.withContext
import java.io.File
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.MessageDigest

/**
 * Canonical standard Base64 without line breaks, implemented by hand because
 * the app's minSdk (24) predates `java.util.Base64` (API 26) and the protocol
 * layer must stay pure JVM for unit tests. Decoding rejects whitespace,
 * misplaced padding and non-zero unused tail bits, matching the camera's
 * strict parser.
 */
internal object WireBase64 {
    private const val ALPHABET = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"
    private val VALUES = IntArray(128) { -1 }.also { values ->
        ALPHABET.forEachIndexed { index, c -> values[c.code] = index }
    }

    fun encode(data: ByteArray): String = buildString(data.size / 3 * 4 + 4) {
        var i = 0
        while (i < data.size) {
            val remaining = data.size - i
            val triple = ((data[i].toInt() and 0xff) shl 16) or
                ((if (remaining > 1) data[i + 1].toInt() and 0xff else 0) shl 8) or
                (if (remaining > 2) data[i + 2].toInt() and 0xff else 0)
            append(ALPHABET[(triple shr 18) and 63])
            append(ALPHABET[(triple shr 12) and 63])
            append(if (remaining > 1) ALPHABET[(triple shr 6) and 63] else '=')
            append(if (remaining > 2) ALPHABET[triple and 63] else '=')
            i += 3
        }
    }

    fun decodeCanonical(text: String): ByteArray? {
        if (text.isEmpty() || text.length % 4 != 0) return null
        val padding = when {
            text.endsWith("==") -> 2
            text.endsWith("=") -> 1
            else -> 0
        }
        for ((index, c) in text.withIndex()) {
            if (index >= text.length - padding) {
                if (c != '=') return null
            } else if (c.code >= 128 || VALUES[c.code] < 0) {
                return null
            }
        }
        if (padding == 1 && (VALUES[text[text.length - 2].code] and 3) != 0) return null
        if (padding == 2 && (VALUES[text[text.length - 3].code] and 15) != 0) return null
        val out = ByteArray(text.length / 4 * 3 - padding)
        var produced = 0
        var i = 0
        while (i < text.length) {
            var triple = 0
            for (j in 0..3) {
                val c = text[i + j]
                triple = (triple shl 6) or (if (c == '=') 0 else VALUES[c.code])
            }
            val bytes = byteArrayOf(
                (triple shr 16).toByte(), (triple shr 8).toByte(), triple.toByte())
            val take = minOf(3, out.size - produced)
            bytes.copyInto(out, produced, 0, take)
            produced += take
            i += 4
        }
        return if (produced == out.size) out else null
    }
}

private const val PAIRING_HINT = "请在相机「手机连接」中开启「连接鉴权」，再重新连接"
class CameraPairingRequired : java.io.IOException(PAIRING_HINT)

/**
 * NX500 相机客户端。
 *
 * 端点契约全部来自相机端源码（nx-remote-controller-daemon + NX-WA 的 8080 CGI），
 * 详见工程根目录的 NX500_PROTOCOL.md。
 *
 * 两个端口的分工：
 *  - [port] 80   : daemon —— 实时取景、按键注入、快门、状态、/DCIM 原图
 *  - [cgiPort] 8080: busybox httpd + CGI —— 实时目录列表、缩略图、拍摄参数
 *
 * 两个端口都可覆盖：真机是 80/8080，但用 PC 上的模拟相机联调时通常是 8081/8082。
 *
 * **本类是纯 JVM 的**（只依赖 org.json 与 java.net），网络绑定通过 [binder] 注入，
 * 因此可以在单元测试里直接对着一个本地 HTTP 服务器跑真实实现。
 */
class NxCamera(
    val ip: String,
    val port: Int = PORT,
    val cgiPort: Int = CGI_PORT,
    binder: HttpBinder = HttpBinder.None,
    authKey: String? = null,
    cameraIdentity: String? = null,
) {
    val downloadIdentity: String = cameraIdentity?.takeIf { it.isNotBlank() }
        ?: "session:${java.util.UUID.randomUUID()}"
    /** Card-session token from the media-changes probe; null until known. Never a raw serial. */
    @Volatile
    var cardIdentity: String? = null
        private set
    @Volatile
    private var mediaChangesUnsupported = false
    /** True when a stored camera connection key was supplied for this connection. */
    val hasHttpAuthKey: Boolean = authKey != null
    private val binder: HttpBinder = authKey?.let { CameraAuthBinder(binder, ip, setOf(port, cgiPort), it) } ?: binder
    /** Share the captured camera route with the stock service on another port. */
    val httpBinder: HttpBinder get() = binder

    companion object {
        const val PORT = 80
        const val CGI_PORT = 8080

        /** liveview 单请求超时：源码里 JS 用 3s，这里给 4s 留余量 */
        const val LIVEVIEW_TIMEOUT_MS = 4_000
        const val COUNTER_PENDING_POLL_MS = 500L
        /** Overall budget for awaiting a pending counter sample: the camera
         *  retires its sampler at 10 s, so 12 s covers it plus margin. */
        const val BODY_COUNTER_BUDGET_MS = 12_000L
    }

    /**
     * 第二轮真机已验证两路可以并行；各路内部仍串行，最多各一个预览请求在途。
     * 页面取消时阻塞 HTTP 未必立即返回，因此锁必须属于 Camera，不能属于某个页面。
     * 这里只隔离预览流，不锁按键、快门或 B 门请求，也不改变它们的时序。
     */
    private val liveViewRequestMutex = Mutex()
    private val osdRequestMutex = Mutex()
    private val nativeControlRequestMutex = Mutex()

    var profile: CameraProfile = CameraProfile()
    /** Android injects its connection identity and private cache; protocol tests use JVM defaults. */
    var isCurrentConnection: () -> Boolean = { true }
    var restoreCacheDirectory: File? = null

    val baseUrl: String get() = if (port == 80) "http://$ip" else "http://$ip:$port"
    val cgiUrl: String get() = if (cgiPort == 80) "http://$ip" else "http://$ip:$cgiPort"

    // ---------------------------------------------------------------- 元信息

    suspend fun info(): CameraInfo {
        val text = NxHttp.getText("$baseUrl/api/v1/camera/info", 3_000, binder)
        return parseInfo(text).also { profile = CameraProfile.fromInfo(text) }
    }

    /** Reports the service's LCD writer, not proof that a complete live frame is available. */
    suspend fun screenVideoSource(): String? {
        val raw = NxHttp.getBytesStrict("$baseUrl/api/v1/camera/info", 3_000, binder)
            .toString(Charsets.UTF_8)
        return MiniJson.str(MiniJson.parseObject(raw), "video_source")
    }

    suspend fun status(): CameraStatus {
        val text = NxHttp.getText("$baseUrl/api/v1/camera/status", 3_000, binder)
        return parseStatus(text)
    }

    /**
     * Explicit manual temperature refresh: the camera samples its
     * thermister once (regular status polls never do) and answers with
     * the full status. Older services without the route fail with the
     * HTTP error; callers must only offer this when [CameraProfile.bodyStatus].
     */
    suspend fun refreshBodyTemperature(): CameraStatus =
        nativeControlRequestMutex.withLock {
            parseStatus(postNativeControl("camera/status/refresh-temperature", "{}"))
        }

    private suspend fun statusStrict(timeoutMs: Int): CameraStatus =
        parseStatus(NxHttp.getBytesStrict(
            "$baseUrl/api/v1/camera/status", timeoutMs, binder,
        ).toString(Charsets.UTF_8))

    /**
     * Wait (bounded) for an in-flight camera counter sample to settle.
     * Re-reads only the lightweight status — never the shell/overview —
     * until the camera stops reporting pending, the overall monotonic
     * budget runs out, a read fails, or the caller cancels. Each request
     * timeout is clamped to the remaining budget so slow replies cannot
     * stack past it. Returns the settled status, or null when the budget
     * expired / a read failed (callers keep what they already showed).
     * The plain status read cannot be reused here: it returns HTTP error
     * bodies as text, which would parse to an all-null status.
     */
    suspend fun awaitBodyCounters(budgetMs: Long = BODY_COUNTER_BUDGET_MS): CameraStatus? {
        val deadlineNanos = System.nanoTime() + budgetMs * 1_000_000L
        while (true) {
            val remainingMs = (deadlineNanos - System.nanoTime()) / 1_000_000L
            if (remainingMs <= 0) return null
            delay(minOf(COUNTER_PENDING_POLL_MS, remainingMs))
            val remainingAfterDelay = (deadlineNanos - System.nanoTime()) / 1_000_000L
            if (remainingAfterDelay <= 0) return null
            val settled = try {
                statusStrict(minOf(3_000L, remainingAfterDelay).toInt().coerceAtLeast(1))
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                return null
            }
            if (!settled.countersPending) return settled
        }
    }

    /** Read-only service evidence; keep each HTTP status and body unmodified. */
    suspend fun readServiceDiagnostics(): String = withContext(Dispatchers.IO) {
        buildString {
            append("相机服务诊断\n地址：$baseUrl\n")
            for (endpoint in listOf("/api/v1/camera/info", "/api/v1/media/status", "/api/v1/storage/status")) {
                currentCoroutineContext().ensureActive()
                val started = System.nanoTime()
                append("\nGET $endpoint\n")
                try {
                    val response = NxHttp.getBytes("$baseUrl$endpoint", 3_000, binder)
                    val elapsedMs = (System.nanoTime() - started) / 1_000_000
                    append("HTTP ${response.code} · ${elapsedMs}ms\n")
                    append(response.bytes.toString(Charsets.UTF_8))
                    append('\n')
                } catch (e: CancellationException) {
                    throw e
                } catch (e: Exception) {
                    val elapsedMs = (System.nanoTime() - started) / 1_000_000
                    append("HTTP 未获得完整响应 · ${elapsedMs}ms\n")
                    append("读取失败：${e.message ?: e.javaClass.simpleName}\n")
                }
            }
        }
    }

    /**
     * 解析 `/api/v1/camera/info`。
     * 真机字段名是 `fw_ver` / `mac_address`（不是 swagger 描述的 firmware/mac），
     * 这里同时兼容两种写法。
     */
    internal fun parseInfo(text: String): CameraInfo = try {
        val o = MiniJson.parseObject(text)
        CameraInfo(
            model = MiniJson.strAny(o, "model", "camera", "modelName"),
            firmware = MiniJson.strAny(o, "fw_ver", "firmware", "version", "firmwareVersion"),
            mac = MiniJson.strAny(o, "mac_address", "mac", "macAddress"),
            instanceId = MiniJson.str(o, "instance_id"),
            raw = text,
        )
    } catch (e: Exception) {
        CameraInfo(raw = text)
    }

    /**
     * 解析 `/api/v1/camera/status`。
     *
     * 真机字段名是蛇形（`battery_charging` / `battery_percent` / `battery_level`），
     * 并且 **`battery_percent = -1` 表示未知** —— 负值一律报 null，避免 UI 显示"-1%"。
     */
    internal fun parseStatus(text: String): CameraStatus = try {
        val o = MiniJson.parseObject(text)
        CameraStatus(
            batteryPercent = MiniJson.intAny(o, "battery_percent", "batteryPercent", "battery")
                ?.takeIf { it >= 0 },
            batteryLevel = MiniJson.intAny(o, "battery_level", "batteryLevel")?.takeIf { it >= 0 },
            charging = MiniJson.boolAny(o, "battery_charging", "batteryCharging", "charging"),
            // Body fields (H04): absent/null on older services; negative
            // counts are never real, so they stay null.
            shutterCount = MiniJson.longAny(o, "shutter_count")?.takeIf { it >= 0 },
            captureReleaseCount = MiniJson.longAny(o, "capture_release_count")?.takeIf { it >= 0 },
            batteryCapacityRaw = MiniJson.longAny(o, "battery_capacity_raw")?.takeIf { it >= 0 },
            temperatureC = MiniJson.intAny(o, "temperature_c"),
            dspTemperatureC = MiniJson.intAny(o, "dsp_temperature_c"),
            // Only a confirmed millivolt source: a percent-scale or
            // otherwise out-of-window value stays unknown, never guessed.
            voltageMv = MiniJson.intAny(o, "voltage_mv")?.takeIf { it in 1000..6000 },
            countersPending = MiniJson.boolAny(o, "body_counters_pending") == true,
            mode = MiniJson.strAny(o, "mode"),
            drive = MiniJson.strAny(o, "drive"),
            hevc = MiniJson.strAny(o, "hevc"),
            cameras = MiniJson.stringList(o["cameras"]),
            raw = text,
        )
    } catch (e: Exception) {
        CameraStatus(raw = text)
    }

    // ----------------------------------------------------------------- 相册

    /**
     * 实时目录列表。
     *
     * 两级回退，覆盖三种相机固件状态：
     *  1. 8080 `dirlist` CGI（装了 NX-WA / NX-KS 的相机；**每次都实时 readdir**，首选）
     *  2. 80 端口 `/DCIM` 的 HTML 目录页（mewlips daemon 的 mongoose / busybox httpd 目录列表；
     *     注意 daemon 版是**启动快照**，新拍照片可能不出现）
     *
     * 源码依据：dirlist-cgi 每次请求实时 readdir SD 卡；daemon 目录页只在启动时生成一次。
     */
    suspend fun listDir(path: String = ""): DirListing = withContext(Dispatchers.IO) {
        // ---- 1) 8080 CGI ----
        val cgiErr = try {
            val listingBase = if (profile.galleryPreview) baseUrl else cgiUrl
            val url = "$listingBase/cgi-bin/dirlist?p=" + urlEncode(path)
            val response = NxHttp.getBytes(url, 8_000, binder)
            val text = response.bytes.toString(Charsets.UTF_8)
            val o = try { MiniJson.parseObject(text) } catch (_: Exception) { null }
            val rejected = o != null && (MiniJson.bool(o, "ok") == false ||
                MiniJson.strAny(o, "error", "err", "code") != null)
            // A structured denial is authoritative, including a paused media
            // service. An HTML snapshot must not bypass it or look successful.
            if (rejected || (o != null && response.code !in 200..299) ||
                (profile.galleryPreview && (response.code !in 200..299 || o == null))) {
                return@withContext galleryListingFailure(path, response.code, text, o)
            }
            if (response.code in 200..299 && o != null && MiniJson.bool(o, "ok") == true) {
                return@withContext DirListing(
                    path = MiniJson.str(o, "path") ?: path,
                    dirs = MiniJson.stringList(o["dirs"]),
                    files = MiniJson.stringList(o["files"]),
                    sizes = MiniJson.obj(o["sizes"]).orEmpty().mapNotNull { (name, value) ->
                        (value as? Number)?.toLong()?.takeIf { it >= 0 }?.let { name to it }
                    }.toMap(),
                    modified = MiniJson.obj(o["modified"]).orEmpty().mapNotNull { (name, value) ->
                        (value as? String)?.let { name to it }
                    }.toMap(),
                    mtimes = MiniJson.obj(o["mtimes"]).orEmpty().mapNotNull { (name, value) ->
                        (value as? Number)?.toLong()?.let { name to it }
                    }.toMap(),
                )
            }
            val failure = galleryListingFailure(path, response.code, text, o)
            if (profile.galleryPreview) return@withContext failure
            failure.err ?: "相机未返回有效目录列表"
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            if (profile.galleryPreview) {
                return@withContext DirListing(path, emptyList(), emptyList(), ok = false,
                    err = "无法读取相册：${e.message ?: "相机目录服务不可用"}")
            }
            e.message ?: "相机目录服务不可用"
        }

        // ---- 2) 80 端口 HTML 目录页 ----
        try {
            val response = NxHttp.getBytes(fileUrl(path.trim('/')), 8_000, binder)
            val html = response.bytes.toString(Charsets.UTF_8)
            if (response.code in 200..299) {
                val listing = parseHtmlListing(html, path)
                if (listing != null) return@withContext listing
            } else NxLog("HTML 目录请求失败 HTTP ${response.code}：$html")
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            // 落到下面统一报错
        }

        DirListing(path, emptyList(), emptyList(), ok = false, err = "无法列目录：$cgiErr")
    }

    private fun galleryListingFailure(path: String, status: Int, body: String,
                                      parsed: Map<String, Any?>?): DirListing {
        val code = parsed?.let { MiniJson.str(it, "code") }?.takeIf { it.isNotBlank() }
        val detail = parsed?.let { MiniJson.strAny(it, "error", "err") }
        val message = when {
            code == "media_paused" -> "相机媒体访问已暂停，当前无法读取相册"
            detail == "media directory unavailable" || detail == "directory unavailable" -> "相机照片目录当前不可访问"
            detail != null -> detail
            body.isNotBlank() && parsed == null -> body.trim().take(600)
            else -> "相机未返回有效目录列表"
        }
        // Keep the exact response for diagnosis while giving the gallery a
        // useful status. Nothing here attempts to resume camera media access.
        NxLog("相册目录请求失败 HTTP $status${code?.let { " ($it)" }.orEmpty()}：$body")
        val statusText = "HTTP $status" + code?.let { "，$it" }.orEmpty()
        if (status == 403 && code == "pairing_required") {
            return DirListing(path, emptyList(), emptyList(), ok = false,
                err = PAIRING_HINT, pairingRequired = true)
        }
        return DirListing(path, emptyList(), emptyList(), ok = false, err = "$message（$statusText）")
    }

    /**
     * 解析 mongoose / busybox httpd 风格的目录页（委托给 [ListingParser]，便于单测）。
     */
    internal fun parseHtmlListing(html: String, path: String): DirListing? {
        val parsed = ListingParser.parse(html) ?: return null
        return DirListing(
            path = path,
            dirs = parsed.dirs,
            files = parsed.files,
            sizes = parsed.sizes,
            modified = parsed.modified,
        )
    }

    /**
     * 取某个目录下每个文件的真实字节数。
     *
     * 原生服务的 dirlist 直接提供 sizes；旧 CGI 只给文件名，大小再从
     * mongoose HTML 目录页读取。
     *
     * @return 文件名 → 字节数；拿不到时返回空表（不影响浏览）
     */
    suspend fun fetchFolderSizes(folder: String): Pair<Map<String, Long>, Map<String, String>> =
        withContext(Dispatchers.IO) {
            if (profile.galleryPreview) {
                val listing = listDir(folder)
                return@withContext listing.sizes to listing.modified
            }
            try {
                val html = NxHttp.getText(fileUrl(folder.trim('/')), 10_000, binder)
                val parsed = ListingParser.parse(html, onlyMedia = false)
                if (parsed == null) {
                    emptyMap<String, Long>() to emptyMap<String, String>()
                } else {
                    parsed.sizes to parsed.modified
                }
            } catch (e: Exception) {
                NxLog("读取 $folder 文件大小失败：${e.message}")
                emptyMap<String, Long>() to emptyMap<String, String>()
            }
        }

    /**
     * 轻量日志钩子。
     * 协议层刻意不依赖 Android（可被 JVM 单测直接跑），所以日志由真机侧注入
     * （见 `NxApp.connect` 里接到 [com.nxwa.nxconnect.NxApp.log]）。
     */
    var logger: ((String) -> Unit)? = null

    private fun NxLog(msg: String) {
        logger?.invoke(msg)
    }

    /** 列出 DCIM 根下的所有相片目录（按名称倒序 = 最新在前） */
    suspend fun listFolders(): List<String> {
        val root = listDir("")
        if (root.pairingRequired) throw CameraPairingRequired()
        if (!root.ok) throw NxException("读取 DCIM 失败：${root.err}")
        return root.dirs.sortedDescending()
    }

    /** 列出某目录下的媒体文件（照片+视频+RAW），按序号倒序 = 最新在前 */
    suspend fun listMedia(folder: String): List<MediaEntry> {
        val listing = listDir(folder)
        if (listing.pairingRequired) throw CameraPairingRequired()
        if (!listing.ok) throw NxException("读取 $folder 失败：${listing.err}")
        return listing.files
            .filter { MediaEntry.isMedia(it) }
            .sortedWith(
                compareByDescending<String> { MediaEntry.sequenceOf(it) ?: -1 }
                    .thenByDescending { it },
            )
            .map {
                MediaEntry(
                    folder = folder,
                    name = it,
                    size = listing.sizes[it] ?: -1L,
                    modified = listing.modified[it],
                    mtimeMs = listing.mtimes[it] ?: -1L,
                )
            }
    }

    data class ClosedMediaFile(val name: String, val size: Long, val mtimeMs: Long)

    data class MediaFolderRevision(
        val name: String,
        val rev: String,
        val mtimeMs: Long = -1L,
        val closed: List<ClosedMediaFile> = emptyList(),
    )

    data class MediaChangesSnapshot(
        val cardId: String?,
        val watchOverflow: Long = 0L,
        val folders: List<MediaFolderRevision>,
    )

    /**
     * Cheap media-change probe (GET /api/v1/media-changes). Returns null when
     * the service does not offer it (404/501, remembered for this connection);
     * transient HTTP failures throw so callers can back off without treating
     * the failure as a new baseline. A successful probe also refreshes
     * [cardIdentity] (null when the camera cannot vouch for a card session).
     */
    suspend fun mediaChanges(): MediaChangesSnapshot? = withContext(Dispatchers.IO) {
        if (mediaChangesUnsupported) return@withContext null
        val response = NxHttp.getBytes("$baseUrl/api/v1/media-changes", 5_000, binder)
        if (response.code == 404 || response.code == 501) {
            mediaChangesUnsupported = true
            return@withContext null
        }
        if (response.code !in 200..299) {
            throw NxException("媒体变更接口不可用（HTTP ${response.code}）")
        }
        val snapshot = parseMediaChanges(response.bytes.toString(Charsets.UTF_8))
            ?: throw NxException("媒体变更响应无效")
        cardIdentity = snapshot.cardId
        snapshot
    }

    internal fun parseMediaChanges(text: String): MediaChangesSnapshot? {
        return try {
        val o = MiniJson.parseObject(text)
        if (MiniJson.bool(o, "ok") != true) return null
        val folders = MiniJson.arr(o["folders"]).orEmpty().mapNotNull { item ->
            val folder = MiniJson.obj(item) ?: return@mapNotNull null
            val name = MiniJson.str(folder, "name")?.takeIf { it.isNotBlank() } ?: return@mapNotNull null
            val closed = MiniJson.arr(folder["closed"]).orEmpty().mapNotNull { entry ->
                val rec = MiniJson.obj(entry) ?: return@mapNotNull null
                val fileName = MiniJson.str(rec, "name")?.takeIf { it.isNotBlank() } ?: return@mapNotNull null
                val size = MiniJson.long(rec, "size")?.takeIf { it >= 0 } ?: return@mapNotNull null
                ClosedMediaFile(fileName, size, MiniJson.long(rec, "mtime_ms") ?: -1L)
            }
            MediaFolderRevision(
                name = name,
                rev = MiniJson.str(folder, "rev") ?: "mtimed:${MiniJson.long(folder, "mtime_ms") ?: -1L}",
                mtimeMs = MiniJson.long(folder, "mtime_ms") ?: -1L,
                closed = closed,
            )
        }
        MediaChangesSnapshot(
            cardId = MiniJson.str(o, "card")?.takeIf { it.isNotBlank() },
            watchOverflow = MiniJson.long(o, "watch_overflow")?.takeIf { it >= 0 } ?: 0L,
            folders = folders,
        )
        } catch (e: Exception) {
            null
        }
    }

    /**
     * 缩略图 URL。
     * 注意：thumb-cgi 失败时也返回 HTTP 200 + text/plain "thumb error: …"，
     * 调用方必须检查 Content-Type（[fetchThumb] 已代劳）。
     */
    fun thumbUrl(relPath: String, width: Int = 400, quality: Int = 82): String {
        val w = width.coerceIn(64, 1024)
        val q = quality.coerceIn(50, 95)
        return "$cgiUrl/cgi-bin/thumb?f=" + urlEncode(relPath) + "&w=$w&q=$q"
    }

    fun previewUrl(relPath: String, size: String = "grid"): String {
        require(size == "grid" || size == "full") { "未知预览尺寸" }
        return "$baseUrl/api/v1/gallery/preview?p=" + urlEncode(relPath) + "&size=$size"
    }

    data class PreviewImage(val bytes: ByteArray, val embedded: Boolean)

    suspend fun fetchPreview(relPath: String, size: String = "grid"): ByteArray =
        fetchPreviewImage(relPath, size).bytes

    suspend fun fetchPreviewImage(relPath: String, size: String = "grid"): PreviewImage {
        check(profile.galleryPreview) { "当前相机未提供内嵌预览" }
        val response = NxHttp.getBytes(previewUrl(relPath, size), 20_000, binder,
            retainHeaders = listOf("X-Preview-Source"))
        if (response.code !in 200..299 || !response.isJpeg) throw NxException("内嵌预览不可用（HTTP ${response.code}）")
        val embedded = response.headers["X-Preview-Source"] in
            setOf("jpeg-exif-thumbnail", "tiff-embedded-jpeg")
        return PreviewImage(response.bytes, embedded)
    }

    suspend fun fetchImageFile(entry: MediaEntry): ByteArray =
        NxHttp.getBytesStrict(fileUrl(entry.relPath), 60_000, binder)

    suspend fun fetchMediaPrefix(entry: MediaEntry, maxBytes: Int): ByteArray =
        NxHttp.getBytesPrefix(fileUrl(entry.relPath), maxBytes, 20_000, binder)

    suspend fun fetchJpegMetadata(entry: MediaEntry): JpegMetadataHeader? =
        NxHttp.getJpegMetadata(fileUrl(entry.relPath), binder)

    /** 原图 URL（80 端口静态文件服务） */
    fun fileUrl(relPath: String): String =
        "$baseUrl/DCIM/" + relPath.split('/').joinToString("/") { urlEncode(it) }

    /**
     * 取缩略图。失败时抛 [NxException]，**不会**把 "thumb error: …" 文本当图片返回。
     */
    suspend fun fetchThumb(relPath: String, width: Int = 400, quality: Int = 82): ByteArray {
        val r = NxHttp.getBytes(thumbUrl(relPath, width, quality), 20_000, binder)
        if (!r.isJpeg) {
            val msg = r.bytes.toString(Charsets.UTF_8).take(150)
            throw NxException("缩略图生成失败：$msg")
        }
        return r.bytes
    }

    /** 下载原图，边下边回调 */
    suspend fun downloadMedia(
        entry: MediaEntry,
        onProgress: (Long, Long) -> Unit,
        ensureCurrent: () -> Unit = {
            check(isCurrentConnection()) { "相机连接已改变，请重新选择照片后下载" }
        },
        onChunk: (ByteArray, Int) -> Unit,
    ): Long = downloadMediaExpected(entry, entry.size, onProgress, ensureCurrent, onChunk)

    /** 回写后相机文件的长度可能变化，读回时使用 edit-status 给出的实际长度。 */
    suspend fun downloadMediaExpected(
        entry: MediaEntry,
        expectedSize: Long,
        onProgress: (Long, Long) -> Unit,
        ensureCurrent: () -> Unit = {
            check(isCurrentConnection()) { "相机连接已改变，请重新选择照片后下载" }
        },
        onChunk: (ByteArray, Int) -> Unit,
    ): Long {
        val verifyConnection = {
            ensureCurrent()
            check(isCurrentConnection()) { "相机连接已改变，请重新选择照片后下载" }
        }
        val received = NxHttp.downloadComplete(
            fileUrl(entry.relPath),
            180_000,
            binder,
            verifyConnection,
            onProgress,
            onChunk,
        )
        verifyConnection()
        check(expectedSize < 0L || received == expectedSize) {
            "下载不完整：$received / $expectedSize 字节"
        }
        return received
    }

    data class GalleryEditStatus(val backupAvailable: Boolean, val size: Long)

    /**
     * Writeback gate. When the displayed listing froze a card token
     * ([expectedCard] non-null), the service must explicitly confirm
     * `card_guard` support; a write without that confirmation would be an
     * unguarded downgrade and is refused. Tokenless legacy calls (null)
     * keep the pre-existing behaviour and never claim a card token.
     */
    suspend fun requireGalleryWriteback(expectedCard: String? = null): Map<String, Any?> {
        return galleryWritebackCapabilities(expectedCard)
    }

    private suspend fun galleryWritebackCapabilities(expectedCard: String? = null): Map<String, Any?> {
        info() // Re-negotiate before a write; a cached profile may describe an earlier daemon.
        check(profile.galleryWriteback && profile.galleryOriginalBackup) { "相机服务不支持保留原始备份的回写，请更新服务" }
        val response = MiniJson.parseObject(NxHttp.getBytesStrict(
            "$baseUrl/api/v1/gallery/upload/capabilities", 5_000, binder).toString(Charsets.UTF_8))
        check(MiniJson.bool(response, "ok") == true && MiniJson.bool(response, "backup_available") == true) {
            "相机服务未确认原始文件备份能力，已停止回写"
        }
        if (expectedCard != null) {
            check(MiniJson.bool(response, "card_guard") == true) {
                "相机服务未确认卡来源校验能力，已停止回写，请更新相机服务"
            }
        }
        return response
    }

    suspend fun galleryEditStatus(entry: MediaEntry): GalleryEditStatus {
        require(entry.ext in setOf("jpg", "jpeg")) { "只支持 JPEG 信息回写" }
        val response = MiniJson.parseObject(NxHttp.getBytesStrict(
            "$baseUrl/api/v1/gallery/edit-status?p=${urlEncode(entry.relPath)}", 5_000, binder).toString(Charsets.UTF_8))
        check(MiniJson.bool(response, "ok") == true) { "无法确认相机文件状态" }
        return GalleryEditStatus(MiniJson.bool(response, "backup_available") == true,
            (response["size"] as? Number)?.toLong() ?: -1L)
    }

    /**
     * Upload only when the receiver confirms an original backup is retained.
     * With a bound [expectedCard], the frozen listing token rides along as
     * `card=` so the camera can refuse a write aimed at another card (409);
     * without one the request keeps its legacy shape.
     */
    suspend fun uploadMedia(
        entry: MediaEntry,
        file: java.io.File,
        expectedCard: String? = null,
        onProgress: (Long, Long) -> Unit = { _, _ -> },
    ): Boolean = withContext(Dispatchers.IO) {
        require(entry.ext in setOf("jpg", "jpeg") && file.length() > 0) { "只支持非空 JPEG 文件" }
        // Enforce the receiver's own receive limit before sending: uploads are
        // buffered whole on the camera, and the limit comes from the same
        // capabilities query that confirms the backup contract.
        val capabilities = requireGalleryWriteback(expectedCard)
        val maxBytes = (capabilities["max_bytes"] as? Number)?.toLong() ?: -1L
        if (maxBytes > 0 && file.length() > maxBytes) {
            throw NxException("文件超出相机接收上限（${maxBytes / (1024 * 1024)} MiB），请在相机端整理后重试")
        }
        val query = "p=" + urlEncode(entry.relPath) + "&require_backup=1" +
            expectedCard?.let { "&card=" + urlEncode(it) }.orEmpty()
        val url = "$baseUrl/api/v1/gallery/upload?$query"
        val response = MiniJson.parseObject(NxHttp.uploadFileStrict(url, file, 120_000, binder,
            contentType = "image/jpeg", onProgress = onProgress).toString(Charsets.UTF_8))
        check(MiniJson.bool(response, "ok") == true && MiniJson.bool(response, "backup_available") == true &&
            (response["bytes"] as? Number)?.toLong() == file.length()) {
            "相机未确认完整写入和原始备份，请检查相机文件后重试"
        }
        true
    }

    /**
     * Restore the retained original. With a bound [expectedCard], the frozen
     * listing token rides along as `card=` on the restore POST (and the
     * `card_guard` capability is required first); without one the request
     * keeps its legacy shape.
     */
    suspend fun restoreMedia(entry: MediaEntry, expectedCard: String? = null): Unit = withContext(Dispatchers.IO) {
        require(entry.ext in setOf("jpg", "jpeg")) { "只支持还原 JPEG" }
        val context = currentCoroutineContext()
        val verifyConnection = {
            context.ensureActive()
            check(isCurrentConnection()) { "相机连接已改变，请重新选择照片后还原" }
        }
        verifyConnection()
        val capabilities = galleryWritebackCapabilities(expectedCard)
        verifyConnection()
        check(MiniJson.bool(capabilities, "original_download_available") == true) {
            "相机服务不支持读取原始备份，无法完整验证还原，请更新服务"
        }
        val expected = File.createTempFile("nx-original-", ".jpg", restoreCacheDirectory)
        try {
            expected.outputStream().buffered().use { output ->
                NxHttp.downloadComplete("$baseUrl/api/v1/gallery/original?p=${urlEncode(entry.relPath)}",
                    180_000, binder, verifyConnection) { bytes, count -> output.write(bytes, 0, count) }
            }
            verifyConnection()
            check(expected.length() > 0) { "原始备份为空，已停止还原" }
            val cardQuery = expectedCard?.let { "&card=" + urlEncode(it) }.orEmpty()
            val response = MiniJson.parseObject(NxHttp.postFormBytesStrict(
                "$baseUrl/api/v1/gallery/restore?p=${urlEncode(entry.relPath)}&require_backup=1$cardQuery", "", 120_000,
                binder, ensureCurrent = verifyConnection).toString(Charsets.UTF_8))
            verifyConnection()
            check(MiniJson.bool(response, "ok") == true && MiniJson.bool(response, "backup_available") == true) {
                "相机未确认原始文件已还原，请检查相机文件"
            }
            expected.inputStream().buffered().use { original ->
                val comparison = ByteArray(64 * 1024)
                NxHttp.downloadComplete(fileUrl(entry.relPath), 180_000, binder, verifyConnection) { bytes, count ->
                    var filled = 0
                    while (filled < count) {
                        val n = original.read(comparison, filled, count - filled)
                        check(n > 0) { "还原后的文件比原始备份更长，请检查相机文件" }
                        filled += n
                    }
                    check((0 until count).all { comparison[it] == bytes[it] }) {
                        "还原后的文件与原始备份不一致，请检查相机文件"
                    }
                }
                check(original.read() == -1) { "还原后的文件不完整，请检查相机文件" }
            }
            verifyConnection()
        } finally {
            expected.delete()
        }
    }

    // ----------------------------------------------------------------- 遥控

    suspend fun readModStatus(): ModManagement.Status = nativeControlRequestMutex.withLock {
        ModManagement.status(readNativeControl("mods/status"))
    }

    suspend fun readModInstallPlan(): ModManagement.Plan = nativeControlRequestMutex.withLock {
        ModManagement.plan(readNativeControl("mods/install-plan"))
    }

    suspend fun readIsoSettings(): ExposureControls.IsoState = nativeControlRequestMutex.withLock {
        check(profile.isoControls) { "当前连接未提供 ISO 设置" }
        ExposureControls.parseIso(NxHttp.getBytesStrict(
            "$baseUrl/api/v1/exposure/iso", 18_000, binder).toString(Charsets.UTF_8))
    }

    /** A UI action submits exactly one changed field, never defaults for sibling controls. */
    suspend fun setIsoSetting(name: String, value: Any): ExposureControls.IsoState = nativeControlRequestMutex.withLock {
        check(profile.isoControls) { "当前连接未提供 ISO 设置" }
        val encoded = ExposureControls.validateIso(name, value)
        val changed = ExposureControls.parseIso(NxHttp.postFormBytesStrict(
            "$baseUrl/api/v1/exposure/iso", "$name=${urlEncode(encoded)}", 18_000, binder)
            .toString(Charsets.UTF_8))
        val actual: Any? = when (name) {
            "iso_step" -> changed.step
            "iso_expansion" -> changed.expansion
            "auto_iso_max" -> changed.maximum
            else -> null
        }
        if (actual != value) throw NxException("ISO 设置读回与请求不一致")
        // POST returns only the changed field. Read a complete snapshot before
        // replacing the dialog state, so siblings remain current and usable.
        ExposureControls.parseIso(NxHttp.getBytesStrict(
            "$baseUrl/api/v1/exposure/iso", 18_000, binder).toString(Charsets.UTF_8))
    }

    suspend fun readFastestShutter(): String = nativeControlRequestMutex.withLock {
        check(profile.shutterLimit) { "当前连接未提供最快快门设置" }
        ExposureControls.parseShutter(NxHttp.getBytesStrict(
            "$baseUrl/api/v1/exposure/shutter", 18_000, binder).toString(Charsets.UTF_8))
    }

    suspend fun setFastestShutter(value: String): String = nativeControlRequestMutex.withLock {
        check(profile.shutterLimit) { "当前连接未提供最快快门设置" }
        require(value in ExposureControls.FASTEST) { "无效的最快快门设置" }
        ExposureControls.parseShutter(NxHttp.postFormBytesStrict(
            "$baseUrl/api/v1/exposure/shutter", "fastest=${urlEncode(value)}", 18_000, binder)
            .toString(Charsets.UTF_8))
    }

    private suspend fun readNativeControl(path: String): String = NxHttp.getBytesStrict(
        "$baseUrl/api/v1/$path", 18_000, binder).toString(Charsets.UTF_8)

    private suspend fun postNativeControl(path: String, json: String): String = NxHttp.postFormBytesStrict(
        "$baseUrl/api/v1/$path", json, 18_000, binder,
        contentType = "application/json; charset=utf-8").toString(Charsets.UTF_8)

    suspend fun readDialLock(): Boolean = nativeControlRequestMutex.withLock {
        check(profile.dialLock) { "当前连接未提供拨盘锁" }
        ExposureControls.parseDialLock(readNativeControl("controls/dial-lock"))
    }

    suspend fun setDialLock(enabled: Boolean): Boolean = nativeControlRequestMutex.withLock {
        check(profile.dialLock) { "当前连接未提供拨盘锁" }
        ExposureControls.parseDialLock(postNativeControl("controls/dial-lock", "{\"enabled\":$enabled}")).also {
            if (it != enabled) throw NxException("拨盘锁读回与请求不一致")
        }
    }

    suspend fun readRgbSettings(): ExposureControls.RgbState = nativeControlRequestMutex.withLock {
        check(profile.colorStyle) { "当前连接未提供 RGB 通道增益" }
        ExposureControls.parseRgb(readNativeControl("color/rgb"))
    }

    /** The native RGB API requires all three channels. Merge one user change
     * with a fresh camera read under the same mutex, never stale dialog defaults. */
    suspend fun setRgbSetting(channel: String, value: Int): ExposureControls.RgbState = nativeControlRequestMutex.withLock {
        check(profile.colorStyle) { "当前连接未提供 RGB 通道增益" }
        require(channel in ExposureControls.RGB_FIELDS && value in 0..200) { "RGB 增益必须为 0–200 的整数" }
        val latest = ExposureControls.parseRgb(readNativeControl("color/rgb")).channels().toMutableMap()
        latest[channel] = value
        val json = latest.entries.joinToString(",", "{", "}") { "\"${it.key}\":${it.value}" }
        ExposureControls.parseRgb(postNativeControl("color/rgb", json)).also {
            if (it.channels() != latest) throw NxException("RGB 增益读回与请求不一致")
        }
    }

    suspend fun resetRgbSettings(): ExposureControls.RgbState = nativeControlRequestMutex.withLock {
        check(profile.colorStyle) { "当前连接未提供 RGB 通道增益" }
        ExposureControls.parseRgb(postNativeControl("color/rgb", "{\"reset\":true}")).also {
            if (it.channels().values.any { value -> value != 100 }) throw NxException("RGB 复位读回未恢复为 100")
        }
    }

    suspend fun readPictureWizard(): ExposureControls.PictureWizardState = nativeControlRequestMutex.withLock {
        check(profile.pictureWizard) { "当前连接未提供原厂画面参数" }
        ExposureControls.parsePictureWizard(readNativeControl("color/picture-wizard"))
    }

    suspend fun setPictureWizardSetting(name: String, value: Int): ExposureControls.PictureWizardState = nativeControlRequestMutex.withLock {
        check(profile.pictureWizard) { "当前连接未提供原厂画面参数" }
        ExposureControls.validatePictureWizard(name, value)
        ExposureControls.parsePictureWizard(postNativeControl("color/picture-wizard", "{\"$name\":$value}")).also {
            if (it.values[name] != value) throw NxException("原厂画面参数读回与请求不一致")
        }
    }

    suspend fun readLooks(): ExposureControls.LooksState = nativeControlRequestMutex.withLock {
        check(profile.looks) { "当前连接未提供 LUT 库" }
        ExposureControls.parseLooks(readNativeControl("looks"))
    }

    suspend fun selectLook(id: String?, strength: Int? = null): ExposureControls.LooksState = nativeControlRequestMutex.withLock {
        check(profile.looks) { "当前连接未提供 LUT 库" }
        if (id != null) ExposureControls.validateLookId(id)
        require(strength == null || id != null && strength in 0..100) { "无效的 LUT 强度" }
        val path = if (id == null) "looks/stock" else "looks/select"
        val json = if (id == null) "{}" else "{\"id\":\"$id\"" +
            (strength?.let { ",\"strength\":$it" } ?: "") + "}"
        ExposureControls.parseLooks(postNativeControl(path, json)).also {
            if (!it.selectionValid || (if (id == null) !it.stock else it.stock || it.selectedId != id)) {
                throw NxException("LUT 暂存选择读回与请求不一致")
            }
            if (strength != null && (!it.strengthSupported || it.strength != strength)) {
                throw NxException("LUT 强度读回与请求不一致")
            }
        }
    }

    /**
     * Writes the deployed LUT order to the camera card. The camera validates
     * that the list is an exact permutation of its current looks.txt and that
     * orderVersion still matches; a concurrent change returns a conflict and
     * the previous order stays on the card.
     */
    suspend fun reorderLooks(version: String, ids: List<String>): ExposureControls.LooksState =
        nativeControlRequestMutex.withLock {
            check(profile.looks) { "当前连接未提供 LUT 库" }
            ExposureControls.validateOrderVersion(version)
            require(ids.isNotEmpty() && ids.size <= 256) { "LUT 顺序列表为空或超出上限" }
            require(ids.distinct().size == ids.size) { "LUT 顺序列表有重复 ID" }
            ids.forEach(ExposureControls::validateLookId)
            val json = buildString {
                append("{\"version\":\"").append(version).append("\",\"order\":[")
                ids.forEachIndexed { index, id ->
                    if (index > 0) append(',')
                    append('"').append(id).append('"')
                }
                append("]}")
            }
            ExposureControls.parseLooks(postNativeControl("looks/order", json)).also {
                if (!it.orderSupported) throw NxException("相机不支持调整 LUT 顺序")
                if (it.looks.map(ExposureControls.Look::id) != ids) {
                    throw NxException("相机 LUT 顺序读回与请求不一致")
                }
            }
        }

    /** Renames a deployed look on the camera card. looks.txt is authoritative;
     * the version guard refuses a stale edit instead of overwriting it. */
    suspend fun renameDeployedLook(id: String, version: String, label: String): ExposureControls.LooksState =
        nativeControlRequestMutex.withLock {
            check(profile.looks) { "当前连接未提供 LUT 库" }
            ExposureControls.validateLookId(id)
            ExposureControls.validateOrderVersion(version)
            val normalized = validateLookLabel(label)
            val json = "{\"version\":\"$version\",\"id\":\"$id\",\"label\":\"" +
                jsonEscape(normalized) + "\"}"
            ExposureControls.parseLooks(postNativeControl("looks/rename", json)).also {
                if (!it.manageSupported) throw NxException("相机不支持无线重命名 LUT")
                if (it.looks.firstOrNull { look -> look.id == id }?.label != normalized) {
                    throw NxException("LUT 名称读回与请求不一致")
                }
            }
        }

    /** Moves the look out of looks/ into the card's .state/lut-backups.
     * The camera refuses the base look, the current selection and any look a
     * deployed blend recipe still names as a source. */
    suspend fun deleteDeployedLook(id: String, version: String): ExposureControls.LooksState =
        nativeControlRequestMutex.withLock {
            check(profile.looks) { "当前连接未提供 LUT 库" }
            ExposureControls.validateLookId(id)
            ExposureControls.validateOrderVersion(version)
            val json = "{\"version\":\"$version\",\"id\":\"$id\"}"
            ExposureControls.parseLooks(postNativeControl("looks/delete", json)).also {
                if (!it.manageSupported) throw NxException("相机不支持无线删除 LUT")
                if (it.looks.any { look -> look.id == id }) {
                    throw NxException("LUT 删除后目录读回仍有此项")
                }
            }
        }

    // ------------------------------------------------- 无线导入与 HTTP 校时

    data class TimeSyncOutcome(
        val status: Status,
        val wallclock: String? = null,
        val detail: String? = null,
        val clockBasis: SyncedClockBasis? = null,
    ) {
        enum class Status { OK, UNSUPPORTED, AUTH_REQUIRED, UNAUTHORIZED, BUSY, FAILED }
        val ok: Boolean get() = status == Status.OK
    }

    data class LookBaseline(val table: ByteArray, val crc32Hex: String)

    /**
     * Basis of the last verified HTTP time sync on this connection, used to
     * interpret offset-less EXIF capture times. Null until a sync succeeds
     * with a consistent readback; cleared by any failed sync attempt. A new
     * connection (new NxCamera instance) never inherits a basis.
     */
    @Volatile
    var syncedClockBasis: SyncedClockBasis? = null
        private set

    /**
     * Sets the camera clock over authenticated HTTP (POST /api/v1/system/time).
     * The phone sends an absolute UTC instant plus its own UTC offset; the
     * camera renders that wall time in its own zone and reads it back, and
     * only a verified readback counts as success. An older service without
     * the endpoint answers 404 and is reported as UNSUPPORTED, never as OK.
     */
    suspend fun syncHttpTime(
        epochSeconds: Long = System.currentTimeMillis() / 1000,
        utcOffsetMinutes: Int = localUtcOffsetMinutes(epochSeconds),
    ): TimeSyncOutcome = nativeControlRequestMutex.withLock {
        require(epochSeconds in 946684800L..2147483647L) { "校时时间超出相机支持范围（2000–2038）" }
        require(utcOffsetMinutes in -720..840) { "时区偏移超出支持范围" }
        // A coroutine left over from a disconnected/replaced connection must
        // not send anything: re-check identity right before the request.
        if (!isCurrentConnection()) {
            syncedClockBasis = null
            return@withLock TimeSyncOutcome(TimeSyncOutcome.Status.FAILED, detail = "相机连接已改变")
        }
        val body = "{\"epochSeconds\":$epochSeconds,\"utcOffsetMinutes\":$utcOffsetMinutes}"
        val raw = try {
            postNativeControl("system/time", body)
        } catch (e: NxException) {
            syncedClockBasis = null
            return@withLock timeSyncFailure(e)
        }
        val parsed = try { MiniJson.parseObject(raw) } catch (_: Exception) { null }
        if (parsed != null && MiniJson.bool(parsed, "ok") == true) {
            val basis = syncedBasisFrom(parsed, epochSeconds, utcOffsetMinutes)
            syncedClockBasis = basis
            TimeSyncOutcome(TimeSyncOutcome.Status.OK, MiniJson.str(parsed, "wallclock"), clockBasis = basis)
        } else {
            syncedClockBasis = null
            TimeSyncOutcome(TimeSyncOutcome.Status.FAILED,
                detail = MiniJson.str(parsed ?: emptyMap(), "error") ?: "相机未确认校时结果")
        }
    }

    /**
     * Builds the capture-time basis from a verified sync response. The basis
     * instant and offset are the phone's request values; the camera-adjusted
     * epochSeconds/readbackEpochSeconds in the reply are only cross-checked
     * for consistency (drift 0..5 s), never used as the phone instant.
     * When the reply carries cameraUtcOffsetSeconds (current service), the
     * camera zone must reproduce the phone's wall time exactly:
     * cameraUtcOffsetSeconds + epochSeconds == request epoch + phone offset.
     * A mismatch discards the basis (the caller then clears any earlier one
     * instead of reusing it). Replies without the field keep the other
     * checks, so older services stay compatible.
     */
    private fun syncedBasisFrom(
        parsed: Map<String, Any?>,
        epochSeconds: Long,
        utcOffsetMinutes: Int,
    ): SyncedClockBasis? {
        val readback = MiniJson.long(parsed, "readbackEpochSeconds") ?: return null
        val responseEpoch = MiniJson.long(parsed, "epochSeconds") ?: return null
        if (MiniJson.int(parsed, "utcOffsetMinutes") != utcOffsetMinutes) return null
        val cameraOffsetSeconds = MiniJson.long(parsed, "cameraUtcOffsetSeconds")
        if (cameraOffsetSeconds != null) {
            val cameraWallEpoch = try {
                Math.addExact(cameraOffsetSeconds, responseEpoch)
            } catch (_: ArithmeticException) {
                return null
            }
            if (cameraWallEpoch != epochSeconds + utcOffsetMinutes * 60L) return null
        }
        if (readback - responseEpoch !in 0..5) return null
        return SyncedClockBasis(
            utcOffsetMinutes = utcOffsetMinutes,
            basisEpochMs = epochSeconds * 1000L,
            timeZoneId = java.util.TimeZone.getDefault().id,
        )
    }

    /**
     * Automatic silent sync after connecting to the same camera. Returns null
     * (silently skipped) unless HTTP auth is enabled on the camera, this
     * connection carries the stored key, and the service advertises time sync.
     */
    suspend fun syncHttpTimeIfAuthenticated(): TimeSyncOutcome? {
        if (!isCurrentConnection()) return null
        if (!profile.httpAuth || !hasHttpAuthKey || !profile.timeSync) return null
        return syncHttpTime()
    }

    private fun localUtcOffsetMinutes(epochSeconds: Long): Int =
        java.util.TimeZone.getDefault().getOffset(epochSeconds * 1000L) / 60000

    private fun timeSyncFailure(e: NxException): TimeSyncOutcome {
        val token = errorToken(e)
        val message = e.message.orEmpty()
        return when {
            token == "auth_required" || message.contains("HTTP 403") ->
                TimeSyncOutcome(TimeSyncOutcome.Status.AUTH_REQUIRED)
            message.contains("HTTP 401") ->
                TimeSyncOutcome(TimeSyncOutcome.Status.UNAUTHORIZED)
            token == "system_time_busy" ->
                TimeSyncOutcome(TimeSyncOutcome.Status.BUSY)
            message.contains("HTTP 404") ->
                TimeSyncOutcome(TimeSyncOutcome.Status.UNSUPPORTED)
            token == "system_time_out_of_range" ->
                TimeSyncOutcome(TimeSyncOutcome.Status.FAILED, detail = "时间超出相机支持范围（2000–2038）")
            token == "system_time_wallclock_unrepresentable" ->
                TimeSyncOutcome(TimeSyncOutcome.Status.FAILED, detail = "该墙上时间在相机时区不存在")
            token == "system_time_verify_failed" ->
                TimeSyncOutcome(TimeSyncOutcome.Status.FAILED, detail = "相机读回时间与写入不一致")
            token == "system_time_set_failed" ->
                TimeSyncOutcome(TimeSyncOutcome.Status.FAILED, detail = "相机拒绝设置系统时间")
            else -> TimeSyncOutcome(TimeSyncOutcome.Status.FAILED, detail = token ?: e.message)
        }
    }

    private fun errorToken(e: NxException): String? {
        val body = e.responseBody ?: return null
        return try {
            val obj = MiniJson.parseObject(body)
            MiniJson.str(obj, "code") ?: MiniJson.str(obj, "error")
        } catch (_: Exception) {
            if (body.contains("auth_required")) "auth_required" else null
        }
    }

    /** Maps camera auth / catalogue-conflict failures to actionable messages. */
    private fun friendlyNativeFailure(e: NxException): NxException {
        val token = errorToken(e)
        val message = e.message.orEmpty()
        return when {
            token == "auth_required" || message.contains("HTTP 403") ->
                NxException("相机未开启 HTTP 鉴权，请在相机端开启连接鉴权后重试", e, e.responseBody)
            message.contains("HTTP 401") ->
                NxException("相机鉴权未通过，请重新输入连接密钥", e, e.responseBody)
            token == "lut_import_version_mismatch" ->
                NxException("相机 LUT 目录已变化，请刷新后重试", e, e.responseBody)
            else -> e
        }
    }

    /** Fetches the stock 3D baseline table the composed table is built from. */
    suspend fun readLookBaseline(): LookBaseline = nativeControlRequestMutex.withLock {
        fetchBaselineLocked()
    }

    private suspend fun fetchBaselineLocked(): LookBaseline {
        check(profile.looksImport) { "当前相机固件不支持无线导入 LUT，请更新相机端服务" }
        val raw = try {
            readNativeControl("looks/baseline")
        } catch (e: NxException) {
            throw friendlyNativeFailure(e)
        }
        return parseLookBaseline(raw)
    }

    internal fun parseLookBaseline(raw: String): LookBaseline {
        val obj = try {
            MiniJson.parseObject(raw)
        } catch (e: Exception) {
            throw NxException("相机基准表响应无效", e)
        }
        val encoded = MiniJson.str(obj, "table_base64")
            ?: throw NxException("相机基准表响应缺少 table_base64")
        val expectedCrc = MiniJson.str(obj, "baseline_crc32")
            ?.takeIf { it.matches(Regex("[0-9a-f]{8}")) }
            ?: throw NxException("相机基准表响应缺少有效的 baseline_crc32")
        val table = WireBase64.decodeCanonical(encoded)
            ?: throw NxException("相机基准表 Base64 无效")
        if (table.size != 4380) throw NxException("相机基准表长度无效：${table.size} 字节")
        val words = ByteBuffer.wrap(table).order(ByteOrder.LITTLE_ENDIAN)
        for (index in 0 until 2190) {
            val value = words.short.toInt() and 0xffff
            if (value > 1023 || (index % 730 == 729 && value != 0)) {
                throw NxException("相机基准表不是有效的 D4 表")
            }
        }
        val crc = java.util.zip.CRC32().also { it.update(table) }
        val actualCrc = "%08x".format(crc.value)
        if (actualCrc != expectedCrc) throw NxException("相机基准表 CRC32 校验失败")
        return LookBaseline(table, actualCrc)
    }

    /**
     * Compiles a picked .cube on the phone and publishes it to the camera in
     * one import: the direct 9x9x9 table and the stock-composed table are
     * built separately (the composed one from the camera's own baseline,
     * fetched and CRC32-verified here -- never substituted with the direct
     * table). The id is deterministic over label + both tables, so retrying
     * the same import is idempotent on the camera. A baseline that changed
     * between fetch and post (lut_import_baseline_mismatch) triggers one
     * refresh-and-recompute retry.
     */
    suspend fun importWirelessLook(
        data: CubeLut.Data,
        label: String,
        version: String,
        onPhase: (String) -> Unit = {},
    ): ExposureControls.LooksState = nativeControlRequestMutex.withLock {
        check(profile.looksImport) { "当前相机固件不支持无线导入 LUT，请更新相机端服务" }
        ExposureControls.validateOrderVersion(version)
        val normalized = validateLookLabel(label)
        onPhase("编译直接表")
        val direct = CubeLut.compileD4(data)
        var lastMismatch: NxException? = null
        for (attempt in 0..1) {
            onPhase("读取相机基准表")
            val baseline = fetchBaselineLocked()
            onPhase("编译原厂组合表")
            val composed = CubeLut.compileD4(data, baseline.table)
            val id = wirelessLookId(normalized, direct, composed)
            val body = buildString {
                append("{\"version\":\"").append(version)
                append("\",\"id\":\"").append(id)
                append("\",\"label\":\"").append(jsonEscape(normalized))
                append("\",\"table_base64\":\"").append(WireBase64.encode(direct))
                append("\",\"composed_table_base64\":\"").append(WireBase64.encode(composed))
                append("\",\"baseline_crc32\":\"").append(baseline.crc32Hex).append("\"}")
            }
            onPhase("发送到相机")
            val raw = try {
                postNativeControl("looks/import", body)
            } catch (e: NxException) {
                if (errorToken(e) == "lut_import_baseline_mismatch" && attempt == 0) {
                    lastMismatch = e
                    continue
                }
                throw friendlyNativeFailure(e)
            }
            onPhase("回读相机 LUT 目录")
            return@withLock ExposureControls.parseLooks(raw).also {
                if (it.looks.none { look -> look.id == id }) {
                    throw NxException("无线导入后目录读回缺少新 LUT")
                }
            }
        }
        throw lastMismatch ?: NxException("相机基准表已变化，导入失败，请重试")
    }

    private fun wirelessLookId(label: String, direct: ByteArray, composed: ByteArray): String {
        val digest = MessageDigest.getInstance("SHA-256")
        digest.update(label.toByteArray(Charsets.UTF_8))
        digest.update(0)
        digest.update(direct)
        digest.update(composed)
        val hex = digest.digest().joinToString("") { "%02x".format(it.toInt() and 0xff) }
        return "wl-" + hex.take(16)
    }

    private fun validateLookLabel(value: String): String {
        val label = value.trim()
        require(label.isNotEmpty()) { "名称不能为空" }
        require(label.toByteArray(Charsets.UTF_8).size <= 191) { "名称最多 191 字节" }
        require(label.none { it.isISOControl() || it == '|' }) { "名称不能包含竖线、换行或控制字符" }
        return label
    }

    private fun jsonEscape(value: String): String = buildString {
        value.forEach { c ->
            when (c) {
                '"' -> append("\\\"")
                '\\' -> append("\\\\")
                '\n' -> append("\\n")
                '\r' -> append("\\r")
                '\t' -> append("\\t")
                else -> if (c.code < 0x20) append(String.format("\\u%04x", c.code)) else append(c)
            }
        }
    }

    suspend fun readRecipes(): RecipeControls.Catalogue = nativeControlRequestMutex.withLock {
        check(profile.recipes) { "当前连接未提供配方目录" }
        RecipeControls.parseCatalogue(readNativeControl("color/recipes"))
    }

    private suspend fun recipeState(mutation: Boolean = false, request: suspend () -> String): RecipeControls.State = try {
        RecipeControls.parseState(request())
    } catch (failure: RecipeControls.Failure) {
        throw failure
    } catch (failure: NxException) {
        throw RecipeControls.failure(failure.responseBody, failure, mutation)
    }

    suspend fun readRecipe(): RecipeControls.State = nativeControlRequestMutex.withLock {
        check(profile.recipeStyle) { "当前连接的配方桥未就绪" }
        recipeState { readNativeControl("color/recipe") }
    }

    suspend fun applyRecipe(recipe: RecipeControls.Recipe): RecipeControls.State = nativeControlRequestMutex.withLock {
        check(profile.recipes && profile.recipeStyle) { "当前连接未提供可用配方目录与桥" }
        RecipeControls.validateId(recipe.id)
        recipeState(mutation = true) { postNativeControl("color/recipe", "{\"id\":\"${recipe.id}\"}") }.also {
            if (!it.enabled || it.superseded || it.values != recipe.values) {
                throw RecipeControls.Failure("配方七值读回与所选目录项不一致，请重新读取目录", it, true)
            }
        }
    }

    suspend fun resetRecipe(): RecipeControls.State = nativeControlRequestMutex.withLock {
        check(profile.recipeStyle) { "当前连接的配方桥未就绪" }
        recipeState(mutation = true) { postNativeControl("color/recipe", "{\"reset\":true}") }.also {
            if (it.enabled || it.superseded || it.values != RecipeControls.NEUTRAL) {
                throw RecipeControls.Failure("配方恢复原厂的七值读回不一致", it, true)
            }
        }
    }

    /**
     * 取一帧实时画面。
     *
     * 用严格模式：端点不存在时立即抛异常并说明原因，而不是把 404 正文当帧返回
     * （后者会让 UI 刷好几帧才报"无法识别的取景帧"，误导排查方向）。
     *
     * 用 keep-alive：取景是每秒多次的高频请求，一次性连接每次都要重新握手，
     * 在单核相机上这部分开销不可忽略（用户实测只有 1–2fps）。
     */
    suspend fun liveView(low: Boolean = false): ByteArray = liveViewRequestMutex.withLock {
        check(profile.sensorLiveview) { "当前连接未提供传感器实时取景" }
        val path = if (low) "/api/v1/liveview/get_low" else "/api/v1/liveview/get"
        NxHttp.getBytesStrict("$baseUrl$path", LIVEVIEW_TIMEOUT_MS, binder, keepAlive = true)
    }

    /**
     * OSD 是唯一的 POST 接口。hashs 必须是客户端当前持有的 108 个服务端哈希。
     * 默认值保留旧的无参调用兼容性，仅适合首帧；连续轮询必须传入更新后的哈希。
     * 空体表示暂不可用，由 UI 重试；这里不调用解析器。
     */
    suspend fun osd(
        hashs: String = NxOsd.buildHashsParam(IntArray(profile.geometry.blockCount), profile.geometry.blockCount),
        overlay: Boolean = false,
    ): ByteArray = osdRequestMutex.withLock {
        require(hashs.length == profile.geometry.blockCount * 8 && hashs.all { it in '0'..'9' || it in 'a'..'f' }) {
            "OSD hashs 必须是 ${profile.geometry.blockCount} 组 8 位小写十六进制哈希"
        }
        require(!overlay || profile.osdOverlay) { "当前连接不支持纯 OSD 叠层" }
        val path = if (overlay) "/api/v1/osd/get?overlay=1" else "/api/v1/osd/get"
        NxHttp.postFormBytesStrict(
            "$baseUrl$path",
            "hashs=$hashs",
            5_000,
            binder,
            keepAlive = true,
        )
    }

    /** 注入一次按键（键名见 KeyMap，X11 keysym） */
    suspend fun sendKey(keysym: String) {
        NxHttp.getBytesStrict("$baseUrl/api/v1/input/inject?key=" + urlEncode(keysym), 4_000, binder)
    }

    suspend fun keyDown(keysym: String) {
        NxHttp.getBytesStrict("$baseUrl/api/v1/input/inject?keydown=" + urlEncode(keysym), 4_000, binder)
    }

    suspend fun keyUp(keysym: String, timeoutMs: Int = 4_000) {
        NxHttp.getBytesStrict("$baseUrl/api/v1/input/inject?keyup=" + urlEncode(keysym), timeoutMs, binder)
    }

    /** 保活：相机长时间无操作会休眠，遥控期间应定期调用 */
    suspend fun keepAlive() {
        check(profile.keepAlive) { "当前连接不支持保活" }
        NxHttp.getText("$baseUrl/api/v1/input/inject_keep_alive", 4_000, binder)
    }

    /**
     * 快门。
     *
     * 相机端实现是 `st cap capdtm setusr ADJUSTSHUTTERTYPE 0x750000/0x750001`，
     * 即**可能只切换快门类型而不触发拍摄**（详见 NX500_PROTOCOL.md 3.1）。
     * 调用方应准备按键注入（S2 = Super_R）作为回退。
     */
    suspend fun shutter(silent: Boolean = false) {
        check(profile.silentShutter) { "当前连接不支持快门类型切换，请使用拍摄按键" }
        NxHttp.getText("$baseUrl/api/v1/shutter/" + if (silent) "silent" else "normal", 6_000, binder)
    }

    suspend fun lcd(on: Boolean, timeoutMs: Int = 4_000) {
        check(profile.lcdControl) { "当前连接不支持 LCD 电源控制" }
        NxHttp.getText("$baseUrl/api/v1/lcd/" + if (on) "on" else "off", timeoutMs, binder)
    }

    suspend fun led(on: Boolean) {
        NxHttp.getText("$baseUrl/api/v1/led/" + if (on) "on" else "off", 4_000, binder)
    }

    suspend fun mouseMove(x: Int, y: Int) {
        require(x in 0 until profile.geometry.width && y in 0 until profile.geometry.height)
        NxHttp.getBytesStrict("$baseUrl/api/v1/input/inject?mousemove=$x-$y", 4_000, binder)
    }

    suspend fun mouseDown() {
        NxHttp.getBytesStrict("$baseUrl/api/v1/input/inject?mousedown=1", 4_000, binder)
    }

    suspend fun mouseUp() {
        NxHttp.getBytesStrict("$baseUrl/api/v1/input/inject?mouseup=1", 4_000, binder)
    }

    suspend fun mouseClick(x: Int, y: Int) {
        mouseMove(x, y)
        try { mouseDown() } finally { withContext(kotlinx.coroutines.NonCancellable) { mouseUp() } }
    }

    /**
     * 读取相机概览（主界面信息面板用）。
     *
     * 数据来源分两层，失败的字段留 null 而不是抛异常：
     *  - **HTTP（可靠）**：机型/固件/MAC 来自 `/api/v1/camera/info`，
     *    电量档位/充电/模式来自 `/api/v1/camera/status`
     *  - **shell（需要相机端装了 mod 的 telnet）**：相机时间、时间偏差、SD 卡空间、uptime
     *
     * 真机实测的限制（会写进 notes 让用户知道为什么某些项是未知）：
     *  - `battery_percent` 恒为 -1：相机硬件不暴露百分比，只能给档位
     *  - `drive`/`mode` 可能是 `UNKNOWN`：daemon 读不到
     *  - **镜头信息拿不到**：`st cap lens` 返回
     *    `Cann't execute capture command over MCB!`（相机 App 正占用 MCB 总线）
     */
    suspend fun readOverview(ip: String, includeShell: Boolean = true): CameraOverview =
        withContext(Dispatchers.IO) {
            val notes = mutableListOf<String>()
            var info: CameraInfo? = null
            var status: CameraStatus? = null

            try {
                info = info()
            } catch (e: Exception) {
                notes += "读取机型信息失败：${e.message?.take(60)}"
            }
            try {
                status = status()
            } catch (e: Exception) {
                notes += "读取状态失败：${e.message?.take(60)}"
            }

            var shellOk = false
            var camTime: String? = null
            var drift: Long? = null
            var sdFree: String? = null
            var sdTotal: String? = null
            var uptime: String? = null

            if (includeShell && profile.shell) {
                val res = NxShell.run(
                    ip,
                    listOf(
                        "date '+%Y-%m-%d %H:%M:%S %Z'",
                        "df -h /mnt/mmc 2>/dev/null | tail -n 1",
                        "cat /proc/uptime",
                    ),
                    binder = binder,
                )
                if (res.ok) {
                    shellOk = true
                    val lines = res.output.lines().map { it.trim() }
                    camTime = lines.firstOrNull {
                        it.matches(Regex("""\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}.*"""))
                    }
                    // 时间偏差按**墙上时间**算：相机时区可能设错，
                    // 用户关心的是"相机显示的时间是否等于手机时间"
                    camTime?.let { ct ->
                        drift = runCatching {
                            val fmt = java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss", java.util.Locale.US)
                            val cam = fmt.parse(ct.substring(0, 19))
                            val phoneWall = fmt.parse(fmt.format(java.util.Date()))
                            if (cam != null && phoneWall != null) (cam.time - phoneWall.time) / 1000 else null
                        }.getOrNull()
                    }
                    // df 行形如：/dev/mmcblk1p1 15G 3.1G 12G 21% /opt/storage/sdcard
                    lines.firstOrNull { it.contains("%") && it.split(Regex("\\s+")).size >= 5 }?.let { dfLine ->
                        val parts = dfLine.split(Regex("\\s+"))
                        if (parts.size >= 4) {
                            sdTotal = parts[1]
                            sdFree = parts[3]
                        }
                    }
                    lines.firstOrNull { it.matches(Regex("""\d+\.\d+ \d+\.\d+""")) }?.let { up ->
                        up.split(' ').firstOrNull()?.toDoubleOrNull()?.let { secs ->
                            val h = (secs / 3600).toInt()
                            val m = ((secs % 3600) / 60).toInt()
                            uptime = if (h > 0) "${h}小时${m}分" else "${m}分"
                        }
                    }
                } else {
                    notes += "读取相机系统信息失败：${res.error}"
                }
            }

            if (status?.batteryPercent == null) {
                notes += "电量百分比未读到"
            }

            CameraOverview(
                ip = ip,
                model = info?.model,
                firmware = info?.firmware,
                mac = info?.mac,
                batteryLevel = status?.batteryLevel,
                batteryPercent = status?.batteryPercent,
                charging = status?.charging,
                shutterCount = status?.shutterCount,
                captureReleaseCount = status?.captureReleaseCount,
                batteryCapacityRaw = status?.batteryCapacityRaw,
                temperatureC = status?.temperatureC,
                dspTemperatureC = status?.dspTemperatureC,
                voltageMv = status?.voltageMv,
                countersPending = status?.countersPending == true,
                mode = status?.mode,
                drive = status?.drive,
                cameraTime = camTime,
                timeDriftSeconds = drift,
                sdFreeText = sdFree,
                sdTotalText = sdTotal,
                uptime = uptime,
                shellAvailable = shellOk,
                notes = notes,
            )
        }

    private fun urlEncode(s: String): String =
        java.net.URLEncoder.encode(s, "UTF-8").replace("+", "%20")

    // ------------------------------------------------------------- 能力探测

    /**
     * 运行期探测相机端到底装了什么。
     * 三种形态的判据：
     *  - daemonOk    : `/api/v1/camera/info` 有响应 → 装了 nx-remote-controller-mod / NX-KS / NX-WA
     *  - cgiDirlistOk: 8080 `/cgi-bin/dirlist` 返回合法 JSON → 装了 NX-WA 的 8080 服务群
     *  - cgiThumbOk  : 8080 `/cgi-bin/thumb` 返回 image/jpeg → 缩略图可用
     */
    suspend fun detectCapabilities(): CameraCapabilities = withContext(Dispatchers.IO) {
        val notes = mutableListOf<String>()

        val daemonOk = try {
            val t = NxHttp.getText("$baseUrl/api/v1/camera/info", 3_000, binder)
            profile = CameraProfile.fromInfo(t)
            t.isNotBlank() && (t.trimStart().startsWith("{") || t.contains("model", true))
        } catch (e: Exception) {
            false
        }

        var cgiDirlistOk = false
        try {
            val cgiText = NxHttp.getText("$cgiUrl/cgi-bin/dirlist?p=", 6_000, binder)
            cgiDirlistOk = try {
                MiniJson.bool(MiniJson.parseObject(cgiText), "ok") == true
            } catch (e: Exception) {
                false
            }
        } catch (e: Exception) {
            // 8080 不存在：正常，说明只装了 80 端口的 daemon
        }

        // 目录是否可读（既可能是 CGI，也可能是 HTML 目录页回退）
        val listing = try {
            listDir("")
        } catch (e: Exception) {
            null
        }
        val listingOk = listing?.ok == true
        if (listingOk && listing!!.dirs.isEmpty() && listing.files.isEmpty()) {
            notes += "目录列表为空：SD 卡未插或 DCIM 为空"
        }

        var thumbOk = false
        if (listingOk) {
            try {
                val firstFolder = listFolders().firstOrNull()
                if (firstFolder != null) {
                    val firstMedia = listMedia(firstFolder).firstOrNull { it.isImage }
                    if (firstMedia != null) {
                        try {
                            if (profile.galleryPreview) fetchPreview(firstMedia.relPath, "grid")
                            else fetchThumb(firstMedia.relPath, 320, 75)
                            thumbOk = true
                        } catch (e: NxException) {
                            notes += "暂时无法读取照片预览，可进入相册重试"
                        }
                    } else {
                        notes += "未找到可做缩略图自检的图片"
                    }
                }
            } catch (e: Exception) {
                notes += "缩略图自检跳过：${e.message?.take(60)}"
            }
        }

        val mode = when {
            daemonOk && listingOk -> CameraMode.FULL_MOD
            listingOk || daemonOk -> CameraMode.STATIC_ONLY
            else -> CameraMode.STOCK
        }
        if (mode == CameraMode.STOCK) {
            notes += "端口 80 无可用服务：请按帮助步骤启用相机端服务（MOBILE 键或 SD 卡 autoexec.sh）"
        }

        CameraCapabilities(
            mode = mode,
            daemonOk = daemonOk,
            cgiDirlistOk = cgiDirlistOk,
            cgiThumbOk = thumbOk,
            notes = notes,
            profile = profile,
        )
    }
}
