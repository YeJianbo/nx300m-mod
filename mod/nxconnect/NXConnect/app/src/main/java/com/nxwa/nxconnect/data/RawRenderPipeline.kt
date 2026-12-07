// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.data

import java.util.concurrent.CountDownLatch
import java.util.concurrent.LinkedBlockingQueue
import java.util.concurrent.ThreadPoolExecutor
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicReference
import kotlin.math.pow

data class RawRenderParams(
    val exposureEv: Float = 0f,
    val contrast: Int = 0,
    val highlights: Int = 0,
    val shadows: Int = 0,
    val temperature: Int = 0,
    val tint: Int = 0,
    val saturation: Int = 0,
    val lutStrength: Int = 100,
) {
    init {
        require(exposureEv in -3f..3f) { "曝光须在 -3 至 +3 EV" }
        require(contrast in -100..100) { "对比度须在 -100 至 100" }
        require(highlights in -100..100) { "高光须在 -100 至 100" }
        require(shadows in -100..100) { "阴影须在 -100 至 100" }
        require(temperature in -100..100) { "色温须在 -100 至 100" }
        require(tint in -100..100) { "色调须在 -100 至 100" }
        require(saturation in -100..100) { "饱和度须在 -100 至 100" }
        require(lutStrength in 0..100) { "LUT 强度须在 0 至 100" }
    }
}

/**
 * Renders LibRaw's 16-bit linear samples to 8-bit display/JPEG codes.
 *
 * Input is three 16-bit linear samples per pixel (see [LinearRawImage]): linear light in the
 * LibRaw output colour space with camera white balance and camera matrix already applied.
 * Exposure, temperature/tint and highlight/shadow recovery run on those linear values.
 *
 * The display transfer is LibRaw's own 16-bit curve table and is applied exactly once, when
 * quantizing; the linear samples are never treated as gamma-encoded and no gamma is applied
 * twice. Contrast, saturation and the 3D LUT keep their display-referred meaning, so existing
 * recipes and LUT strengths behave as before.
 *
 * All per-frame constants are resolved once per call. Large frames are split into contiguous
 * pixel spans (whole rows for the banded callers) across at most [MAX_WORKERS] daemon workers;
 * the output buffer is shared, so peak memory is unchanged. A cancelled call waits for its
 * workers to observe the cancellation before returning, and concurrent calls use disjoint
 * outputs and independent cancellation flags.
 */
object RawRenderPipeline {
    const val CURVE_SIZE = 65_536

    private const val LINEAR_MAX = 65535f
    private const val CURVE_STEP = (CURVE_SIZE - 1).toFloat()
    private const val CURVE_LAST_INDEX = CURVE_SIZE - 2

    /** Cancellation is polled every 16384 pixels, as before; also bounds worker stop latency. */
    private const val CANCEL_STRIDE = 0x4000

    /** Below this many pixels the pool round-trip costs more than the split saves. */
    private const val MIN_PARALLEL_PIXELS = 1 shl 15

    /** Upper bound on render workers: keeps a phone from waking every core for one frame. */
    private const val MAX_WORKERS = 4

    private val workerCount: Int by lazy {
        minOf(MAX_WORKERS, Runtime.getRuntime().availableProcessors()).coerceAtLeast(1)
    }

    private val pool: ThreadPoolExecutor by lazy {
        // A fixed core size is what makes the first four submits run on four threads; the
        // unbounded queue keeps concurrent renders from being rejected, and idle workers
        // expire so a phone is not left with four sleeping render threads.
        ThreadPoolExecutor(
            workerCount, workerCount, 30L, TimeUnit.SECONDS, LinkedBlockingQueue(),
        ) { task ->
            Thread(task, "nx-raw-render-worker").apply {
                isDaemon = true
                priority = Thread.NORM_PRIORITY - 1
            }
        }.apply { allowCoreThreadTimeOut(true) }
    }

    fun render(
        linear: ShortArray,
        displayCurve: ShortArray,
        params: RawRenderParams,
        lut: CubeLut.Data? = null,
    ): IntArray {
        val output = IntArray(linear.size / 3)
        renderInto(linear, output, displayCurve, params, lut)
        return output
    }

    /**
     * Renders [count] pixels from [linear] into [output]. [count] may be smaller than the
     * output array so callers can reuse one band-sized buffer for the last short band of an
     * image; the band is a contiguous slice of a full-width row band.
     *
     * [shouldContinue] is polled on the calling thread only, at the same cadence as before;
     * parallel workers observe its outcome through an internal atomic flag. The call returns
     * false after every worker has stopped, so no worker writes after the caller observes
     * cancellation. A worker exception, or an exception thrown by [shouldContinue] during
     * polling, is rethrown unchanged on the calling thread only after every worker has stopped;
     * if both fail, the worker exception is primary and the other is attached as suppressed.
     */
    fun renderInto(
        linear: ShortArray,
        output: IntArray,
        displayCurve: ShortArray,
        params: RawRenderParams,
        lut: CubeLut.Data? = null,
        count: Int = output.size,
        shouldContinue: () -> Boolean = { true },
    ): Boolean {
        val workers = if (workerCount <= 1 || count < MIN_PARALLEL_PIXELS) 1 else workerCount
        return renderInto(linear, output, displayCurve, params, lut, count, workers, shouldContinue)
    }

    /** Same contract as the public overload with an explicit worker count (tests, benchmarks). */
    internal fun renderInto(
        linear: ShortArray,
        output: IntArray,
        displayCurve: ShortArray,
        params: RawRenderParams,
        lut: CubeLut.Data?,
        count: Int,
        workers: Int,
        shouldContinue: () -> Boolean,
    ): Boolean {
        require(displayCurve.size == CURVE_SIZE) { "显示曲线须为 $CURVE_SIZE 项" }
        require(count in 0..minOf(output.size, linear.size / 3)) { "线性输入与输出像素数量不一致" }
        require(workers in 1..MAX_WORKERS) { "渲染 worker 数量须在 1 至 $MAX_WORKERS" }
        if (count == 0) return true

        val kernel = Kernel.of(displayCurve, params, lut)
        if (workers == 1) {
            return renderSpan(kernel, linear, output, 0, count, shouldContinue)
        }
        return renderParallel(kernel, linear, output, count, workers, shouldContinue)
    }

    /** Applies the 65536-entry display transfer once, with linear interpolation between entries. */
    fun encodeDisplay(linear: Float, displayCurve: ShortArray): Float {
        val position = linear.coerceIn(0f, 1f) * CURVE_STEP
        val lower = position.toInt().coerceIn(0, CURVE_LAST_INDEX)
        val fraction = position - lower
        val low = displayCurve[lower].toInt() and 0xffff
        val high = displayCurve[lower + 1].toInt() and 0xffff
        return (low + (high - low) * fraction) / LINEAR_MAX
    }

    private fun renderParallel(
        kernel: Kernel,
        linear: ShortArray,
        output: IntArray,
        count: Int,
        workers: Int,
        shouldContinue: () -> Boolean,
    ): Boolean {
        if (!shouldContinue()) return false

        val aborted = AtomicBoolean(false)
        val workerFailure = AtomicReference<Throwable?>(null)
        val active = minOf(workers, count)
        val remaining = CountDownLatch(active)
        for (worker in 0 until active) {
            val spanFrom = (count.toLong() * worker / active).toInt()
            val spanTo = (count.toLong() * (worker + 1) / active).toInt()
            pool.execute {
                try {
                    if (!renderSpan(kernel, linear, output, spanFrom, spanTo) { !aborted.get() }) {
                        aborted.set(true)
                    }
                } catch (t: Throwable) {
                    // Stop the siblings and keep the first failure, but rethrow it on the
                    // caller thread only after every worker has counted down.
                    aborted.set(true)
                    workerFailure.compareAndSet(null, t)
                } finally {
                    remaining.countDown()
                }
            }
        }

        var interrupted = false
        var callbackFailure: Throwable? = null
        var poll = true
        while (true) {
            try {
                if (remaining.await(2L, TimeUnit.MILLISECONDS)) break
            } catch (e: InterruptedException) {
                // Keep waiting so no worker writes after the caller unwinds.
                interrupted = true
                aborted.set(true)
            }
            if (poll && !aborted.get()) {
                try {
                    if (!shouldContinue()) aborted.set(true)
                } catch (t: Throwable) {
                    // A throwing predicate is a failure, not cancellation: stop polling, let
                    // the workers observe the abort, then surface the original exception.
                    aborted.set(true)
                    callbackFailure = t
                    poll = false
                }
            }
        }
        if (interrupted) Thread.currentThread().interrupt()

        val primary = workerFailure.get() ?: callbackFailure
        if (primary != null) {
            val secondary = if (primary === workerFailure.get()) callbackFailure else workerFailure.get()
            if (secondary != null && secondary !== primary) primary.addSuppressed(secondary)
            throw primary
        }
        return !aborted.get()
    }

    private fun renderSpan(
        kernel: Kernel,
        linear: ShortArray,
        output: IntArray,
        from: Int,
        to: Int,
        shouldContinue: () -> Boolean,
    ): Boolean {
        val curve = kernel.curve
        val exposureRed = kernel.exposureRed
        val exposureGreen = kernel.exposureGreen
        val exposureBlue = kernel.exposureBlue
        val tone = kernel.tone
        val highlightGain = kernel.highlightGain
        val shadowGain = kernel.shadowGain
        val contrastFactor = kernel.contrastFactor
        val saturationFactor = kernel.saturationFactor
        val applyContrast = kernel.applyContrast
        val applySaturation = kernel.applySaturation
        val lut = kernel.lut
        val lutMix = kernel.lutMix
        val lutActive = lut != null && lutMix > 0f
        val lutLast = kernel.lutLast
        val lutLastIndex = kernel.lutLastIndex
        val lutMinRed = kernel.lutMinRed
        val lutMinGreen = kernel.lutMinGreen
        val lutMinBlue = kernel.lutMinBlue
        val lutScaleRed = kernel.lutScaleRed
        val lutScaleGreen = kernel.lutScaleGreen
        val lutScaleBlue = kernel.lutScaleBlue
        val lutYStride = kernel.lutYStride
        val lutZStride = kernel.lutZStride

        var checkIn = 0
        for (index in from until to) {
            if (checkIn-- == 0) {
                checkIn = CANCEL_STRIDE
                if (!shouldContinue()) return false
            }
            val sample = index * 3
            var red = (linear[sample].toInt() and 0xffff) * exposureRed
            var green = (linear[sample + 1].toInt() and 0xffff) * exposureGreen
            var blue = (linear[sample + 2].toInt() and 0xffff) * exposureBlue

            if (tone) {
                val luma = 0.2126f * red + 0.7152f * green + 0.0722f * blue
                val highWeight = smoothStep01((luma - 0.35f) * (1f / 0.6f))
                val shadowWeight = 1f - smoothStep01((luma - 0.005f) * (1f / 0.475f))
                val gain = 1f + highlightGain * highWeight + shadowGain * shadowWeight
                red *= gain
                green *= gain
                blue *= gain
            }

            red = encodeDisplay(red, curve)
            green = encodeDisplay(green, curve)
            blue = encodeDisplay(blue, curve)

            if (applyContrast) {
                red = (red - 0.5f) * contrastFactor + 0.5f
                green = (green - 0.5f) * contrastFactor + 0.5f
                blue = (blue - 0.5f) * contrastFactor + 0.5f
            }

            if (applySaturation) {
                val luma = 0.2126f * red + 0.7152f * green + 0.0722f * blue
                red = luma + (red - luma) * saturationFactor
                green = luma + (green - luma) * saturationFactor
                blue = luma + (blue - luma) * saturationFactor
            }

            red = red.coerceIn(0f, 1f)
            green = green.coerceIn(0f, 1f)
            blue = blue.coerceIn(0f, 1f)

            if (lut != null && lutActive) {
                // Cube axes are x = red, y = green, z = blue, matching CubeLut.identity().
                val x = ((red - lutMinRed) * lutScaleRed).coerceIn(0f, lutLast)
                val y = ((green - lutMinGreen) * lutScaleGreen).coerceIn(0f, lutLast)
                val z = ((blue - lutMinBlue) * lutScaleBlue).coerceIn(0f, lutLast)
                val x0 = x.toInt().coerceAtMost(lutLastIndex)
                val y0 = y.toInt().coerceAtMost(lutLastIndex)
                val z0 = z.toInt().coerceAtMost(lutLastIndex)
                val base = z0 * lutZStride + y0 * lutYStride + x0 * 3
                val rgb = lut.rgb
                val fx = x - x0
                val fy = y - y0
                val fz = z - z0
                val mappedRed = cornerLerp(
                    rgb, base, lutYStride, lutZStride, fx, fy, fz, 0,
                ).coerceIn(0f, 1f)
                val mappedGreen = cornerLerp(
                    rgb, base, lutYStride, lutZStride, fx, fy, fz, 1,
                ).coerceIn(0f, 1f)
                val mappedBlue = cornerLerp(
                    rgb, base, lutYStride, lutZStride, fx, fy, fz, 2,
                ).coerceIn(0f, 1f)
                red += (mappedRed - red) * lutMix
                green += (mappedGreen - green) * lutMix
                blue += (mappedBlue - blue) * lutMix
            }

            output[index] = 0xff000000.toInt() or
                (toByte(red) shl 16) or (toByte(green) shl 8) or toByte(blue)
        }
        return true
    }

    /**
     * Seven-lerp float trilinear sample of one channel from the eight corners around [base].
     * x/y/z order matches the cube layout used by [CubeLut.identity].
     */
    private fun cornerLerp(
        rgb: FloatArray,
        base: Int,
        yStride: Int,
        zStride: Int,
        fx: Float,
        fy: Float,
        fz: Float,
        channel: Int,
    ): Float {
        val c000 = base + channel
        val v000 = rgb[c000]
        val v100 = rgb[c000 + 3]
        val v010 = rgb[c000 + yStride]
        val v110 = rgb[c000 + yStride + 3]
        val v001 = rgb[c000 + zStride]
        val v101 = rgb[c000 + zStride + 3]
        val v011 = rgb[c000 + zStride + yStride]
        val v111 = rgb[c000 + zStride + yStride + 3]
        val x00 = v000 + (v100 - v000) * fx
        val x10 = v010 + (v110 - v010) * fx
        val x01 = v001 + (v101 - v001) * fx
        val x11 = v011 + (v111 - v011) * fx
        val y0 = x00 + (x10 - x00) * fy
        val y1 = x01 + (x11 - x01) * fy
        return y0 + (y1 - y0) * fz
    }

    private fun smoothStep01(value: Float): Float {
        val x = value.coerceIn(0f, 1f)
        return x * x * (3f - 2f * x)
    }

    private fun toByte(value: Float): Int = (value.coerceIn(0f, 1f) * 255f + 0.5f).toInt()

    /**
     * Per-call constants. The LUT geometry is resolved once instead of per pixel; the cube is
     * still read through its existing FloatArray, so no second copy of the table is created.
     */
    private class Kernel(
        val curve: ShortArray,
        val exposureRed: Float,
        val exposureGreen: Float,
        val exposureBlue: Float,
        val tone: Boolean,
        val highlightGain: Float,
        val shadowGain: Float,
        val contrastFactor: Float,
        val saturationFactor: Float,
        val applyContrast: Boolean,
        val applySaturation: Boolean,
        val lut: CubeLut.Data?,
        val lutMix: Float,
        val lutLast: Float,
        val lutLastIndex: Int,
        val lutMinRed: Float,
        val lutMinGreen: Float,
        val lutMinBlue: Float,
        val lutScaleRed: Float,
        val lutScaleGreen: Float,
        val lutScaleBlue: Float,
        val lutYStride: Int,
        val lutZStride: Int,
    ) {
        companion object {
            fun of(displayCurve: ShortArray, params: RawRenderParams, lut: CubeLut.Data?): Kernel {
                val unitExposure = 2f.pow(params.exposureEv) / LINEAR_MAX
                val warmth = params.temperature / 100f
                val tint = params.tint / 100f
                val grid = lut?.grid ?: 0
                return Kernel(
                    curve = displayCurve,
                    exposureRed = unitExposure * (1f + warmth * 0.18f + tint * 0.10f),
                    exposureGreen = unitExposure * (1f - tint * 0.16f),
                    exposureBlue = unitExposure * (1f - warmth * 0.18f + tint * 0.10f),
                    tone = params.highlights != 0 || params.shadows != 0,
                    highlightGain = params.highlights / 100f * 0.45f,
                    shadowGain = params.shadows / 100f * 0.55f,
                    contrastFactor = 1f + params.contrast / 100f * 0.8f,
                    saturationFactor = 1f + params.saturation / 100f,
                    applyContrast = params.contrast != 0,
                    applySaturation = params.saturation != 0,
                    lut = lut,
                    lutMix = if (lut == null) 0f else params.lutStrength / 100f,
                    lutLast = if (lut == null) 0f else (grid - 1).toFloat(),
                    lutLastIndex = if (lut == null) 0 else grid - 2,
                    lutMinRed = if (lut == null) 0f else lut.domainMin[0].toFloat(),
                    lutMinGreen = if (lut == null) 0f else lut.domainMin[1].toFloat(),
                    lutMinBlue = if (lut == null) 0f else lut.domainMin[2].toFloat(),
                    lutScaleRed = if (lut == null) 0f else
                        ((grid - 1) / (lut.domainMax[0] - lut.domainMin[0])).toFloat(),
                    lutScaleGreen = if (lut == null) 0f else
                        ((grid - 1) / (lut.domainMax[1] - lut.domainMin[1])).toFloat(),
                    lutScaleBlue = if (lut == null) 0f else
                        ((grid - 1) / (lut.domainMax[2] - lut.domainMin[2])).toFloat(),
                    lutYStride = if (lut == null) 0 else grid * 3,
                    lutZStride = if (lut == null) 0 else grid * grid * 3,
                )
            }
        }
    }
}
