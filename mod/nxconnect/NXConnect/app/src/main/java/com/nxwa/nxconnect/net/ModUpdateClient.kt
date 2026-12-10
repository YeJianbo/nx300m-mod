// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.net

import java.io.File
import java.io.InputStream
import java.net.HttpURLConnection
import java.net.URL
import java.security.MessageDigest
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.withContext

/**
 * Reads releases for LOCAL_REDACTED/nx300m-mod and caches upgrade packages on the
 * phone. Downloads use the system default network, which is reachable while
 * the phone still has internet; the camera hotspot is only used for camera
 * requests, so the package can also be fetched before joining it.
 *
 * Nothing here talks to the camera or writes to a card.
 */
class ModUpdateClient(
    private val apiBase: String = DEFAULT_API,
    private val owner: String = DEFAULT_OWNER,
    private val repo: String = DEFAULT_REPO,
) {
    data class Download(val file: File, val sha256: String, val cached: Boolean)

    suspend fun listReleases(): List<ModRelease.Release> = withContext(Dispatchers.IO) {
        val body = fetchText("$apiBase/repos/$owner/$repo/releases?per_page=30", MAX_JSON_BYTES)
        ModRelease.parseReleases(body)
    }

    /** SHA-256 values for one release. Empty when it publishes no checksum file. */
    suspend fun checksums(release: ModRelease.Release): Map<String, String> = withContext(Dispatchers.IO) {
        val asset = release.checksumAsset() ?: return@withContext emptyMap()
        ModRelease.parseSums(fetchText(asset.downloadUrl, MAX_SUMS_BYTES))
    }

    /**
     * Downloads an upgrade asset and verifies its SHA-256 before publishing it
     * into the cache. A package without a published checksum is refused rather
     * than trusted by file name.
     */
    suspend fun download(
        release: ModRelease.Release,
        asset: ModRelease.Asset,
        cacheDir: File,
        onProgress: (Long, Long) -> Unit = { _, _ -> },
    ): Download = withContext(Dispatchers.IO) {
        val sums = checksums(release)
        val expected = asset.sha256 ?: sums[asset.name]
            ?: throw NxException("发布没有提供 ${asset.name} 的 SHA-256 校验值，已拒绝下载")
        val directory = File(cacheDir, "releases").apply { mkdirs() }
        val target = File(directory, "$expected-${safeName(asset.name)}")
        if (target.isFile && sha256(target) == expected) {
            return@withContext Download(target, expected, cached = true)
        }
        target.delete()
        val part = File(directory, "${target.name}.part")
        part.delete()
        try {
            val connection = open(asset.downloadUrl)
            try {
                val length = connection.contentLengthLong
                if (length > MAX_ASSET_BYTES) throw NxException("升级包超出支持大小")
                val digest = MessageDigest.getInstance("SHA-256")
                var total = 0L
                connection.inputStream.use { input ->
                    part.outputStream().use { output ->
                        val buffer = ByteArray(64 * 1024)
                        while (true) {
                            val count = input.read(buffer)
                            if (count < 0) break
                            total += count
                            if (total > MAX_ASSET_BYTES) throw NxException("升级包超出支持大小")
                            digest.update(buffer, 0, count)
                            output.write(buffer, 0, count)
                            onProgress(total, if (length > 0) length else -1L)
                        }
                    }
                }
                if (asset.size != null && total != asset.size) {
                    throw NxException("下载大小与发布信息不一致（${total}/${asset.size} 字节）")
                }
                val actual = digest.digest().joinToString("") { "%02x".format(it.toInt() and 0xff) }
                if (actual != expected) throw NxException("下载校验失败：SHA-256 不匹配")
            } finally {
                connection.disconnect()
            }
            if (!part.renameTo(target)) throw NxException("无法缓存已校验的升级包")
            Download(target, expected, cached = false)
        } catch (error: Throwable) {
            part.delete()
            throw error
        }
    }

    private fun open(url: String): HttpURLConnection {
        val connection = URL(url).openConnection() as HttpURLConnection
        connection.connectTimeout = 20_000
        connection.readTimeout = 30_000
        connection.instanceFollowRedirects = true
        connection.setRequestProperty("User-Agent", "NXConnect")
        val code = connection.responseCode
        if (code !in 200..299) {
            connection.disconnect()
            throw NxException("GitHub 返回 HTTP $code")
        }
        return connection
    }

    private fun fetchText(url: String, limit: Long): String {
        val connection = open(url)
        try {
            return connection.inputStream.use { input -> input.readLimited(limit).toString(Charsets.UTF_8) }
        } finally {
            connection.disconnect()
        }
    }

    private fun InputStream.readLimited(limit: Long): ByteArray {
        val bytes = java.io.ByteArrayOutputStream()
        val buffer = ByteArray(32 * 1024)
        var total = 0L
        while (true) {
            val count = read(buffer)
            if (count < 0) break
            total += count
            if (total > limit) throw NxException("响应超出支持大小")
            bytes.write(buffer, 0, count)
        }
        return bytes.toByteArray()
    }

    private fun sha256(file: File): String {
        val digest = MessageDigest.getInstance("SHA-256")
        file.inputStream().use { input ->
            val buffer = ByteArray(64 * 1024)
            while (true) {
                val count = input.read(buffer)
                if (count < 0) break
                digest.update(buffer, 0, count)
            }
        }
        return digest.digest().joinToString("") { "%02x".format(it.toInt() and 0xff) }
    }

    private fun safeName(name: String): String = name.replace(Regex("[^A-Za-z0-9._-]"), "_").take(80)

    companion object {
        const val DEFAULT_OWNER = "LOCAL_REDACTED"
        const val DEFAULT_REPO = "nx300m-mod"
        const val DEFAULT_API = "https://api.github.com"
        private const val MAX_JSON_BYTES = 4L * 1024 * 1024
        private const val MAX_SUMS_BYTES = 256L * 1024
        private const val MAX_ASSET_BYTES = 256L * 1024 * 1024
    }
}
