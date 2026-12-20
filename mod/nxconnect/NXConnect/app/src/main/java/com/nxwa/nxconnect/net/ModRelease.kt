// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.net

import com.nxwa.nxconnect.data.MiniJson
import java.io.InputStream
import java.security.MessageDigest
import java.util.zip.ZipInputStream

/**
 * GitHub release metadata and upgrade-package inspection.
 *
 * Everything here is read-only: it parses a release listing, a SHA256SUMS
 * file, or a menu-upgrade ZIP and never writes to a card or the camera.
 * Source identity comes from the release's own SHA256SUMS asset; the ZIP
 * manifest's `payload` hashes only prove the package is internally consistent.
 */
object ModRelease {
    data class Asset(
        val name: String,
        val size: Long?,
        val downloadUrl: String,
        /** GitHub's `digest` field ("sha256:<hex>"), when the API provides it. */
        val sha256: String?,
    )

    data class Release(
        val tag: String,
        val name: String,
        val notes: String,
        val publishedAt: String?,
        val prerelease: Boolean,
        val assets: List<Asset>,
    ) {
        fun upgradeAssets(): List<Asset> = assets.filter { asset ->
            val name = asset.name.lowercase()
            name.endsWith(".zip") && !name.contains("windows") && !name.contains("source") &&
                (name.contains("upgrade") || name.contains("menu"))
        }
        fun checksumAsset(): Asset? = assets.firstOrNull { it.name == "SHA256SUMS.txt" }
    }

    data class Package(
        val version: String,
        val schema: Int,
        val requires: Map<String, String>,
        val replaces: Map<String, List<String>>,
        val payload: Map<String, String>,
        val menuSha256: String,
        /** replaces 条目里出现过 JSON null 的文件：卡上可以不存在（基线尚未引入该文件）。 */
        val replacesAllowAbsent: Set<String> = emptySet(),
        /** 清单声明的 runtime_helpers；清单未声明（含显式 null）为 null，与 update_release_card.py 的 .get 语义一致。 */
        val runtimeHelpers: List<String>? = null,
        val model: String? = null,
        val firmware: String? = null,
        /** 负载字节（目标卡上路径 -> 内容），供 OTG 升级写入；检查摘要后保留。 */
        val payloadBytes: Map<String, ByteArray> = emptyMap(),
    ) {
        val summary: String get() = buildString {
            append("升级包版本：$version\n")
            append("匹配的现有文件：${requires.size} 个")
            if (requires.isNotEmpty()) {
                append("（")
                append(requires.keys.take(3).joinToString("、"))
                if (requires.size > 3) append(" 等")
                append("）")
            }
            append("\n")
            append("将替换：${replaces.size} 个\n")
            append("负载文件：${payload.size} 个，逐个 SHA-256 与清单一致\n")
            append("菜单 SHA-256：$menuSha256\n")
            append("这是 SD 卡 MOD 升级包，不是原厂固件。App 尚未写入任何文件。")
        }
    }

    private val hex64 = Regex("[0-9a-f]{64}")
    private val versionText = Regex("[A-Za-z0-9._-]{1,64}")

    fun parseReleases(raw: String): List<Release> {
        val array = MiniJson.arr(MiniJson.parse(raw)) ?: throw NxException("GitHub 返回的不是发布列表")
        return array.mapNotNull { value ->
            val item = MiniJson.obj(value) ?: return@mapNotNull null
            val tag = MiniJson.str(item, "tag_name")?.takeIf { it.isNotBlank() } ?: return@mapNotNull null
            val assets = MiniJson.arr(item["assets"]).orEmpty().mapNotNull { entry ->
                val asset = MiniJson.obj(entry) ?: return@mapNotNull null
                val name = MiniJson.str(asset, "name") ?: return@mapNotNull null
                val url = MiniJson.str(asset, "browser_download_url") ?: return@mapNotNull null
                Asset(name, (asset["size"] as? Number)?.toLong(), url,
                    parseDigest(MiniJson.str(asset, "digest")))
            }
            Release(tag, MiniJson.str(item, "name")?.takeIf { it.isNotBlank() } ?: tag,
                MiniJson.str(item, "body").orEmpty(), MiniJson.str(item, "published_at"),
                item["prerelease"] == true, assets)
        }
    }

    fun parseDigest(value: String?): String? {
        val text = value?.trim()?.lowercase() ?: return null
        val hex = when {
            text.startsWith("sha256:") -> text.removePrefix("sha256:")
            text.startsWith("sha256=") -> text.removePrefix("sha256=")
            else -> text
        }
        return hex.takeIf { hex64.matches(it) }
    }

    /** Parses `sha256sum` output: "<hex>  <name>". Comments and blanks are ignored. */
    fun parseSums(raw: String): Map<String, String> {
        val result = LinkedHashMap<String, String>()
        raw.lineSequence().forEach { line ->
            val trimmed = line.trim()
            if (trimmed.isEmpty() || trimmed.startsWith("#")) return@forEach
            val parts = trimmed.split(Regex("\\s+"), limit = 2)
            if (parts.size != 2) return@forEach
            val hash = parts[0].lowercase()
            if (!hex64.matches(hash)) return@forEach
            val name = parts[1].removePrefix("*").trim()
            if (name.isNotEmpty()) result[name] = hash
        }
        return result
    }

    fun sha256(bytes: ByteArray): String =
        MessageDigest.getInstance("SHA-256").digest(bytes).joinToString("") { "%02x".format(it.toInt() and 0xff) }

    /**
     * Reads a `nx300m-menu-upgrade-*.zip` without extracting it. Rejects
     * traversal, unsupported kinds/schema, missing payloads and any payload
     * whose bytes do not match the manifest hash.
     */
    fun inspectUpgradeZip(input: InputStream): Package {
        var manifest: Map<String, Any?>? = null
        val assets = LinkedHashMap<String, ByteArray>()
        var total = 0L
        ZipInputStream(input).use { zip ->
            while (true) {
                val entry = zip.nextEntry ?: break
                if (assets.size >= 200) throw NxException("升级包条目过多")
                val name = entry.name
                val parts = name.split('/')
                if (name.startsWith("/") || name.contains('\\') ||
                    parts.any { it == ".." || it == "." || it.isEmpty() }) throw NxException("升级包路径无效：$name")
                if (entry.isDirectory) continue
                val data = zip.readBytesLimited(64L * 1024 * 1024 - total)
                total += data.size
                if (name == "manifest.json") {
                    if (data.size > 262144) throw NxException("升级清单过大")
                    manifest = MiniJson.parseObject(data.toString(Charsets.UTF_8))
                } else assets[name] = data
            }
        }
        val root = manifest ?: throw NxException("升级包缺少 manifest.json")
        val schema = MiniJson.int(root, "schema") ?: throw NxException("升级清单缺少 schema")
        if (schema !in 1..2) throw NxException("升级包版本不受支持")
        if (MiniJson.str(root, "kind") != "nx300m-menu-upgrade") throw NxException("不是 NX300M 菜单升级包")
        val version = MiniJson.str(root, "version")?.takeIf { versionText.matches(it) }
            ?: throw NxException("升级包版本无效")
        val menuSha = parseDigest(MiniJson.str(root, "menu_sha256"))
            ?: throw NxException("升级清单缺少菜单摘要")
        val requires = MiniJson.obj(root["requires"])?.entries.orEmpty().associate { (name, value) ->
            val hash = parseDigest(value as? String) ?: throw NxException("基线清单摘要无效：$name")
            validateTarget(name)
            name to hash
        }
        if (requires.isEmpty()) throw NxException("升级清单没有基线文件，无法确认适用版本")
        val replaces = LinkedHashMap<String, List<String>>()
        val allowAbsent = HashSet<String>()
        MiniJson.obj(root["replaces"])?.forEach { (name, value) ->
            validateTarget(name)
            val items = MiniJson.arr(value) ?: throw NxException("替换清单无效：$name")
            val accepted = items.mapNotNull { item ->
                if (item == null) {
                    allowAbsent += name
                    null
                } else {
                    parseDigest(item as? String ?: throw NxException("替换清单摘要无效：$name"))
                        ?: throw NxException("替换清单摘要无效：$name")
                }
            }
            if (accepted.isEmpty() && name !in allowAbsent) throw NxException("替换清单为空：$name")
            replaces[name] = accepted
        }
        val runtimeHelpers: List<String>? = if (!root.containsKey("runtime_helpers")) {
            null
        } else {
            val items = MiniJson.arr(root["runtime_helpers"])
            if (items == null || items.any { it !is String }) emptyList()
            else MiniJson.stringList(root["runtime_helpers"])
        }
        val payload = LinkedHashMap<String, String>()
        val payloadBytes = LinkedHashMap<String, ByteArray>()
        if (schema == 1) {
            val data = assets["payload/nxui.arm"] ?: throw NxException("升级包缺少菜单负载")
            if (sha256(data) != menuSha) throw NxException("菜单负载与清单摘要不一致")
            payload["nx300m-mod/bin/nxui.arm"] = menuSha
            payloadBytes["nx300m-mod/bin/nxui.arm"] = data
        } else {
            MiniJson.obj(root["payload"])?.forEach { (name, value) ->
                validateTarget(name)
                val record = MiniJson.obj(value) ?: throw NxException("负载记录无效：$name")
                val asset = MiniJson.str(record, "asset") ?: throw NxException("负载缺少文件：$name")
                if (!asset.startsWith("payload/") || asset.contains("..")) throw NxException("负载路径无效：$asset")
                val expected = parseDigest(MiniJson.str(record, "sha256"))
                    ?: throw NxException("负载摘要无效：$name")
                val data = assets[asset] ?: throw NxException("升级包缺少负载：$asset")
                if (sha256(data) != expected) throw NxException("负载校验失败：$name")
                payload[name] = expected
                payloadBytes[name] = data
            }
            // 菜单负载按清单声明的 asset 取（发行包为 payload/bin/nxui.arm；
            // schema 1 的扁平 payload/nxui.arm 只在上分支出现）。
            val menu = payloadBytes["nx300m-mod/bin/nxui.arm"]
            if (payload.isEmpty() || menu == null || sha256(menu) != menuSha) {
                throw NxException("升级包菜单负载不完整")
            }
        }
        return Package(
            version, schema, requires, replaces, payload, menuSha,
            allowAbsent, runtimeHelpers,
            MiniJson.str(root, "model"), MiniJson.str(root, "firmware"),
            payloadBytes,
        )
    }

    private fun validateTarget(name: String) {
        if (!name.startsWith("nx300m-mod/") || name.contains('\\') || name.split('/').any { it == ".." || it == "." }) {
            throw NxException("升级清单包含不允许的路径：$name")
        }
    }

    private fun ZipInputStream.readBytesLimited(limit: Long): ByteArray {
        val output = java.io.ByteArrayOutputStream()
        val buffer = ByteArray(64 * 1024)
        var total = 0L
        while (true) {
            val count = read(buffer)
            if (count < 0) break
            total += count
            if (total > limit) throw NxException("升级包超出支持大小")
            output.write(buffer, 0, count)
        }
        return output.toByteArray()
    }
}
