// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.data

import android.content.ContentResolver
import android.content.Context
import android.net.Uri
import android.os.Build
import android.os.Environment
import android.os.StatFs
import android.os.storage.StorageManager
import android.provider.DocumentsContract
import android.webkit.MimeTypeMap
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.InputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.security.MessageDigest
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.UUID
import java.util.concurrent.ConcurrentHashMap

/** Pure-JVM sorting helper for camera & SD-card LUT catalogues. */
object CardLutOrderHelper {
    enum class CardSortMode { NAME_ASC, NAME_DESC, GROUP, FAVORITE_FIRST }

    data class SortCandidate(
        val id: String,
        val label: String,
        val favorite: Boolean = false,
        val groupLabels: List<String> = emptyList(),
    )

    fun sortLookIds(
        candidates: List<SortCandidate>,
        protectedId: String?,
        mode: CardSortMode,
    ): List<String> {
        val protected = candidates.filter { it.id == protectedId }
        val rest = candidates.filterNot { it.id == protectedId }
        val sortedRest = when (mode) {
            CardSortMode.NAME_ASC -> rest.sortedBy { it.label.lowercase(Locale.ROOT) }
            CardSortMode.NAME_DESC -> rest.sortedByDescending { it.label.lowercase(Locale.ROOT) }
            CardSortMode.FAVORITE_FIRST -> rest.sortedWith(
                compareByDescending<SortCandidate> { it.favorite }
                    .thenBy { it.label.lowercase(Locale.ROOT) }
            )
            CardSortMode.GROUP -> rest.sortedWith(
                compareBy<SortCandidate> { candidate ->
                    if (candidate.groupLabels.isEmpty()) 1 else 0
                }.thenBy { candidate ->
                    candidate.groupLabels.firstOrNull()?.lowercase(Locale.ROOT).orEmpty()
                }.thenBy { it.label.lowercase(Locale.ROOT) }
            )
        }
        return (protected + sortedRest).map(SortCandidate::id)
    }
}

/** Direct, permission-scoped access to nx300m-mod on a removable SD card. */
class CardLutLibrary private constructor(
    private val context: Context,
    val treeUri: Uri,
) {
    data class Look(
        val id: String,
        val label: String,
        val directoryPresent: Boolean,
        val groups: List<CardLutFormat.Group>,
        val favorite: Boolean,
        val isBlend: Boolean,
    )

    data class Snapshot(
        val rootLabel: String,
        val looks: List<Look>,
        val groups: List<CardLutFormat.Group>,
        val favorites: Set<String>,
        val protectedId: String,
    ) {
        fun count(groupId: String) = looks.count { look -> look.groups.any { it.id == groupId } }
    }

    data class ImportResult(val id: String, val label: String, val grid: Int)

    data class BlendSource(val id: String, val label: String, val grid: Int)

    data class BlendResult(val id: String, val label: String, val grid: Int)

    data class BlendInput(
        val id: String,
        val label: String,
        val data: CubeLut.Data,
        val snapshot: ByteArray,
    )

    private data class BuiltBlend(
        val cube: ByteArray,
        val direct: ByteArray,
        val composed: ByteArray,
        val metadata: org.json.JSONObject,
        val recipe: org.json.JSONObject,
        val sourceA: ByteArray,
        val sourceB: ByteArray,
        val reference: ByteArray?,
    )

    private val resolver: ContentResolver = context.contentResolver
    private val selectedUri: Uri
    private val selectedName: String
    private val moduleUri: Uri
    private val moduleName: String
    private val looksUri: Uri
    private val looksTxtUri: Uri
    private val stateUri: Uri
    private val backups = File(context.filesDir, "card-lut-backups").apply { mkdirs() }
    private val childrenCache = ConcurrentHashMap<String, List<Doc>>()

    private data class Doc(val id: String, val name: String, val mime: String, val size: Long?)

    private data class Originals(
        val catalog: ByteArray,
        val favorites: ByteArray?,
        val groupsJson: ByteArray?,
        val groupsCamera: ByteArray?,
    )

    init {
        val treeId = DocumentsContract.getTreeDocumentId(treeUri)
        selectedUri = DocumentsContract.buildDocumentUriUsingTree(treeUri, treeId)
        selectedName = document(selectedUri).name
        val direct = selectedName == MODULE
        moduleUri = if (direct) selectedUri else
            child(selectedUri, MODULE, DocumentsContract.Document.MIME_TYPE_DIR)
                ?: error("所选目录中没有 $MODULE。请选择 SD 卡根目录或 $MODULE 文件夹")
        moduleName = document(moduleUri).name
        looksUri = child(moduleUri, "looks", DocumentsContract.Document.MIME_TYPE_DIR)
            ?: error("$moduleName 缺少 looks 文件夹")
        looksTxtUri = child(moduleUri, "looks.txt", "text/plain")
            ?: error("$moduleName 缺少 looks.txt")
        stateUri = child(moduleUri, ".state", DocumentsContract.Document.MIME_TYPE_DIR)
            ?: createDirectory(moduleUri, ".state")
    }

    fun refresh(): Snapshot {
        // SAF also changes from another app instance or desktop, so refresh must bypass prior listings.
        childrenCache.clear()
        val rows = CardLutFormat.parseCatalog(readText(looksTxtUri, MAX_TEXT_BYTES))
        val favorites = CardLutFormat.parseFavorites(readTextOrNull(stateFileOrNull("lut-favorites")), rows)
        val groups = CardLutFormat.parseGroups(readTextOrNull(stateFileOrNull("lut-groups.json")), rows)
        val dirs = children(looksUri).filter { it.mime == DocumentsContract.Document.MIME_TYPE_DIR }
            .mapTo(HashSet(), Doc::name)
        val byId = groups.groups.associateBy(CardLutFormat.Group::id)
        val looks = rows.map { row ->
            Look(row.id, row.label, row.id in dirs,
                groups.members[row.id].orEmpty().mapNotNull(byId::get), row.id in favorites,
                row.id.startsWith("blend-"))
        }
        return Snapshot(moduleName, looks, groups.groups, favorites, BASE_ID)
    }

    fun exportMaster(id: String, target: Uri) {
        val (_, bytes) = exportMasterBytes(id)
        resolver.openOutputStream(target, "wt")?.use { output -> output.write(bytes) }
            ?: error("无法写入所选位置")
    }

    fun exportMasterBytes(id: String): Pair<String, ByteArray> {
        CardLutFormat.validateLookId(id)
        require(id != BASE_ID) { "基础 LUT 不支持导出" }
        val rows = CardLutFormat.parseCatalog(readText(looksTxtUri, MAX_TEXT_BYTES))
        val label = rows.firstOrNull { it.id == id }?.label ?: id
        val directory = requiredLookDirectory(id)
        val source = child(directory, "source.cube", "text/plain")
            ?: error("此 LUT 没有保留 source.cube；可导出生成表或重新导入原始 .cube")
        return label to readBytes(source, MAX_CUBE_BYTES)
    }

    fun exportMasterZip(
        ids: List<String>,
        target: Uri,
        onProgress: (String) -> Unit = {},
    ): Int {
        val snapshot = refresh()
        val requested = if (ids.isEmpty()) snapshot.looks.map(Look::id) else ids
        val candidates = requested.filter { it != BASE_ID }.distinct()
        require(candidates.isNotEmpty()) { "没有可导出的 LUT（基础 LUT 不包含在导出中）" }
        val payload = mutableListOf<Pair<String, ByteArray>>()
        candidates.forEachIndexed { index, id ->
            val look = snapshot.looks.firstOrNull { it.id == id } ?: return@forEachIndexed
            onProgress("正在读取 ${index + 1}/${candidates.size}：${look.label}")
            val directory = child(looksUri, id, DocumentsContract.Document.MIME_TYPE_DIR) ?: return@forEachIndexed
            val source = child(directory, "source.cube", "text/plain") ?: return@forEachIndexed
            payload += look.label to readBytes(source, MAX_CUBE_BYTES)
        }
        require(payload.isNotEmpty()) { "所选 LUT 均没有保留 source.cube，无法打包导出" }
        onProgress("正在写入 .zip (${payload.size} 项)")
        resolver.openOutputStream(target, "wt")?.use { output ->
            LutLibraryCodec.writeCubeZip(payload, output)
        } ?: error("无法写入所选位置")
        return payload.size
    }

    fun importZip(input: InputStream, onProgress: (String) -> Unit = {}): Pair<List<ImportResult>, List<String>> {
        onProgress("正在解压 .zip")
        val results = mutableListOf<ImportResult>()
        val failures = mutableListOf<String>()
        return LutLibraryCodec.withValidatedCubeEntriesFromZip(input, context.cacheDir) { cubes ->
            cubes.forEachIndexed { index, cube ->
                try {
                    results += importCube(cube.file.inputStream(), cube.name) { phase ->
                        onProgress("正在导入 ${index + 1}/${cubes.size}：${cube.name} · $phase")
                    }
                } catch (error: Throwable) {
                    failures += "${cube.name}：${error.message ?: "导入失败"}"
                }
            }
            results to failures
        }
    }

    fun sortLooks(mode: CardLutOrderHelper.CardSortMode): Snapshot {
        val snapshot = refresh()
        val orderedIds = CardLutOrderHelper.sortLookIds(
            candidates = snapshot.looks.map { look ->
                CardLutOrderHelper.SortCandidate(
                    id = look.id,
                    label = look.label,
                    favorite = look.favorite,
                    groupLabels = look.groups.map(CardLutFormat.Group::label),
                )
            },
            protectedId = snapshot.protectedId,
            mode = mode,
        )
        return reorderLooks(orderedIds)
    }

    fun blendSources(): List<BlendSource> {
        val rows = CardLutFormat.parseCatalog(readText(looksTxtUri, MAX_TEXT_BYTES))
        return rows.mapNotNull { row ->
            val directory = child(looksUri, row.id, DocumentsContract.Document.MIME_TYPE_DIR) ?: return@mapNotNull null
            val source = child(directory, "source.cube", "text/plain") ?: return@mapNotNull null
            val metadata = child(directory, "look.json", "application/json")?.let { uri ->
                runCatching { org.json.JSONObject(readText(uri, MAX_TEXT_BYTES)) }.getOrNull()
            } ?: return@mapNotNull null
            if (metadata.optString("source_kind") == "blend-linear-srgb") return@mapNotNull null
            if (metadata.optString("input_space") != "srgb" ||
                metadata.optString("output_space") != "srgb") return@mapNotNull null
            BlendSource(row.id, row.label, metadata.optInt("source_grid", 0))
        }
    }

    fun createBlend(sourceA: String?, sourceB: String?, amountB: Double, label: String,
                    referenceImage: ByteArray? = null,
                    onProgress: (String) -> Unit = {}): BlendResult {
        onProgress("读取 A/B 源 LUT")
        val a = loadBlendSource(sourceA)
        val b = loadBlendSource(sourceB)
        return createBlendFromInputs(a, b, amountB, label, referenceImage, onProgress)
    }

    fun createBlendFromInputs(a: BlendInput, b: BlendInput, amountB: Double, label: String,
                              referenceImage: ByteArray? = null,
                              onProgress: (String) -> Unit = {}): BlendResult {
        val rows = CardLutFormat.parseCatalog(readText(looksTxtUri, MAX_TEXT_BYTES))
        require(rows.size < 256) { "相机目录已达 256 项上限" }
        val normalized = CardLutFormat.validateLookLabel(label)
        val id = "blend-" + UUID.randomUUID().toString().replace("-", "").take(16)
        val built = buildBlend(id, normalized, a, b, amountB, referenceImage, onProgress)
        val oldCatalog = readBytes(looksTxtUri, MAX_TEXT_BYTES)
        val oldGroupsJson = readBytesOrNull(stateFileOrNull("lut-groups.json"))
        val oldGroupsCamera = readBytesOrNull(stateFileOrNull("lut-groups.txt"))
        backupText("blend", "looks.txt", oldCatalog)
        val directory = createDirectory(looksUri, id)
        try {
            writeBlendPackage(directory, built, onProgress)
            val next = rows + CardLutFormat.Row(id, normalized,
                listOf(id, normalized, "0", "0", "0", "0", "0", "0", "0"))
            onProgress("更新并回读 looks.txt")
            writeVerified(looksTxtUri, CardLutFormat.catalogText(next).toByteArray(Charsets.UTF_8))
            var groups = CardLutFormat.parseGroups(readTextOrNull(stateFileOrNull("lut-groups.json")), rows)
            val selfMade = groups.groups.firstOrNull { it.label == "自制" }
                ?: CardLutFormat.Group(CardLutFormat.createGroupId(), "自制").also { created ->
                    require(groups.groups.size < 32) { "相机端最多支持 32 个自定义分类" }
                    groups = groups.copy(groups = groups.groups + created)
                    writeGroups(groups, "lut-blend-group-create")
                }
            val members = LinkedHashMap(groups.members).also { it[id] = listOf(selfMade.id) }
            writeGroups(groups.copy(members = members), "lut-blend-group-assign")
        } catch (error: Throwable) {
            restore(looksTxtUri, oldCatalog)
            val groupsJson = child(stateUri, "lut-groups.json", "application/json")
            val groupsCamera = child(stateUri, "lut-groups.txt", "text/plain")
            if (oldGroupsJson == null) {
                groupsJson?.let { runCatching { DocumentsContract.deleteDocument(resolver, it) } }
            } else if (groupsJson != null) writeVerified(groupsJson, oldGroupsJson)
            if (oldGroupsCamera == null) {
                groupsCamera?.let { runCatching { DocumentsContract.deleteDocument(resolver, it) } }
            } else if (groupsCamera != null) writeVerified(groupsCamera, oldGroupsCamera)
            try { DocumentsContract.deleteDocument(resolver, directory) } catch (_: Exception) { }
            invalidate(looksUri)
            throw error
        }
        invalidate(looksUri)
        refresh()
        return BlendResult(id, normalized, CubeLut.BLEND_GRID)
    }

    fun updateBlend(id: String, amountB: Double, label: String,
                    referenceImage: ByteArray? = null,
                    onProgress: (String) -> Unit = {}): BlendResult {
        val normalized = CardLutFormat.validateLookLabel(label)
        val directory = requiredLookDirectory(id)
        val recipeFile = child(directory, "blend.json", "application/json")
            ?: error("该 LUT 没有可编辑的混合配方")
        val recipe = org.json.JSONObject(readText(recipeFile, MAX_TEXT_BYTES))
        val previousMetadata = child(directory, "look.json", "application/json")?.let { uri ->
            org.json.JSONObject(readText(uri, MAX_TEXT_BYTES))
        }
        require(recipe.optString("algorithm") == CubeLut.BLEND_ALGORITHM) { "混合算法版本不受支持" }
        val sources = child(directory, "sources", DocumentsContract.Document.MIME_TYPE_DIR)
            ?: error("混合配方缺少源快照")
        val aFile = child(sources, "a.cube", "text/plain") ?: error("缺少 A 源快照")
        val bFile = child(sources, "b.cube", "text/plain") ?: error("缺少 B 源快照")
        val aBytes = readBytes(aFile, MAX_CUBE_BYTES)
        val bBytes = readBytes(bFile, MAX_CUBE_BYTES)
        val aId = recipe.getJSONObject("a").optString("id", "__original__")
        val bId = recipe.getJSONObject("b").optString("id", "__original__")
        val a = BlendInput(aId, recipe.getJSONObject("a").optString("label", "A"),
            aBytes.inputStream().reader(Charsets.UTF_8).use(CubeLut::read), aBytes)
        val b = BlendInput(bId, recipe.getJSONObject("b").optString("label", "B"),
            bBytes.inputStream().reader(Charsets.UTF_8).use(CubeLut::read), bBytes)
        val built = buildBlend(id, normalized, a, b, amountB, referenceImage, onProgress)
        previousMetadata?.optString("created_at")?.takeIf { it.isNotBlank() }?.let {
            built.metadata.put("created_at", it)
        }
        built.metadata.put("updated_at", SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss", Locale.ROOT).format(Date()))
        val rows = CardLutFormat.parseCatalog(readText(looksTxtUri, MAX_TEXT_BYTES))
        val index = rows.indexOfFirst { it.id == id }
        require(index >= 0) { "混合风格已不在 LUT 目录中" }
        val oldCatalog = readBytes(looksTxtUri, MAX_TEXT_BYTES)
        val old = mutableMapOf<String, ByteArray?>()
        for (name in listOf("source.cube", "table.d4lut", "table-stock3d.d4lut", "look.json", "blend.json", "reference.jpg")) {
            old[name] = child(directory, name, "")?.let { readBytesOrNull(it) }
        }
        backupText("blend-edit", "looks.txt", oldCatalog)
        val backup = newBackup("blend-edit-$id")
        copyDocument(directory, File(backup, id))
        try {
            onProgress("替换并回读混合成品")
            writeNew(directory, "source.cube", built.cube)
            writeNew(directory, "table.d4lut", built.direct)
            writeNew(directory, "table-stock3d.d4lut", built.composed)
            writeNew(directory, "blend.json", (built.recipe.toString(2) + "\n").toByteArray(Charsets.UTF_8))
            writeNew(directory, "look.json", (built.metadata.toString(2) + "\n").toByteArray(Charsets.UTF_8))
            built.reference?.let { writeNew(directory, "reference.jpg", it) }
            val nextRows = rows.toMutableList().also { it[index] = it[index].withLabel(normalized) }
            writeVerified(looksTxtUri, CardLutFormat.catalogText(nextRows).toByteArray(Charsets.UTF_8))
        } catch (error: Throwable) {
            restore(looksTxtUri, oldCatalog)
            for ((name, data) in old) {
                if (data != null) {
                    val uri = child(directory, name, "") ?: createFile(directory, name, "application/octet-stream")
                    writeVerified(uri, data)
                }
            }
            throw error
        }
        return BlendResult(id, normalized, CubeLut.BLEND_GRID).also { refresh() }
    }

    fun blendRecipe(id: String): org.json.JSONObject {
        val directory = requiredLookDirectory(id)
        val recipe = child(directory, "blend.json", "application/json")
            ?: error("该 LUT 没有可编辑的混合配方")
        return org.json.JSONObject(readText(recipe, MAX_TEXT_BYTES))
    }

    fun blendInputs(sourceA: String?, sourceB: String?): Pair<CubeLut.Data, CubeLut.Data> {
        val a = loadBlendSource(sourceA)
        val b = loadBlendSource(sourceB)
        return Pair(CubeLut.resample(a.data), CubeLut.resample(b.data))
    }

    fun snapshotBlendInputs(id: String): Pair<BlendInput, BlendInput> {
        val directory = requiredLookDirectory(id)
        val recipe = blendRecipe(id)
        val sources = child(directory, "sources", DocumentsContract.Document.MIME_TYPE_DIR)
            ?: error("混合配方缺少源快照")
        val aFile = child(sources, "a.cube", "text/plain") ?: error("缺少 A 源快照")
        val bFile = child(sources, "b.cube", "text/plain") ?: error("缺少 B 源快照")
        val aBytes = readBytes(aFile, MAX_CUBE_BYTES)
        val bBytes = readBytes(bFile, MAX_CUBE_BYTES)
        val a = BlendInput(recipe.getJSONObject("a").optString("id", "original"),
            recipe.getJSONObject("a").optString("label", "A"),
            aBytes.inputStream().reader(Charsets.UTF_8).use(CubeLut::read), aBytes)
        val b = BlendInput(recipe.getJSONObject("b").optString("id", "original"),
            recipe.getJSONObject("b").optString("label", "B"),
            bBytes.inputStream().reader(Charsets.UTF_8).use(CubeLut::read), bBytes)
        return Pair(a, b)
    }

    fun setFavorites(ids: Set<String>, favorite: Boolean): Snapshot {
        val rows = CardLutFormat.parseCatalog(readText(looksTxtUri, MAX_TEXT_BYTES))
        val known = rows.mapTo(HashSet(), CardLutFormat.Row::id)
        require(ids.isNotEmpty() && ids.all { it in known }) { "所选 LUT 已发生变化，请刷新" }
        val previous = CardLutFormat.parseFavorites(readTextOrNull(stateFileOrNull("lut-favorites")), rows).toMutableSet()
        if (favorite) previous += ids else previous -= ids
        val text = CardLutFormat.favoriteText(previous, rows)
        val old = readBytesOrNull(stateFileOrNull("lut-favorites"))
        backupText("favorite", "lut-favorites", old)
        writeVerified(stateFile("lut-favorites", create = true), text.toByteArray(Charsets.UTF_8))
        val actual = CardLutFormat.parseFavorites(readTextOrNull(stateFileOrNull("lut-favorites")), rows)
        if (ids.any { (it in actual) != favorite }) {
            restoreOptional(stateFile("lut-favorites"), old)
            error("收藏写入后回读不一致")
        }
        return refresh()
    }

    fun assignGroups(ids: Set<String>, groupIds: Set<String>): Snapshot {
        val rows = CardLutFormat.parseCatalog(readText(looksTxtUri, MAX_TEXT_BYTES))
        val state = CardLutFormat.parseGroups(readTextOrNull(stateFileOrNull("lut-groups.json")), rows)
        val knownLooks = rows.mapTo(HashSet(), CardLutFormat.Row::id)
        val knownGroups = state.groups.mapTo(HashSet(), CardLutFormat.Group::id)
        require(ids.isNotEmpty() && ids.all { it in knownLooks }) { "所选 LUT 已发生变化，请刷新" }
        require(groupIds.all { it in knownGroups }) { "所选分类已发生变化，请刷新" }
        val members = LinkedHashMap(state.members)
        ids.forEach { id ->
            val ordered = state.groups.map(CardLutFormat.Group::id).filter { it in groupIds }
            if (ordered.isEmpty()) members.remove(id) else members[id] = ordered
        }
        writeGroups(state.copy(members = members), "lut-group-assign")
        return refresh()
    }

    fun createGroup(label: String): Snapshot {
        val rows = CardLutFormat.parseCatalog(readText(looksTxtUri, MAX_TEXT_BYTES))
        val state = CardLutFormat.parseGroups(readTextOrNull(stateFileOrNull("lut-groups.json")), rows)
        val normalized = CardLutFormat.validateGroupLabel(label)
        require(state.groups.none { it.label.equals(normalized, ignoreCase = true) }) { "已有同名分类" }
        require(state.groups.size < 32) { "相机端最多支持 32 个自定义分类" }
        writeGroups(state.copy(groups = state.groups + CardLutFormat.Group(CardLutFormat.createGroupId(), normalized)),
            "lut-group-create")
        return refresh()
    }

    fun renameGroup(groupId: String, label: String): Snapshot {
        val rows = CardLutFormat.parseCatalog(readText(looksTxtUri, MAX_TEXT_BYTES))
        val state = CardLutFormat.parseGroups(readTextOrNull(stateFileOrNull("lut-groups.json")), rows)
        val normalized = CardLutFormat.validateGroupLabel(label)
        require(state.groups.any { it.id == groupId }) { "分类已不存在，请刷新" }
        require(state.groups.none { it.id != groupId && it.label.equals(normalized, ignoreCase = true) }) { "已有同名分类" }
        writeGroups(state.copy(groups = state.groups.map {
            if (it.id == groupId) it.copy(label = normalized) else it
        }), "lut-group-rename")
        return refresh()
    }

    fun deleteGroup(groupId: String): Snapshot {
        val rows = CardLutFormat.parseCatalog(readText(looksTxtUri, MAX_TEXT_BYTES))
        val state = CardLutFormat.parseGroups(readTextOrNull(stateFileOrNull("lut-groups.json")), rows)
        require(state.groups.any { it.id == groupId }) { "分类已不存在，请刷新" }
        val members = LinkedHashMap<String, List<String>>()
        state.members.forEach { (id, selected) ->
            val remaining = selected - groupId
            if (remaining.isNotEmpty()) members[id] = remaining
        }
        writeGroups(state.copy(groups = state.groups.filterNot { it.id == groupId }, members = members),
            "lut-group-delete")
        return refresh()
    }

    fun renameLook(id: String, label: String): Snapshot {
        require(id != BASE_ID) { "原图微调是相机基准项，不能删除或改名" }
        val normalized = CardLutFormat.validateLookLabel(label)
        val rows = CardLutFormat.parseCatalog(readText(looksTxtUri, MAX_TEXT_BYTES))
        val index = rows.indexOfFirst { it.id == id }
        require(index >= 0) { "LUT 已不存在，请刷新" }
        val directory = requiredLookDirectory(id)
        val metadataUri = child(directory, "look.json", "application/json")
        val oldCatalog = readBytes(looksTxtUri, MAX_TEXT_BYTES)
        val oldMetadata = metadataUri?.let { readBytesOrNull(it) }
        backupText("rename", "looks.txt", oldCatalog)
        val nextRows = rows.toMutableList().also { it[index] = it[index].withLabel(normalized) }
        try {
            if (metadataUri != null && oldMetadata != null) {
                val root = org.json.JSONObject(String(oldMetadata, Charsets.UTF_8)).put("label", normalized)
                writeVerified(metadataUri, (root.toString(2) + "\n").toByteArray(Charsets.UTF_8))
            }
            writeVerified(looksTxtUri, CardLutFormat.catalogText(nextRows).toByteArray(Charsets.UTF_8))
        } catch (error: Throwable) {
            restore(metadataUri, oldMetadata)
            restore(looksTxtUri, oldCatalog)
            throw error
        }
        return refresh()
    }

    /**
     * Persists the camera's real catalogue order in looks.txt, which is what
     * the menu, the engine and the Custom-key cycle all read first.
     *
     * looks-cycle.txt is a separate curated subset: lut-cycle.sh prefers it
     * only while no favourites exist. It is reordered with the same relative
     * order but keeps its exact membership, so cycling does not gain or lose
     * looks. Either both writes land or the previous bytes are restored.
     */
    fun reorderLooks(orderedIds: List<String>): Snapshot {
        val rows = CardLutFormat.parseCatalog(readText(looksTxtUri, MAX_TEXT_BYTES))
        val nextRows = CardLutFormat.reorderRows(rows, orderedIds)
        val oldCatalog = readBytes(looksTxtUri, MAX_TEXT_BYTES)
        val nextCatalog = CardLutFormat.catalogText(nextRows).toByteArray(Charsets.UTF_8)
        if (nextCatalog.contentEquals(oldCatalog)) return refresh()
        val cycleUri = child(moduleUri, CYCLE_FILE, "text/plain")
        val oldCycle = cycleUri?.let { readBytesOrNull(it) }
        val cycleRows = oldCycle?.toString(Charsets.UTF_8)
            ?.let { runCatching { CardLutFormat.parseCatalog(it) }.getOrNull() }
        require(oldCycle == null || cycleRows != null) {
            "卡上的 looks-cycle.txt 无法解析；未修改任何文件"
        }
        val nextCycle = cycleRows?.let { cycle ->
            CardLutFormat.catalogText(
                CardLutFormat.reorderCycle(cycle, orderedIds)).toByteArray(Charsets.UTF_8)
        }
        backupText("reorder", "looks.txt", oldCatalog)
        if (cycleUri != null) backupText("reorder", CYCLE_FILE, oldCycle)
        try {
            writeVerified(looksTxtUri, nextCatalog)
            if (cycleUri != null && nextCycle != null) writeVerified(cycleUri, nextCycle)
            val actual = CardLutFormat.parseCatalog(readText(looksTxtUri, MAX_TEXT_BYTES))
            check(actual.map(CardLutFormat.Row::id) == orderedIds) { "排序写入后回读不一致" }
        } catch (error: Throwable) {
            restore(looksTxtUri, oldCatalog)
            if (cycleUri != null) restore(cycleUri, oldCycle)
            throw error
        }
        invalidate(moduleUri)
        return refresh()
    }

    /** Copies the complete look directory to app-private backup before unlinking it. */
    fun deleteLook(id: String): Snapshot {
        require(id != BASE_ID) { "原图微调是相机基准项，不能删除或改名" }
        val rows = CardLutFormat.parseCatalog(readText(looksTxtUri, MAX_TEXT_BYTES))
        require(rows.any { it.id == id }) { "LUT 已不存在，请刷新" }
        val lookDir = requiredLookDirectory(id)
        val favorites = CardLutFormat.parseFavorites(readTextOrNull(stateFileOrNull("lut-favorites")), rows) - id
        val groups = CardLutFormat.parseGroups(readTextOrNull(stateFileOrNull("lut-groups.json")), rows)
        val members = LinkedHashMap(groups.members).also { it.remove(id) }
        val nextRows = rows.filterNot { it.id == id }
        val old = originals()
        val backup = newBackup("delete-$id")
        copyDocument(lookDir, File(backup, id))
        try {
            writeVerified(looksTxtUri, CardLutFormat.catalogText(nextRows).toByteArray(Charsets.UTF_8))
            writeVerified(stateFile("lut-favorites", create = true),
                CardLutFormat.favoriteText(favorites, nextRows).toByteArray(Charsets.UTF_8))
            writeGroupsRaw(groups.copy(members = members))
        } catch (error: Throwable) {
            restoreOriginals(old)
            throw error
        }
        try { DocumentsContract.deleteDocument(resolver, lookDir) }
        catch (_: Exception) {
            try { DocumentsContract.renameDocument(resolver, lookDir, ".removed-$id-${stamp()}") }
            catch (_: Exception) { /* The row is gone; the private backup remains authoritative. */ }
        }
        invalidate(looksUri)
        val actual = CardLutFormat.parseCatalog(readText(looksTxtUri, MAX_TEXT_BYTES))
        check(actual.none { it.id == id }) { "删除后目录回读仍有此 LUT" }
        return refresh()
    }

    fun importCube(input: InputStream, filename: String, onProgress: (String) -> Unit = {}): ImportResult {
        val rows = CardLutFormat.parseCatalog(readText(looksTxtUri, MAX_TEXT_BYTES))
        require(rows.size < 256) { "相机目录已达 256 项上限" }
        val temp = File.createTempFile("nx-lut-", ".cube", context.cacheDir)
        try {
            onProgress("读取 .cube")
            input.use { incoming -> temp.outputStream().use { outgoing ->
                val buffer = ByteArray(64 * 1024)
                var total = 0L
                while (true) {
                    val count = incoming.read(buffer)
                    if (count < 0) break
                    total += count
                    require(total <= MAX_CUBE_BYTES) { "LUT 文件不能超过 64 MB" }
                    outgoing.write(buffer, 0, count)
                }
            } }
            onProgress("解析 .cube 格点")
            val data = temp.reader(Charsets.UTF_8).use(CubeLut::read)
            onProgress("已解析 ${data.grid}×${data.grid}×${data.grid} 格点")
            val label = CardLutFormat.validateLookLabel(
                data.title?.takeIf(String::isNotBlank)?.trim()
                    ?: filename.substringBeforeLast('.', filename).ifBlank { "导入 LUT" })
            onProgress("检查原厂 9×9×9 基准表")
            val baseline = child(requiredLookDirectory(BASE_ID), "table-stock3d.d4lut", "application/octet-stream")
                ?: error("卡内缺少原厂 3D 基准表，不能生成可用的 Still 组合表")
            val stock = readBytes(baseline, 4380)
            validateD4(stock, "原厂 3D 基准表")
            onProgress("转换直接表和原厂组合表")
            val direct = CubeLut.compileD4(data)
            val composed = CubeLut.compileD4(data, stock)
            val source = temp.readBytes()
            val id = "import-" + UUID.randomUUID().toString().replace("-", "").take(16)
            backupText("import", "looks.txt", readBytes(looksTxtUri, MAX_TEXT_BYTES))
            val directory = createDirectory(looksUri, id)
            try {
                onProgress("写入并回读 source.cube")
                writeNew(directory, "source.cube", source)
                onProgress("写入并回读直接 9×9×9 表")
                writeNew(directory, "table.d4lut", direct)
                onProgress("写入并回读原厂组合表")
                writeNew(directory, "table-stock3d.d4lut", composed)
                val metadata = org.json.JSONObject()
                    .put("id", id).put("label", label).put("source_kind", "user-cube")
                    .put("input_space", "srgb").put("output_space", "srgb")
                    .put("master", "source.cube").put("native_table", "table.d4lut")
                    .put("native_format", org.json.JSONObject()
                        .put("grid", 9).put("channels", 3).put("bits", 10).put("bytes", 4380))
                    .put("calibration", org.json.JSONObject().put("camera", "NX300M").put("status", "unmeasured"))
                    .put("runtime_status", "compiled-not-loaded")
                    .put("native_stock_3d_table", "table-stock3d.d4lut")
                    .put("compiler", org.json.JSONObject().put("method", "trilinear-lattice")
                        .put("source_grid", data.grid)
                        .put("tables", org.json.JSONObject()
                            .put("table.d4lut", sha256(direct))
                            .put("table-stock3d.d4lut", sha256(composed))))
                onProgress("写入并回读元数据")
                writeNew(directory, "look.json", (metadata.toString(2) + "\n").toByteArray(Charsets.UTF_8))
                val next = rows + CardLutFormat.Row(id, label, listOf(id, label, "0", "0", "0", "0", "0", "0", "0"))
                onProgress("更新并回读 looks.txt")
                writeVerified(looksTxtUri, CardLutFormat.catalogText(next).toByteArray(Charsets.UTF_8))
            } catch (error: Throwable) {
                try { DocumentsContract.deleteDocument(resolver, directory) } catch (_: Exception) { }
                invalidate(looksUri)
                throw error
            }
            invalidate(looksUri)
            return ImportResult(id, label, data.grid)
        } finally {
            temp.delete()
        }
    }

    fun preparedBlendInput(id: String?): BlendInput = loadBlendSource(id)

    private fun loadBlendSource(id: String?): BlendInput {
        if (id.isNullOrBlank() || id == "__original__") {
            val identity = CubeLut.identity(title = "原图")
            return BlendInput("__original__", "原图", identity, cubeBytes(identity))
        }
        val rows = CardLutFormat.parseCatalog(readText(looksTxtUri, MAX_TEXT_BYTES))
        val row = rows.firstOrNull { it.id == id } ?: error("混合源已不存在，请刷新")
        val directory = requiredLookDirectory(id)
        val source = child(directory, "source.cube", "text/plain")
            ?: error("“${row.label}”没有保留 source.cube，不能参与混合")
        val metadata = child(directory, "look.json", "application/json")?.let { uri ->
            org.json.JSONObject(readText(uri, MAX_TEXT_BYTES))
        } ?: error("“${row.label}”缺少元数据")
        require(metadata.optString("source_kind") != "blend-linear-srgb") {
            "首版不允许把已混合风格继续当作输入源"
        }
        require(metadata.optString("input_space") == "srgb" &&
            metadata.optString("output_space") == "srgb") {
            "“${row.label}”未明确声明 sRGB 输入和输出域"
        }
        val snapshot = readBytes(source, MAX_CUBE_BYTES)
        val data = snapshot.inputStream().reader(Charsets.UTF_8).use(CubeLut::read)
        CubeLut.requireCanonical(data)
        return BlendInput(id, row.label, data, snapshot)
    }

    private fun buildBlend(id: String, label: String, a: BlendInput,
                           b: BlendInput, amountB: Double, referenceImage: ByteArray?,
                           onProgress: (String) -> Unit): BuiltBlend {
        require(amountB.isFinite() && amountB in 0.0..1.0) { "混合比例须在 0–100%" }
        onProgress("在统一 33×33×33 网格采样")
        val blended = CubeLut.blend(a.data, b.data, amountB, title = label)
        val cube = cubeBytes(blended)
        onProgress("检查原厂 9×9×9 基准表")
        val baseline = child(requiredLookDirectory(BASE_ID), "table-stock3d.d4lut", "application/octet-stream")
            ?: error("卡内缺少原厂 3D 基准表，不能生成可用的 Still 组合表")
        val stock = readBytes(baseline, 4380)
        validateD4(stock, "原厂 3D 基准表")
        require(sha256(stock) == STOCK_3D_SHA256) { "原厂 3D 基准表不匹配" }
        onProgress("编译直接表和原厂组合表")
        val direct = CubeLut.compileD4(blended, roundNearest = true)
        val composed = CubeLut.compileD4(blended, stock, roundNearest = true)
        val recipe = org.json.JSONObject()
            .put("schema", 1)
            .put("mode", "linear")
            .put("algorithm", CubeLut.BLEND_ALGORITHM)
            .put("working_space", CubeLut.BLEND_WORKING_SPACE)
            .put("grid", CubeLut.BLEND_GRID)
            .put("amount_b", amountB)
            .put("a", org.json.JSONObject()
                .put("id", a.id).put("label", a.label).put("original", a.id == "__original__")
                .put("content_sha256", sha256(a.snapshot)).put("snapshot", "sources/a.cube")
                .put("source_grid", a.data.grid))
            .put("b", org.json.JSONObject()
                .put("id", b.id).put("label", b.label).put("original", b.id == "__original__")
                .put("content_sha256", sha256(b.snapshot)).put("snapshot", "sources/b.cube")
                .put("source_grid", b.data.grid))
            .put("output_sha256", sha256(cube))
        if (referenceImage != null) recipe.put("reference", "reference.jpg")
        val metadata = org.json.JSONObject()
            .put("id", id).put("label", label).put("source_kind", "blend-linear-srgb")
            .put("description", "两款 sRGB LUT 按比例生成的独立风格")
            .put("input_space", "srgb").put("output_space", "srgb")
            .put("source_grid", CubeLut.BLEND_GRID).put("source_sha256", sha256(cube))
            .put("master", "source.cube").put("recipe", "blend.json")
            .put("blend_recipe", recipe)
            .put("native_table", "table.d4lut")
            .put("native_stock_3d_table", "table-stock3d.d4lut")
            .put("native_format", org.json.JSONObject()
                .put("grid", 9).put("channels", 3).put("bits", 10).put("bytes", 4380))
            .put("calibration", org.json.JSONObject().put("camera", "NX300M").put("status", "unmeasured"))
            .put("runtime_status", "compiled-not-loaded")
            .put("created_at", SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss", Locale.ROOT).format(Date()))
            .put("compiler", org.json.JSONObject().put("method", "round")
                .put("tables", org.json.JSONObject()
                    .put("table.d4lut", sha256(direct))
                    .put("table-stock3d.d4lut", sha256(composed))))
        return BuiltBlend(cube, direct, composed, metadata, recipe, a.snapshot, b.snapshot, referenceImage)
    }

    private fun cubeBytes(data: CubeLut.Data): ByteArray {
        val output = ByteArrayOutputStream()
        output.writer(Charsets.UTF_8).use { writer -> CubeLut.writeCube(data, writer) }
        return output.toByteArray()
    }

    private fun writeBlendPackage(directory: Uri, built: BuiltBlend,
                                  onProgress: (String) -> Unit) {
        onProgress("写入并回读 source.cube")
        writeNew(directory, "source.cube", built.cube)
        onProgress("写入并回读 9×9×9 直接表")
        writeNew(directory, "table.d4lut", built.direct)
        onProgress("写入并回读原厂组合表")
        writeNew(directory, "table-stock3d.d4lut", built.composed)
        onProgress("写入并回读源快照")
        val sources = createDirectory(directory, "sources")
        writeNew(sources, "a.cube", built.sourceA)
        writeNew(sources, "b.cube", built.sourceB)
        writeNew(directory, "blend.json", (built.recipe.toString(2) + "\n").toByteArray(Charsets.UTF_8))
        onProgress("写入并回读混合配方")
        writeNew(directory, "look.json", (built.metadata.toString(2) + "\n").toByteArray(Charsets.UTF_8))
        built.reference?.let { writeNew(directory, "reference.jpg", it) }
    }

    private fun writeGroups(state: CardLutFormat.GroupState, operation: String) {
        backupText(operation, "lut-groups.json", readBytesOrNull(stateFileOrNull("lut-groups.json")))
        writeGroupsRaw(state)
    }

    private fun writeGroupsRaw(state: CardLutFormat.GroupState) {
        val oldJson = readBytesOrNull(stateFileOrNull("lut-groups.json"))
        val oldCamera = readBytesOrNull(stateFileOrNull("lut-groups.txt"))
        val json = CardLutFormat.groupsJson(state).toByteArray(Charsets.UTF_8)
        val camera = CardLutFormat.cameraGroupsText(state).toByteArray(Charsets.UTF_8)
        try {
            writeVerified(stateFile("lut-groups.json", create = true), json)
            writeVerified(stateFile("lut-groups.txt", create = true), camera)
        } catch (error: Throwable) {
            restoreOptional(stateFile("lut-groups.json"), oldJson)
            restoreOptional(stateFile("lut-groups.txt"), oldCamera)
            throw error
        }
    }

    private fun originals() = Originals(
        readBytes(looksTxtUri, MAX_TEXT_BYTES),
        readBytesOrNull(stateFileOrNull("lut-favorites")),
        readBytesOrNull(stateFileOrNull("lut-groups.json")),
        readBytesOrNull(stateFileOrNull("lut-groups.txt")),
    )

    private fun restoreOriginals(old: Originals) {
        restore(looksTxtUri, old.catalog)
        restoreOptional(stateFileOrNull("lut-favorites"), old.favorites)
        restoreOptional(stateFileOrNull("lut-groups.json"), old.groupsJson)
        restoreOptional(stateFileOrNull("lut-groups.txt"), old.groupsCamera)
    }

    private fun stateFile(name: String, create: Boolean = false): Uri {
        val mime = MIME_TYPE_MAP.getMimeTypeFromExtension(name.substringAfterLast('.', "txt")) ?: "text/plain"
        return child(stateUri, name, mime)
            ?: if (create) createFile(stateUri, name, mime) else
                throw NoSuchElementException("卡上缺少 .state/$name")
    }

    private fun stateFileOrNull(name: String): Uri? {
        val mime = MIME_TYPE_MAP.getMimeTypeFromExtension(name.substringAfterLast('.', "txt")) ?: "text/plain"
        val fallback = when {
            name.endsWith(".json") -> "$name.txt"
            '.' !in name -> "$name.txt"
            else -> null
        }
        return child(stateUri, name, mime) ?: fallback?.let { child(stateUri, it, mime) }
    }

    private fun requiredLookDirectory(id: String): Uri =
        child(looksUri, id, DocumentsContract.Document.MIME_TYPE_DIR)
            ?: error("卡上缺少 looks/$id")

    private fun document(uri: Uri): Doc = resolver.query(uri, DOC_COLUMNS, null, null, null)?.use { cursor ->
        require(cursor.moveToFirst()) { "无法读取所选目录" }
        Doc(cursor.getString(0), cursor.getString(1), cursor.getString(2),
            if (cursor.isNull(3)) null else cursor.getLong(3))
    } ?: error("系统文件选择器没有返回目录信息")

    private fun children(parent: Uri): List<Doc> {
        childrenCache[parent.toString()]?.let { return it }
        val id = DocumentsContract.getDocumentId(parent)
        val uri = DocumentsContract.buildChildDocumentsUriUsingTree(treeUri, id)
        return (resolver.query(uri, DOC_COLUMNS, null, null, null)?.use { cursor ->
            buildList {
                while (cursor.moveToNext()) add(Doc(cursor.getString(0), cursor.getString(1), cursor.getString(2),
                    if (cursor.isNull(3)) null else cursor.getLong(3)))
            }
        } ?: emptyList()).also { childrenCache[parent.toString()] = it }
    }

    private fun child(parent: Uri, name: String, expectedMime: String, type: String = ""): Uri? {
        val matches = children(parent).filter { it.name == name }
        if (matches.isEmpty()) return null
        val doc = matches.firstOrNull {
            (type.isEmpty() || it.mime == type) &&
                (expectedMime.isEmpty() || it.mime == expectedMime)
        } ?: matches.firstOrNull { type.isEmpty() || it.mime == type } ?: matches.first()
        if (type.isNotEmpty() && doc.mime != type) error("$name 不是预期目录")
        if (expectedMime == DocumentsContract.Document.MIME_TYPE_DIR) {
            if (doc.mime != expectedMime) error("$name 不是预期目录")
        } else if (expectedMime.isNotEmpty() && doc.mime == DocumentsContract.Document.MIME_TYPE_DIR) {
            error("$name 不是预期文件")
        }
        return DocumentsContract.buildDocumentUriUsingTree(treeUri, doc.id)
    }

    private fun createDirectory(parent: Uri, name: String): Uri =
        (DocumentsContract.createDocument(resolver, parent, DocumentsContract.Document.MIME_TYPE_DIR, name)
            ?: error("无法在卡上创建目录 $name")).also { invalidate(parent) }

    private fun createFile(parent: Uri, name: String, mime: String): Uri {
        val created = DocumentsContract.createDocument(resolver, parent, mime, name)
            ?: error("无法在卡上创建 $name")
        invalidate(parent)
        val named = if (document(created).name == name) created else
            DocumentsContract.renameDocument(resolver, created, name)
                ?: error("卡不支持把新建文件命名为 $name")
        invalidate(parent)
        check(document(named).name == name) { "创建后文件名不一致：$name" }
        return named
    }

    private fun writeNew(parent: Uri, name: String, data: ByteArray) {
        val uri = child(parent, name, "") ?: createFile(parent, name, MIME_TYPE_MAP.getMimeTypeFromExtension(name.substringAfterLast('.', "bin")) ?: "application/octet-stream")
        writeVerified(uri, data)
    }

    private fun writeVerified(uri: Uri, data: ByteArray) {
        resolver.openOutputStream(uri, "wt")?.use { stream ->
            stream.write(data)
            stream.flush()
        } ?: error("无法写入卡上文件")
        check(readBytes(uri, maxOf(MAX_TEXT_BYTES, data.size + 1L)).contentEquals(data)) { "写入后回读不一致" }
    }

    private fun readText(uri: Uri, limit: Long): String = String(readBytes(uri, limit), Charsets.UTF_8)
    private fun readTextOrNull(uri: Uri?): String? = readBytesOrNull(uri)?.toString(Charsets.UTF_8)

    private fun readBytesOrNull(uri: Uri?): ByteArray? {
        if (uri == null || documentOrNull(uri) == null) return null
        return readBytes(uri, MAX_FILE_BYTES)
    }

    private fun documentOrNull(uri: Uri): Doc? = resolver.query(uri, DOC_COLUMNS, null, null, null)?.use {
        if (it.moveToFirst()) Doc(it.getString(0), it.getString(1), it.getString(2),
            if (it.isNull(3)) null else it.getLong(3)) else null
    }

    private fun readBytes(uri: Uri, limit: Long): ByteArray = resolver.openInputStream(uri)?.use { input ->
        val output = java.io.ByteArrayOutputStream()
        val buffer = ByteArray(64 * 1024)
        var total = 0L
        while (true) {
            val count = input.read(buffer)
            if (count < 0) break
            total += count
            require(total <= limit) { "卡上文件超过允许大小" }
            output.write(buffer, 0, count)
        }
        output.toByteArray()
    } ?: error("无法读取卡上文件")

    private fun backupText(operation: String, name: String, data: ByteArray?) {
        val directory = newBackup(operation)
        if (data == null) File(directory, "$name.missing.txt").writeText("missing before operation\n")
        else checkedWrite(File(directory, name), data)
    }

    private fun newBackup(operation: String): File {
        val safe = operation.replace(Regex("[^A-Za-z0-9_-]+"), "_").take(48)
        return File(backups, "${stamp()}-$safe-${UUID.randomUUID().toString().take(6)}").apply {
            check(mkdirs() || isDirectory) { "无法创建手机端备份" }
        }
    }

    private fun copyDocument(uri: Uri, target: File): Long {
        val doc = document(uri)
        if (doc.mime == DocumentsContract.Document.MIME_TYPE_DIR) {
            require(target.mkdirs() || target.isDirectory)
            var total = 0L
            children(uri).forEach { item -> total += copyDocument(
                DocumentsContract.buildDocumentUriUsingTree(treeUri, item.id), File(target, item.name)) }
            return total
        }
        target.parentFile?.mkdirs()
        val total = resolver.openInputStream(uri)?.use { input -> target.outputStream().use { input.copyTo(it) } }
            ?: error("无法备份 ${doc.name}")
        check(target.length() == total) { "备份 ${doc.name} 后大小不一致" }
        return total
    }

    private fun checkedWrite(file: File, data: ByteArray) {
        file.parentFile?.mkdirs()
        file.outputStream().use { it.write(data) }
        check(file.readBytes().contentEquals(data)) { "手机端备份回读不一致" }
    }

    private fun restore(uri: Uri?, data: ByteArray?) { if (uri != null && data != null) writeVerified(uri, data) }
    private fun restoreOptional(uri: Uri?, data: ByteArray?) { if (uri != null && data != null) writeVerified(uri, data) }

    private fun invalidate(parent: Uri) { childrenCache.remove(parent.toString()) }

    private fun validateD4(data: ByteArray, name: String) {
        require(data.size == 4380) { "$name 必须为 4380 字节" }
        val words = ByteBuffer.wrap(data).order(ByteOrder.LITTLE_ENDIAN)
        for (index in 0 until 2190) {
            val value = words.short.toInt() and 0xffff
            require(value <= 1023) { "$name 含超过 10 bit 的值" }
            if (index % 730 == 729) require(value == 0) { "$name 填充字不为零" }
        }
    }

    private fun sha256(data: ByteArray): String = MessageDigest.getInstance("SHA-256").digest(data)
        .joinToString("") { "%02x".format(it.toInt() and 0xff) }

    private fun stamp(): String = SimpleDateFormat("yyyyMMdd'T'HHmmssSSS", Locale.ROOT).format(Date())

    // ---- T07/T08 通用卡文件访问（配置导入导出与 OTG 升级共用同一事务通道） ----

    enum class ConfigStat { FILE, DIRECTORY, ABSENT }

    fun cardLabel(): String = selectedName

    /** 目标卡指纹：授权树 + 模块目录身份。同一张卡重新插入后不变，换卡必变。 */
    fun cardFingerprint(): String = sha256(
        (treeUri.toString() + "|" + document(moduleUri).id).toByteArray(Charsets.UTF_8))

    /** 授权目录是 SD 根时才可达 autoexec.sh（树直接选到 nx300m-mod 时不可达）。 */
    fun autoexecAccessible(): Boolean = selectedName != MODULE

    fun configStat(path: String): ConfigStat {
        val uri = resolveConfigUri(path) ?: return ConfigStat.ABSENT
        val doc = documentOrNull(uri) ?: return ConfigStat.ABSENT
        return if (doc.mime == DocumentsContract.Document.MIME_TYPE_DIR) ConfigStat.DIRECTORY else ConfigStat.FILE
    }

    fun configSize(path: String): Long? {
        val uri = resolveConfigUri(path) ?: return null
        return documentOrNull(uri)?.takeIf { it.mime != DocumentsContract.Document.MIME_TYPE_DIR }?.size
    }

    /**
     * 卡上文件摘要。缺失返回 null；给了期望大小且大小不同时返回空串（必然不相等，
     * 免去为冲突预览整卡读取）；路径是目录时抛错。
     */
    fun configSha256(path: String, expectedSize: Long? = null): String? {
        val uri = resolveConfigUri(path) ?: return null
        val doc = documentOrNull(uri) ?: return null
        require(doc.mime != DocumentsContract.Document.MIME_TYPE_DIR) { "不是普通文件：$path" }
        if (expectedSize != null && doc.size != null && doc.size != expectedSize) return ""
        val digest = MessageDigest.getInstance("SHA-256")
        resolver.openInputStream(uri)?.use { input ->
            val buffer = ByteArray(64 * 1024)
            while (true) {
                val count = input.read(buffer)
                if (count < 0) break
                digest.update(buffer, 0, count)
            }
        } ?: error("无法读取卡上文件：$path")
        return digest.digest().joinToString("") { "%02x".format(it.toInt() and 0xff) }
    }

    fun configTextOrNull(path: String): String? =
        configBytesOrNull(path, MAX_TEXT_BYTES)?.toString(Charsets.UTF_8)

    fun configBytesOrNull(path: String, limit: Long = 1024L * 1024): ByteArray? {
        val uri = resolveConfigUri(path) ?: return null
        documentOrNull(uri) ?: return null
        return readBytes(uri, limit)
    }

    /** 把卡上文件流式抄到手机文件并返回摘要（备份用）。 */
    fun copyConfigToFile(path: String, target: File): String {
        val uri = resolveConfigUri(path) ?: error("卡上缺少文件：$path")
        target.parentFile?.mkdirs()
        val digest = MessageDigest.getInstance("SHA-256")
        resolver.openInputStream(uri)?.use { input ->
            target.outputStream().use { output ->
                val buffer = ByteArray(64 * 1024)
                while (true) {
                    val count = input.read(buffer)
                    if (count < 0) break
                    digest.update(buffer, 0, count)
                    output.write(buffer, 0, count)
                }
            }
        } ?: error("无法读取卡上文件：$path")
        return digest.digest().joinToString("") { "%02x".format(it.toInt() and 0xff) }
    }

    /** 流式写入并回读摘要校验（导入/升级共用）。 */
    fun writeConfigFromFile(path: String, source: File, expectedSha256: String) {
        val parent = resolveConfigParent(path, createDirs = true)
        val name = path.substringAfterLast('/')
        val uri = child(parent, name, "") ?: createFile(parent, name, configMime(name))
        source.inputStream().use { input ->
            resolver.openOutputStream(uri, "wt")?.use { output ->
                input.copyTo(output)
                output.flush()
            } ?: error("无法写入卡上文件：$path")
        }
        invalidate(parent)
        val actual = configSha256(path)
        check(actual == expectedSha256) { "写入后回读不一致：$path" }
    }

    /**
     * 只删普通文件并回读确认缺失。目录一律拒绝：DocumentsContract.deleteDocument
     * 对目录是递归删除，本事务通道绝不允许用它清目录，空目录保留。
     */
    fun deleteConfigFile(path: String): Boolean {
        val uri = resolveConfigUri(path) ?: return configStat(path) == ConfigStat.ABSENT
        if (configStat(path) != ConfigStat.FILE) return false
        return try {
            val parent = resolveConfigParent(path, createDirs = false)
            val deleted = DocumentsContract.deleteDocument(resolver, uri)
            invalidate(parent)
            deleted && configStat(path) == ConfigStat.ABSENT
        } catch (_: Exception) {
            false
        }
    }

    /** 同目录改名发布：目标名必须不存在（不依赖覆盖改名，兼容 exFAT），成功后双向回读核实。 */
    fun renameConfig(path: String, newName: String): Boolean {
        val uri = resolveConfigUri(path) ?: return false
        if (configStat(path) != ConfigStat.FILE) return false
        return try {
            val parent = resolveConfigParent(path, createDirs = false)
            if (child(parent, newName, "") != null) return false
            val renamed = DocumentsContract.renameDocument(resolver, uri, newName)
            invalidate(parent)
            val parentPath = path.substringBeforeLast('/', "")
            val targetPath = if (parentPath.isEmpty()) newName else "$parentPath/$newName"
            renamed != null && configStat(targetPath) == ConfigStat.FILE && configStat(path) == ConfigStat.ABSENT
        } catch (_: Exception) {
            false
        }
    }

    /** 卡上文件内容是否恰为 [source] 的前缀（含等长全等）；用于识别本事务的截断半写。 */
    fun configMatchesPrefix(path: String, source: File): Boolean {
        val uri = resolveConfigUri(path) ?: return false
        if (configStat(path) != ConfigStat.FILE) return false
        var result = false
        try {
            resolver.openInputStream(uri)?.use { cardInput ->
                source.inputStream().use { sourceInput ->
                    // SAF 流允许短读，源端用可续读缓冲逐字节对齐比较（仅恢复路径调用）。
                    val cardBuffer = ByteArray(64 * 1024)
                    val sourceBuffer = ByteArray(64 * 1024)
                    var sourcePos = 0
                    var sourceLen = 0
                    var matched = true
                    var exhausted = false
                    while (matched && !exhausted) {
                        val cardCount = cardInput.read(cardBuffer)
                        if (cardCount < 0) {
                            exhausted = true // 卡上先到头：此前字节全部相等即前缀
                        } else {
                            for (index in 0 until cardCount) {
                                if (sourcePos >= sourceLen) {
                                    sourceLen = sourceInput.read(sourceBuffer)
                                    sourcePos = 0
                                    if (sourceLen < 0) { matched = false; break } // 源先到头而卡上还有数据
                                }
                                if ((cardBuffer[index].toInt() and 0xff) !=
                                    (sourceBuffer[sourcePos++].toInt() and 0xff)) {
                                    matched = false; break
                                }
                            }
                        }
                    }
                    result = matched && exhausted
                }
            }
        } catch (_: Exception) {
            result = false
        }
        return result
    }

    /** 卡上可用空间（字节）；无法确认时返回 null，调用方必须拒绝写入。 */
    fun configFreeBytes(): Long? = try {
        val volumeId = DocumentsContract.getTreeDocumentId(treeUri).substringBefore(':')
        val path = if (Build.VERSION.SDK_INT >= 30) {
            val manager = context.getSystemService(Context.STORAGE_SERVICE) as? StorageManager
            manager?.storageVolumes?.firstOrNull { volume ->
                if (volume.isPrimary) volumeId.equals("primary", ignoreCase = true)
                else volume.uuid?.equals(volumeId, ignoreCase = true) == true
            }?.directory?.path
        } else if (volumeId.equals("primary", ignoreCase = true)) {
            Environment.getExternalStorageDirectory().path
        } else {
            val root = context.getExternalFilesDirs(null)
                .filterNotNull()
                .mapNotNull { dir ->
                    val path = dir.absolutePath
                    val marker = "/Android/data/"
                    val index = path.indexOf(marker)
                    if (index > 0) path.substring(0, index) else null
                }
                .firstOrNull { File(it).name.equals(volumeId, ignoreCase = true) }
            root ?: File("/storage", volumeId).takeIf { it.isDirectory }?.path
        }
        path?.let { StatFs(it).availableBytes }
    } catch (_: Exception) {
        null
    }

    /** 导出清单：目录（排序）、循环子集、镜头列表、各 LUT 白名单文件、.state 白名单文件。 */
    fun exportConfigPaths(): List<String> {
        val snapshot = refresh()
        val paths = ArrayList<String>()
        paths += "$MODULE/looks.txt"
        if (child(moduleUri, CYCLE_FILE, "text/plain") != null) paths += "$MODULE/$CYCLE_FILE"
        if (child(moduleUri, "lenses.txt", "text/plain") != null) paths += "$MODULE/lenses.txt"
        snapshot.looks.forEach { look ->
            val directory = child(looksUri, look.id, DocumentsContract.Document.MIME_TYPE_DIR)
                ?: error("LUT「${look.label}」目录缺失，无法导出完整配置")
            children(directory).forEach { doc ->
                when {
                    doc.mime == DocumentsContract.Document.MIME_TYPE_DIR && doc.name == "sources" -> {
                        val sourcesUri = DocumentsContract.buildDocumentUriUsingTree(treeUri, doc.id)
                        children(sourcesUri).filter { it.mime != DocumentsContract.Document.MIME_TYPE_DIR }
                            .forEach { file ->
                                val path = "$MODULE/looks/${look.id}/sources/${file.name}"
                                if (ConfigBundle.isAllowedPath(path)) paths += path
                            }
                    }
                    doc.mime != DocumentsContract.Document.MIME_TYPE_DIR -> {
                        val path = "$MODULE/looks/${look.id}/${doc.name}"
                        if (ConfigBundle.isAllowedPath(path)) paths += path
                    }
                }
            }
        }
        children(stateUri).filter { it.mime != DocumentsContract.Document.MIME_TYPE_DIR }
            .forEach { doc ->
                val canonical = when (doc.name) {
                    "lut-favorites.txt" -> "lut-favorites"
                    "lut-groups.json.txt" -> "lut-groups.json"
                    else -> doc.name
                }
                val path = "$MODULE/.state/$canonical"
                if (ConfigBundle.isAllowedPath(path) && path !in paths) paths += path
            }
        return paths
    }

    /** 导出登记：先流式算摘要与大小，写包时复读并复核（源文件被改动则整包作废）。 */
    fun exportConfigPlannedFiles(
        onProgress: (String) -> Unit = {},
    ): List<ConfigBundle.PlannedFile> {
        val paths = exportConfigPaths()
        return paths.mapIndexed { index, path ->
            onProgress("正在登记 ${index + 1}/${paths.size}：${path.removePrefix("$MODULE/")}")
            val uri = exportUriFor(path) ?: error("导出时文件消失：$path")
            val digest = MessageDigest.getInstance("SHA-256")
            var size = 0L
            resolver.openInputStream(uri)?.use { input ->
                val buffer = ByteArray(64 * 1024)
                while (true) {
                    val count = input.read(buffer)
                    if (count < 0) break
                    size += count
                    digest.update(buffer, 0, count)
                }
            } ?: error("无法读取卡上文件：$path")
            val hash = digest.digest().joinToString("") { "%02x".format(it.toInt() and 0xff) }
            ConfigBundle.PlannedFile(path, hash, size) {
                resolver.openInputStream(uri) ?: error("无法读取卡上文件：$path")
            }
        }
    }

    private fun exportUriFor(path: String): Uri? {
        resolveConfigUri(path)?.let { return it }
        // 旧卡上 .state 的 .txt 后缀回退名（stateFileOrNull 同一规则）
        val segments = path.split('/')
        if (segments.size == 3 && segments[1] == ".state") {
            return stateFileOrNull(segments[2])
        }
        return null
    }

    private fun configMime(name: String): String =
        MIME_TYPE_MAP.getMimeTypeFromExtension(name.substringAfterLast('.', "bin")) ?: "application/octet-stream"

    /** 卡根相对路径 -> 文档 Uri。树根若直接是 nx300m-mod 则剥掉该段。 */
    private fun resolveConfigUri(path: String): Uri? {
        val segments = path.split('/').filter(String::isNotEmpty)
        val relative = if (selectedName == MODULE && segments.firstOrNull() == MODULE) {
            segments.drop(1)
        } else {
            segments
        }
        if (relative.isEmpty()) return null
        var parent = selectedUri
        relative.dropLast(1).forEach { segment ->
            parent = child(parent, segment, DocumentsContract.Document.MIME_TYPE_DIR) ?: return null
        }
        return child(parent, relative.last(), "")
    }

    private fun resolveConfigParent(path: String, createDirs: Boolean): Uri {
        val segments = path.split('/').filter(String::isNotEmpty)
        val relative = if (selectedName == MODULE && segments.firstOrNull() == MODULE) {
            segments.drop(1)
        } else {
            segments
        }
        var parent = selectedUri
        for (segment in relative.dropLast(1)) {
            val existing = child(parent, segment, DocumentsContract.Document.MIME_TYPE_DIR)
            if (existing != null) {
                require(document(existing).mime == DocumentsContract.Document.MIME_TYPE_DIR) {
                    "卡上路径不是目录：$segment"
                }
                parent = existing
            } else if (createDirs) {
                parent = createDirectory(parent, segment)
            } else {
                error("卡上缺少目录：$segment")
            }
        }
        return parent
    }

    companion object {
        private const val MODULE = "nx300m-mod"
        private const val CYCLE_FILE = "looks-cycle.txt"
        private const val BASE_ID = "nx300-adjust-base"
        private const val MAX_TEXT_BYTES = 4L * 1024 * 1024
        private const val MAX_CUBE_BYTES = 64L * 1024 * 1024
        private const val MAX_FILE_BYTES = 256L * 1024 * 1024
        private const val STOCK_3D_SHA256 = "8e90e5a7528928585c86e4fe7e74d689ed96abd6cbb37f94bce234ddca09a07a"
        private val DOC_COLUMNS = arrayOf(
            DocumentsContract.Document.COLUMN_DOCUMENT_ID,
            DocumentsContract.Document.COLUMN_DISPLAY_NAME,
            DocumentsContract.Document.COLUMN_MIME_TYPE,
            DocumentsContract.Document.COLUMN_SIZE,
        )
        private val MIME_TYPE_MAP = MimeTypeMap.getSingleton()

        fun open(context: Context, treeUri: Uri) = CardLutLibrary(context, treeUri)
    }
}
