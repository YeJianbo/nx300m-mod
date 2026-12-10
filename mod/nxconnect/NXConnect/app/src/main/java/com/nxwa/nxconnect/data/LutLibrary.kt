// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.data

import android.content.Context
import android.util.AtomicFile
import java.io.BufferedInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.InputStream
import java.io.OutputStream
import java.util.Locale
import java.util.UUID
import java.util.zip.ZipEntry
import java.util.zip.ZipInputStream
import java.util.zip.ZipOutputStream

/** Pure-JVM serialization, sorting, grouping and zip batching for the phone LUT library. */
object LutLibraryCodec {
    enum class SortMode { MANUAL, NAME_ASC, NAME_DESC, GROUP, IMPORTED_DESC, FAVORITE_FIRST }

    data class Group(val id: String, val label: String)

    data class Entry(
        val id: String,
        val label: String,
        val filename: String,
        val grid: Int,
        val importedAt: Long,
        val domainMin: List<Double>,
        val domainMax: List<Double>,
        val groupIds: List<String> = emptyList(),
        val favorite: Boolean = false,
    )

    data class Snapshot(
        val entries: List<Entry>,
        val groups: List<Group> = emptyList(),
    )

    private val entryIdPattern = Regex("user-[a-f0-9-]{36}")
    private val groupIdPattern = Regex("group-[a-f0-9-]{12,36}")
    private const val MAX_ZIP_ENTRIES = 256
    private const val MAX_ENTRY_BYTES = 64L * 1024 * 1024
    private const val MAX_TOTAL_ZIP_BYTES = 128L * 1024 * 1024

    fun validateLabel(label: String): String {
        val name = label.trim()
        require(name.isNotEmpty() && name.length <= 80 && name.none { it.isISOControl() || it == '|' }) {
            "名称须为 1–80 个字符，不能包含换行或竖线"
        }
        return name
    }

    fun validateGroupLabel(label: String): String {
        val name = label.trim()
        require(name.isNotEmpty() && name.length <= 40 && name.none { it.isISOControl() || it == '|' }) {
            "分组名称须为 1–40 个字符，不能包含换行或竖线"
        }
        return name
    }

    fun createGroupId(): String =
        "group-" + UUID.randomUUID().toString().replace("-", "").take(12)

    fun parseIndex(raw: String): Snapshot {
        if (raw.isBlank()) return Snapshot(emptyList(), emptyList())
        val data = MiniJson.parseObject(raw)
        val version = MiniJson.int(data, "version") ?: throw IllegalArgumentException("不支持的 LUT 库版本")
        require(version == 1) { "不支持的 LUT 库版本" }

        val groups = MiniJson.arr(data["groups"]).orEmpty().map { item ->
            val obj = MiniJson.obj(item) ?: throw IllegalArgumentException("LUT 分组条目无效")
            val id = MiniJson.str(obj, "id") ?: throw IllegalArgumentException("LUT 分组缺少 ID")
            require(groupIdPattern.matches(id)) { "LUT 分组 ID 无效" }
            val label = validateGroupLabel(MiniJson.str(obj, "label").orEmpty())
            Group(id, label)
        }
        require(groups.map(Group::id).distinct().size == groups.size) { "LUT 分组 ID 重复" }
        val knownGroups = groups.mapTo(HashSet(), Group::id)

        val rows = MiniJson.arr(data["entries"]) ?: throw IllegalArgumentException("LUT 库缺少 entries")
        val entries = rows.map { item ->
            val row = MiniJson.obj(item) ?: throw IllegalArgumentException("LUT 库条目无效")
            val id = MiniJson.str(row, "id") ?: throw IllegalArgumentException("LUT 库缺少 ID")
            require(entryIdPattern.matches(id)) { "LUT 库条目无效" }
            fun vector(key: String): List<Double> {
                val arr = MiniJson.arr(row[key]) ?: throw IllegalArgumentException("LUT 颜色范围无效")
                require(arr.size == 3) { "LUT 颜色范围无效" }
                return arr.map { v ->
                    (v as? Number)?.toDouble() ?: throw IllegalArgumentException("LUT 颜色范围无效")
                }
            }
            val groupIds = MiniJson.arr(row["groupIds"]).orEmpty()
                .mapNotNull { it as? String }
                .filter { it in knownGroups }
                .distinct()
            Entry(
                id = id,
                label = MiniJson.str(row, "label") ?: throw IllegalArgumentException("LUT 缺少名称"),
                filename = MiniJson.str(row, "filename") ?: throw IllegalArgumentException("LUT 缺少文件名"),
                grid = MiniJson.int(row, "grid") ?: throw IllegalArgumentException("LUT 缺少网格大小"),
                importedAt = (row["importedAt"] as? Number)?.toLong()
                    ?: throw IllegalArgumentException("LUT 缺少导入时间"),
                domainMin = vector("domainMin"),
                domainMax = vector("domainMax"),
                groupIds = groupIds,
                favorite = row["favorite"] as? Boolean ?: false,
            )
        }
        require(entries.map(Entry::id).distinct().size == entries.size) { "LUT 库 ID 重复" }
        return Snapshot(entries, groups)
    }

    fun serializeIndex(snapshot: Snapshot): String = buildString {
        val knownGroups = snapshot.groups.mapTo(HashSet(), Group::id)
        append("{\"version\":1,\"groups\":[")
        snapshot.groups.forEachIndexed { index, group ->
            if (index > 0) append(',')
            append("{\"id\":\"").append(escapeJson(group.id))
                .append("\",\"label\":\"").append(escapeJson(group.label)).append("\"}")
        }
        append("],\"entries\":[")
        snapshot.entries.forEachIndexed { index, entry ->
            if (index > 0) append(',')
            append("{\"id\":\"").append(escapeJson(entry.id)).append('"')
            append(",\"label\":\"").append(escapeJson(entry.label)).append('"')
            append(",\"filename\":\"").append(escapeJson(entry.filename)).append('"')
            append(",\"grid\":").append(entry.grid)
            append(",\"importedAt\":").append(entry.importedAt)
            append(",\"domainMin\":").append(entry.domainMin.joinToString(",", "[", "]"))
            append(",\"domainMax\":").append(entry.domainMax.joinToString(",", "[", "]"))
            append(",\"favorite\":").append(entry.favorite)
            val validGroups = entry.groupIds.filter { it in knownGroups }.distinct()
            append(",\"groupIds\":[").append(validGroups.joinToString(",") { "\"${escapeJson(it)}\"" }).append(']')
            append('}')
        }
        append("]}")
    }

    fun sortEntries(entries: List<Entry>, groups: List<Group>, mode: SortMode): List<Entry> {
        val groupLabelById = groups.associate { it.id to it.label.lowercase(Locale.ROOT) }
        return when (mode) {
            SortMode.MANUAL -> entries
            SortMode.NAME_ASC -> entries.sortedBy { it.label.lowercase(Locale.ROOT) }
            SortMode.NAME_DESC -> entries.sortedByDescending { it.label.lowercase(Locale.ROOT) }
            SortMode.IMPORTED_DESC -> entries.sortedByDescending { it.importedAt }
            SortMode.FAVORITE_FIRST -> entries.sortedWith(
                compareByDescending<Entry> { it.favorite }
                    .thenBy { it.label.lowercase(Locale.ROOT) }
            )
            SortMode.GROUP -> entries.sortedWith(
                compareBy<Entry> { entry ->
                    val firstGroup = entry.groupIds.firstNotNullOfOrNull { groupLabelById[it] }
                    if (firstGroup == null) 1 else 0
                }.thenBy { entry ->
                    entry.groupIds.firstNotNullOfOrNull { groupLabelById[it] }.orEmpty()
                }.thenBy { it.label.lowercase(Locale.ROOT) }
            )
        }
    }

    fun createGroup(snapshot: Snapshot, label: String): Pair<Snapshot, Group> {
        val normalized = validateGroupLabel(label)
        require(snapshot.groups.none { it.label.equals(normalized, ignoreCase = true) }) { "已有同名分组" }
        require(snapshot.groups.size < 32) { "手机 LUT 库最多支持 32 个分组" }
        val group = Group(createGroupId(), normalized)
        return snapshot.copy(groups = snapshot.groups + group) to group
    }

    fun renameGroup(snapshot: Snapshot, groupId: String, label: String): Snapshot {
        val normalized = validateGroupLabel(label)
        require(snapshot.groups.any { it.id == groupId }) { "分组已不存在" }
        require(snapshot.groups.none { it.id != groupId && it.label.equals(normalized, ignoreCase = true) }) {
            "已有同名分组"
        }
        return snapshot.copy(groups = snapshot.groups.map {
            if (it.id == groupId) it.copy(label = normalized) else it
        })
    }

    fun deleteGroup(snapshot: Snapshot, groupId: String): Snapshot {
        require(snapshot.groups.any { it.id == groupId }) { "分组已不存在" }
        val remainingGroups = snapshot.groups.filterNot { it.id == groupId }
        val updatedEntries = snapshot.entries.map { entry ->
            if (groupId in entry.groupIds) entry.copy(groupIds = entry.groupIds - groupId) else entry
        }
        return Snapshot(updatedEntries, remainingGroups)
    }

    fun assignGroups(snapshot: Snapshot, entryIds: Set<String>, groupIds: Set<String>): Snapshot {
        require(entryIds.isNotEmpty()) { "请先选择 LUT" }
        val knownEntries = snapshot.entries.mapTo(HashSet(), Entry::id)
        require(entryIds.all { it in knownEntries }) { "所选 LUT 已不存在" }
        val knownGroups = snapshot.groups.mapTo(HashSet(), Group::id)
        require(groupIds.all { it in knownGroups }) { "所选分组已不存在" }
        val ordered = snapshot.groups.map(Group::id).filter { it in groupIds }
        return snapshot.copy(entries = snapshot.entries.map { entry ->
            if (entry.id in entryIds) entry.copy(groupIds = ordered) else entry
        })
    }

    fun moveEntriesToGroup(snapshot: Snapshot, entryIds: Set<String>, targetGroupId: String?): Snapshot {
        require(entryIds.isNotEmpty()) { "请先选择 LUT" }
        val knownEntries = snapshot.entries.mapTo(HashSet(), Entry::id)
        require(entryIds.all { it in knownEntries }) { "所选 LUT 已不存在" }
        if (targetGroupId != null) {
            require(snapshot.groups.any { it.id == targetGroupId }) { "目标分组不存在" }
        }
        val groupIds = if (targetGroupId == null) emptyList() else listOf(targetGroupId)
        return snapshot.copy(entries = snapshot.entries.map { entry ->
            if (entry.id in entryIds) entry.copy(groupIds = groupIds) else entry
        })
    }

    fun setFavorites(snapshot: Snapshot, entryIds: Set<String>, favorite: Boolean): Snapshot {
        require(entryIds.isNotEmpty()) { "请先选择 LUT" }
        val knownEntries = snapshot.entries.mapTo(HashSet(), Entry::id)
        require(entryIds.all { it in knownEntries }) { "所选 LUT 已不存在" }
        return snapshot.copy(entries = snapshot.entries.map { entry ->
            if (entry.id in entryIds) entry.copy(favorite = favorite) else entry
        })
    }

    fun reorderEntries(snapshot: Snapshot, orderedIds: List<String>): Snapshot {
        require(orderedIds.distinct().size == orderedIds.size) { "排序列表存在重复 ID" }
        val byId = snapshot.entries.associateBy(Entry::id)
        require(orderedIds.size == snapshot.entries.size && orderedIds.all { it in byId }) {
            "LUT 列表已变化，请刷新"
        }
        return snapshot.copy(entries = orderedIds.map { byId.getValue(it) })
    }

    fun extractCubeEntriesFromZip(
        zipStream: InputStream,
        maxEntries: Int = MAX_ZIP_ENTRIES,
        maxEntryBytes: Long = MAX_ENTRY_BYTES,
    ): List<Pair<String, ByteArray>> {
        val result = mutableListOf<Pair<String, ByteArray>>()
        var totalBytes = 0L
        ZipInputStream(BufferedInputStream(zipStream)).use { zip ->
            val buffer = ByteArray(64 * 1024)
            while (true) {
                val entry = zip.nextEntry ?: break
                try {
                    if (entry.isDirectory) continue
                    val rawPath = entry.name.replace('\\', '/')
                    if (rawPath.startsWith("/") || rawPath.contains("..") || rawPath.startsWith("__MACOSX/")) {
                        continue
                    }
                    val baseName = rawPath.substringAfterLast('/')
                    if (baseName.isBlank() || baseName.startsWith(".") || !baseName.lowercase(Locale.ROOT).endsWith(".cube")) {
                        continue
                    }
                    require(result.size < maxEntries) { "ZIP 压缩包内最多包含 $maxEntries 个 .cube 文件" }
                    val out = ByteArrayOutputStream()
                    var entrySize = 0L
                    while (true) {
                        val read = zip.read(buffer)
                        if (read < 0) break
                        entrySize += read
                        totalBytes += read
                        require(entrySize <= maxEntryBytes) { "$baseName 超过单个文件大小上限" }
                        require(totalBytes <= MAX_TOTAL_ZIP_BYTES) { "ZIP 解压总大小超过 128 MB 上限" }
                        out.write(buffer, 0, read)
                    }
                    result += baseName to out.toByteArray()
                } finally {
                    zip.closeEntry()
                }
            }
        }
        require(result.isNotEmpty()) { "压缩包中没有找到有效的 .cube 文件" }
        return result
    }

    data class StagedCube(val name: String, val file: File)

    /** Validates and stages every cube before [onValidated] is allowed to mutate the library. */
    fun <T> withValidatedCubeEntriesFromZip(
        zipStream: InputStream,
        tempDirectory: File,
        maxEntries: Int = MAX_ZIP_ENTRIES,
        maxEntryBytes: Long = MAX_ENTRY_BYTES,
        onValidated: (List<StagedCube>) -> T,
    ): T {
        require(tempDirectory.isDirectory || tempDirectory.mkdirs()) { "无法创建 LUT ZIP 临时目录" }
        val staging = File(tempDirectory, "nx-lut-zip-${UUID.randomUUID()}")
        check(staging.mkdir()) { "无法创建 LUT ZIP 暂存目录" }
        try {
            var totalBytes = 0L
            val cubes = mutableListOf<StagedCube>()
            ZipInputStream(BufferedInputStream(zipStream)).use { zip ->
                val buffer = ByteArray(64 * 1024)
                while (true) {
                    val entry = zip.nextEntry ?: break
                    try {
                        if (entry.isDirectory) continue
                        val rawPath = entry.name.replace('\\', '/')
                        if (rawPath.startsWith("/") || rawPath.contains("..") || rawPath.startsWith("__MACOSX/")) {
                            continue
                        }
                        val baseName = rawPath.substringAfterLast('/')
                        if (baseName.isBlank() || baseName.startsWith(".") || !baseName.lowercase(Locale.ROOT).endsWith(".cube")) {
                            continue
                        }
                        require(cubes.size < maxEntries) { "ZIP 压缩包内最多包含 $maxEntries 个 .cube 文件" }
                        val stagedFile = File(staging, "cube-${cubes.size}.tmp")
                        var entrySize = 0L
                        stagedFile.outputStream().use { output ->
                            while (true) {
                                val read = zip.read(buffer)
                                if (read < 0) break
                                entrySize += read
                                totalBytes += read
                                require(entrySize <= maxEntryBytes) { "$baseName 超过单个文件大小上限" }
                                require(totalBytes <= MAX_TOTAL_ZIP_BYTES) { "ZIP 解压总大小超过 128 MB 上限" }
                                output.write(buffer, 0, read)
                            }
                        }
                        cubes += StagedCube(baseName, stagedFile)
                    } finally {
                        zip.closeEntry()
                    }
                }
            }
            require(cubes.isNotEmpty()) { "压缩包中没有找到有效的 .cube 文件" }
            return onValidated(cubes)
        } finally {
            staging.deleteRecursively()
        }
    }

    fun writeCubeZip(items: List<Pair<String, ByteArray>>, output: OutputStream) {
        require(items.isNotEmpty()) { "没有可导出的 LUT" }
        val usedNames = HashSet<String>()
        ZipOutputStream(output).use { zip ->
            for ((rawName, bytes) in items) {
                val safeBase = sanitizeFilename(rawName.removeSuffix(".cube").removeSuffix(".CUBE")).ifEmpty { "LUT" }
                var candidate = "$safeBase.cube"
                var index = 2
                while (!usedNames.add(candidate.lowercase(Locale.ROOT))) {
                    candidate = "$safeBase ($index).cube"
                    index++
                }
                zip.putNextEntry(ZipEntry(candidate))
                zip.write(bytes)
                zip.closeEntry()
            }
        }
    }

    fun sanitizeFilename(name: String): String =
        name.replace(Regex("[\\\\/:*?\"<>|\\p{Cntrl}]"), "_").trim().take(80)

    private fun escapeJson(value: String): String = buildString {
        value.forEach { c ->
            when (c) {
                '"' -> append("\\\"")
                '\\' -> append("\\\\")
                '\n' -> append("\\n")
                '\r' -> append("\\r")
                '\t' -> append("\\t")
                else -> if (c.code < 0x20) append(String.format(Locale.ROOT, "\\u%04x", c.code)) else append(c)
            }
        }
    }
}

/** Phone-local masters, groups, favorites and display order. A local entry is never a camera installation. */
class LutLibrary(context: Context) {
    private data class CachedBlendInput(
        val size: Long,
        val modified: Long,
        val input: CardLutLibrary.BlendInput,
    )
    private val cacheDirectory = context.cacheDir
    private val directory = File(context.filesDir, "lut-library").apply { mkdirs() }
    private val index = AtomicFile(File(directory, "index.json"))
    private val blendInputCache = object : LinkedHashMap<String, CachedBlendInput>(4, 0.75f, true) {
        override fun removeEldestEntry(eldest: MutableMap.MutableEntry<String, CachedBlendInput>?): Boolean {
            return size > 2
        }
    }

    @Synchronized fun snapshot(): LutLibraryCodec.Snapshot {
        if (!index.baseFile.exists() && !File(directory, "index.json.bak").exists()) {
            return LutLibraryCodec.Snapshot(emptyList(), emptyList())
        }
        val raw = index.openRead().bufferedReader(Charsets.UTF_8).use { it.readText() }
        return LutLibraryCodec.parseIndex(raw)
    }

    @Synchronized fun list(): List<LutLibraryCodec.Entry> = snapshot().entries

    @Synchronized fun groups(): List<LutLibraryCodec.Group> = snapshot().groups

    @Synchronized fun import(input: InputStream, filename: String): LutLibraryCodec.Entry {
        val current = snapshot()
        require(current.entries.size < 256) { "手机 LUT 库最多保存 256 项，请先删除不需要的项目" }
        val id = "user-" + UUID.randomUUID().toString()
        val target = File(directory, "$id.cube")
        try {
            input.use { incoming ->
                target.outputStream().use { outgoing ->
                    val buffer = ByteArray(65536)
                    var total = 0L
                    while (true) {
                        val count = incoming.read(buffer)
                        if (count < 0) break
                        total += count
                        require(total <= 64L * 1024 * 1024) { "LUT 文件不能超过 64 MB" }
                        outgoing.write(buffer, 0, count)
                    }
                    outgoing.fd.sync()
                }
            }
            val info = target.reader(Charsets.UTF_8).use(CubeLut::inspect)
            val label = (info.title?.takeIf { it.isNotBlank() } ?: filename.substringBeforeLast('.', filename))
                .replace(Regex("[\\p{Cntrl}|]"), " ").trim().take(80).ifEmpty { "未命名 LUT" }
            val entry = LutLibraryCodec.Entry(id, label, filename, info.grid, System.currentTimeMillis(), info.domainMin, info.domainMax)
            saveSnapshot(current.copy(entries = current.entries + entry))
            return entry
        } catch (error: Throwable) {
            target.delete()
            throw error
        }
    }

    @Synchronized fun importZip(input: InputStream): Pair<List<LutLibraryCodec.Entry>, List<String>> {
        val imported = mutableListOf<LutLibraryCodec.Entry>()
        val failures = mutableListOf<String>()
        return LutLibraryCodec.withValidatedCubeEntriesFromZip(input, cacheDirectory) { cubes ->
            for (cube in cubes) {
                try {
                    imported += import(cube.file.inputStream(), cube.name)
                } catch (error: Throwable) {
                    failures += "${cube.name}：${error.message ?: "导入失败"}"
                }
            }
            imported to failures
        }
    }

    @Synchronized fun rename(id: String, label: String) {
        val name = LutLibraryCodec.validateLabel(label)
        val current = snapshot()
        require(current.entries.any { it.id == id }) { "LUT 已不存在" }
        saveSnapshot(current.copy(entries = current.entries.map { if (it.id == id) it.copy(label = name) else it }))
        blendInputCache.remove(id)
    }

    @Synchronized fun delete(id: String) {
        deleteMany(setOf(id))
    }

    @Synchronized fun deleteMany(ids: Set<String>) {
        if (ids.isEmpty()) return
        val current = snapshot()
        val existing = current.entries.mapTo(HashSet(), LutLibraryCodec.Entry::id)
        require(ids.all { it in existing }) { "部分 LUT 已不存在" }
        saveSnapshot(current.copy(entries = current.entries.filterNot { it.id in ids }))
        ids.forEach { id ->
            File(directory, "$id.cube").delete()
            blendInputCache.remove(id)
        }
    }

    @Synchronized fun move(id: String, direction: Int) {
        val current = snapshot()
        val entries = current.entries.toMutableList()
        val from = entries.indexOfFirst { it.id == id }
        require(from >= 0 && direction in listOf(-1, 1)) { "LUT 已不存在" }
        val to = (from + direction).coerceIn(0, entries.lastIndex)
        if (from != to) {
            val item = entries.removeAt(from)
            entries.add(to, item)
            saveSnapshot(current.copy(entries = entries))
        }
    }

    @Synchronized fun sort(byName: Boolean) {
        sortBy(if (byName) LutLibraryCodec.SortMode.NAME_ASC else LutLibraryCodec.SortMode.IMPORTED_DESC)
    }

    @Synchronized fun sortBy(mode: LutLibraryCodec.SortMode): List<LutLibraryCodec.Entry> {
        val current = snapshot()
        val sorted = LutLibraryCodec.sortEntries(current.entries, current.groups, mode)
        saveSnapshot(current.copy(entries = sorted))
        return sorted
    }

    @Synchronized fun reorder(orderedIds: List<String>) {
        val current = snapshot()
        saveSnapshot(LutLibraryCodec.reorderEntries(current, orderedIds))
    }

    @Synchronized fun setFavorites(ids: Set<String>, favorite: Boolean) {
        val current = snapshot()
        saveSnapshot(LutLibraryCodec.setFavorites(current, ids, favorite))
    }

    @Synchronized fun createGroup(label: String): LutLibraryCodec.Group {
        val current = snapshot()
        val (next, created) = LutLibraryCodec.createGroup(current, label)
        saveSnapshot(next)
        return created
    }

    @Synchronized fun renameGroup(groupId: String, label: String) {
        val current = snapshot()
        saveSnapshot(LutLibraryCodec.renameGroup(current, groupId, label))
    }

    @Synchronized fun deleteGroup(groupId: String) {
        val current = snapshot()
        saveSnapshot(LutLibraryCodec.deleteGroup(current, groupId))
    }

    @Synchronized fun assignGroups(ids: Set<String>, groupIds: Set<String>) {
        val current = snapshot()
        saveSnapshot(LutLibraryCodec.assignGroups(current, ids, groupIds))
    }

    @Synchronized fun moveToGroup(ids: Set<String>, groupId: String?) {
        val current = snapshot()
        saveSnapshot(LutLibraryCodec.moveEntriesToGroup(current, ids, groupId))
    }

    @Synchronized fun exportZip(ids: List<String>, output: OutputStream): Int {
        val entriesById = list().associateBy(LutLibraryCodec.Entry::id)
        val targets = if (ids.isEmpty()) list() else ids.mapNotNull { entriesById[it] }
        require(targets.isNotEmpty()) { "没有可导出的手机 LUT" }
        val payload = targets.map { entry ->
            val file = File(directory, "${entry.id}.cube")
            check(file.isFile) { "${entry.label} 原文件已丢失，请重新导入" }
            entry.label to file.readBytes()
        }
        LutLibraryCodec.writeCubeZip(payload, output)
        return payload.size
    }

    @Synchronized fun source(id: String): File {
        require(list().any { it.id == id }) { "LUT 已不存在" }
        return File(directory, "$id.cube").also { check(it.isFile) { "LUT 原文件已丢失，请重新导入" } }
    }

    @Synchronized fun blendSources(): List<LutLibraryCodec.Entry> = list().filter { entry ->
        (0..2).all { kotlin.math.abs(entry.domainMin[it]) <= 1e-6 } &&
            (0..2).all { kotlin.math.abs(entry.domainMax[it] - 1.0) <= 1e-6 } &&
            File(directory, "${entry.id}.cube").isFile
    }

    @Synchronized fun preparedBlendInput(id: String): CardLutLibrary.BlendInput {
        val entry = list().firstOrNull { it.id == id } ?: error("手机 LUT 已不存在")
        val file = File(directory, "${entry.id}.cube")
        check(file.isFile) { "LUT 原文件已丢失，请重新导入" }
        val cached = blendInputCache[id]
        if (cached != null && cached.size == file.length() && cached.modified == file.lastModified()) {
            return cached.input
        }
        val snapshot = file.readBytes()
        require(snapshot.size <= 64 * 1024 * 1024) { "LUT 文件不能超过 64 MB" }
        val data = snapshot.inputStream().reader(Charsets.UTF_8).use(CubeLut::read)
        CubeLut.requireCanonical(data)
        return CardLutLibrary.BlendInput("phone:" + entry.id, entry.label, data, snapshot).also { input ->
            blendInputCache[id] = CachedBlendInput(file.length(), file.lastModified(), input)
        }
    }

    private fun saveSnapshot(snapshot: LutLibraryCodec.Snapshot) {
        val data = LutLibraryCodec.serializeIndex(snapshot).toByteArray(Charsets.UTF_8)
        val stream = index.startWrite()
        try { stream.write(data); index.finishWrite(stream) }
        catch (error: Throwable) { index.failWrite(stream); throw error }
    }
}
