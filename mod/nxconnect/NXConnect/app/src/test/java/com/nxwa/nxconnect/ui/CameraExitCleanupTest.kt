// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.ui

import com.nxwa.nxconnect.net.FakeHttpServer
import com.nxwa.nxconnect.net.NxCamera
import com.nxwa.nxconnect.remote.KeyMap
import java.util.Collections
import java.util.concurrent.atomic.AtomicBoolean
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.launch
import kotlinx.coroutines.runBlocking
import kotlinx.coroutines.withTimeout
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/**
 * 退出清理契约：真实 [CameraExitCleanup] + 真实 [NxCamera] + 本地假相机。
 *
 * 覆盖父会话点出的两个缺口：
 *  - 连接归属在 S2 → 120 ms → S1 之间变化时，后续命令必须逐条重查并跳过；
 *  - 调用方（lifecycleScope）被取消时，松键与屏幕恢复仍要发出。
 */
class CameraExitCleanupTest {

    private lateinit var server: FakeHttpServer
    /** 请求到达顺序，用于断言 S2 → S1 → LCD。 */
    private val requests: MutableList<String> = Collections.synchronizedList(mutableListOf<String>())
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private var cleanup: CameraExitCleanup = CameraExitCleanup(scope, {})

    @Before
    fun setUp() {
        server = FakeHttpServer { req ->
            requests.add(req.path + "?" + req.query.entries.joinToString("&") { "${it.key}=${it.value}" })
            FakeHttpServer.Response(200, "{}".toByteArray(), "application/json")
        }.start()
    }

    @After
    fun tearDown() {
        scope.cancel()
        server.stop()
    }

    private fun camera() = NxCamera("127.0.0.1", server.port, server.port)

    private fun keyups() = requests.filter { it.contains("keyup=") }

    private fun lcdOns() = requests.filter { it.startsWith("/api/v1/lcd/on") }

    @Test
    fun `releases S2 then S1 and restores lcd afterwards`() = runBlocking {
        val cam = camera()
        cleanup.run(cam, releaseShutter = true, cam, restoreLcd = true, isCurrent = { true }).join()

        assertEquals("requests=$requests", 2, keyups().size)
        assertTrue("requests=$requests", keyups()[0].contains("keyup=${KeyMap.S2}"))
        assertTrue("requests=$requests", keyups()[1].contains("keyup=${KeyMap.S1}"))
        assertEquals("requests=$requests", 1, lcdOns().size)
        // S1 必须排在 LCD 恢复之前。
        val order = requests.map { r ->
            when {
                r.contains("keyup=${KeyMap.S2}") -> "S2"
                r.contains("keyup=${KeyMap.S1}") -> "S1"
                r.startsWith("/api/v1/lcd/on") -> "LCD"
                else -> "?"
            }
        }.filter { it != "?" }
        assertEquals("requests=$requests order=$order", listOf("S2", "S1", "LCD"), order)
    }

    @Test
    fun `re-checks the connection before S1 and skips the rest when it changed`() = runBlocking {
        val cam = camera()
        // S2 到达后 isCurrent 就变 false：S1 与 LCD 都必须跳过。
        val current = AtomicBoolean(true)
        val job = cleanup.run(
            cam, releaseShutter = true, cam, restoreLcd = true,
            isCurrent = {
                if (keyups().isNotEmpty()) current.set(false)
                current.get()
            },
        )
        job.join()

        assertEquals("requests=$requests", 1, keyups().size)
        assertTrue("requests=$requests", keyups()[0].contains("keyup=${KeyMap.S2}"))
        assertTrue("requests=$requests", lcdOns().isEmpty())
    }

    @Test
    fun `re-checks the connection before restoring the lcd`() = runBlocking {
        val cam = camera()
        // 只有 LCD 阶段会看到连接已更换。
        val job = cleanup.run(
            cam, releaseShutter = true, cam, restoreLcd = true,
            isCurrent = { if (keyups().size >= 2) false else true },
        )
        job.join()

        assertEquals("requests=$requests", 2, keyups().size)
        assertTrue("requests=$requests", lcdOns().isEmpty())
    }

    @Test
    fun `a second cleanup waits for the in-flight release before restoring the lcd`() = runBlocking {
        val cam = camera()
        // 模拟：手动结束 B 门（第一个 job 正在发 S2/S1）后页面立即销毁，
        // onDestroy 的 LCD 恢复必须排在在途 S1 之后，不能和它抢跑。
        val release = cleanup.run(cam, releaseShutter = true, cam, restoreLcd = false, isCurrent = { true })
        val lcdOnly = cleanup.run(
            cam, releaseShutter = false, cam, restoreLcd = true,
            isCurrent = { true }, after = release,
        )
        lcdOnly.join()

        val order = requests.mapNotNull { r ->
            when {
                r.contains("keyup=${KeyMap.S2}") -> "S2"
                r.contains("keyup=${KeyMap.S1}") -> "S1"
                r.startsWith("/api/v1/lcd/on") -> "LCD"
                else -> null
            }
        }
        assertEquals("requests=$requests", listOf("S2", "S1", "LCD"), order)
    }

    @Test
    fun `cancelling the caller does not drop the key releases`() = runBlocking {
        val cam = camera()
        // 真实代码里 run() 是同步调用的（stopBulb 在函数体里就建好应用级 job），
        // 随后被取消的是等待它的 lifecycleScope——这里复现的正是那个顺序。
        val job = cleanup.run(cam, releaseShutter = true, cam, restoreLcd = false, isCurrent = { true })
        val caller = scope.launch { job.join() }
        caller.cancel()
        withTimeout(5_000) { job.join() }
        assertEquals("requests=$requests", 2, keyups().size)
        assertTrue("requests=$requests", keyups()[1].contains("keyup=${KeyMap.S1}"))
    }

    @Test
    fun `a slow request does not starve the following commands`() = runBlocking {
        val slow = FakeHttpServer { req ->
            requests.add(req.path + "?" + req.query.entries.joinToString("&") { "${it.key}=${it.value}" })
            if (req.query["keyup"] == KeyMap.S2) Thread.sleep(600)   // 超过 per-request 时限
            FakeHttpServer.Response(200, "{}".toByteArray(), "application/json")
        }.start()
        try {
            val cam = NxCamera("127.0.0.1", slow.port, slow.port)
            val tight = CameraExitCleanup(scope, {}, requestTimeoutMs = 150, sequenceTimeoutMs = 5_000)
            tight.run(cam, releaseShutter = true, cam, restoreLcd = true, isCurrent = { true }).join()

            assertTrue("requests=$requests", keyups().any { it.contains("keyup=${KeyMap.S1}") })
            assertTrue("requests=$requests", lcdOns().isNotEmpty())
        } finally {
            slow.stop()
        }
    }

    @Test
    fun `never waits on the caller thread`() {
        val cam = camera()
        val started = System.currentTimeMillis()
        val job: Job = cleanup.run(cam, releaseShutter = true, cam, restoreLcd = true, isCurrent = { true })
        val schedulingMs = System.currentTimeMillis() - started
        runBlocking { job.join() }
        // 这里只证明调用本身立即返回（真正的发送在 IO 协程里），
        // 不是给真机延迟定量。
        assertFalse("run() 不应同步执行命令", schedulingMs > 500)
    }
}
