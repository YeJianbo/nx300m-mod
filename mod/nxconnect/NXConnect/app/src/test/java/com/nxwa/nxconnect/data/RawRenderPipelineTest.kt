package com.nxwa.nxconnect.data

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertSame
import org.junit.Assert.assertTrue
import org.junit.Assume.assumeNotNull
import org.junit.Test
import kotlin.math.pow

/**
 * Fixture data comes from a real NX300M SRW (SAM_5398) through LibRaw with the app's decode
 * parameters. See outputs/review/2026-11-30-nxconnect-raw-precision/make_fixture.py.
 *
 * crop-linear16.bin          LibRaw 16-bit linear samples (the data the JNI band reader returns)
 * crop-libraw8.bin           LibRaw's own 8-bit decode, i.e. the previous app's picture
 * crop-reference-2ev.bin     +2 EV reference computed in float64 from the 16-bit linear data
 * crop-oldpath-2ev.bin       +2 EV through the previous 8-bit-input pipeline
 */
class RawRenderPipelineTest {
    private val curve: ShortArray by lazy {
        val reference = fixtureBytes("display-curve.bin")
        if (reference != null) {
            decodeShorts(reference)
        } else {
            // Host CI has no private LibRaw crop. Synthetic tests still exercise
            // a nonlinear display transfer with deterministic sRGB values.
            ShortArray(65536) { index ->
                val linear = index / 65535.0
                val srgb = if (linear <= 0.0031308) linear * 12.92
                else 1.055 * linear.pow(1.0 / 2.4) - 0.055
                (srgb * 65535.0 + 0.5).toInt().toShort()
            }
        }
    }
    private val fixtureWidth by lazy { fixtureValue("width").toInt() }
    private val fixtureHeight by lazy { fixtureValue("height").toInt() }
    private val width get() = fixtureWidth
    private val height get() = fixtureHeight
    private val linear by lazy { decodeShorts(readBytes("crop-linear16.bin")) }
    private val libraw8 by lazy { readBytes("crop-libraw8.bin") }
    private val reference2Ev by lazy { readBytes("crop-reference-2ev.bin") }
    private val oldPath2Ev by lazy { readBytes("crop-oldpath-2ev.bin") }

    @Test
    fun neutralRenderingMatchesLibRawsOwnQuantization() {
        val output = RawRenderPipeline.render(linear, curve, RawRenderParams())
        var total = 0L
        var max = 0
        for (index in 0 until width * height) {
            val pixel = output[index]
            for (channel in 0..2) {
                val ours = (pixel shr (16 - 8 * channel)) and 0xff
                val theirs = libraw8[index * 3 + channel].toInt() and 0xff
                val difference = kotlin.math.abs(ours - theirs)
                total += difference
                if (difference > max) max = difference
            }
        }
        val mean = total.toDouble() / (width * height * 3)
        assertTrue("默认亮度偏差过大：平均 $mean", mean <= 0.5)
        assertEquals("中性渲染与 LibRaw 8 位输出最多差 1 码", 1, max)
    }

    @Test
    fun exposureIsAppliedInLinearLightAtSixteenBitPrecision() {
        val output = RawRenderPipeline.render(linear, curve, RawRenderParams(exposureEv = 2f))
        var total = 0L
        var max = 0
        for (index in 0 until width * height) {
            val pixel = output[index]
            for (channel in 0..2) {
                val ours = (pixel shr (16 - 8 * channel)) and 0xff
                val theirs = reference2Ev[index * 3 + channel].toInt() and 0xff
                val difference = kotlin.math.abs(ours - theirs)
                total += difference
                if (difference > max) max = difference
            }
        }
        val mean = total.toDouble() / (width * height * 3)
        assertTrue("+2EV 与高位深参考不一致：平均 $mean", mean <= 0.5)
        assertTrue("+2EV 与 float 参考最多差 1 码，实际 $max", max <= 1)

        // The previous build quantized the decode to 8-bit sRGB before exposure; that loses
        // most of the shadow gradient that the linear path keeps.
        var legacyTotal = 0L
        for (index in 0 until width * height * 3) {
            legacyTotal += kotlin.math.abs(
                (oldPath2Ev[index].toInt() and 0xff) - (reference2Ev[index].toInt() and 0xff),
            )
        }
        val legacyMean = legacyTotal.toDouble() / (width * height * 3)
        assertTrue("旧 8 位输入路径应明显偏离参考，实际 $legacyMean", legacyMean >= 5.0)
    }

    @Test
    fun highlightAndWhiteBalanceSlidersActOnRealLinearData() {
        val rendered = RawRenderPipeline.render(linear, curve, RawRenderParams())
        val pulled = RawRenderPipeline.render(linear, curve, RawRenderParams(highlights = -100))
        var brightBefore = 0L
        var brightAfter = 0L
        var brightCount = 0
        var darkBefore = 0L
        var darkAfter = 0L
        for (index in 0 until width * height) {
            val luma = (0.2126f * (linear[index * 3].toInt() and 0xffff) +
                0.7152f * (linear[index * 3 + 1].toInt() and 0xffff) +
                0.0722f * (linear[index * 3 + 2].toInt() and 0xffff)) / 65535f
            val before = greenOf(rendered[index])
            val after = greenOf(pulled[index])
            if (luma > 0.5f) {
                brightBefore += before
                brightAfter += after
                brightCount++
            } else if (luma < 0.02f) {
                darkBefore += before
                darkAfter += after
            }
        }
        assertTrue("缺乏高光样本", brightCount > 0)
        assertTrue("高光 -100 应拉低亮部：${brightBefore} -> ${brightAfter}", brightAfter < brightBefore)
        assertTrue("高光调整不应改变暗部：${darkBefore} -> ${darkAfter}", darkAfter == darkBefore)

        val warmed = RawRenderPipeline.render(linear, curve, RawRenderParams(temperature = 100))
        var redBefore = 0L
        var blueBefore = 0L
        var redAfter = 0L
        var blueAfter = 0L
        for (index in 0 until width * height) {
            redBefore += (rendered[index] shr 16) and 0xff
            blueBefore += rendered[index] and 0xff
            redAfter += (warmed[index] shr 16) and 0xff
            blueAfter += warmed[index] and 0xff
        }
        assertTrue("色温 +100 应提高红蓝比", (redAfter - blueAfter) > (redBefore - blueBefore))
    }

    @Test
    fun shadowBandKeepsMoreLevelsThanTheEightBitDecode() {
        val rendered = RawRenderPipeline.render(linear, curve, RawRenderParams(exposureEv = 2f))
        val shadow = shadowMask()
        val ours = HashSet<Int>()
        val legacy = HashSet<Int>()
        for (index in 0 until width * height) {
            if (!shadow[index]) continue
            val pixel = rendered[index]
            ours += pixel shr 16 and 0xff
            ours += pixel shr 8 and 0xff
            ours += pixel and 0xff
            legacy += oldPath2Ev[index * 3].toInt() and 0xff
            legacy += oldPath2Ev[index * 3 + 1].toInt() and 0xff
            legacy += oldPath2Ev[index * 3 + 2].toInt() and 0xff
        }
        assertTrue("暗部样本不足", ours.isNotEmpty())
        assertTrue("16 位线性暗部层级 ${ours.size} 未超过 8 位路径 ${legacy.size}", ours.size > legacy.size * 3 / 2)
    }

    @Test
    fun temperatureAndTintActInLinearLight() {
        val grey = shortArrayOf(12000, 12000, 12000)
        val warm = RawRenderPipeline.render(grey, curve, RawRenderParams(temperature = 100))[0]
        assertTrue((warm shr 16 and 0xff) > (warm and 0xff))
        val magenta = RawRenderPipeline.render(grey, curve, RawRenderParams(tint = 100))[0]
        assertTrue((magenta shr 8 and 0xff) < (magenta shr 16 and 0xff))
        assertTrue((magenta shr 8 and 0xff) < (magenta and 0xff))
    }

    @Test
    fun highlightsAndShadowsAdjustLinearLight() {
        val bright = shortArrayOf(30000, 30000, 30000)
        val neutralBright = RawRenderPipeline.render(bright, curve, RawRenderParams())[0] and 0xff
        val pulledHighlights = RawRenderPipeline.render(bright, curve, RawRenderParams(highlights = -100))[0] and 0xff
        assertTrue(pulledHighlights < neutralBright)

        val dark = shortArrayOf(900, 900, 900)
        val neutralDark = RawRenderPipeline.render(dark, curve, RawRenderParams())[0] and 0xff
        val lifted = RawRenderPipeline.render(dark, curve, RawRenderParams(shadows = 100))[0] and 0xff
        assertTrue(lifted > neutralDark)
    }

    @Test
    fun identityLutAtFullStrengthIsNeutral() {
        val identityCurve = ShortArray(RawRenderPipeline.CURVE_SIZE) { it.toShort() }
        val input = shortArrayOf(
            (0x34 * 257).toShort(), (0x56 * 257).toShort(), (0x78 * 257).toShort(),
            (0xab * 257).toShort(), (0xcd * 257).toShort(), (0xef * 257).toShort(),
        )
        val output = RawRenderPipeline.render(input, identityCurve, RawRenderParams(lutStrength = 100), CubeLut.identity())
        assertEquals(listOf(0xff345678.toInt(), 0xffabcdef.toInt()), output.toList())
    }

    @Test
    fun cancellationStopsBeforeWritingPixels() {
        val output = IntArray(width * height)
        val completed = RawRenderPipeline.renderInto(
            linear, output, curve, RawRenderParams(exposureEv = 1f), shouldContinue = { false },
        )
        assertFalse(completed)
        assertEquals(0, output[0])
    }

    @Test
    fun partialBandOnlyTouchesCountPixels() {
        val identityCurve = ShortArray(RawRenderPipeline.CURVE_SIZE) { it.toShort() }
        val input = ShortArray(2 * 2 * 3) { 65535.toShort() }
        val output = IntArray(2 * 2) { 0x11223344 }
        val completed = RawRenderPipeline.renderInto(
            input, output, identityCurve, RawRenderParams(), count = 2,
        )
        assertTrue(completed)
        assertEquals(0xff000000.toInt() or 0xffffff, output[0])
        assertEquals(0x11223344, output[2])
    }

    @Test
    fun lutAxesMapRedToXGreenToYBlueToZ() {
        val identityCurve = ShortArray(RawRenderPipeline.CURVE_SIZE) { it.toShort() }
        // Swap red and blue in the cube: only a correct axis mapping reproduces the swap.
        val swap = CubeLut.Data(
            2, "swap", listOf(0.0, 0.0, 0.0), listOf(1.0, 1.0, 1.0),
            FloatArray(2 * 2 * 2 * 3).also { rgb ->
                var offset = 0
                for (b in 0..1) for (g in 0..1) for (r in 0..1) {
                    rgb[offset++] = b.toFloat()
                    rgb[offset++] = g.toFloat()
                    rgb[offset++] = r.toFloat()
                }
            },
        )
        val pixel = RawRenderPipeline.render(
            shortArrayOf(
                (0.2f * 65535f).toInt().toShort(),
                (0.6f * 65535f).toInt().toShort(),
                (0.9f * 65535f).toInt().toShort(),
            ),
            identityCurve,
            RawRenderParams(lutStrength = 100),
            swap,
        )[0]
        assertChannel(0.9f, pixel shr 16 and 0xff, "红通道应由 LUT 的 z/蓝轴驱动")
        assertChannel(0.6f, pixel shr 8 and 0xff, "绿通道应由 LUT 的 y/绿轴驱动")
        assertChannel(0.2f, pixel and 0xff, "蓝通道应由 LUT 的 x/红轴驱动")
    }

    @Test
    fun lutDomainEdgesClampAtBothGridEnds() {
        val identityCurve = ShortArray(RawRenderPipeline.CURVE_SIZE) { it.toShort() }
        val corners = FloatArray(2 * 2 * 2 * 3).also { rgb ->
            var offset = 0
            for (b in 0..1) for (g in 0..1) for (r in 0..1) {
                rgb[offset++] = r.toFloat()
                rgb[offset++] = g.toFloat()
                rgb[offset++] = b.toFloat()
            }
        }
        val lut = CubeLut.Data(
            2, "edges", listOf(0.25, 0.25, 0.25), listOf(0.75, 0.75, 0.75), corners,
        )
        val params = RawRenderParams(lutStrength = 100)
        val dark = RawRenderPipeline.render(shortArrayOf(0, 0, 0), identityCurve, params, lut)[0]
        assertEquals("低于 DOMAIN_MIN 应钳到首节点", 0xff000000.toInt(), dark)
        val white = 0xffff.toShort()
        val bright = RawRenderPipeline.render(shortArrayOf(white, white, white), identityCurve, params, lut)[0]
        assertEquals("高于 DOMAIN_MAX 应钳到末节点", 0xffffffff.toInt(), bright)
    }

    @Test
    fun floatTrilinearMatchesTheNestedCornerReference() {
        val grid = 9
        val lut = CubeLut.Data(
            grid, "reference", listOf(0.0, 0.0, 0.0), listOf(1.0, 1.0, 1.0),
            FloatArray(grid * grid * grid * 3) { index ->
                ((index * 37 + 11) % 97) / 96f
            },
        )
        val params = RawRenderParams(
            exposureEv = 0.6f,
            contrast = 18,
            highlights = -35,
            shadows = 25,
            temperature = 12,
            tint = -7,
            saturation = 20,
            lutStrength = 70,
        )
        val count = 4096
        val linear = ShortArray(count * 3) { index -> ((index * 7919 + 104729) % 65536).toShort() }
        val rendered = RawRenderPipeline.render(linear, curve, params, lut)
        val reference = legacyReference(linear, curve, params, lut, count)
        var max = 0
        var total = 0L
        for (index in 0 until count) {
            for (shift in 0..16 step 8) {
                val difference = kotlin.math.abs(
                    (rendered[index] shr shift and 0xff) - (reference[index] shr shift and 0xff),
                )
                if (difference > max) max = difference
                total += difference
            }
        }
        val mean = total.toDouble() / (count * 3)
        assertTrue("七次插值与嵌套角权重参考的最大差 $max", max <= 1)
        assertTrue("七次插值与嵌套角权重参考的平均差 $mean", mean <= 0.05)
    }

    @Test
    fun parallelSpansMatchOneWorkerAndCoverEveryPixel() {
        val count = 300_000
        val linear = ShortArray(count * 3) { index -> ((index * 7919 + 104729) % 65536).toShort() }
        val params = RawRenderParams(exposureEv = 0.4f, contrast = 10, saturation = 8, lutStrength = 60)
        val lut = CubeLut.identity(33)
        val single = IntArray(count)
        val parallel = IntArray(count)
        assertTrue(
            RawRenderPipeline.renderInto(linear, single, curve, params, lut, count, 1) { true },
        )
        assertTrue(
            RawRenderPipeline.renderInto(linear, parallel, curve, params, lut, count, 4) { true },
        )
        for (index in 0 until count) {
            assertEquals("像素 $index 在并联分片边界处不一致", single[index], parallel[index])
        }
    }

    @Test
    fun parallelWorkersHandleCountsSmallerThanTheWorkerLimit() {
        val identityCurve = ShortArray(RawRenderPipeline.CURVE_SIZE) { it.toShort() }
        val input = ShortArray(5 * 3) { 0xffff.toShort() }
        val output = IntArray(5)
        assertTrue(
            RawRenderPipeline.renderInto(input, output, identityCurve, RawRenderParams(), null, 5, 4) { true },
        )
        assertTrue("每个分片都应覆盖且只覆盖自己的像素", output.all { it == 0xffffffff.toInt() })
    }

    @Test
    fun parallelCancellationBeforeStartLeavesOutputUntouched() {
        val count = 300_000
        val output = IntArray(count)
        val completed = RawRenderPipeline.renderInto(
            linear = ShortArray(count * 3) { 9000 },
            output = output,
            displayCurve = curve,
            params = RawRenderParams(),
            lut = null,
            count = count,
            workers = 4,
        ) { false }
        assertFalse(completed)
        assertTrue("立即取消不应写入任何像素", output.all { it == 0 })
    }

    @Test
    fun parallelCancellationStopsEveryWorkerBeforeReturning() {
        val count = 4_000_000
        val output = IntArray(count)
        var checks = 0
        val started = System.nanoTime()
        val completed = RawRenderPipeline.renderInto(
            linear = ShortArray(count * 3) { 30000 },
            output = output,
            displayCurve = curve,
            params = RawRenderParams(exposureEv = 1f, lutStrength = 70),
            lut = CubeLut.identity(33),
            count = count,
            workers = 4,
        ) {
            checks++
            checks <= 1
        }
        val elapsedMs = (System.nanoTime() - started) / 1_000_000
        assertFalse(completed)
        assertTrue("取消应在一秒内收口，实际 ${elapsedMs}ms", elapsedMs < 1_000)
        val snapshot = output.copyOf()
        Thread.sleep(100)
        assertArrayEquals("返回后仍有 worker 在写输出", snapshot, output)
    }

    @Test
    fun concurrentRendersKeepTheirOwnFrames() {
        val count = 400_000
        val linear = ShortArray(count * 3) { index -> ((index * 40503 + 7) % 65536).toShort() }
        val warm = RawRenderParams(exposureEv = 0.3f, temperature = 20, saturation = 10, lutStrength = 50)
        val cool = RawRenderParams(exposureEv = -0.4f, contrast = -15, highlights = 20, shadows = -10)
        val warmLut = CubeLut.identity(9)
        val expectedWarm = IntArray(count)
        val expectedCool = IntArray(count)
        assertTrue(RawRenderPipeline.renderInto(linear, expectedWarm, curve, warm, warmLut, count, 1) { true })
        assertTrue(RawRenderPipeline.renderInto(linear, expectedCool, curve, cool, null, count, 1) { true })

        val warmOutput = IntArray(count)
        val coolOutput = IntArray(count)
        val pool = java.util.concurrent.Executors.newFixedThreadPool(2)
        try {
            val warmTask = pool.submit<Boolean> {
                RawRenderPipeline.renderInto(linear, warmOutput, curve, warm, warmLut, count, 4) { true }
            }
            val coolTask = pool.submit<Boolean> {
                RawRenderPipeline.renderInto(linear, coolOutput, curve, cool, null, count, 4) { true }
            }
            assertTrue(warmTask.get(30, java.util.concurrent.TimeUnit.SECONDS))
            assertTrue(coolTask.get(30, java.util.concurrent.TimeUnit.SECONDS))
        } finally {
            pool.shutdown()
        }
        for (index in 0 until count) {
            assertEquals("暖色帧像素 $index 被并发渲染污染", expectedWarm[index], warmOutput[index])
            assertEquals("冷色帧像素 $index 被并发渲染污染", expectedCool[index], coolOutput[index])
        }
    }

    @Test
    fun workerFailureIsRethrownAfterAllWorkersStop() {
        val count = 300_000
        // grid=1 makes the cube index invalid, so the failure happens inside a worker.
        val invalid = CubeLut.Data(
            1, "invalid", listOf(0.0, 0.0, 0.0), listOf(1.0, 1.0, 1.0), FloatArray(3),
        )
        val output = IntArray(count)
        val parallel = catchFailure {
            RawRenderPipeline.renderInto(
                ShortArray(count * 3) { 30000 }, output, curve, RawRenderParams(), invalid, count, 4,
            ) { true }
        }
        assertNotNull("worker 异常必须交给调用方", parallel)
        assertTrue(
            "应保留原始数组越界异常，实际 ${parallel!!::class.java.name}: ${parallel.message}",
            parallel is ArrayIndexOutOfBoundsException,
        )
        val snapshot = output.copyOf()
        Thread.sleep(100)
        assertArrayEquals("异常返回后仍有 worker 在写输出", snapshot, output)

        val sequential = catchFailure {
            RawRenderPipeline.renderInto(
                ShortArray(64 * 3) { 30000 }, IntArray(64), curve, RawRenderParams(), invalid, 64, 1,
            ) { true }
        }
        assertEquals("并行与串行必须抛同类原始异常", sequential!!.javaClass, parallel.javaClass)
    }

    @Test
    fun shouldContinueFailureIsRethrownAfterAllWorkersStop() {
        val count = 4_000_000
        val output = IntArray(count)
        val failure = IllegalStateException("poll failed")
        var calls = 0
        val caught = catchFailure {
            RawRenderPipeline.renderInto(
                ShortArray(count * 3) { 30000 },
                output,
                curve,
                RawRenderParams(exposureEv = 1f, lutStrength = 70),
                CubeLut.identity(33),
                count,
                4,
            ) {
                calls++
                if (calls == 1) true else throw failure
            }
        }
        assertSame("必须抛回 shouldContinue 的原始异常", failure, caught)
        assertEquals("预检一次 + 轮询一次", 2, calls)
        val snapshot = output.copyOf()
        Thread.sleep(100)
        assertArrayEquals("异常返回后仍有 worker 在写输出", snapshot, output)
    }

    private inline fun catchFailure(block: () -> Unit): Throwable? = try {
        block()
        null
    } catch (t: Throwable) {
        t
    }

    private fun assertChannel(expectedFraction: Float, actual: Int, message: String) {
        val expected = (expectedFraction * 255f + 0.5f).toInt()
        assertTrue("$message：期望 $expected，实际 $actual", kotlin.math.abs(expected - actual) <= 1)
    }

    /** Verbatim pre-optimisation display/LUT stage: nested corner weights in double precision. */
    private fun legacyReference(
        linear: ShortArray,
        displayCurve: ShortArray,
        params: RawRenderParams,
        lut: CubeLut.Data,
        count: Int,
    ): IntArray {
        val output = IntArray(count)
        val exposure = 2f.pow(params.exposureEv)
        val highlights = params.highlights / 100f
        val shadows = params.shadows / 100f
        val warmth = params.temperature / 100f
        val tint = params.tint / 100f
        val saturation = params.saturation / 100f
        val contrast = params.contrast / 100f
        val redBalance = 1f + warmth * 0.18f + tint * 0.10f
        val greenBalance = 1f - tint * 0.16f
        val blueBalance = 1f - warmth * 0.18f + tint * 0.10f
        val lutMix = params.lutStrength / 100f
        for (index in 0 until count) {
            val sample = index * 3
            var red = ((linear[sample].toInt() and 0xffff) / 65535f) * exposure * redBalance
            var green = ((linear[sample + 1].toInt() and 0xffff) / 65535f) * exposure * greenBalance
            var blue = ((linear[sample + 2].toInt() and 0xffff) / 65535f) * exposure * blueBalance
            if (highlights != 0f || shadows != 0f) {
                val luma = 0.2126f * red + 0.7152f * green + 0.0722f * blue
                val highWeight = legacySmoothStep(0.35f, 0.95f, luma)
                val shadowWeight = 1f - legacySmoothStep(0.005f, 0.48f, luma)
                val gain = 1f + highlights * 0.45f * highWeight + shadows * 0.55f * shadowWeight
                red *= gain
                green *= gain
                blue *= gain
            }
            red = RawRenderPipeline.encodeDisplay(red, displayCurve)
            green = RawRenderPipeline.encodeDisplay(green, displayCurve)
            blue = RawRenderPipeline.encodeDisplay(blue, displayCurve)
            if (contrast != 0f) {
                val factor = 1f + contrast * 0.8f
                red = (red - 0.5f) * factor + 0.5f
                green = (green - 0.5f) * factor + 0.5f
                blue = (blue - 0.5f) * factor + 0.5f
            }
            if (saturation != 0f) {
                val luma = 0.2126f * red + 0.7152f * green + 0.0722f * blue
                val factor = 1f + saturation
                red = luma + (red - luma) * factor
                green = luma + (green - luma) * factor
                blue = luma + (blue - luma) * factor
            }
            red = red.coerceIn(0f, 1f)
            green = green.coerceIn(0f, 1f)
            blue = blue.coerceIn(0f, 1f)
            val size = lut.grid
            val x = ((red - lut.domainMin[0]) / (lut.domainMax[0] - lut.domainMin[0]))
                .coerceIn(0.0, 1.0) * (size - 1)
            val y = ((green - lut.domainMin[1]) / (lut.domainMax[1] - lut.domainMin[1]))
                .coerceIn(0.0, 1.0) * (size - 1)
            val z = ((blue - lut.domainMin[2]) / (lut.domainMax[2] - lut.domainMin[2]))
                .coerceIn(0.0, 1.0) * (size - 1)
            val x0 = kotlin.math.floor(x).toInt().coerceAtMost(size - 2)
            val y0 = kotlin.math.floor(y).toInt().coerceAtMost(size - 2)
            val z0 = kotlin.math.floor(z).toInt().coerceAtMost(size - 2)
            val dx = x - x0
            val dy = y - y0
            val dz = z - z0
            var mappedRed = 0f
            var mappedGreen = 0f
            var mappedBlue = 0f
            for (dzBit in 0..1) for (dyBit in 0..1) for (dxBit in 0..1) {
                val offset = (((z0 + dzBit) * size + y0 + dyBit) * size + x0 + dxBit) * 3
                val weight = ((if (dxBit == 0) 1.0 - dx else dx) *
                    (if (dyBit == 0) 1.0 - dy else dy) *
                    (if (dzBit == 0) 1.0 - dz else dz)).toFloat()
                mappedRed += lut.rgb[offset] * weight
                mappedGreen += lut.rgb[offset + 1] * weight
                mappedBlue += lut.rgb[offset + 2] * weight
            }
            red += (mappedRed.coerceIn(0f, 1f) - red) * lutMix
            green += (mappedGreen.coerceIn(0f, 1f) - green) * lutMix
            blue += (mappedBlue.coerceIn(0f, 1f) - blue) * lutMix
            output[index] = 0xff000000.toInt() or
                (quantize(red) shl 16) or (quantize(green) shl 8) or quantize(blue)
        }
        return output
    }

    private fun legacySmoothStep(edge0: Float, edge1: Float, value: Float): Float {
        val x = ((value - edge0) / (edge1 - edge0)).coerceIn(0f, 1f)
        return x * x * (3f - 2f * x)
    }

    private fun quantize(value: Float): Int = (value.coerceIn(0f, 1f) * 255f + 0.5f).toInt()

    private fun greenOf(pixel: Int): Int = (pixel shr 8) and 0xff

    private fun shadowMask(): BooleanArray {
        val mask = BooleanArray(width * height)
        for (index in 0 until width * height) {
            val luma = (0.2126f * (linear[index * 3].toInt() and 0xffff) +
                0.7152f * (linear[index * 3 + 1].toInt() and 0xffff) +
                0.0722f * (linear[index * 3 + 2].toInt() and 0xffff)) / 65535f
            mask[index] = luma in 0.005f..0.02f
        }
        return mask
    }

    private fun fixtureValue(key: String): String {
        val text = String(readBytes("fixture.txt"), Charsets.UTF_8)
        val values = text.lineSequence()
            .filter { '=' in it }
            .associate { it.substringBefore('=').trim() to it.substringAfter('=').trim() }
        return values.getValue(key)
    }

    private fun fixtureBytes(name: String): ByteArray? =
        javaClass.getResourceAsStream("/raw-linear/$name")?.use { it.readBytes() }

    private fun readBytes(name: String): ByteArray {
        val bytes = fixtureBytes(name)
        assumeNotNull(bytes)
        return checkNotNull(bytes)
    }

    private fun decodeShorts(bytes: ByteArray): ShortArray {
        assertEquals("16-bit fixture must have an even length", 0, bytes.size % 2)
        val values = ShortArray(bytes.size / 2)
        for (index in values.indices) {
            values[index] = (((bytes[index * 2].toInt() and 0xff) or
                ((bytes[index * 2 + 1].toInt() and 0xff) shl 8))).toShort()
        }
        return values
    }
}
