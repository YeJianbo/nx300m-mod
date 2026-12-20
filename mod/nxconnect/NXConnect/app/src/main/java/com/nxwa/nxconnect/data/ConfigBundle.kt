// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.data

import java.io.File
import java.io.InputStream
import java.io.OutputStream
import java.security.MessageDigest
import java.util.Locale
import java.util.zip.ZipEntry
import java.util.zip.ZipInputStream
import java.util.zip.ZipOutputStream

/** 配置包无效。消息直接面向用户。 */
class ConfigBundleException(message: String) : Exception(message)

/**
 * T07 整卡配置包（schema 1）：版本化打包卡上 nx300m-mod 的用户配置。
 *
 * 内容限定为白名单路径：looks.txt / looks-cycle.txt（排序）、lenses.txt（镜头列表）、
 * looks/<id>/ 下的母带与生成表、.state 下的收藏、分组、八项调整预设、按键绑定与选择状态。
 * 连接密钥（remote-auth / hotspot / telnet 等）一律不在白名单内，编解码两端都拒绝。
 *
 * 本类是纯 JVM 代码（只依赖 MiniJson 与 CardLutFormat），不碰 Android 类，可离线夹具验证。
 */
object ConfigBundle {
    const val SCHEMA = 1
    const val KIND = "nx300m-config"
    const val MANIFEST = "manifest.json"
    const val MODULE_PREFIX = "nx300m-mod/"

    const val MAX_FILES = 4096
    const val MAX_TOTAL_BYTES = 512L * 1024 * 1024
    const val MAX_MANIFEST_BYTES = 256L * 1024
    const val BASE_LOOK_ID = "nx300m-adjust-base"

    data class EntryMeta(val path: String, val sha256: String, val size: Long)

    data class Bundle(
        val createdAt: String?,
        val appVersion: String?,
        val files: Map<String, EntryMeta>,
    ) {
        val totalBytes: Long get() = files.values.sumOf(EntryMeta::size)
    }

    /** 待写入包内的一个文件：清单先行登记摘要，内容随后流式写入。 */
    class PlannedFile(
        val path: String,
        val sha256: String,
        val size: Long,
        val open: () -> InputStream,
    )

    enum class FileStatus { NEW, SAME, CHANGED }

    data class FileConflict(val path: String, val status: FileStatus, val size: Long)

    data class Preview(
        val conflicts: List<FileConflict>,
        val newLooks: List<String>,
        val changedLooks: List<String>,
        val removedFromCatalog: List<String>,
        val droppedFavorites: Int,
        val catalogCount: Int,
    ) {
        val newCount: Int get() = conflicts.count { it.status == FileStatus.NEW }
        val changedCount: Int get() = conflicts.count { it.status == FileStatus.CHANGED }
        val sameCount: Int get() = conflicts.count { it.status == FileStatus.SAME }
        val writeBytes: Long get() = conflicts.filter { it.status != FileStatus.SAME }.sumOf(FileConflict::size)
        val hasChanges: Boolean get() = newCount + changedCount > 0
    }

    private val hex64 = Regex("[0-9a-f]{64}")
    private val lookId = Regex("[A-Za-z0-9_-]{1,63}")
    private val tuneKey = Regex("[a-z0-9_-]{1,63}")
    private val segmentChars = Regex("[A-Za-z0-9._-]+")
    private val groupIdPattern = Regex("group-[0-9a-f]{12}")

    private val lookFiles = setOf(
        "source.cube", "table.d4lut", "table-stock3d.d4lut", "look.json", "blend.json", "reference.jpg",
    )
    private val lookSourceFiles = setOf("a.cube", "b.cube")
    private val topFiles = setOf("looks.txt", "looks-cycle.txt", "lenses.txt")
    private val stateFiles = setOf(
        "lut-favorites", "lut-favorites.0", "lut-favorites.1",
        "lut-groups.json", "lut-groups.txt",
        "lut-choice", "lut-choice.0", "lut-choice.1", "lut-selection",
        "lut-category", "lut-hud-layout", "lut-hud-theme", "lut-preview", "lut-fps",
        "lens-choice", "wifi-key-bind",
        "panel-key-short", "panel-key-long", "panel-key-double",
        "panel-key-fn-long", "panel-key-menu-long",
        "panel-key-rec-short", "panel-key-rec-double", "panel-key-rec-long",
    )
    private val secretMarkers = listOf(
        "remote-auth", "hotspot-", "telnet", "password", "seed", ".lock",
    )

    /** 按键绑定动作词，与相机端 shortcut_actions.h 的固定集合一致。 */
    val keyActions = setOf(
        "none", "lut", "menu", "settings", "connection",
        "cycle", "lut-off", "preview", "mode",
    )

    /** REC 键绑定动作词，与相机端 rec_key.h 的固定集合一致（独立于面板键集合）。 */
    val recKeyActions = setOf(
        "stock", "none", "preview", "raw-jpeg", "record", "af-on",
        "af-centre", "af-center", "mf-zoom")

    private val recKeyFiles = listOf("panel-key-rec-short", "panel-key-rec-double", "panel-key-rec-long")

    fun isAllowedPath(path: String): Boolean = allowedPathError(path) == null

    fun allowedPathError(path: String): String? {
        if (path.isEmpty() || path.startsWith("/") || path.contains('\\') || path.contains(':')) {
            return "配置包路径无效：$path"
        }
        val lower = path.lowercase(Locale.ROOT)
        if (secretMarkers.any { it in lower }) return "配置包含有不允许的文件：$path"
        val parts = path.split('/')
        if (parts.any { it.isEmpty() || it == "." || it == ".." || !segmentChars.matches(it) }) {
            return "配置包路径无效：$path"
        }
        if (parts[0] != "nx300m-mod") return "配置包路径不在 nx300m-mod 内：$path"
        return when (parts.size) {
            2 -> if (parts[1] in topFiles) null else "配置包不包含此文件：$path"
            3 -> when {
                parts[1] == ".state" && (parts[2] in stateFiles || stateTuneName(parts[2])) -> null
                else -> "配置包不包含此文件：$path"
            }
            4 -> if (parts[1] == "looks" && lookId.matches(parts[2]) && parts[3] in lookFiles) null
                else "配置包不包含此 LUT 文件：$path"
            5 -> if (parts[1] == "looks" && lookId.matches(parts[2]) && parts[3] == "sources" &&
                parts[4] in lookSourceFiles) null
                else "配置包不包含此 LUT 文件：$path"
            else -> "配置包路径不允许：$path"
        }
    }

    private fun stateTuneName(name: String): Boolean {
        val preset = Regex("lut-preset-([a-z0-9_-]{1,63})\\.[01]").matchEntire(name)
        if (preset != null) return tuneKey.matches(preset.groupValues[1])
        val tune = Regex("lut-tune-([a-z0-9_-]{1,63})").matchEntire(name)
        return tune != null && tuneKey.matches(tune.groupValues[1])
    }

    fun maxFileBytes(path: String): Long = when {
        path.endsWith("/source.cube") || path.endsWith("/reference.jpg") ||
            path.endsWith("/a.cube") || path.endsWith("/b.cube") -> 64L * 1024 * 1024
        path.endsWith(".d4lut") -> 1024L * 1024
        path.contains("/.state/") -> 1024L * 1024
        else -> 4L * 1024 * 1024
    }

    fun sha256(bytes: ByteArray): String =
        MessageDigest.getInstance("SHA-256").digest(bytes).joinToString("") { "%02x".format(it.toInt() and 0xff) }

    fun sha256(stream: InputStream): String {
        val digest = MessageDigest.getInstance("SHA-256")
        val buffer = ByteArray(64 * 1024)
        while (true) {
            val count = stream.read(buffer)
            if (count < 0) break
            digest.update(buffer, 0, count)
        }
        return digest.digest().joinToString("") { "%02x".format(it.toInt() and 0xff) }
    }

    /** 把已登记摘要的文件流式写成配置包 zip：manifest.json 在前，其余条目即卡根相对路径。 */
    fun writeBundle(
        output: OutputStream,
        createdAt: String,
        appVersion: String,
        files: List<PlannedFile>,
        onProgress: (String) -> Unit = {},
    ): Bundle {
        require(files.size in 1..MAX_FILES) { "配置包文件数无效" }
        require(files.map(PlannedFile::path).distinct().size == files.size) { "配置包有重复文件" }
        files.forEach { file ->
            allowedPathError(file.path)?.let { throw ConfigBundleException(it) }
            require(hex64.matches(file.sha256)) { "文件摘要无效：${file.path}" }
            require(file.size in 0..maxFileBytes(file.path)) { "文件超过配置包上限：${file.path}" }
        }
        val total = files.sumOf(PlannedFile::size)
        require(total <= MAX_TOTAL_BYTES) { "配置包超过总大小上限" }
        require(files.any { it.path == MODULE_PREFIX + "looks.txt" }) { "配置包缺少 looks.txt" }
        val manifest = buildString {
            append("{\n")
            append("  \"schema\": ").append(SCHEMA).append(",\n")
            append("  \"kind\": ").append(jsonString(KIND)).append(",\n")
            append("  \"created_at\": ").append(jsonString(createdAt)).append(",\n")
            append("  \"app_version\": ").append(jsonString(appVersion)).append(",\n")
            append("  \"files\": {\n")
            files.forEachIndexed { index, file ->
                append("    ").append(jsonString(file.path)).append(": {\"sha256\": ")
                    .append(jsonString(file.sha256)).append(", \"size\": ").append(file.size).append('}')
                if (index < files.size - 1) append(',')
                append('\n')
            }
            append("  }\n}\n")
        }
        ZipOutputStream(output).use { zip ->
            zip.putNextEntry(ZipEntry(MANIFEST))
            zip.write(manifest.toByteArray(Charsets.UTF_8))
            zip.closeEntry()
            files.forEachIndexed { index, file ->
                onProgress("正在写入 ${index + 1}/${files.size}：${file.path.removePrefix(MODULE_PREFIX)}")
                zip.putNextEntry(ZipEntry(file.path))
                file.open().use { input ->
                    val digest = MessageDigest.getInstance("SHA-256")
                    val buffer = ByteArray(64 * 1024)
                    var written = 0L
                    while (true) {
                        val count = input.read(buffer)
                        if (count < 0) break
                        written += count
                        digest.update(buffer, 0, count)
                        zip.write(buffer, 0, count)
                    }
                    val actual = digest.digest().joinToString("") { "%02x".format(it.toInt() and 0xff) }
                    require(actual == file.sha256 && written == file.size) {
                        "导出时文件发生变化：${file.path}"
                    }
                }
                zip.closeEntry()
            }
        }
        return Bundle(createdAt, appVersion, files.associate { it.path to EntryMeta(it.path, it.sha256, it.size) })
    }

    /**
     * 流式读取配置包到 [stagingDir]（按包内路径落盘），逐项核对清单摘要与大小。
     * 任一项不合格抛 [ConfigBundleException]，调用方删除暂存目录。
     */
    fun readBundle(input: InputStream, stagingDir: File): Bundle {
        stagingDir.mkdirs()
        var manifest: Map<String, Any?>? = null
        val actual = LinkedHashMap<String, EntryMeta>()
        var total = 0L
        ZipInputStream(input).use { zip ->
            while (true) {
                val entry = zip.nextEntry ?: break
                val name = entry.name
                if (name == MANIFEST) {
                    val bytes = zip.readLimited(MAX_MANIFEST_BYTES)
                    manifest = MiniJson.parseObject(bytes.toString(Charsets.UTF_8))
                    continue
                }
                if (entry.isDirectory) continue
                allowedPathError(name)?.let { throw ConfigBundleException(it) }
                if (actual.size >= MAX_FILES) throw ConfigBundleException("配置包文件数超过上限")
                if (name in actual) throw ConfigBundleException("配置包有重复文件：$name")
                val limit = maxFileBytes(name)
                val target = File(stagingDir, name)
                target.parentFile?.mkdirs()
                val digest = MessageDigest.getInstance("SHA-256")
                var size = 0L
                target.outputStream().use { output ->
                    val buffer = ByteArray(64 * 1024)
                    while (true) {
                        val count = zip.read(buffer)
                        if (count < 0) break
                        size += count
                        total += count
                        if (size > limit) throw ConfigBundleException("配置包文件超过上限：$name")
                        if (total > MAX_TOTAL_BYTES) throw ConfigBundleException("配置包超过总大小上限")
                        digest.update(buffer, 0, count)
                        output.write(buffer, 0, count)
                    }
                }
                val hash = digest.digest().joinToString("") { "%02x".format(it.toInt() and 0xff) }
                actual[name] = EntryMeta(name, hash, size)
            }
        }
        val root = manifest ?: throw ConfigBundleException("配置包缺少 manifest.json")
        if (MiniJson.int(root, "schema") != SCHEMA) throw ConfigBundleException("配置包版本不受支持")
        if (MiniJson.str(root, "kind") != KIND) throw ConfigBundleException("这不是 NXConnect 配置包")
        val declared = MiniJson.obj(root["files"]) ?: throw ConfigBundleException("配置包缺少文件清单")
        val files = LinkedHashMap<String, EntryMeta>()
        declared.forEach { (name, value) ->
            allowedPathError(name)?.let { throw ConfigBundleException(it) }
            val record = MiniJson.obj(value) ?: throw ConfigBundleException("配置包清单无效：$name")
            val hash = (MiniJson.str(record, "sha256") ?: "").lowercase()
            if (!hex64.matches(hash)) throw ConfigBundleException("配置包清单摘要无效：$name")
            val size = MiniJson.long(record, "size") ?: throw ConfigBundleException("配置包清单大小无效：$name")
            if (size < 0) throw ConfigBundleException("配置包清单大小无效：$name")
            files[name] = EntryMeta(name, hash, size)
        }
        if (files.keys != actual.keys) {
            val missing = files.keys - actual.keys
            val extra = actual.keys - files.keys
            throw ConfigBundleException(
                buildString {
                    append("配置包内容与清单不一致")
                    if (missing.isNotEmpty()) append("；缺少：").append(missing.take(3).joinToString("、"))
                    if (extra.isNotEmpty()) append("；多出：").append(extra.take(3).joinToString("、"))
                })
        }
        files.values.forEach { meta ->
            val seen = actual.getValue(meta.path)
            if (seen.sha256 != meta.sha256 || seen.size != meta.size) {
                throw ConfigBundleException("配置包校验失败：${meta.path}")
            }
        }
        if (MODULE_PREFIX + "looks.txt" !in files) throw ConfigBundleException("配置包缺少 looks.txt")
        return Bundle(
            MiniJson.str(root, "created_at"),
            MiniJson.str(root, "app_version"),
            files,
        )
    }

    /**
     * 语义校验（不写卡）：目录可解析、分组与收藏引用不悬空、按键动作为固定集合、镜头行格式。
     * [readText] 读取暂存的小文本文件（UTF-8）。
     */
    fun validateSemantics(paths: Set<String>, readText: (String) -> String?) {
        val catalogText = readText(MODULE_PREFIX + "looks.txt")
            ?: throw ConfigBundleException("配置包缺少 looks.txt")
        val rows = try {
            CardLutFormat.parseCatalog(catalogText)
        } catch (error: IllegalArgumentException) {
            throw ConfigBundleException(error.message ?: "looks.txt 无法解析")
        }
        val known = rows.mapTo(HashSet(), CardLutFormat.Row::id)
        rows.forEach { row ->
            val dir = "$MODULE_PREFIX${"looks/" + row.id}/"
            val present = paths.filter { it.startsWith(dir) }
            if (row.id == BASE_LOOK_ID) {
                if (dir + "table-stock3d.d4lut" !in paths && dir + "table.d4lut" !in paths) {
                    throw ConfigBundleException("原图微调缺少基准表，配置包不完整")
                }
            } else if (dir + "source.cube" !in paths && dir + "table.d4lut" !in paths) {
                throw ConfigBundleException("「${row.label}」缺少 LUT 文件，配置包不完整")
            }
        }
        readText("$MODULE_PREFIX${"looks-cycle.txt"}")?.let { cycle ->
            if (cycle.isNotBlank()) {
                val cycleRows = try {
                    CardLutFormat.parseCatalog(cycle)
                } catch (error: IllegalArgumentException) {
                    throw ConfigBundleException(error.message ?: "looks-cycle.txt 无法解析")
                }
                val unknown = cycleRows.map(CardLutFormat.Row::id).filter { it !in known }
                if (unknown.isNotEmpty()) {
                    throw ConfigBundleException("looks-cycle.txt 引用不存在的 LUT：${unknown.take(3).joinToString("、")}")
                }
            }
        }
        readText("$MODULE_PREFIX${".state/lut-groups.json"}")?.let { raw ->
            if (raw.isNotBlank()) validateGroups(raw, known)
        }
        listOf("panel-key-short", "panel-key-long", "panel-key-double", "panel-key-fn-long", "panel-key-menu-long")
            .forEach { name ->
                readText("$MODULE_PREFIX${".state/$name"}")?.let { value ->
                    val token = value.trim()
                    if (token.isNotEmpty() && token !in keyActions) {
                        throw ConfigBundleException("$name 的动作无效：$token")
                    }
                }
            }
        recKeyFiles.forEach { name ->
            readText("$MODULE_PREFIX${".state/$name"}")?.let { value ->
                val token = value.trim()
                if (token.isNotEmpty() && token !in recKeyActions) {
                    throw ConfigBundleException("$name 的动作无效：$token")
                }
            }
        }
        readText(MODULE_PREFIX + "lenses.txt")?.let { raw ->
            raw.lineSequence().filter(String::isNotBlank).forEachIndexed { index, line ->
                val fields = line.split('|')
                if (fields.size != 4 || !lookId.matches(fields[0]) || fields[1].isBlank()) {
                    throw ConfigBundleException("lenses.txt 第 ${index + 1} 行格式无效")
                }
                val min = fields[2].toDoubleOrNull()
                val max = fields[3].toDoubleOrNull()
                if (min == null || max == null || !min.isFinite() || !max.isFinite() ||
                    min <= 0.0 || max < min || max > 10_000.0) {
                    throw ConfigBundleException("lenses.txt 第 ${index + 1} 行焦距无效")
                }
            }
        }
    }

    private fun validateGroups(raw: String, knownLooks: Set<String>) {
        val root = try {
            MiniJson.parseObject(raw)
        } catch (error: Exception) {
            throw ConfigBundleException("lut-groups.json 无法解析")
        }
        if (MiniJson.int(root, "schema") != 1) throw ConfigBundleException("lut-groups.json 版本不受支持")
        val entries = MiniJson.arr(root["groups"]) ?: throw ConfigBundleException("lut-groups.json 缺少分组")
        if (entries.size > 32) throw ConfigBundleException("分类超过相机上限 32 个")
        val groupIds = HashSet<String>()
        val labels = HashSet<String>()
        entries.forEach { item ->
            val obj = MiniJson.obj(item) ?: throw ConfigBundleException("lut-groups.json 分组记录无效")
            val id = MiniJson.str(obj, "id") ?: throw ConfigBundleException("lut-groups.json 分组缺少 ID")
            val label = MiniJson.str(obj, "label") ?: throw ConfigBundleException("lut-groups.json 分组缺少名称")
            if (!groupIdPattern.matches(id)) throw ConfigBundleException("lut-groups.json 分组 ID 无效：$id")
            if (!groupIds.add(id)) throw ConfigBundleException("lut-groups.json 分组 ID 重复：$id")
            if (!labels.add(label.lowercase(Locale.ROOT))) {
                throw ConfigBundleException("lut-groups.json 分类名称重复：$label")
            }
        }
        val members = MiniJson.obj(root["members"]) ?: throw ConfigBundleException("lut-groups.json 缺少成员")
        members.forEach { (lookId, value) ->
            if (lookId !in knownLooks) return@forEach
            MiniJson.stringList(value).forEach { group ->
                if (group !in groupIds) throw ConfigBundleException("lut-groups.json 引用不存在的分类：$group")
            }
        }
    }

    /**
     * 生成冲突预览。[currentSha] 返回卡上现行文件的 SHA-256（缺失返回 null）；
     * 实现方应先比大小、大小相同才算摘要以省去整卡读取。
     */
    fun buildPreview(
        bundle: Bundle,
        currentCatalogIds: List<String>,
        currentSha: (String, Long) -> String?,
        readText: (String) -> String?,
    ): Preview {
        val conflicts = bundle.files.values.map { meta ->
            val current = currentSha(meta.path, meta.size)
            FileConflict(
                meta.path,
                when {
                    current == null -> FileStatus.NEW
                    current == meta.sha256 -> FileStatus.SAME
                    else -> FileStatus.CHANGED
                },
                meta.size,
            )
        }
        val byLook = conflicts
            .filter { it.path.startsWith("$MODULE_PREFIX${"looks/"}") }
            .groupBy { it.path.split('/')[2] }
        val bundleCatalog = CardLutFormat.parseCatalog(
            readText(MODULE_PREFIX + "looks.txt") ?: error("配置包缺少 looks.txt"))
        // 调用方已通过 validateSemantics，此处解析失败直接上抛。
        val bundleIds = bundleCatalog.map(CardLutFormat.Row::id)
        val newLooks = bundleIds.filter { id -> id !in currentCatalogIds }
        val changedLooks = bundleIds.filter { id ->
            id in currentCatalogIds && byLook[id].orEmpty().any { it.status == FileStatus.CHANGED }
        }
        val removed = currentCatalogIds.filter { it !in bundleIds }
        var droppedFavorites = 0
        readText("$MODULE_PREFIX${".state/lut-favorites"}")?.let { raw ->
            val known = bundleIds.toSet()
            droppedFavorites = raw.split(Regex("\\s+")).filter(String::isNotBlank).count { it !in known }
        }
        return Preview(conflicts, newLooks, changedLooks, removed, droppedFavorites, bundleIds.size)
    }

    fun previewText(preview: Preview, cardLabel: String): String = buildString {
        append("目标卡：").append(cardLabel).append('\n')
        append("配置包含 ").append(preview.catalogCount).append(" 款 LUT。")
        if (!preview.hasChanges) {
            append("\n卡上配置与配置包完全相同，无需恢复。")
        } else {
            append("\n将新增 ").append(preview.newCount).append(" 个文件，覆盖 ")
                .append(preview.changedCount).append(" 个文件，其余 ").append(preview.sameCount)
                .append(" 个相同跳过。\n")
            if (preview.newLooks.isNotEmpty()) {
                append("新增 LUT：").append(preview.newLooks.take(8).joinToString("、"))
                if (preview.newLooks.size > 8) append(" 等 ").append(preview.newLooks.size).append(" 款")
                append('\n')
            }
            if (preview.changedLooks.isNotEmpty()) {
                append("将覆盖的 LUT：").append(preview.changedLooks.take(8).joinToString("、"))
                if (preview.changedLooks.size > 8) append(" 等 ").append(preview.changedLooks.size).append(" 款")
                append('\n')
            }
            if (preview.removedFromCatalog.isNotEmpty()) {
                append("卡上以下 LUT 不在配置包目录中，恢复后将从目录移除（文件仍留在卡上）：")
                    .append(preview.removedFromCatalog.take(8).joinToString("、"))
                if (preview.removedFromCatalog.size > 8) append(" 等 ").append(preview.removedFromCatalog.size).append(" 款")
                append('\n')
            }
            if (preview.droppedFavorites > 0) {
                append("收藏中有 ").append(preview.droppedFavorites).append(" 项不在目录中，恢复时将丢弃。\n")
            }
            append("覆盖前会在手机上备份当前文件，失败可回滚。照片不受影响。")
        }
    }

    private fun ZipInputStream.readLimited(limit: Long): ByteArray {
        val output = java.io.ByteArrayOutputStream()
        val buffer = ByteArray(8192)
        var total = 0L
        while (true) {
            val count = read(buffer)
            if (count < 0) break
            total += count
            if (total > limit) throw ConfigBundleException("配置包清单过大")
            output.write(buffer, 0, count)
        }
        return output.toByteArray()
    }

    private fun jsonString(value: String): String = buildString {
        append('"')
        value.forEach { char ->
            when (char) {
                '"' -> append("\\\"")
                '\\' -> append("\\\\")
                '\n' -> append("\\n")
                '\r' -> append("\\r")
                '\t' -> append("\\t")
                else -> if (char < ' ') append("\\u%04x".format(char.code)) else append(char)
            }
        }
        append('"')
    }
}
