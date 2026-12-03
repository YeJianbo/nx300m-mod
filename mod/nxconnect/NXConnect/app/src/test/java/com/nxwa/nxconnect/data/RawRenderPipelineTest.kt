package com.nxwa.nxconnect.data

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Test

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
    private val curve = readShorts("display-curve.bin")
    private val fixtureWidth = fixtureValue("width").toInt()
    private val fixtureHeight = fixtureValue("height").toInt()
    private val width get() = fixtureWidth
    private val height get() = fixtureHeight
    private val linear = readShorts("crop-linear16.bin")
    private val libraw8 = readBytes("crop-libraw8.bin")
    private val reference2Ev = readBytes("crop-reference-2ev.bin")
    private val oldPath2Ev = readBytes("crop-oldpath-2ev.bin")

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

    private fun readBytes(name: String): ByteArray {
        val stream = javaClass.classLoader.getResourceAsStream("raw-linear/$name")
        assertNotNull("缺少测试夹具 $name", stream)
        return stream!!.use { it.readBytes() }
    }

    private fun readShorts(name: String): ShortArray {
        val bytes = readBytes(name)
        assertEquals("$name 不是 16 位样本", 0, bytes.size % 2)
        val values = ShortArray(bytes.size / 2)
        for (index in values.indices) {
            values[index] = (((bytes[index * 2].toInt() and 0xff) or
                ((bytes[index * 2 + 1].toInt() and 0xff) shl 8))).toShort()
        }
        return values
    }
}
