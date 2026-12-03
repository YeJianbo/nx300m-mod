// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.data

import kotlin.math.floor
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
 */
object RawRenderPipeline {
    const val CURVE_SIZE = 65_536
    private const val LINEAR_MAX = 65535f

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
        require(displayCurve.size == CURVE_SIZE) { "显示曲线须为 $CURVE_SIZE 项" }
        require(count in 0..minOf(output.size, linear.size / 3)) { "线性输入与输出像素数量不一致" }

        val exposure = 2f.pow(params.exposureEv)
        val contrast = params.contrast / 100f
        val highlights = params.highlights / 100f
        val shadows = params.shadows / 100f
        val warmth = params.temperature / 100f
        val tint = params.tint / 100f
        val saturation = params.saturation / 100f
        val lutMix = if (lut == null) 0f else params.lutStrength / 100f
        val redBalance = 1f + warmth * 0.18f + tint * 0.10f
        val greenBalance = 1f - tint * 0.16f
        val blueBalance = 1f - warmth * 0.18f + tint * 0.10f
        val tone = highlights != 0f || shadows != 0f

        for (index in 0 until count) {
            if (index and 0x3fff == 0 && !shouldContinue()) return false
            val sample = index * 3
            var red = ((linear[sample].toInt() and 0xffff) / LINEAR_MAX) * exposure * redBalance
            var green = ((linear[sample + 1].toInt() and 0xffff) / LINEAR_MAX) * exposure * greenBalance
            var blue = ((linear[sample + 2].toInt() and 0xffff) / LINEAR_MAX) * exposure * blueBalance

            if (tone) {
                val luma = 0.2126f * red + 0.7152f * green + 0.0722f * blue
                val highWeight = smoothStep(0.35f, 0.95f, luma)
                val shadowWeight = 1f - smoothStep(0.005f, 0.48f, luma)
                val gain = 1f + highlights * 0.45f * highWeight + shadows * 0.55f * shadowWeight
                red *= gain
                green *= gain
                blue *= gain
            }

            red = encodeDisplay(red, displayCurve)
            green = encodeDisplay(green, displayCurve)
            blue = encodeDisplay(blue, displayCurve)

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

            if (lut != null && lutMix > 0f) {
                val size = lut.grid
                val x = ((red - lut.domainMin[0]) / (lut.domainMax[0] - lut.domainMin[0]))
                    .coerceIn(0.0, 1.0) * (size - 1)
                val y = ((green - lut.domainMin[1]) / (lut.domainMax[1] - lut.domainMin[1]))
                    .coerceIn(0.0, 1.0) * (size - 1)
                val z = ((blue - lut.domainMin[2]) / (lut.domainMax[2] - lut.domainMin[2]))
                    .coerceIn(0.0, 1.0) * (size - 1)
                val x0 = floor(x).toInt().coerceAtMost(size - 2)
                val y0 = floor(y).toInt().coerceAtMost(size - 2)
                val z0 = floor(z).toInt().coerceAtMost(size - 2)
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
            }

            output[index] = 0xff000000.toInt() or
                (toByte(red) shl 16) or (toByte(green) shl 8) or toByte(blue)
        }
        return true
    }

    /** Applies the 65536-entry display transfer once, with linear interpolation between entries. */
    fun encodeDisplay(linear: Float, displayCurve: ShortArray): Float {
        val position = linear.coerceIn(0f, 1f) * (CURVE_SIZE - 1)
        val lower = position.toInt().coerceIn(0, CURVE_SIZE - 2)
        val fraction = position - lower
        val low = displayCurve[lower].toInt() and 0xffff
        val high = displayCurve[lower + 1].toInt() and 0xffff
        return (low + (high - low) * fraction) / LINEAR_MAX
    }

    private fun smoothStep(edge0: Float, edge1: Float, value: Float): Float {
        val x = ((value - edge0) / (edge1 - edge0)).coerceIn(0f, 1f)
        return x * x * (3f - 2f * x)
    }

    private fun toByte(value: Float): Int = (value.coerceIn(0f, 1f) * 255f + 0.5f).toInt()
}
