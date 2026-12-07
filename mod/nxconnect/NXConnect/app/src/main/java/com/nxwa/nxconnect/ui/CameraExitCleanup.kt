// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.ui

import com.nxwa.nxconnect.net.NxCamera
import com.nxwa.nxconnect.remote.KeyMap
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeoutOrNull

/**
 * 退出页面或结束 B 门时的相机命令序列（松开 S2 → S1、恢复相机屏幕）。
 *
 * 这些命令必须在页面销毁后仍然发出，否则快门会停在按下状态、相机屏幕会停在关闭状态，
 * 所以它们跑在应用级作用域里，而不是随时会被取消的 `lifecycleScope`。
 *
 * 两条约束：
 *  - 每条命令发送前都重新确认目标连接仍是发起时的那条（[isCurrent]），
 *    避免页面退出后重连的新会话被旧会话的清理误伤；
 *  - 每条命令都带自己的请求时限。`keyUp`/`lcd` 内部是阻塞 GET，外层
 *    `withTimeoutOrNull` 抢占不了阻塞 IO，只有把时限交给请求本身才是真上限。
 */
internal class CameraExitCleanup(
    private val scope: CoroutineScope,
    private val log: (String) -> Unit,
    private val requestTimeoutMs: Int = REQUEST_TIMEOUT_MS,
    private val sequenceTimeoutMs: Long = SEQUENCE_TIMEOUT_MS,
    private val shutterGapMs: Long = SHUTTER_GAP_MS,
) {
    companion object {
        /**
         * 单条清理命令的请求时限。相机端 daemon 自己的上限是 4 s（`NxCamera` 里
         * keyUp/lcd 的默认值），这里刻意更短：清理是收尾动作，短时限能让后续命令
         * 还有机会发出，而不是让一条慢请求吃掉整段预算。
         */
        const val REQUEST_TIMEOUT_MS = 2_000

        /** S2 → 120 ms → S1 → LCD 的最坏情况约 2 + 0.12 + 2 + 2 秒。 */
        const val SEQUENCE_TIMEOUT_MS = 7_000L

        /** 先松 S2 结束曝光，再松 S1：与按下的顺序相反。 */
        const val SHUTTER_GAP_MS = 120L
    }

    /**
     * 执行一次清理，返回的 [Job] 属于应用级作用域：调用方被取消也不会中断它。
     *
     * @param shutterCam 发起曝光时绑定的连接（松键只回到它）
     * @param releaseShutter 是否要松开 S2/S1
     * @param lcdCam 关闭相机屏幕时绑定的连接（恢复只回到它）
     * @param restoreLcd 是否要恢复相机屏幕
     * @param isCurrent 发送前的归属检查，参数是即将使用的连接
     * @param after 需要先等待的在途任务（例如另一条松键序列），保证 S1 之后才恢复屏幕
     */
    fun run(
        shutterCam: NxCamera?,
        releaseShutter: Boolean,
        lcdCam: NxCamera?,
        restoreLcd: Boolean,
        isCurrent: (NxCamera) -> Boolean,
        after: Job? = null,
    ): Job = scope.launch {
        val release = releaseShutter && shutterCam != null
        val restore = restoreLcd && lcdCam != null
        if (!release && !restore) return@launch
        val completed = withTimeoutOrNull(sequenceTimeoutMs) {
            // 别等自己（onDestroy 传入的可能是本 job），否则会永远等不完。
            val self = currentCoroutineContext()[Job]
            if (after != null && after !== self && after.isActive) after.join()
            if (release && shutterCam != null) {
                send("松开 S2", shutterCam, isCurrent) {
                    shutterCam.keyUp(KeyMap.S2, requestTimeoutMs)
                }
                delay(shutterGapMs)
                send("松开 S1", shutterCam, isCurrent) {
                    shutterCam.keyUp(KeyMap.S1, requestTimeoutMs)
                }
                log("已松开 B 门快门（S2 → S1）")
            }
            if (restore && lcdCam != null) {
                send("恢复相机屏幕", lcdCam, isCurrent) {
                    lcdCam.lcd(on = true, timeoutMs = requestTimeoutMs)
                }
            }
            true
        }
        if (completed == null) log("退出清理超时：命令可能只发出了一部分")
    }

    private suspend fun send(label: String, cam: NxCamera, isCurrent: (NxCamera) -> Boolean, block: suspend () -> Unit) {
        // 逐条重查：连接可能在 S2 与 S1 之间的 120 ms 内换掉。
        if (!isCurrent(cam)) {
            log("跳过$label：相机连接已更换")
            return
        }
        try {
            block()
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            log("$label 失败：${e.message}")
        }
    }
}
