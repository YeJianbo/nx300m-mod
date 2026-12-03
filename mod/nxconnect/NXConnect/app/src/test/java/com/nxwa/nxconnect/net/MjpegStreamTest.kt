// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.net

import kotlinx.coroutines.runBlocking
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test
import java.io.ByteArrayOutputStream

/**
 * `/liveview.mjpg` 的 multipart 读取契约。
 *
 * 对端是 [FakeHttpServer]，它按单个 Content-Length 写完整个响应体再关闭，
 * 因此这里验证的是“一连接内多帧 + 帧长度按 Content-Length 读取 + EOF 退出”，
 * 与真机长连接的差别只在关闭时机。
 */
class MjpegStreamTest {

    private lateinit var server: FakeHttpServer

    /** 最小 SOF0 JPEG 头：宽高可解析，后面跟一个 EOI。 */
    private fun jpeg(width: Int, height: Int, marker: Byte = 0x11): ByteArray {
        val out = ByteArrayOutputStream()
        out.write(byteArrayOf(0xFF.toByte(), 0xD8.toByte()))
        // APP0，让解析器练习跳过普通段
        out.write(byteArrayOf(0xFF.toByte(), 0xE0.toByte(), 0x00, 0x04, 0x00, 0x00))
        // SOF0: FF C0, length 11, precision 8, height, width, 1 component
        out.write(byteArrayOf(0xFF.toByte(), 0xC0.toByte(), 0x00, 0x0B, 0x08,
            (height shr 8).toByte(), height.toByte(),
            (width shr 8).toByte(), width.toByte(), 0x01, 0x01, 0x11, 0x00))
        out.write(marker.toInt())
        out.write(byteArrayOf(0xFF.toByte(), 0xD9.toByte()))
        return out.toByteArray()
    }

    private fun part(data: ByteArray): ByteArray {
        val head = "--nx300mframe\r\nContent-Type: image/jpeg\r\nContent-Length: ${data.size}\r\n\r\n"
        val out = ByteArrayOutputStream()
        out.write(head.toByteArray(Charsets.ISO_8859_1))
        out.write(data)
        out.write("\r\n".toByteArray(Charsets.ISO_8859_1))
        return out.toByteArray()
    }

    private fun startStream(body: ByteArray, contentType: String =
        "multipart/x-mixed-replace; boundary=nx300mframe") {
        server = FakeHttpServer {
            FakeHttpServer.Response(code = 200, body = body, contentType = contentType)
        }.start()
    }

    @Before
    fun setUp() {
        // 每个用例自行启动服务器；这里只保证 tearDown 有对象可关。
        server = FakeHttpServer { FakeHttpServer.Response() }.start()
    }

    @After
    fun tearDown() {
        server.stop()
    }

    @Test
    fun `读取两帧并按 SOF 解析宽高`() = runBlocking {
        val body = part(jpeg(800, 480)) + part(jpeg(400, 240, 0x22))
        server.stop()
        startStream(body)
        val frames = mutableListOf<MjpegStream.Frame>()
        MjpegStream("http://127.0.0.1:${server.port}").readFrames { frame ->
            frames.add(frame)
            true
        }
        assertEquals(2, frames.size)
        assertEquals(800, frames[0].width)
        assertEquals(480, frames[0].height)
        assertEquals(400, frames[1].width)
        assertEquals(240, frames[1].height)
        assertTrue(frames[0].jpeg.size > 2)
    }

    @Test
    fun `回调返回 false 时停止读取`() = runBlocking {
        val body = part(jpeg(800, 480)) + part(jpeg(800, 480, 0x22))
        server.stop()
        startStream(body)
        var calls = 0
        MjpegStream("http://127.0.0.1:${server.port}").readFrames {
            calls++
            false
        }
        assertEquals(1, calls)
    }

    @Test
    fun `downsample 参数进入查询串`() = runBlocking {
        val seen = mutableListOf<String>()
        server.stop()
        server = FakeHttpServer { request ->
            seen.add(request.query["downsample"] ?: "")
            FakeHttpServer.Response(
                code = 200,
                body = part(jpeg(400, 240)),
                contentType = "multipart/x-mixed-replace; boundary=nx300mframe",
            )
        }.start()
        MjpegStream("http://127.0.0.1:${server.port}", downsample = true).readFrames { true }
        assertEquals(listOf("1"), seen)
    }

    @Test
    fun `非 multipart 响应直接报错`() = runBlocking {
        server.stop()
        startStream(part(jpeg(800, 480)), contentType = "image/jpeg")
        val error = runCatching {
            MjpegStream("http://127.0.0.1:${server.port}").readFrames { true }
        }.exceptionOrNull()
        assertNotNull(error)
        assertTrue(error is java.io.IOException)
    }

    @Test
    fun `缺少 Content-Length 的 part 被拒绝`() = runBlocking {
        val body = "--nx300mframe\r\nContent-Type: image/jpeg\r\n\r\n".toByteArray() + jpeg(800, 480)
        server.stop()
        startStream(body)
        val error = runCatching {
            MjpegStream("http://127.0.0.1:${server.port}").readFrames { true }
        }.exceptionOrNull()
        assertNotNull(error)
        assertTrue(error is java.io.IOException)
    }

    @Test
    fun `jpegSize 对非 JPEG 返回 null`() {
        val stream = MjpegStream("http://127.0.0.1")
        assertNull(stream.jpegSize(byteArrayOf(1, 2, 3, 4)))
        assertNull(stream.jpegSize(ByteArray(0)))
        assertEquals(800 to 480, stream.jpegSize(jpeg(800, 480)))
    }
}
