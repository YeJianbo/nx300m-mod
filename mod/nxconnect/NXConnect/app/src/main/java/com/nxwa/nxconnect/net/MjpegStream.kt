// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.net

import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.withContext
import java.io.BufferedInputStream
import java.io.ByteArrayOutputStream
import java.io.IOException
import java.io.InputStream
import java.net.HttpURLConnection
import java.net.SocketTimeoutException

/**
 * 读取 `nx-remote-controller` 的 `/liveview.mjpg` 长连接。
 *
 * 协议是 `multipart/x-mixed-replace`，边界 `nx300mframe`。服务端每帧先发
 * `Content-Length`，再发 JPEG；这里只按长度读完整帧，绝不把边界扫描结果
 * 当作帧长度。断线由调用方重连，本类不隐藏读取错误。
 *
 * 纯 JVM：测试里用 [FakeHttpServer] 直接喂 multipart 字节。
 */
class MjpegStream(
    private val baseUrl: String,
    private val binder: HttpBinder = HttpBinder.None,
    private val downsample: Boolean = false,
    private val readTimeoutMs: Int = READ_TIMEOUT_MS,
) {
    companion object {
        /** 单帧上限与后端发送上限一致（512 KiB + multipart 头）。 */
        const val MAX_FRAME_BYTES = 768 * 1024

        /** 读超时：服务端空闲时只发头不发帧，不能无限等。 */
        const val READ_TIMEOUT_MS = 8_000

        /** 单帧前的响应头上限，防止异常对端无限发送头部。 */
        private const val MAX_PART_HEADER_BYTES = 64 * 1024
    }

    init {
        require(readTimeoutMs > 0) { "取景流读超时必须为正数" }
    }

    /** 当前连接；[close] 可从其他线程断开阻塞读取。 */
    @Volatile
    private var active: HttpURLConnection? = null
    private val connectionLock = Any()
    private var closeGeneration = 0L

    /** 立即关闭当前流，让阻塞中的 readFrames 尽快返回/抛出。 */
    fun close() {
        val connection = synchronized(connectionLock) {
            closeGeneration++
            active.also { active = null }
        }
        connection?.disconnect()
    }

    /** 一帧 JPEG；[width]/[height] 由 JPEG 头解析，未知时为 0。 */
    data class Frame(val jpeg: ByteArray, val width: Int, val height: Int)

    /**
     * 打开流并逐帧回调。正常结束（EOF）返回；网络/协议错误抛 [IOException]。
     * 回调在 IO 线程执行，需要更新 UI 时必须自行切回主线程；
     * 回调返回 false 时停止读取并关闭连接。
     *
     * [onOpened] 在响应头和内容类型校验通过后、读取第一帧前调用。调用方可用它
     * 区分“还没连上”和“已连上但相机一直不出帧”；后者是相机端没有可用
     * LCD 视频层时最常见的黑屏原因。
     */
    suspend fun readFrames(
        onOpened: (suspend () -> Unit)? = null,
        onFrame: suspend (Frame) -> Boolean,
    ): Unit {
        val generation = synchronized(connectionLock) { closeGeneration }
        return withContext(Dispatchers.IO) {
            val url = "$baseUrl/liveview.mjpg?downsample=" + if (downsample) "1" else "0"
            val connection = binder.openConnection(java.net.URL(url)).apply {
                connectTimeout = NxHttp.DEFAULT_CONNECT_TIMEOUT_MS
                readTimeout = readTimeoutMs
                useCaches = false
                setRequestProperty("Accept", "multipart/x-mixed-replace, image/jpeg")
                setRequestProperty("Accept-Encoding", "identity")
                setRequestProperty("Connection", "close")
            }
            val accepted = synchronized(connectionLock) {
                if (generation != closeGeneration) false
                else {
                    active = connection
                    true
                }
            }
            if (!accepted) {
                connection.disconnect()
                return@withContext
            }
            try {
                val code = try {
                    connection.responseCode
                } catch (e: SocketTimeoutException) {
                    throw IOException("连接取景流超时（${NxHttp.DEFAULT_CONNECT_TIMEOUT_MS / 1000}s）", e)
                }
                if (code !in 200..299) {
                    throw httpFailure(code, readErrorDetail(connection.errorStream))
                }
                val type = connection.contentType.orEmpty()
                if (!type.contains("multipart/x-mixed-replace", ignoreCase = true)) {
                    throw IOException("取景流内容类型不是 multipart/x-mixed-replace：$type")
                }
                val input = BufferedInputStream(connection.inputStream, 64 * 1024)
                try {
                    onOpened?.invoke()
                    var frames = 0
                    while (true) {
                        currentCoroutineContext().ensureActive()
                        val part = try {
                            readPart(input)
                        } catch (e: SocketTimeoutException) {
                            throw IOException(timeoutMessage(frames), e)
                        } ?: return@withContext
                        if (!onFrame(part)) return@withContext
                        frames++
                    }
                } finally {
                    runCatching { input.close() }
                }
            } finally {
                synchronized(connectionLock) {
                    if (active === connection) active = null
                }
                connection.disconnect()
            }
        }
    }

    private fun readErrorDetail(stream: InputStream?): String {
        if (stream == null) return ""
        return try {
            stream.use {
                val buffer = ByteArray(512)
                val read = it.read(buffer)
                if (read <= 0) "" else String(buffer, 0, read, Charsets.UTF_8).trim()
            }
        } catch (_: Exception) {
            ""
        }
    }

    private fun httpFailure(code: Int, detail: String): IOException {
        val suffix = detail.take(200).takeIf { it.isNotBlank() }?.let { "：$it" }.orEmpty()
        return when (code) {
            401, 403 -> IOException(
                "取景流鉴权失败（HTTP $code）：相机连接密钥缺失或不匹配，请回到首页重新连接/配对$suffix",
            )
            404 -> IOException("相机端没有 /liveview.mjpg（HTTP 404），当前服务不支持实时取景流$suffix")
            else -> IOException("取景流返回 HTTP $code$suffix")
        }
    }

    private fun timeoutMessage(frames: Int): String {
        val seconds = (readTimeoutMs + 999) / 1000
        return if (frames == 0) {
            "取景流已连接，但 ${seconds} 秒内没有收到任何画面；" +
                "相机端 /liveview.mjpg 没有可用的 LCD 视频层（video_source 可能为 none）"
        } else {
            "取景流已连接，但 ${seconds} 秒内没有新画面（已收 $frames 帧）"
        }
    }

    /** 读一个 multipart part，跳过 preamble；EOF 返回 null。 */
    private suspend fun readPart(input: InputStream): Frame? {
        var headerBytes = 0
        var contentLength = -1
        var partType: String? = null
        var sawHeader = false
        // Header block ends with an empty line. A frame boundary may precede it.
        while (true) {
            val line = readLine(input, 8192) ?: return null
            headerBytes += line.length + 2
            if (headerBytes > MAX_PART_HEADER_BYTES) throw IOException("取景流响应头过长")
            if (line.isEmpty()) {
                if (contentLength > 0) break
                if (sawHeader) throw IOException("取景流 part 缺少 Content-Length")
                // 有些服务端会在第一个 boundary 前多发一个空行。
                continue
            }
            val colon = line.indexOf(':')
            if (colon <= 0) continue
            sawHeader = true
            val name = line.substring(0, colon).trim()
            val value = line.substring(colon + 1).trim()
            when {
                name.equals("Content-Length", ignoreCase = true) -> {
                    contentLength = value.toIntOrNull()
                        ?: throw IOException("取景流 Content-Length 非法：$value")
                }
                name.equals("Content-Type", ignoreCase = true) -> partType = value
            }
        }
        if (contentLength <= 0) throw IOException("取景流 part 缺少 Content-Length")
        if (contentLength > MAX_FRAME_BYTES) throw IOException("取景流单帧过大：$contentLength")
        if (partType != null && !partType.contains("image/jpeg", ignoreCase = true)) {
            throw IOException("取景流 part 不是 JPEG（$partType），可能收到了错误页")
        }
        val jpeg = ByteArray(contentLength)
        var offset = 0
        while (offset < contentLength) {
            currentCoroutineContext().ensureActive()
            val read = input.read(jpeg, offset, contentLength - offset)
            if (read < 0) throw IOException("取景流在帧中途断开（$offset/$contentLength）")
            offset += read
        }
        // Consume the CRLF after the part body so the next read starts at the boundary.
        readLine(input, 16)
        if (jpeg.size < 2 || jpeg[0] != 0xFF.toByte() || jpeg[1] != 0xD8.toByte()) {
            throw IOException("取景流 part 缺少 JPEG 起始标记（${jpeg.size} 字节）")
        }
        val size = jpegSize(jpeg)
        return Frame(jpeg, size?.first ?: 0, size?.second ?: 0)
    }

    private fun readLine(input: InputStream, limit: Int): String? {
        val buffer = ByteArrayOutputStream(128)
        while (true) {
            val value = input.read()
            if (value < 0) return if (buffer.size() == 0) null else buffer.toString("ISO-8859-1")
            if (value == '\n'.code) {
                val bytes = buffer.toByteArray()
                val end = if (bytes.isNotEmpty() && bytes.last() == '\r'.code.toByte()) bytes.size - 1 else bytes.size
                return String(bytes, 0, end, Charsets.ISO_8859_1)
            }
            if (buffer.size() >= limit) throw IOException("取景流头部行过长")
            buffer.write(value)
        }
    }

    /** 只解析 SOF 段，拿宽高；不完整或非 JPEG 时返回 null。 */
    internal fun jpegSize(data: ByteArray): Pair<Int, Int>? {
        if (data.size < 4 || data[0] != 0xFF.toByte() || data[1] != 0xD8.toByte()) return null
        var index = 2
        while (index + 9 < data.size) {
            if (data[index] != 0xFF.toByte()) { index++; continue }
            // Fill bytes: 0xFF may repeat before the marker code (ITU T.81
            // B.1.1.2). Skip the extra prefix bytes instead of reading the
            // second 0xFF as a marker and then misusing the next bytes as a
            // segment length.
            while (index + 1 < data.size && data[index + 1] == 0xFF.toByte()) index++
            if (index + 1 >= data.size) return null
            var marker = data[index + 1].toInt() and 0xFF
            index += 2
            if (marker == 0xD8 || marker == 0xD9 || marker in 0xD0..0xD7) continue
            if (index + 1 >= data.size) return null
            val length = ((data[index].toInt() and 0xFF) shl 8) or (data[index + 1].toInt() and 0xFF)
            if (length < 2 || index + length > data.size) return null
            // SOF0/1/2/3/5/6/7/9/10/11/13/14/15 carry the frame dimensions.
            if (marker in 0xC0..0xCF && marker != 0xC4 && marker != 0xC8 && marker != 0xCC) {
                if (length < 7) return null
                val height = ((data[index + 3].toInt() and 0xFF) shl 8) or (data[index + 4].toInt() and 0xFF)
                val width = ((data[index + 5].toInt() and 0xFF) shl 8) or (data[index + 6].toInt() and 0xFF)
                if (width <= 0 || height <= 0) return null
                return width to height
            }
            index += length
        }
        return null
    }
}
