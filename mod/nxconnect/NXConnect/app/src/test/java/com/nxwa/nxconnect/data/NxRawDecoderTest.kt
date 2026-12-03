package com.nxwa.nxconnect.data

import org.junit.Assert.assertArrayEquals
import org.junit.Assert.assertEquals
import org.junit.Test

class NxRawDecoderTest {
    @Test
    fun streamingDownsampleMatchesAFullFrameBoxAverage() {
        val sourceWidth = 37
        val sourceHeight = 29
        val width = 11
        val height = 7
        val source = ShortArray(sourceWidth * sourceHeight * 3) { index ->
            ((index * 977 + 13) % 65536).toShort()
        }
        val expected = naiveBox(source, sourceWidth, sourceHeight, width, height)
        val actual = NxRawDecoder.boxDownsample(sourceWidth, sourceHeight, width, height) { top, rows, destination ->
            assertEquals(rows * sourceWidth * 3, destination.size)
            source.copyInto(destination, 0, top * sourceWidth * 3, (top + rows) * sourceWidth * 3)
        }
        assertArrayEquals(expected, actual)
    }

    @Test
    fun streamingDownsampleKeepsAFlatFrameFlat() {
        val source = ShortArray(16 * 9 * 3) { 0x4000 }
        val down = NxRawDecoder.boxDownsample(16, 9, 5, 4) { top, rows, destination ->
            source.copyInto(destination, 0, top * 16 * 3, (top + rows) * 16 * 3)
        }
        assertEquals(5 * 4 * 3, down.size)
        down.forEach { assertEquals(0x4000, it.toInt()) }
    }

    @Test
    fun cancellingTheDownsampleThrows() {
        var thrown = false
        try {
            NxRawDecoder.boxDownsample(64, 32, 8, 4, shouldContinue = { false }) { _, _, _ -> }
        } catch (error: DecodeCancelledException) {
            thrown = true
        }
        assertEquals(true, thrown)
    }

    private fun naiveBox(
        source: ShortArray,
        sourceWidth: Int,
        sourceHeight: Int,
        width: Int,
        height: Int,
    ): ShortArray {
        val target = ShortArray(width * height * 3)
        for (y in 0 until height) {
            val y0 = y * sourceHeight / height
            val y1 = (((y + 1) * sourceHeight + height - 1) / height).coerceAtMost(sourceHeight).coerceAtLeast(y0 + 1)
            for (x in 0 until width) {
                val x0 = x * sourceWidth / width
                val x1 = (((x + 1) * sourceWidth + width - 1) / width).coerceAtMost(sourceWidth).coerceAtLeast(x0 + 1)
                var red = 0
                var green = 0
                var blue = 0
                var count = 0
                for (row in y0 until y1) for (column in x0 until x1) {
                    val offset = (row * sourceWidth + column) * 3
                    red += source[offset].toInt() and 0xffff
                    green += source[offset + 1].toInt() and 0xffff
                    blue += source[offset + 2].toInt() and 0xffff
                    count++
                }
                val out = (y * width + x) * 3
                target[out] = ((red + count / 2) / count).toShort()
                target[out + 1] = ((green + count / 2) / count).toShort()
                target[out + 2] = ((blue + count / 2) / count).toShort()
            }
        }
        return target
    }
}
