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
) {
    companion object {
        /** 单帧上限与后端发送上限一致（512 KiB + multipart 头）。 */
        const val MAX_FRAME_BYTES = 768 * 1024

        /** 读超时：服务端空闲时只发头不发帧，不能无限等。 */
        const val READ_TIMEOUT_MS = 8_000

    }

    /** 当前连接；[close] 可从其他线程断开阻塞读取。 */
    @Volatile
    private var active: HttpURLConnection? = null

    /** 立即关闭当前流，让阻塞中的 readFrames 尽快返回/抛出。 */
    fun close() {
        active?.disconnect()
    }

    /** 一帧 JPEG；[width]/[height] 由 JPEG 头解析，未知时为 0。 */
    data class Frame(val jpeg: ByteArray, val width: Int, val height: Int)

    /**
     * 打开流并逐帧回调。正常结束（EOF）返回；网络/协议错误抛 [IOException]。
     * 回调在 IO 线程执行，需要更新 UI 时必须自行切回主线程；
     * 回调返回 false 时停止读取并关闭连接。
     */
    suspend fun readFrames(onFrame: suspend (Frame) -> Boolean) = withContext(Dispatchers.IO) {
        val url = "$baseUrl/liveview.mjpg?downsample=" + if (downsample) "1" else "0"
        val connection = binder.openConnection(java.net.URL(url)).apply {
            connectTimeout = NxHttp.DEFAULT_CONNECT_TIMEOUT_MS
            readTimeout = READ_TIMEOUT_MS
            useCaches = false
            setRequestProperty("Accept", "multipart/x-mixed-replace, image/jpeg")
            setRequestProperty("Connection", "close")
        }
        active = connection
        try {
            val code = connection.responseCode
            if (code !in 200..299) throw IOException("取景流返回 HTTP $code")
            val type = connection.contentType.orEmpty()
            if (!type.contains("multipart/x-mixed-replace", ignoreCase = true)) {
                throw IOException("取景流内容类型不是 multipart/x-mixed-replace：$type")
            }
            val input = BufferedInputStream(connection.inputStream, 64 * 1024)
            try {
                while (true) {
                    currentCoroutineContext().ensureActive()
                    val part = readPart(input) ?: return@withContext
                    if (!onFrame(part)) return@withContext
                }
            } finally {
                runCatching { input.close() }
            }
        } finally {
            if (active === connection) active = null
            connection.disconnect()
        }
    }

    /** 读一个 multipart part，跳过 preamble；EOF 返回 null。 */
    private suspend fun readPart(input: InputStream): Frame? {
        var headerBytes = 0
        var contentLength = -1
        // Header block ends with an empty line. A frame boundary may precede it.
        while (true) {
            val line = readLine(input, 8192) ?: return null
            headerBytes += line.length + 2
            if (headerBytes > 64 * 1024) throw IOException("取景流响应头过长")
            if (line.isEmpty()) break
            val colon = line.indexOf(':')
            if (colon <= 0) continue
            val name = line.substring(0, colon).trim()
            val value = line.substring(colon + 1).trim()
            if (name.equals("Content-Length", ignoreCase = true)) {
                contentLength = value.toIntOrNull() ?: throw IOException("取景流 Content-Length 非法：$value")
            }
        }
        if (contentLength <= 0) throw IOException("取景流 part 缺少 Content-Length")
        if (contentLength > MAX_FRAME_BYTES) throw IOException("取景流单帧过大：$contentLength")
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
