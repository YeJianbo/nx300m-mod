// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.data

import com.homesoft.photo.libraw.LibRaw
import java.io.Closeable
import java.io.File
import java.nio.ByteOrder

data class NxRawInfo(
    val make: String,
    val model: String,
    val width: Int,
    val height: Int,
    val iso: Float,
    val shutterSeconds: Float,
    val aperture: Float,
    val focalLength: Float,
    val libRawVersion: String,
)

/**
 * 16-bit linear preview source.
 *
 * [samples] holds three 16-bit samples per pixel in row-major order. The values are linear
 * light in the LibRaw output colour space (sRGB primaries, camera white balance and camera
 * matrix already applied, 1.0 == LibRaw white point); they are *not* gamma encoded and must
 * not be treated as display values. [displayCurve] is LibRaw's own 65536-entry transfer
 * table (gamma 0.45 / toe 4.5 with the default parameters), applied once by
 * [RawRenderPipeline] when quantizing to display/JPEG codes.
 */
class LinearRawImage(
    val width: Int,
    val height: Int,
    val samples: ShortArray,
    val displayCurve: ShortArray,
    val info: NxRawInfo,
    val halfSize: Boolean,
)

/**
 * A processed LibRaw frame kept open so full resolution rows can be read in bands without
 * materializing a 16-bit full-frame buffer (3696 x 5536 x 3 x 2 bytes at full size).
 * Not thread safe: use it from one coroutine and close it when finished.
 */
class LinearRawReader internal constructor(
    private val raw: LibRaw,
    val width: Int,
    val height: Int,
    val displayCurve: ShortArray,
    val info: NxRawInfo,
    val halfSize: Boolean,
) : Closeable {
    private var closed = false

    /** Reads rows [topRow, topRow + rows) as linear RGB; [destination] needs rows*width*3 samples. */
    fun readBand(topRow: Int, rows: Int, destination: ShortArray) {
        check(!closed) { "RAW 读取器已关闭" }
        val result = raw.readLinearRgb16(destination, topRow, rows)
        if (result != 0) throw IllegalStateException("读取 RAW 行失败（LibRaw $result）")
    }

    override fun close() {
        if (closed) return
        closed = true
        raw.close()
    }
}

/**
 * LibRaw opens the file and applies its NX300M camera matrix and recorded white balance
 * first; everything after that stays at 16-bit linear precision until
 * [RawRenderPipeline] applies the single display transfer.
 */
object NxRawDecoder {
    /**
     * Decodes [file] and keeps the LibRaw image open. The caller owns the returned reader and
     * must close it on every path, including cancellation and failures.
     */
    fun openLinear(file: File, halfSize: Boolean): LinearRawReader {
        require(file.isFile) { "RAW 文件已不存在" }
        val raw = LibRaw()
        try {
            val openResult = raw.open(file.absolutePath)
            if (openResult != 0) throw RawDecodeException("打开 RAW", openResult)
            val info = NxRawInfo(
                make = raw.cameraMake.trim(),
                model = raw.cameraModel.trim(),
                width = raw.width,
                height = raw.height,
                iso = raw.isoSpeed,
                shutterSeconds = raw.shutter,
                aperture = raw.aperture,
                focalLength = raw.focalLength,
                libRawVersion = LibRaw.getVersion(),
            )

            raw.setQuality(3)
            raw.setHalfSize(halfSize)
            raw.setCameraWhiteBalance(true)
            raw.setAutoWhiteBalance(false)
            raw.setUseCameraMatrix(LibRaw.USE_CAMERA_MATRIX_DEFAULT)
            raw.setAutoBrightness(false)
            raw.setAutoScale(true)
            raw.setOutputColorSpace(LibRaw.COLORSPACE_SRGB)
            // 16-bit output is the LibRaw precision mode this path is built on; the band reader
            // below takes the same pre-curve samples LibRaw would quantize to 16 bps.
            raw.setOutputBps(16)
            raw.setHighlightMode(0)
            raw.setFbddNoiseReduction(0)
            raw.setCaptureScaleMul(false)

            val processResult = raw.dcrawProcess()
            if (processResult != 0) throw RawDecodeException("显影 RAW", processResult)
            val curve = readDisplayCurve(raw)
            val width = raw.outputWidth
            val height = raw.outputHeight
            require(width > 0 && height > 0) { "LibRaw 没有返回图像尺寸" }
            return LinearRawReader(raw, width, height, curve, info, halfSize)
        } catch (error: RawDecodeException) {
            raw.close()
            throw error
        } catch (error: Throwable) {
            raw.close()
            throw IllegalStateException(
                "LibRaw 无法解码这个文件：${error.message ?: error.javaClass.simpleName}",
                error,
            )
        }
    }

    /**
     * Decodes at [halfSize] and shrinks the linear frame so its longest edge is at most
     * [previewMaxDimension]. The box average happens in linear light, so the preview keeps the
     * 16-bit input precision before any display transfer is applied. Source rows are consumed
     * in bands, so no full-frame 16-bit copy is held next to LibRaw's own image.
     */
    fun decodePreview(
        file: File,
        halfSize: Boolean = true,
        previewMaxDimension: Int = 0,
        shouldContinue: () -> Boolean = { true },
    ): LinearRawImage {
        openLinear(file, halfSize).use { reader ->
            require(reader.width.toLong() * reader.height * 3 <= Int.MAX_VALUE) {
                "RAW 尺寸超出预览上限"
            }
            val longest = maxOf(reader.width, reader.height)
            if (previewMaxDimension <= 0 || longest <= previewMaxDimension) {
                val source = ShortArray(reader.width * reader.height * 3)
                val rowsPerBand = (262_144 / reader.width).coerceIn(16, 256)
                val band = ShortArray(reader.width * rowsPerBand * 3)
                var top = 0
                while (top < reader.height) {
                    if (!shouldContinue()) throw DecodeCancelledException()
                    val rows = minOf(rowsPerBand, reader.height - top)
                    reader.readBand(top, rows, band)
                    band.copyInto(source, top * reader.width * 3, 0, rows * reader.width * 3)
                    top += rows
                }
                return LinearRawImage(
                    reader.width, reader.height, source, reader.displayCurve, reader.info, halfSize,
                )
            }
            val scale = previewMaxDimension.toFloat() / longest
            val targetWidth = (reader.width * scale).toInt().coerceAtLeast(1)
            val targetHeight = (reader.height * scale).toInt().coerceAtLeast(1)
            val preview = boxDownsample(
                reader.width, reader.height, targetWidth, targetHeight, shouldContinue,
            ) { top, rows, destination -> reader.readBand(top, rows, destination) }
            return LinearRawImage(
                targetWidth, targetHeight, preview, reader.displayCurve, reader.info, halfSize,
            )
        }
    }

    /** LibRaw's own display transfer, i.e. the table copy8/copy16 quantize through. */
    private fun readDisplayCurve(raw: LibRaw): ShortArray {
        val buffer = raw.colorCurve ?: throw IllegalStateException("LibRaw 没有返回显示曲线")
        val curve = ShortArray(CurveTableSize)
        buffer.order(ByteOrder.nativeOrder()).asShortBuffer().get(curve)
        require(curve[CurveTableSize - 1].toInt() != 0) { "LibRaw 显示曲线尚未生成" }
        return curve
    }

    /**
     * Linear-light box downsample that reads exactly the source rows each destination row band
     * needs. [MaxBandRows] bounds the band buffer (about 1.2 MB for a 1920 px wide preview).
     */
    internal fun boxDownsample(
        sourceWidth: Int,
        sourceHeight: Int,
        width: Int,
        height: Int,
        shouldContinue: () -> Boolean = { true },
        readBand: (top: Int, rows: Int, destination: ShortArray) -> Unit,
    ): ShortArray {
        val target = ShortArray(width * height * 3)
        val band = ShortArray(sourceWidth * minOf(MaxBandRows, sourceHeight) * 3)
        var firstRow = 0
        while (firstRow < height) {
            if (!shouldContinue()) throw DecodeCancelledException()
            val top = sourceRowStart(firstRow, sourceHeight, height)
            var lastRow = firstRow
            var bottom = sourceRowEnd(firstRow, sourceHeight, height)
            while (lastRow + 1 < height) {
                val nextBottom = sourceRowEnd(lastRow + 1, sourceHeight, height)
                if (nextBottom - top > MaxBandRows) break
                lastRow++
                bottom = nextBottom
            }
            val rows = bottom - top
            val exact = rows * sourceWidth * 3
            val slice = if (exact == band.size) band else ShortArray(exact)
            readBand(top, rows, slice)
            for (y in firstRow..lastRow) {
                val y0 = sourceRowStart(y, sourceHeight, height) - top
                val y1 = sourceRowEnd(y, sourceHeight, height) - top
                for (x in 0 until width) {
                    val x0 = (x.toLong() * sourceWidth / width).toInt()
                    val x1 = (((x + 1).toLong() * sourceWidth + width - 1) / width).toInt()
                        .coerceAtMost(sourceWidth).coerceAtLeast(x0 + 1)
                    var red = 0
                    var green = 0
                    var blue = 0
                    var count = 0
                    for (row in y0 until y1) {
                        var offset = (row * sourceWidth + x0) * 3
                        for (column in x0 until x1) {
                            red += slice[offset].toInt() and 0xffff
                            green += slice[offset + 1].toInt() and 0xffff
                            blue += slice[offset + 2].toInt() and 0xffff
                            offset += 3
                            count++
                        }
                    }
                    val out = (y * width + x) * 3
                    target[out] = ((red + count / 2) / count).toShort()
                    target[out + 1] = ((green + count / 2) / count).toShort()
                    target[out + 2] = ((blue + count / 2) / count).toShort()
                }
            }
            firstRow = lastRow + 1
        }
        return target
    }

    private fun sourceRowStart(row: Int, sourceHeight: Int, height: Int): Int =
        (row.toLong() * sourceHeight / height).toInt()

    private fun sourceRowEnd(row: Int, sourceHeight: Int, height: Int): Int =
        (((row + 1).toLong() * sourceHeight + height - 1) / height).toInt()
            .coerceAtMost(sourceHeight)
            .coerceAtLeast(sourceRowStart(row, sourceHeight, height) + 1)

    private const val MaxBandRows = 96
    private const val CurveTableSize = 65_536
}

class RawDecodeException(stage: String, val resultCode: Int) :
    Exception("${stage}失败（LibRaw $resultCode）${resultHint(resultCode)}")

class DecodeCancelledException : Exception("RAW 解码已取消")

private fun resultHint(code: Int): String = when (code) {
    -2 -> "：文件或格式不受支持"
    -100007 -> "：内存不足"
    -100008 -> "：输入数据损坏"
    -100009 -> "：无法读取文件"
    -100012 -> "：文件过大"
    else -> ""
}
