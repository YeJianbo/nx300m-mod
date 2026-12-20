// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.ui

import android.content.Intent
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.drawable.GradientDrawable
import android.net.Uri
import android.os.Bundle
import android.provider.OpenableColumns
import android.text.InputFilter
import android.view.Gravity
import android.view.MenuItem
import android.view.View
import android.view.ViewGroup
import android.widget.ArrayAdapter
import android.widget.EditText
import android.widget.HorizontalScrollView
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.Spinner
import android.widget.TextView
import androidx.activity.result.contract.ActivityResultContracts
import androidx.core.content.ContextCompat
import androidx.core.content.FileProvider
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.repeatOnLifecycle
import androidx.recyclerview.widget.LinearLayoutManager
import androidx.recyclerview.widget.RecyclerView
import com.google.android.material.button.MaterialButton
import com.google.android.material.checkbox.MaterialCheckBox
import com.google.android.material.progressindicator.CircularProgressIndicator
import com.google.android.material.slider.Slider
import com.google.android.material.tabs.TabLayout
import com.nxwa.nxconnect.NxApp
import com.nxwa.nxconnect.R
import com.nxwa.nxconnect.data.CardLutFormat
import com.nxwa.nxconnect.data.CardLutLibrary
import com.nxwa.nxconnect.data.CardLutOrderHelper
import com.nxwa.nxconnect.data.CubeLut
import com.nxwa.nxconnect.data.LutLibrary
import com.nxwa.nxconnect.data.LutLibraryCodec
import com.nxwa.nxconnect.data.MiniJson
import com.nxwa.nxconnect.net.ExposureControls
import com.nxwa.nxconnect.net.NxCamera
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.Locale
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull

/** Unified LUT manager across camera, SD card and phone-local workspaces. */
class LutLibraryActivity : OneUiInfoActivity() {
    private enum class Area { CAMERA, CARD, PHONE }

    private data class BlendChoice(val id: String, val label: String, val grid: Int)

    private data class CameraLocalMeta(
        val groups: List<LutLibraryCodec.Group> = emptyList(),
        val members: Map<String, List<String>> = emptyMap(),
        val favorites: Set<String> = emptySet(),
    )

    private lateinit var page: OneUiInfoPage
    private lateinit var library: LutLibrary
    private var area = Area.CARD

    // 手机本地库状态
    private var phoneSnapshot = LutLibraryCodec.Snapshot(emptyList(), emptyList())
    private var localLoaded = false
    private var phoneQuery = ""
    private var phoneFavoritesOnly = false
    private var phoneGroupFilter: String? = null // null=全部, "__ungrouped__"=未分组, 其余=groupId
    private val selectedPhoneIds = linkedSetOf<String>()

    // SD 卡库状态
    private var cardLibrary: CardLutLibrary? = null
    private var card: CardLutLibrary.Snapshot? = null
    private var cardQuery = ""
    private var cardFavoritesOnly = false
    private var cardGroupFilter: String? = null // null=全部, "__ungrouped__"=未分类, 其余=groupId
    private val selectedCardIds = linkedSetOf<String>()

    // 相机在线状态（附带 App 本地标签/收藏协同筛选）
    private var state: ExposureControls.LooksState? = null
    private var loadedCamera: NxCamera? = null
    private var cameraMeta = CameraLocalMeta()
    private var cameraQuery = ""
    private var cameraFavoritesOnly = false
    private var cameraGroupFilter: String? = null
    private val selectedCameraIds = linkedSetOf<String>()
    private var cameraLocalSortOrder: List<String> = emptyList()

    // 无线导入（选 .cube → 手机编译 → POST /looks/import）状态
    private var wirelessJob: Job? = null
    private var wirelessActive = false
    private var pendingWirelessUri: Uri? = null
    private var pendingWirelessName = ""

    private var busy = false
    private var message = ""
    private var exportId: String? = null
    private var exportFromCard = false
    private var zipExportFromCard = false
    private var zipExportIds: ArrayList<String> = arrayListOf()

    private var importMenu: MenuItem? = null
    private var refreshMenu: MenuItem? = null

    private var selectAllButton: MaterialButton? = null
    private var favoriteSelectedButton: MaterialButton? = null
    private var statusRefreshJob: Job? = null
    private var statusRevision = 0
    private var blendPhotoAction: ((Uri) -> Unit)? = null
    private val preferences by lazy { getSharedPreferences("lut_card", MODE_PRIVATE) }
    private val cameraPrefs by lazy { getSharedPreferences("lut_camera_local", MODE_PRIVATE) }

    private val treePicker = registerForActivityResult(ActivityResultContracts.OpenDocumentTree()) { uri ->
        if (uri != null) authorizeCard(uri)
    }

    private val phoneImporter = registerForActivityResult(ActivityResultContracts.OpenMultipleDocuments()) { uris ->
        if (uris.isNotEmpty()) work {
            val failures = mutableListOf<String>()
            var imported = 0
            withContext(Dispatchers.IO) {
                for ((index, uri) in uris.withIndex()) {
                    val name = displayName(uri, "LUT.cube")
                    updateBusyMessage("正在导入手机 ${index + 1}/${uris.size}：$name")
                    try {
                        contentResolver.openInputStream(uri)?.use { stream ->
                            if (name.lowercase(Locale.ROOT).endsWith(".zip")) {
                                val (entries, zipFailures) = library.importZip(stream)
                                imported += entries.size
                                failures += zipFailures
                            } else {
                                library.import(stream, name)
                                imported++
                            }
                        } ?: error("无法读取文件")
                    } catch (error: CancellationException) {
                        throw error
                    } catch (error: Exception) {
                        failures += "$name：${error.message ?: "导入失败"}"
                    }
                }
            }
            updateBusyMessage("正在回读手机 LUT 仓库")
            reloadPhoneSnapshot()
            message = "已导入 $imported 项到手机库"
            reportFailures(failures, "部分文件未导入")
        }
    }

    private val cardImporter = registerForActivityResult(ActivityResultContracts.OpenMultipleDocuments()) { uris ->
        if (uris.isNotEmpty()) work {
            val target = cardLibrary ?: error("请先选择 SD 卡目录")
            val failures = mutableListOf<String>()
            var imported = 0
            for ((index, uri) in uris.withIndex()) {
                val name = withContext(Dispatchers.IO) { displayName(uri, "LUT.cube") }
                updateBusyMessage("正在导入 ${index + 1}/${uris.size}：$name")
                try {
                    withContext(Dispatchers.IO) {
                        contentResolver.openInputStream(uri)?.use { input ->
                            if (name.lowercase(Locale.ROOT).endsWith(".zip")) {
                                val (results, zipFailures) = target.importZip(input) { phase ->
                                    updateBusyMessage("正在导入 $name · $phase")
                                }
                                imported += results.size
                                failures += zipFailures
                            } else {
                                target.importCube(input, name) { phase ->
                                    updateBusyMessage("正在导入 ${index + 1}/${uris.size}：$name · $phase")
                                }
                                imported++
                            }
                        } ?: error("无法读取文件")
                    }
                } catch (error: CancellationException) {
                    throw error
                } catch (error: Exception) {
                    failures += "$name：${error.message ?: "导入失败"}"
                }
            }
            updateBusyMessage("正在回读 SD 卡 LUT 目录")
            useCardSnapshot(withContext(Dispatchers.IO) { target.refresh() })
            message = "已写入 SD 卡 $imported 项；9×9×9 表已回读校验"
            reportFailures(failures, "部分 LUT 未写入")
        }
    }

    private val wirelessImporter = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri != null) {
            val name = displayName(uri, "LUT.cube")
            if (name.lowercase(Locale.ROOT).endsWith(".zip")) {
                message = "无线导入仅支持单个 .cube 文件，请先解压后重试"
                render()
            } else {
                startWirelessImport(uri, name)
            }
        }
    }

    private val exporter = registerForActivityResult(ActivityResultContracts.CreateDocument("application/octet-stream")) { uri ->
        val id = exportId
        val fromCard = exportFromCard
        exportId = null
        exportFromCard = false
        if (uri != null && id != null) work {
            withContext(Dispatchers.IO) {
                if (fromCard) {
                    val target = cardLibrary ?: error("SD 卡目录已断开")
                    target.exportMaster(id, uri)
                } else {
                    library.source(id).inputStream().use { incoming ->
                        contentResolver.openOutputStream(uri, "wt")?.use { incoming.copyTo(it) }
                            ?: error("无法写入所选位置")
                    }
                }
            }
            message = "已导出 .cube 文件"
        }
    }

    private val zipExporter = registerForActivityResult(ActivityResultContracts.CreateDocument("application/zip")) { uri ->
        val ids = zipExportIds.toList()
        val fromCard = zipExportFromCard
        zipExportIds.clear()
        zipExportFromCard = false
        if (uri != null) work {
            val count = withContext(Dispatchers.IO) {
                if (fromCard) {
                    val target = cardLibrary ?: error("SD 卡目录已断开")
                    target.exportMasterZip(ids, uri) { phase -> updateBusyMessage(phase) }
                } else {
                    contentResolver.openOutputStream(uri, "wt")?.use { output ->
                        library.exportZip(ids, output)
                    } ?: error("无法写入所选位置")
                }
            }
            message = "已打包导出 $count 个 LUT (.zip)"
        }
    }

    private val blendPhotoPicker = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri != null) blendPhotoAction?.invoke(uri)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        library = LutLibrary(applicationContext)
        cameraMeta = loadCameraLocalMeta()
        area = savedInstanceState?.getString("area")?.let { value ->
            Area.entries.firstOrNull { it.name == value }
        } ?: if (savedInstanceState?.getBoolean("cameraTab") == true || intent.getBooleanExtra("camera_tab", false)) {
            Area.CAMERA
        } else if (intent.getBooleanExtra("phone_tab", false)) {
            Area.PHONE
        } else Area.CARD

        exportId = savedInstanceState?.getString("exportId")
        exportFromCard = savedInstanceState?.getBoolean("exportFromCard") ?: false
        zipExportFromCard = savedInstanceState?.getBoolean("zipExportFromCard") ?: false
        zipExportIds = savedInstanceState?.getStringArrayList("zipExportIds") ?: arrayListOf()

        cardQuery = savedInstanceState?.getString("cardQuery").orEmpty()
        cardFavoritesOnly = savedInstanceState?.getBoolean("cardFavoritesOnly") ?: false
        cardGroupFilter = savedInstanceState?.getString("cardGroupFilter")
        selectedCardIds += savedInstanceState?.getStringArrayList("selectedCardIds").orEmpty()

        phoneQuery = savedInstanceState?.getString("phoneQuery").orEmpty()
        phoneFavoritesOnly = savedInstanceState?.getBoolean("phoneFavoritesOnly") ?: false
        phoneGroupFilter = savedInstanceState?.getString("phoneGroupFilter")
        selectedPhoneIds += savedInstanceState?.getStringArrayList("selectedPhoneIds").orEmpty()

        cameraQuery = savedInstanceState?.getString("cameraQuery").orEmpty()
        cameraFavoritesOnly = savedInstanceState?.getBoolean("cameraFavoritesOnly") ?: false
        cameraGroupFilter = savedInstanceState?.getString("cameraGroupFilter")
        selectedCameraIds += savedInstanceState?.getStringArrayList("selectedCameraIds").orEmpty()

        page = OneUiInfoPage(this, "LUT 库")
        importMenu = page.binding.pageToolbar.menu.add("导入").apply {
            setIcon(R.drawable.ic_oneui_add)
            setShowAsAction(MenuItem.SHOW_AS_ACTION_IF_ROOM)
            setOnMenuItemClickListener {
                if (!busy) triggerImport()
                true
            }
        }
        refreshMenu = page.binding.pageToolbar.menu.add("刷新").apply {
            setShowAsAction(MenuItem.SHOW_AS_ACTION_IF_ROOM)
            setOnMenuItemClickListener { if (!busy) refresh(); true }
        }

        render()
        lifecycleScope.launch {
            repeatOnLifecycle(Lifecycle.State.STARTED) {
                NxApp.connection.collect {
                    stopStatusRefresh()
                    state = null
                    loadedCamera = null
                    pendingWirelessUri = null
                    pendingWirelessName = ""
                    if (area == Area.CAMERA) render()
                    if (area == Area.CAMERA && !busy) refresh()
                }
            }
        }
        when (area) {
            Area.CARD -> openSavedCard()
            Area.CAMERA -> refresh()
            Area.PHONE -> refresh()
        }
    }

    override fun onSaveInstanceState(outState: Bundle) {
        outState.putString("area", area.name)
        outState.putString("exportId", exportId)
        outState.putBoolean("exportFromCard", exportFromCard)
        outState.putBoolean("zipExportFromCard", zipExportFromCard)
        outState.putStringArrayList("zipExportIds", zipExportIds)
        outState.putString("cardQuery", cardQuery)
        outState.putBoolean("cardFavoritesOnly", cardFavoritesOnly)
        outState.putString("cardGroupFilter", cardGroupFilter)
        outState.putStringArrayList("selectedCardIds", ArrayList(selectedCardIds))
        outState.putString("phoneQuery", phoneQuery)
        outState.putBoolean("phoneFavoritesOnly", phoneFavoritesOnly)
        outState.putString("phoneGroupFilter", phoneGroupFilter)
        outState.putStringArrayList("selectedPhoneIds", ArrayList(selectedPhoneIds))
        outState.putString("cameraQuery", cameraQuery)
        outState.putBoolean("cameraFavoritesOnly", cameraFavoritesOnly)
        outState.putString("cameraGroupFilter", cameraGroupFilter)
        outState.putStringArrayList("selectedCameraIds", ArrayList(selectedCameraIds))
        super.onSaveInstanceState(outState)
    }

    override fun onStop() {
        stopStatusRefresh()
        super.onStop()
    }

    private fun stopStatusRefresh() {
        statusRevision++
        statusRefreshJob?.cancel()
        statusRefreshJob = null
    }

    private fun triggerImport() {
        when (area) {
            Area.PHONE -> phoneImporter.launch(arrayOf("*/*"))
            Area.CARD -> if (card != null) {
                cardImporter.launch(arrayOf("text/plain", "application/octet-stream", "application/zip", "*/*"))
            } else {
                treePicker.launch(null)
            }
            Area.CAMERA -> {
                val cam = NxApp.camera
                if (cam != null) openCameraImportEntry(cam) else openCameraImportGuide()
            }
        }
    }

    private fun render() {
        page.binding.pageContent.removeAllViews()
        selectAllButton = null
        favoriteSelectedButton = null
        importMenu?.isEnabled = !busy
        refreshMenu?.isEnabled = !busy

        val tabs = TabLayout(this).apply {
            tabMode = TabLayout.MODE_FIXED
            tabGravity = TabLayout.GRAVITY_FILL
            setBackgroundColor(android.graphics.Color.TRANSPARENT)
            setTabTextColors(color(R.color.nx_on_surface_variant), color(R.color.nx_primary))
            addTab(newTab().setText("相机"), area == Area.CAMERA)
            addTab(newTab().setText("SD 卡"), area == Area.CARD)
            addTab(newTab().setText("手机"), area == Area.PHONE)
            addOnTabSelectedListener(object : TabLayout.OnTabSelectedListener {
                override fun onTabSelected(tab: TabLayout.Tab) {
                    stopStatusRefresh()
                    area = Area.entries[tab.position]
                    message = ""
                    render()
                    when (area) {
                        Area.CARD -> if (card != null) refresh() else openSavedCard()
                        Area.CAMERA -> if (!busy) refresh()
                        Area.PHONE -> if (!localLoaded && !busy) refresh()
                    }
                }
                override fun onTabUnselected(tab: TabLayout.Tab) = Unit
                override fun onTabReselected(tab: TabLayout.Tab) = Unit
            })
        }
        page.binding.pageContent.addView(tabs)

        if (message.isNotEmpty() && !busy) {
            page.card().addView(
                page.text(message, 14f, true).apply { accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE }
            )
        }
        if (busy) {
            renderBusy()
            return
        }
        when (area) {
            Area.CAMERA -> renderCamera()
            Area.CARD -> renderCard()
            Area.PHONE -> renderPhone()
        }
    }

    // =========================================================================
    // 1. 手机本地 LUT 库（一等公民导入/导出/排序/分组/收藏/分享）
    // =========================================================================
    private fun renderPhone() {
        if (!localLoaded) {
            if (!busy) page.card().addView(page.text("未能读取手机 LUT 库，请刷新重试。", secondary = true))
            return
        }
        val snapshot = phoneSnapshot
        val visible = visiblePhoneEntries()

        page.card("手机 LUT 仓库").also { toolbar ->
            toolbar.addView(
                page.text("${snapshot.entries.size} 款 LUT · ${snapshot.entries.count { it.favorite }} 款收藏 · ${snapshot.groups.size} 个分组", 15f)
            )
            val statusFilters = buildList {
                if (phoneFavoritesOnly) add("仅收藏")
                when (phoneGroupFilter) {
                    null -> Unit
                    UNGROUPED_FILTER -> add("未分组")
                    else -> snapshot.groups.firstOrNull { it.id == phoneGroupFilter }?.let { add("分组：${it.label}") }
                }
                if (phoneQuery.isNotBlank()) add("搜索：$phoneQuery")
            }.ifEmpty { listOf("全部") }
            toolbar.addView(page.text("当前视图：${statusFilters.joinToString(" · ")} · 显示 ${visible.size} 项", 13f, true))

            // 显式一等公民主操作栏：导入 / 导出 / 排序 / 分组管理
            val primaryRow = actionRow(toolbar)
            compactButton(primaryRow, "导入") { phoneImporter.launch(arrayOf("*/*")) }
            compactButton(primaryRow, "导出", enabled = snapshot.entries.isNotEmpty()) { openPhoneExportMenu() }
            compactButton(primaryRow, "排序", enabled = snapshot.entries.size > 1) { openPhoneSortDialog() }
            compactButton(primaryRow, "分组管理") { managePhoneGroups() }

            // 第二行快捷筛选与批量操作栏
            val secondaryRow = actionRow(toolbar)
            selectAllButton = compactButton(
                secondaryRow,
                if (visible.isNotEmpty() && visible.all { it.id in selectedPhoneIds }) "取消全选" else "全选 (${visible.size})",
                enabled = visible.isNotEmpty(),
            ) {
                if (visible.isNotEmpty() && visible.all { it.id in selectedPhoneIds }) {
                    selectedPhoneIds.removeAll(visible.map { it.id }.toSet())
                } else {
                    selectedPhoneIds.addAll(visible.map { it.id })
                }
                render()
            }
            favoriteSelectedButton = compactButton(
                secondaryRow,
                "收藏 ${selectedPhoneIds.size}",
                enabled = snapshot.entries.isNotEmpty(),
            ) {
                if (selectedPhoneIds.isEmpty()) { message = "请先勾选 LUT"; render(); return@compactButton }
                val ids = selectedPhoneIds.toSet()
                val targetFav = snapshot.entries.any { it.id in ids && !it.favorite }
                changeLocal { library.setFavorites(ids, targetFav) }
            }
            compactButton(secondaryRow, "移动分组", enabled = snapshot.entries.isNotEmpty()) {
                if (selectedPhoneIds.isEmpty()) { message = "请先勾选 LUT"; render(); return@compactButton }
                assignPhoneGroupsDialog(selectedPhoneIds.toSet())
            }
            compactButton(secondaryRow, "搜索") { searchPhone() }

            val batchRow = actionRow(toolbar)
            compactButton(batchRow, "打包导出选中/全部", enabled = snapshot.entries.isNotEmpty()) {
                if (selectedPhoneIds.isNotEmpty()) exportPhoneZip(selectedPhoneIds.toList())
                else exportPhoneZip(emptyList())
            }
            compactButton(batchRow, "批量删除", enabled = snapshot.entries.isNotEmpty()) {
                if (selectedPhoneIds.isEmpty()) { message = "请先勾选要删除的 LUT"; render(); return@compactButton }
                NxDialogBuilder(this)
                    .setTitle("删除所选 ${selectedPhoneIds.size} 款 LUT？")
                    .setMessage("仅从手机私有仓库删除，不会影响 SD 卡上的文件。")
                    .setNegativeButton("取消", null)
                    .setPositiveButton("删除") { _, _ ->
                        val ids = selectedPhoneIds.toSet()
                        selectedPhoneIds.clear()
                        changeLocal { library.deleteMany(ids) }
                    }.show()
            }

            // 显式分组筛选胶囊条
            toolbar.addView(buildGroupFilterStrip(
                totalCount = snapshot.entries.size,
                favoriteCount = snapshot.entries.count { it.favorite },
                ungroupedCount = snapshot.entries.count { it.groupIds.isEmpty() },
                groups = snapshot.groups.map { g -> Triple(g.id, g.label, snapshot.entries.count { g.id in it.groupIds }) },
                favoritesOnly = phoneFavoritesOnly,
                activeGroupId = phoneGroupFilter,
                onSelectAll = { phoneFavoritesOnly = false; phoneGroupFilter = null; render() },
                onSelectFavorites = { phoneFavoritesOnly = true; phoneGroupFilter = null; render() },
                onSelectGroup = { id -> phoneFavoritesOnly = false; phoneGroupFilter = id; render() },
                onCreateGroup = {
                    inputDialog("新建手机 LUT 分组", "分组名称") { label ->
                        changeLocal { library.createGroup(label) }
                    }
                },
            ))
        }

        if (snapshot.entries.isEmpty()) {
            page.card().also { cardView ->
                cardView.addView(page.text("手机仓库还没有 LUT", 18f))
                cardView.addView(page.text("支持单选/多选 .cube 或直接导入 .zip 压缩包；可按名称/分组/收藏排序和导出分享。", 14f, true))
                button(cardView, "导入 .cube / .zip") { phoneImporter.launch(arrayOf("*/*")) }
            }
            return
        }

        val listCard = page.card("${visible.size} 项手机 LUT")
        if (visible.isEmpty()) {
            listCard.addView(page.text("没有符合当前分组或搜索条件的 LUT", secondary = true))
            button(listCard, "清除筛选") {
                phoneQuery = ""; phoneFavoritesOnly = false; phoneGroupFilter = null; render()
            }
            return
        }

        val list = RecyclerView(this).apply {
            layoutManager = LinearLayoutManager(this@LutLibraryActivity)
            itemAnimator = null
            setHasFixedSize(true)
            adapter = PhoneLookAdapter(visible)
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                minOf(page.dp(520), maxOf(page.dp(150), page.dp(74) * visible.size)),
            )
        }
        listCard.addView(list)
    }

    private fun visiblePhoneEntries(): List<LutLibraryCodec.Entry> {
        val query = phoneQuery.trim()
        return phoneSnapshot.entries.filter { entry ->
            (!phoneFavoritesOnly || entry.favorite) &&
                when (phoneGroupFilter) {
                    null -> true
                    UNGROUPED_FILTER -> entry.groupIds.isEmpty()
                    else -> phoneGroupFilter in entry.groupIds
                } &&
                (query.isEmpty() || entry.label.contains(query, ignoreCase = true) ||
                    entry.filename.contains(query, ignoreCase = true))
        }
    }

    private fun openPhoneSortDialog() {
        val options = arrayOf(
            "按名称 (A → Z)",
            "按名称 (Z → A)",
            "按所属分组归类",
            "收藏置顶",
            "按最近导入",
            "手动调整顺序 (↑ / ↓)",
        )
        NxDialogBuilder(this).setTitle("手机 LUT 排序").setItems(options) { _, which ->
            when (which) {
                0 -> changeLocal { library.sortBy(LutLibraryCodec.SortMode.NAME_ASC) }
                1 -> changeLocal { library.sortBy(LutLibraryCodec.SortMode.NAME_DESC) }
                2 -> changeLocal { library.sortBy(LutLibraryCodec.SortMode.GROUP) }
                3 -> changeLocal { library.sortBy(LutLibraryCodec.SortMode.FAVORITE_FIRST) }
                4 -> changeLocal { library.sortBy(LutLibraryCodec.SortMode.IMPORTED_DESC) }
                5 -> openReorderDialog(
                    title = "手机 LUT 手动顺序",
                    hint = "调整后点击保存；仅更新手机本地库展示顺序。",
                    entries = phoneSnapshot.entries.map { it.id to it.label },
                    saveLabel = "保存顺序",
                ) { ids -> changeLocal { library.reorder(ids) } }
            }
        }.setNegativeButton("取消", null).show()
    }

    private fun openPhoneExportMenu() {
        val hasSelection = selectedPhoneIds.isNotEmpty()
        val actions = buildList {
            if (selectedPhoneIds.size == 1) {
                add("保存选中 .cube")
                add("分享选中 .cube")
            }
            if (hasSelection) {
                add("保存选中为 .zip (${selectedPhoneIds.size} 项)")
                add("分享选中 .zip (${selectedPhoneIds.size} 项)")
            }
            add("保存全部为 .zip (${phoneSnapshot.entries.size} 项)")
            add("分享全部 .zip (${phoneSnapshot.entries.size} 项)")
        }
        NxDialogBuilder(this).setTitle("导出手机 LUT").setItems(actions.toTypedArray()) { _, which ->
            when (actions[which]) {
                "保存选中 .cube" -> {
                    val entry = phoneSnapshot.entries.firstOrNull { it.id == selectedPhoneIds.firstOrNull() } ?: return@setItems
                    exportId = entry.id
                    exportFromCard = false
                    exporter.launch(LutLibraryCodec.sanitizeFilename(entry.label).ifEmpty { "LUT" } + ".cube")
                }
                "分享选中 .cube" -> {
                    val entry = phoneSnapshot.entries.firstOrNull { it.id == selectedPhoneIds.firstOrNull() } ?: return@setItems
                    sharePhoneSingle(entry)
                }
                "保存选中为 .zip (${selectedPhoneIds.size} 项)" -> exportPhoneZip(selectedPhoneIds.toList())
                "分享选中 .zip (${selectedPhoneIds.size} 项)" -> sharePhoneZip(selectedPhoneIds.toList())
                "保存全部为 .zip (${phoneSnapshot.entries.size} 项)" -> exportPhoneZip(emptyList())
                "分享全部 .zip (${phoneSnapshot.entries.size} 项)" -> sharePhoneZip(emptyList())
            }
        }.setNegativeButton("取消", null).show()
    }

    private fun exportPhoneZip(ids: List<String>) {
        zipExportFromCard = false
        zipExportIds = ArrayList(ids)
        zipExporter.launch("nx-phone-luts.zip")
    }

    private fun sharePhoneSingle(entry: LutLibraryCodec.Entry) = work {
        val file = withContext(Dispatchers.IO) {
            val dir = File(cacheDir, "shared").apply { mkdirs() }
            val safe = LutLibraryCodec.sanitizeFilename(entry.label).ifEmpty { "LUT" }
            val target = File(dir, "$safe.cube")
            library.source(entry.id).inputStream().use { incoming ->
                target.outputStream().use { incoming.copyTo(it) }
            }
            target
        }
        launchShareIntent(file, "text/plain", "分享 LUT：${entry.label}")
    }

    private fun sharePhoneZip(ids: List<String>) = work {
        val (file, count) = withContext(Dispatchers.IO) {
            val dir = File(cacheDir, "shared").apply { mkdirs() }
            val target = File(dir, "nx-phone-luts.zip")
            val exported = target.outputStream().use { output -> library.exportZip(ids, output) }
            target to exported
        }
        message = "已准备分享 $count 个 LUT (.zip)"
        launchShareIntent(file, "application/zip", "分享 $count 个 LUT (.zip)")
    }

    private fun managePhoneGroups() {
        val items = arrayOf("新建分组", "重命名分组", "删除分组")
        NxDialogBuilder(this).setTitle("手机 LUT 分组管理").setItems(items) { _, which ->
            when (which) {
                0 -> inputDialog("新建手机 LUT 分组", "分组名称") { label ->
                    changeLocal { library.createGroup(label) }
                    message = "已新建分组 $label"
                }
                1 -> pickGenericGroup("重命名分组", phoneSnapshot.groups.map { it.id to it.label }) { id, oldLabel ->
                    inputDialog("重命名“$oldLabel”", "分组名称", oldLabel) { label ->
                        changeLocal { library.renameGroup(id, label) }
                        message = "分组已重命名为 $label"
                    }
                }
                2 -> pickGenericGroup("删除分组", phoneSnapshot.groups.map { it.id to it.label }) { id, label ->
                    val count = phoneSnapshot.entries.count { id in it.groupIds }
                    NxDialogBuilder(this).setTitle("删除“$label”？")
                        .setMessage("这会从 $count 款手机 LUT 移除此分组，LUT 文件不受影响。")
                        .setNegativeButton("取消", null)
                        .setPositiveButton("删除") { _, _ ->
                            changeLocal { library.deleteGroup(id) }
                            message = "已删除分组 $label"
                        }.show()
                }
            }
        }.setNegativeButton("取消", null).show()
    }

    private fun assignPhoneGroupsDialog(entryIds: Set<String>) {
        if (entryIds.isEmpty()) return
        val groups = phoneSnapshot.groups
        if (groups.isEmpty()) {
            inputDialog("新建分组并移入", "分组名称") { label ->
                changeLocal {
                    val created = library.createGroup(label)
                    library.assignGroups(entryIds, setOf(created.id))
                }
                message = "已新建分组并归入 ${entryIds.size} 项"
            }
            return
        }
        val selectedEntries = phoneSnapshot.entries.filter { it.id in entryIds }
        val common = groups.filter { g -> selectedEntries.all { g.id in it.groupIds } }.mapTo(HashSet()) { it.id }
        val checked = BooleanArray(groups.size) { groups[it].id in common }
        NxDialogBuilder(this).setTitle("移动 / 分配分组 (${selectedEntries.size} 项)")
            .setMultiChoiceItems(groups.map { it.label }.toTypedArray(), checked) { _, which, isChecked ->
                checked[which] = isChecked
            }
            .setNegativeButton("取消", null)
            .setNeutralButton("新建分组") { _, _ ->
                inputDialog("新建分组并移入", "分组名称") { label ->
                    changeLocal {
                        val created = library.createGroup(label)
                        library.moveToGroup(entryIds, created.id)
                    }
                    message = "已移入新建分组 $label"
                }
            }
            .setPositiveButton("应用") { _, _ ->
                val targetGroups = groups.filterIndexed { index, _ -> checked[index] }.mapTo(HashSet()) { it.id }
                changeLocal { library.assignGroups(entryIds, targetGroups) }
                message = "已更新 ${entryIds.size} 款 LUT 的分组"
            }.show()
    }

    private fun searchPhone() {
        searchInputDialog("搜索手机 LUT", phoneQuery) { q ->
            phoneQuery = q
            render()
        }
    }

    private fun phoneActions(entry: LutLibraryCodec.Entry) {
        val index = phoneSnapshot.entries.indexOfFirst { it.id == entry.id }
        if (index < 0 || busy) return
        val actions = mutableListOf(
            if (entry.favorite) "取消收藏" else "加入收藏",
            "移动 / 分配分组",
            "重命名",
            "保存 .cube",
            "分享 .cube",
        )
        if (index > 0) actions += "上移"
        if (index < phoneSnapshot.entries.lastIndex) actions += "下移"
        actions += "详细信息"
        actions += "删除"
        NxDialogBuilder(this).setTitle(entry.label).setItems(actions.toTypedArray()) { _, which ->
            when (actions[which]) {
                "加入收藏" -> changeLocal { library.setFavorites(setOf(entry.id), true) }
                "取消收藏" -> changeLocal { library.setFavorites(setOf(entry.id), false) }
                "移动 / 分配分组" -> assignPhoneGroupsDialog(setOf(entry.id))
                "重命名" -> phoneRename(entry)
                "保存 .cube" -> {
                    exportId = entry.id
                    exportFromCard = false
                    exporter.launch(LutLibraryCodec.sanitizeFilename(entry.label).ifEmpty { "LUT" } + ".cube")
                }
                "分享 .cube" -> sharePhoneSingle(entry)
                "上移" -> changeLocal { library.move(entry.id, -1) }
                "下移" -> changeLocal { library.move(entry.id, 1) }
                "详细信息" -> {
                    val groupNames = entry.groupIds.mapNotNull { gid ->
                        phoneSnapshot.groups.firstOrNull { it.id == gid }?.label
                    }.joinToString("、").ifEmpty { "未分组" }
                    NxDialogBuilder(this).setTitle(entry.label)
                        .setMessage("${entry.filename}\n${entry.grid} × ${entry.grid} × ${entry.grid}\n分组：$groupNames\n收藏：${if (entry.favorite) "是" else "否"}\n输入下限：${entry.domainMin.joinToString()}\n输入上限：${entry.domainMax.joinToString()}\n保存在手机私有仓库")
                        .setPositiveButton("确定", null).show()
                }
                "删除" -> NxDialogBuilder(this).setTitle("删除 ${entry.label}？")
                    .setMessage("将从手机私有仓库删除。SD 卡上的 LUT 不受影响。")
                    .setNegativeButton("取消", null).setPositiveButton("删除") { _, _ ->
                        selectedPhoneIds.remove(entry.id)
                        changeLocal { library.delete(entry.id) }
                    }.show()
            }
        }.setNegativeButton("取消", null).show()
    }

    private fun phoneRename(entry: LutLibraryCodec.Entry) {
        inputDialog("重命名", "LUT 名称", entry.label) { name ->
            changeLocal { library.rename(entry.id, name) }
        }
    }

    // =========================================================================
    // 2. SD 卡直插管理（显式导入/导出/排序/分组筛选条 + 批量操作）
    // =========================================================================
    private fun renderCard() {
        val snapshot = card
        if (snapshot == null) {
            page.card().also { cardView ->
                cardView.addView(page.text("直接管理相机 SD 卡", 20f))
                cardView.addView(page.text("不需要连接相机。选择卡里的 nx300m-mod 文件夹后，可直接导入 .cube/.zip、导出打包、排序、分组、收藏与混合；App 不碰照片。", 14f, true))
                button(cardView, "选择 nx300m-mod 文件夹") { treePicker.launch(null) }
            }
            return
        }
        val visible = visibleCardLooks()
        page.card("插入式 SD 卡").also { summary ->
            summary.addView(page.text("${snapshot.looks.size} 款 LUT · ${snapshot.favorites.size} 款收藏 · ${snapshot.groups.size} 个分组", 16f))
            summary.addView(page.text("目录：${snapshot.rootLabel} · 离线读写，写入后逐文件回读", 13f, true))
            val filters = buildList {
                if (cardFavoritesOnly) add("仅收藏")
                when (cardGroupFilter) {
                    null -> Unit
                    UNGROUPED_FILTER -> add("未分组")
                    else -> snapshot.groups.firstOrNull { it.id == cardGroupFilter }?.let { add("分组：${it.label}") }
                }
                if (cardQuery.isNotBlank()) add("搜索：$cardQuery")
            }.ifEmpty { listOf("全部 LUT") }
            summary.addView(page.text("视图：${filters.joinToString(" · ")} · 显示 ${visible.size} 项", 13f, true))

            // 显式一等公民主操作栏：导入 / 导出 / 排序 / 分组管理
            val primaryRow = actionRow(summary)
            compactButton(primaryRow, "导入") {
                cardImporter.launch(arrayOf("text/plain", "application/octet-stream", "application/zip", "*/*"))
            }
            compactButton(primaryRow, "导出") { openCardExportMenu() }
            compactButton(primaryRow, "排序") { openCardSortDialog() }
            compactButton(primaryRow, "分组管理") { manageGroups() }

            // 批量选择与分类操作行
            val selectionRow = actionRow(summary)
            selectAllButton = compactButton(selectionRow, if (visible.isNotEmpty() && visible.all { it.id in selectedCardIds }) "取消全选" else "全选 (${visible.size})") {
                if (visible.isNotEmpty() && visible.all { it.id in selectedCardIds }) selectedCardIds.removeAll(visible.map { it.id }.toSet())
                else selectedCardIds.addAll(visible.map { it.id })
                render()
            }
            favoriteSelectedButton = compactButton(selectionRow, "收藏 ${selectedCardIds.size}") { setCardFavorites(true) }
            compactButton(selectionRow, "取消收藏") { setCardFavorites(false) }
            compactButton(selectionRow, "移动分组") { assignSelectedGroups() }

            // 第三行：搜索 / 混合 / 换卡
            val toolsRow = actionRow(summary)
            compactButton(toolsRow, "搜索") { searchCard() }
            compactButton(toolsRow, "创建混合") { openBlendDialog() }
            compactButton(toolsRow, "更换卡目录") { treePicker.launch(null) }

            // 显式分组筛选胶囊条
            summary.addView(buildGroupFilterStrip(
                totalCount = snapshot.looks.size,
                favoriteCount = snapshot.favorites.size,
                ungroupedCount = snapshot.looks.count { it.groups.isEmpty() },
                groups = snapshot.groups.map { g -> Triple(g.id, g.label, snapshot.count(g.id)) },
                favoritesOnly = cardFavoritesOnly,
                activeGroupId = cardGroupFilter,
                onSelectAll = { cardFavoritesOnly = false; cardGroupFilter = null; render() },
                onSelectFavorites = { cardFavoritesOnly = true; cardGroupFilter = null; render() },
                onSelectGroup = { id -> cardFavoritesOnly = false; cardGroupFilter = id; render() },
                onCreateGroup = {
                    inputDialog("新建 SD 卡 LUT 分组", "分组名称") { label ->
                        val target = cardLibrary ?: return@inputDialog
                        work {
                            useCardSnapshot(withContext(Dispatchers.IO) { target.createGroup(label) })
                            message = "已新建分组 $label"
                        }
                    }
                },
            ))
        }

        val listCard = page.card("${visible.size} 个结果")
        if (visible.isEmpty()) {
            listCard.addView(page.text(if (snapshot.looks.isEmpty()) "卡内目录为空" else "没有符合当前筛选的 LUT", secondary = true))
            if (snapshot.looks.isNotEmpty()) button(listCard, "清除筛选") { clearCardFilters() }
            return
        }
        val list = RecyclerView(this).apply {
            layoutManager = LinearLayoutManager(this@LutLibraryActivity)
            itemAnimator = null
            setHasFixedSize(true)
            adapter = CardLookAdapter(visible)
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                minOf(page.dp(520), maxOf(page.dp(150), page.dp(74) * visible.size)),
            )
        }
        listCard.addView(list)
    }

    private fun openCardSortDialog() {
        if (card == null) return
        val options = arrayOf(
            "按名称 (A → Z)",
            "按名称 (Z → A)",
            "按分组归类",
            "收藏置顶",
            "手动调整顺序 (↑ / ↓)",
        )
        NxDialogBuilder(this).setTitle("SD 卡 LUT 排序").setItems(options) { _, which ->
            val target = cardLibrary ?: return@setItems
            when (which) {
                0 -> work {
                    useCardSnapshot(withContext(Dispatchers.IO) { target.sortLooks(CardLutOrderHelper.CardSortMode.NAME_ASC) })
                    message = "已按名称 A→Z 排序并写入 looks.txt"
                }
                1 -> work {
                    useCardSnapshot(withContext(Dispatchers.IO) { target.sortLooks(CardLutOrderHelper.CardSortMode.NAME_DESC) })
                    message = "已按名称 Z→A 排序并写入 looks.txt"
                }
                2 -> work {
                    useCardSnapshot(withContext(Dispatchers.IO) { target.sortLooks(CardLutOrderHelper.CardSortMode.GROUP) })
                    message = "已按分组排序并写入 looks.txt"
                }
                3 -> work {
                    useCardSnapshot(withContext(Dispatchers.IO) { target.sortLooks(CardLutOrderHelper.CardSortMode.FAVORITE_FIRST) })
                    message = "已将收藏置顶并写入 looks.txt"
                }
                4 -> openCardReorder()
            }
        }.setNegativeButton("取消", null).show()
    }

    private fun openCardExportMenu() {
        val snapshot = card ?: return
        val exportableSelected = selectedCardIds.filter { it != snapshot.protectedId }
        val actions = buildList {
            if (exportableSelected.size == 1) {
                add("保存选中 .cube")
                add("分享选中 .cube")
            }
            if (exportableSelected.isNotEmpty()) {
                add("保存选中为 .zip (${exportableSelected.size} 项)")
                add("分享选中 .zip (${exportableSelected.size} 项)")
            }
            add("保存全卡源表为 .zip")
            add("分享全卡源表 .zip")
        }
        NxDialogBuilder(this).setTitle("导出 SD 卡 LUT").setItems(actions.toTypedArray()) { _, which ->
            when (actions[which]) {
                "保存选中 .cube" -> {
                    val id = exportableSelected.firstOrNull() ?: return@setItems
                    val look = snapshot.looks.firstOrNull { it.id == id } ?: return@setItems
                    exportId = look.id
                    exportFromCard = true
                    exporter.launch(LutLibraryCodec.sanitizeFilename(look.label).ifEmpty { look.id } + ".cube")
                }
                "分享选中 .cube" -> {
                    val id = exportableSelected.firstOrNull() ?: return@setItems
                    shareCardSingle(id)
                }
                "保存选中为 .zip (${exportableSelected.size} 项)" -> exportCardZip(exportableSelected)
                "分享选中 .zip (${exportableSelected.size} 项)" -> shareCardZip(exportableSelected)
                "保存全卡源表为 .zip" -> exportCardZip(emptyList())
                "分享全卡源表 .zip" -> shareCardZip(emptyList())
            }
        }.setNegativeButton("取消", null).show()
    }

    private fun exportCardZip(ids: List<String>) {
        zipExportFromCard = true
        zipExportIds = ArrayList(ids)
        zipExporter.launch("nx-card-luts.zip")
    }

    private fun shareCardSingle(id: String) {
        val target = cardLibrary ?: return
        work {
            val (label, file) = withContext(Dispatchers.IO) {
                val (name, bytes) = target.exportMasterBytes(id)
                val dir = File(cacheDir, "shared").apply { mkdirs() }
                val safe = LutLibraryCodec.sanitizeFilename(name).ifEmpty { id }
                val outFile = File(dir, "$safe.cube")
                outFile.writeBytes(bytes)
                name to outFile
            }
            launchShareIntent(file, "text/plain", "分享 LUT：$label")
        }
    }

    private fun shareCardZip(ids: List<String>) {
        val target = cardLibrary ?: return
        work {
            val (file, count) = withContext(Dispatchers.IO) {
                val dir = File(cacheDir, "shared").apply { mkdirs() }
                val outFile = File(dir, "nx-card-luts.zip")
                val snapshot = target.refresh()
                val requested = if (ids.isEmpty()) snapshot.looks.map { it.id } else ids
                val candidates = requested.filter { it != snapshot.protectedId }.distinct()
                val payload = candidates.mapNotNull { id ->
                    runCatching { target.exportMasterBytes(id) }.getOrNull()
                }
                require(payload.isNotEmpty()) { "所选 LUT 没有保留 source.cube，无法打包分享" }
                outFile.outputStream().use { LutLibraryCodec.writeCubeZip(payload, it) }
                outFile to payload.size
            }
            message = "已准备分享 $count 个卡内 LUT (.zip)"
            launchShareIntent(file, "application/zip", "分享 $count 个卡内 LUT (.zip)")
        }
    }

    // =========================================================================
    // 3. 在线相机工作区（显式导入指引/导出提示/在线排序/App 本地分组协同）
    // =========================================================================
    private fun renderCamera() {
        val current = NxApp.camera
        if (current == null) {
            page.card("相机工作区").also { c ->
                c.addView(page.text("连接相机后，可切换、重命名、排序相机上的 LUT。", 14f, true))
                c.addView(page.text("未连接相机时，仍可切换到「SD 卡」直插或「手机」仓库管理全部 LUT。", 13f, true))
                val row = actionRow(c)
                compactButton(row, "去管理手机 LUT") {
                    area = Area.PHONE; render(); if (!localLoaded) refresh()
                }
                compactButton(row, "去管理 SD 卡") {
                    area = Area.CARD; render(); if (card == null) openSavedCard()
                }
            }
            return
        }
        pendingWirelessCard()
        val snapshot = state.takeIf { loadedCamera === current }
        if (snapshot == null) {
            if (!busy) page.card().addView(page.text("尚未读取相机 LUT。点击刷新重试。", secondary = true))
            return
        }

        val status = page.card("当前色彩")
        status.addView(page.text(if (snapshot.stock) "原厂色彩" else snapshot.looks.firstOrNull { it.id == snapshot.selectedId }?.label ?: "当前选择无效", 19f))
        val tuneSummary = if (snapshot.tuneSupported && !snapshot.stock && !snapshot.tune.isZero()) {
            " · ${snapshot.tune.describe()}"
        } else ""
        status.addView(page.text(stageText(snapshot) + tuneSummary, 13f, true))
        if (snapshot.persistenceSupported) status.addView(page.text(
            if (snapshot.persistent) "已保存到相机卡" else "未保存到卡，仅本次有效", 13f, true))
        button(status, "恢复原厂色彩", snapshot.writable && !snapshot.stock) { applyLook(current, null, null) }
        if (!snapshot.writable) status.addView(page.text("相机 LUT 模块尚未就绪，当前只能查看列表。", 13f, true))

        val visible = visibleCameraLooks(snapshot)
        page.card("相机 LUT 管理").also { toolbar ->
            toolbar.addView(page.text("${snapshot.looks.size} 款机内 LUT · 显示 ${visible.size} 项（本地标签仅辅助 App 筛选与排序）", 13f, true))
            val primaryRow = actionRow(toolbar)
            compactButton(primaryRow, "导入") { openCameraImportEntry(current) }
            compactButton(primaryRow, "导出") { openCameraExportGuide() }
            compactButton(primaryRow, "排序") { openCameraSortDialog(current, snapshot) }
            compactButton(primaryRow, "分组管理") { manageCameraLocalGroups() }

            val secondaryRow = actionRow(toolbar)
            selectAllButton = compactButton(
                secondaryRow,
                if (visible.isNotEmpty() && visible.all { it.id in selectedCameraIds }) "取消全选" else "全选 (${visible.size})",
                enabled = visible.isNotEmpty(),
            ) {
                if (visible.isNotEmpty() && visible.all { it.id in selectedCameraIds }) {
                    selectedCameraIds.removeAll(visible.map { it.id }.toSet())
                } else {
                    selectedCameraIds.addAll(visible.map { it.id })
                }
                render()
            }
            favoriteSelectedButton = compactButton(
                secondaryRow,
                "收藏 ${selectedCameraIds.size}",
                enabled = visible.isNotEmpty(),
            ) {
                if (selectedCameraIds.isEmpty()) { message = "请先勾选 LUT"; render(); return@compactButton }
                val ids = selectedCameraIds.toSet()
                val nextFavs = cameraMeta.favorites.toMutableSet()
                val add = ids.any { it !in nextFavs }
                if (add) nextFavs += ids else nextFavs -= ids
                saveCameraLocalMeta(cameraMeta.copy(favorites = nextFavs))
                message = if (add) "已标记 ${ids.size} 项为本地收藏" else "已取消 ${ids.size} 项本地收藏"
                render()
            }
            compactButton(secondaryRow, "移动分组", enabled = visible.isNotEmpty()) {
                if (selectedCameraIds.isEmpty()) { message = "请先勾选 LUT"; render(); return@compactButton }
                assignCameraLocalGroupsDialog(selectedCameraIds.toSet())
            }
            compactButton(secondaryRow, "搜索") {
                searchInputDialog("搜索相机 LUT", cameraQuery) { q ->
                    cameraQuery = q
                    render()
                }
            }

            toolbar.addView(buildGroupFilterStrip(
                totalCount = snapshot.looks.size,
                favoriteCount = snapshot.looks.count { it.id in cameraMeta.favorites },
                ungroupedCount = snapshot.looks.count { cameraMeta.members[it.id].isNullOrEmpty() },
                groups = cameraMeta.groups.map { g ->
                    Triple(g.id, g.label, snapshot.looks.count { g.id in cameraMeta.members[it.id].orEmpty() })
                },
                favoritesOnly = cameraFavoritesOnly,
                activeGroupId = cameraGroupFilter,
                onSelectAll = { cameraFavoritesOnly = false; cameraGroupFilter = null; render() },
                onSelectFavorites = { cameraFavoritesOnly = true; cameraGroupFilter = null; render() },
                onSelectGroup = { id -> cameraFavoritesOnly = false; cameraGroupFilter = id; render() },
                onCreateGroup = {
                    inputDialog("新建相机本地分组", "分组名称") { label ->
                        val normalized = LutLibraryCodec.validateGroupLabel(label)
                        require(cameraMeta.groups.none { it.label.equals(normalized, ignoreCase = true) }) { "已有同名分组" }
                        val created = LutLibraryCodec.Group(LutLibraryCodec.createGroupId(), normalized)
                        saveCameraLocalMeta(cameraMeta.copy(groups = cameraMeta.groups + created))
                        message = "已新建本地分组 $normalized"
                        render()
                    }
                },
            ))
        }

        if (visible.isEmpty()) {
            page.card().also { empty ->
                empty.addView(page.text("没有符合当前筛选的相机 LUT", secondary = true))
                button(empty, "清除筛选") {
                    cameraQuery = ""; cameraFavoritesOnly = false; cameraGroupFilter = null; render()
                }
            }
            return
        }

        visible.forEach { look ->
            val cardView = page.card()
            val row = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
            }
            val check = MaterialCheckBox(this).apply {
                isChecked = look.id in selectedCameraIds
                contentDescription = "勾选 ${look.label}"
                setOnCheckedChangeListener { _, checked ->
                    if (checked) selectedCameraIds += look.id else selectedCameraIds -= look.id
                    favoriteSelectedButton?.text = "收藏 ${selectedCameraIds.size}"
                    val all = visible.isNotEmpty() && visible.all { it.id in selectedCameraIds }
                    selectAllButton?.text = if (all) "取消全选" else "全选 (${visible.size})"
                }
            }
            row.addView(check, LinearLayout.LayoutParams(page.dp(44), page.dp(44)))

            val labels = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
            val favPrefix = if (look.id in cameraMeta.favorites) "★ " else ""
            labels.addView(page.text(favPrefix + look.label, 17f))
            val selected = snapshot.selectionValid && !snapshot.stock && snapshot.selectedId == look.id
            val groupTags = cameraMeta.members[look.id].orEmpty()
                .mapNotNull { gid -> cameraMeta.groups.firstOrNull { it.id == gid }?.label }
                .joinToString("、")
            val detail = buildString {
                append(when {
                    !look.tableValid -> "文件不可用"
                    selected -> "当前选择" + if (snapshot.strengthSupported) " · ${snapshot.strength}%" else ""
                    else -> "已在相机"
                })
                if (groupTags.isNotEmpty()) append(" · $groupTags")
            }
            labels.addView(page.text(detail, 13f, true))
            row.addView(labels, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))

            row.addView(androidx.appcompat.widget.AppCompatImageButton(this).apply {
                setImageResource(R.drawable.ic_gallery_more)
                imageTintList = android.content.res.ColorStateList.valueOf(color(R.color.nx_on_surface))
                setBackgroundColor(android.graphics.Color.TRANSPARENT)
                contentDescription = "${look.label}，更多操作"
                isEnabled = !busy
                setOnClickListener {
                    if (!busy) cameraLookActions(current, snapshot, look)
                }
            }, LinearLayout.LayoutParams(page.dp(44), page.dp(44)))

            cardView.addView(row)
            cardView.minimumHeight = page.dp(72)
            labels.isFocusable = true
            labels.isEnabled = !busy && snapshot.writable && look.selectable && look.tableValid
            GalleryChrome.press(labels)
            labels.setOnClickListener {
                if (!busy && snapshot.writable && look.selectable && look.tableValid) selectCameraLook(current, snapshot, look)
            }
        }
    }

    private fun visibleCameraLooks(snapshot: ExposureControls.LooksState): List<ExposureControls.Look> {
        val rank = cameraLocalSortOrder.withIndex().associate { it.value to it.index }
        val baseOrdered = if (rank.isEmpty()) snapshot.looks else {
            snapshot.looks.sortedBy { rank[it.id] ?: Int.MAX_VALUE }
        }
        val query = cameraQuery.trim()
        return baseOrdered.filter { look ->
            (!cameraFavoritesOnly || look.id in cameraMeta.favorites) &&
                when (cameraGroupFilter) {
                    null -> true
                    UNGROUPED_FILTER -> cameraMeta.members[look.id].isNullOrEmpty()
                    else -> cameraGroupFilter in cameraMeta.members[look.id].orEmpty()
                } &&
                (query.isEmpty() || look.label.contains(query, ignoreCase = true) || look.id.contains(query, ignoreCase = true))
        }
    }

    private fun pendingWirelessCard() {
        val uri = pendingWirelessUri ?: return
        val name = pendingWirelessName
        page.card("无线导入未完成").also { c ->
            c.addView(page.text("上次导入未完成：$name\n可以重新尝试；相同内容不会在相机上重复写入。", 13f, true))
            val row = actionRow(c)
            compactButton(row, "重试导入") { startWirelessImport(uri, name) }
            compactButton(row, "放弃") {
                pendingWirelessUri = null
                pendingWirelessName = ""
                message = ""
                render()
            }
        }
    }

    private fun openCameraImportEntry(camera: NxCamera) {
        if (camera.profile.looksImport) {
            wirelessImporter.launch(arrayOf("*/*"))
        } else {
            openCameraImportGuide()
        }
    }

    private fun openCameraImportGuide() {
        NxDialogBuilder(this)
            .setTitle("导入 LUT")
            .setMessage("当前相机固件不支持无线导入 LUT，请先更新相机端服务。更新后连接相机，在本页点击「导入」选择 .cube 文件，App 会在手机上编译直表与原厂组合表后无线写入。你也可以：\n1. 先导入到「手机」本地仓库整理、分组和导出；\n2. 或插上读卡器后在「SD 卡」页签直接批量导入 .cube / .zip 并自动编译 9×9×9 表。")
            .setPositiveButton("导入到手机库") { _, _ ->
                area = Area.PHONE
                render()
                phoneImporter.launch(arrayOf("*/*"))
            }
            .setNeutralButton("去 SD 卡页签") { _, _ ->
                area = Area.CARD
                render()
                if (card == null) openSavedCard()
            }
            .setNegativeButton("取消", null)
            .show()
    }

    private fun openCameraExportGuide() {
        NxDialogBuilder(this)
            .setTitle("导出 LUT")
            .setMessage("原始 .cube 文件保存在相机卡或手机本地库中。若要打包导出为 .cube / .zip 分享，请切换到「SD 卡」或「手机」页签直接一键导出。")
            .setPositiveButton("去手机导出") { _, _ ->
                area = Area.PHONE
                render()
                if (!localLoaded) refresh()
            }
            .setNeutralButton("去 SD 卡导出") { _, _ ->
                area = Area.CARD
                render()
                if (card == null) openSavedCard()
            }
            .setNegativeButton("关闭", null)
            .show()
    }

    private fun openCameraSortDialog(camera: NxCamera, snapshot: ExposureControls.LooksState) {
        val canWrite = snapshot.orderSupported && !snapshot.orderVersion.isNullOrBlank()
        val options = buildList {
            add("按名称 (A → Z)")
            add("按名称 (Z → A)")
            add("按本地分组归类")
            add("本地收藏置顶")
            if (canWrite) add("手动调整顺序 (↑ / ↓)")
        }
        val suffix = if (canWrite) "（将写入相机卡）" else "（旧固件：仅调整 App 内显示顺序）"
        NxDialogBuilder(this).setTitle("相机 LUT 排序$suffix").setItems(options.toTypedArray()) { _, which ->
            if (which == 4 && canWrite) {
                openCameraReorder()
                return@setItems
            }
            val mode = when (which) {
                0 -> CardLutOrderHelper.CardSortMode.NAME_ASC
                1 -> CardLutOrderHelper.CardSortMode.NAME_DESC
                2 -> CardLutOrderHelper.CardSortMode.GROUP
                else -> CardLutOrderHelper.CardSortMode.FAVORITE_FIRST
            }
            val groupLabelById = cameraMeta.groups.associate { it.id to it.label }
            val orderedIds = CardLutOrderHelper.sortLookIds(
                candidates = snapshot.looks.map { look ->
                    CardLutOrderHelper.SortCandidate(
                        id = look.id,
                        label = look.label,
                        favorite = look.id in cameraMeta.favorites,
                        groupLabels = cameraMeta.members[look.id].orEmpty().mapNotNull { groupLabelById[it] },
                    )
                },
                protectedId = snapshot.baseId,
                mode = mode,
            )
            if (canWrite) {
                val version = snapshot.orderVersion!!
                work {
                    try {
                        val result = camera.reorderLooks(version, orderedIds)
                        check(NxApp.camera === camera) { "相机连接已变化，请刷新" }
                        loadedCamera = camera
                        state = result
                        cameraLocalSortOrder = emptyList()
                        message = "已按新顺序写入相机卡（${orderedIds.size} 项）"
                    } catch (error: CancellationException) {
                        throw error
                    } catch (error: Exception) {
                        message = reorderError(error)
                    }
                }
            } else {
                cameraLocalSortOrder = orderedIds
                message = "已按本地视图重排（当前相机固件不支持无线写回顺序）"
                render()
            }
        }.setNegativeButton("取消", null).show()
    }

    private fun manageCameraLocalGroups() {
        val items = arrayOf("新建本地分组", "重命名本地分组", "删除本地分组")
        NxDialogBuilder(this).setTitle("相机本地分组管理").setItems(items) { _, which ->
            when (which) {
                0 -> inputDialog("新建相机本地分组", "分组名称") { label ->
                    val normalized = LutLibraryCodec.validateGroupLabel(label)
                    require(cameraMeta.groups.none { it.label.equals(normalized, ignoreCase = true) }) { "已有同名分组" }
                    val created = LutLibraryCodec.Group(LutLibraryCodec.createGroupId(), normalized)
                    saveCameraLocalMeta(cameraMeta.copy(groups = cameraMeta.groups + created))
                    message = "已新建本地分组 $normalized"
                    render()
                }
                1 -> pickGenericGroup("重命名本地分组", cameraMeta.groups.map { it.id to it.label }) { id, oldLabel ->
                    inputDialog("重命名“$oldLabel”", "分组名称", oldLabel) { label ->
                        val normalized = LutLibraryCodec.validateGroupLabel(label)
                        require(cameraMeta.groups.none { it.id != id && it.label.equals(normalized, ignoreCase = true) }) { "已有同名分组" }
                        saveCameraLocalMeta(cameraMeta.copy(groups = cameraMeta.groups.map {
                            if (it.id == id) it.copy(label = normalized) else it
                        }))
                        message = "本地分组已重命名为 $normalized"
                        render()
                    }
                }
                2 -> pickGenericGroup("删除本地分组", cameraMeta.groups.map { it.id to it.label }) { id, label ->
                    val nextMembers = LinkedHashMap<String, List<String>>()
                    cameraMeta.members.forEach { (lookId, gids) ->
                        val rest = gids - id
                        if (rest.isNotEmpty()) nextMembers[lookId] = rest
                    }
                    if (cameraGroupFilter == id) cameraGroupFilter = null
                    saveCameraLocalMeta(cameraMeta.copy(groups = cameraMeta.groups.filterNot { it.id == id }, members = nextMembers))
                    message = "已删除本地分组 $label"
                    render()
                }
            }
        }.setNegativeButton("取消", null).show()
    }

    private fun assignCameraLocalGroupsDialog(lookIds: Set<String>) {
        if (lookIds.isEmpty()) return
        val groups = cameraMeta.groups
        if (groups.isEmpty()) {
            inputDialog("新建本地分组并移入", "分组名称") { label ->
                val normalized = LutLibraryCodec.validateGroupLabel(label)
                val created = LutLibraryCodec.Group(LutLibraryCodec.createGroupId(), normalized)
                val nextMembers = LinkedHashMap(cameraMeta.members)
                lookIds.forEach { nextMembers[it] = listOf(created.id) }
                saveCameraLocalMeta(cameraMeta.copy(groups = cameraMeta.groups + created, members = nextMembers))
                message = "已新建分组并归入 ${lookIds.size} 项"
                render()
            }
            return
        }
        val common = groups.filter { g -> lookIds.all { lid -> g.id in cameraMeta.members[lid].orEmpty() } }.mapTo(HashSet()) { it.id }
        val checked = BooleanArray(groups.size) { groups[it].id in common }
        NxDialogBuilder(this).setTitle("分配本地分组 (${lookIds.size} 项)")
            .setMultiChoiceItems(groups.map { it.label }.toTypedArray(), checked) { _, which, isChecked ->
                checked[which] = isChecked
            }
            .setNegativeButton("取消", null)
            .setPositiveButton("应用") { _, _ ->
                val chosen = groups.filterIndexed { index, _ -> checked[index] }.map { it.id }
                val nextMembers = LinkedHashMap(cameraMeta.members)
                lookIds.forEach { lid ->
                    if (chosen.isEmpty()) nextMembers.remove(lid) else nextMembers[lid] = chosen
                }
                saveCameraLocalMeta(cameraMeta.copy(members = nextMembers))
                message = "已更新 ${lookIds.size} 款相机 LUT 的本地分组"
                render()
            }.show()
    }

    private fun cameraLookActions(
        camera: NxCamera,
        snapshot: ExposureControls.LooksState,
        look: ExposureControls.Look,
    ) {
        val canManage = snapshot.manageSupported && look.id != snapshot.baseId && snapshot.orderVersion != null
        val actions = buildList {
            if (look.id in cameraMeta.favorites) add("取消本地收藏") else add("加入本地收藏")
            add("分配本地分组")
            if (canManage) {
                add("重命名（写入相机）")
                add("删除并备份（写入相机）")
            }
        }
        NxDialogBuilder(this).setTitle(look.label).setItems(actions.toTypedArray()) { _, which ->
            when (actions[which]) {
                "加入本地收藏" -> {
                    saveCameraLocalMeta(cameraMeta.copy(favorites = cameraMeta.favorites + look.id))
                    render()
                }
                "取消本地收藏" -> {
                    saveCameraLocalMeta(cameraMeta.copy(favorites = cameraMeta.favorites - look.id))
                    render()
                }
                "分配本地分组" -> assignCameraLocalGroupsDialog(setOf(look.id))
                "重命名（写入相机）" -> {
                    val version = snapshot.orderVersion ?: return@setItems
                    inputDialog("重命名相机 LUT", "LUT 名称", look.label) { label ->
                        work {
                            try {
                                val result = camera.renameDeployedLook(look.id, version, label)
                                check(NxApp.camera === camera) { "相机连接已变化，请刷新" }
                                loadedCamera = camera
                                state = result
                                message = "已重命名相机上的 LUT；未应用或拍摄"
                            } catch (error: CancellationException) {
                                throw error
                            } catch (error: Exception) {
                                message = manageError(error)
                            }
                        }
                    }
                }
                "删除并备份（写入相机）" -> {
                    val version = snapshot.orderVersion ?: return@setItems
                    NxDialogBuilder(this).setTitle("删除 ${look.label}？")
                        .setMessage("先把 looks/${look.id} 移到相机卡上的 .state/lut-backups，再从 looks.txt 移除。不会删除照片、原厂关或原图微调。当前选择或被混合配方引用的风格会被相机拒绝。")
                        .setNegativeButton("取消", null)
                        .setPositiveButton("删除") { _, _ ->
                            work {
                                try {
                                    val result = camera.deleteDeployedLook(look.id, version)
                                    check(NxApp.camera === camera) { "相机连接已变化，请刷新" }
                                    loadedCamera = camera
                                    state = result
                                    message = "已移出相机目录，备份保存在卡的 .state/lut-backups"
                                } catch (error: CancellationException) {
                                    throw error
                                } catch (error: Exception) {
                                    message = manageError(error)
                                }
                            }
                        }.show()
                }
            }
        }.setNegativeButton("取消", null).show()
    }

    private fun loadCameraLocalMeta(): CameraLocalMeta {
        val raw = cameraPrefs.getString("meta_v1", null) ?: return CameraLocalMeta()
        return runCatching {
            val obj = MiniJson.parseObject(raw)
            val groups = MiniJson.arr(obj["groups"]).orEmpty().mapNotNull { item ->
                val g = MiniJson.obj(item) ?: return@mapNotNull null
                val id = MiniJson.str(g, "id") ?: return@mapNotNull null
                val label = MiniJson.str(g, "label") ?: return@mapNotNull null
                LutLibraryCodec.Group(id, label)
            }
            val knownGroups = groups.mapTo(HashSet()) { it.id }
            val members = LinkedHashMap<String, List<String>>()
            MiniJson.obj(obj["members"])?.forEach { (lookId, value) ->
                val gids = MiniJson.stringList(value).filter { it in knownGroups }.distinct()
                if (gids.isNotEmpty()) members[lookId] = gids
            }
            val favs = MiniJson.stringList(obj["favorites"]).toSet()
            CameraLocalMeta(groups, members, favs)
        }.getOrDefault(CameraLocalMeta())
    }

    private fun saveCameraLocalMeta(next: CameraLocalMeta) {
        cameraMeta = next
        val json = buildString {
            append("{\"groups\":[")
            next.groups.forEachIndexed { idx, g ->
                if (idx > 0) append(',')
                append("{\"id\":\"").append(escapeJson(g.id)).append("\",\"label\":\"").append(escapeJson(g.label)).append("\"}")
            }
            append("],\"members\":{")
            var firstMember = true
            next.members.forEach { (lid, gids) ->
                if (!firstMember) append(',')
                firstMember = false
                append("\"").append(escapeJson(lid)).append("\":[")
                    .append(gids.joinToString(",") { "\"${escapeJson(it)}\"" }).append(']')
            }
            append("},\"favorites\":[")
            append(next.favorites.joinToString(",") { "\"${escapeJson(it)}\"" })
            append("]}")
        }
        cameraPrefs.edit().putString("meta_v1", json).apply()
    }

    private fun escapeJson(value: String): String =
        value.replace("\\", "\\\\").replace("\"", "\\\"").replace("\n", "\\n").replace("\r", "\\r")

    // =========================================================================
    // 公共辅助 UI 组件：分组筛选胶囊条、操作行、分享、卡片逻辑
    // =========================================================================
    private fun actionRow(parent: LinearLayout): LinearLayout = LinearLayout(this).apply {
        orientation = LinearLayout.HORIZONTAL
        gravity = Gravity.CENTER_VERTICAL
        layoutParams = LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        ).apply { topMargin = page.dp(6) }
        parent.addView(this)
    }

    private fun buildGroupFilterStrip(
        totalCount: Int,
        favoriteCount: Int,
        ungroupedCount: Int,
        groups: List<Triple<String, String, Int>>,
        favoritesOnly: Boolean,
        activeGroupId: String?,
        onSelectAll: () -> Unit,
        onSelectFavorites: () -> Unit,
        onSelectGroup: (String) -> Unit,
        onCreateGroup: () -> Unit,
    ): HorizontalScrollView {
        val row = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, page.dp(8), 0, page.dp(2))
        }
        fun chip(label: String, selected: Boolean, onClick: () -> Unit) {
            val tv = TextView(this).apply {
                text = label
                textSize = 13f
                typeface = if (selected) android.graphics.Typeface.DEFAULT_BOLD else android.graphics.Typeface.DEFAULT
                setTextColor(color(if (selected) R.color.nx_primary else R.color.nx_on_surface))
                background = GradientDrawable().apply {
                    shape = GradientDrawable.RECTANGLE
                    cornerRadius = page.dp(18).toFloat()
                    setColor(color(if (selected) R.color.nx_surface_variant else R.color.nx_surface))
                }
                setPadding(page.dp(12), page.dp(7), page.dp(12), page.dp(7))
                layoutParams = LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                ).apply { marginEnd = page.dp(6) }
                GalleryChrome.press(this)
                setOnClickListener { if (!busy) onClick() }
            }
            row.addView(tv)
        }
        chip("全部 ($totalCount)", !favoritesOnly && activeGroupId == null, onSelectAll)
        chip("★ 收藏 ($favoriteCount)", favoritesOnly, onSelectFavorites)
        groups.forEach { (id, label, count) ->
            chip("$label ($count)", !favoritesOnly && activeGroupId == id) { onSelectGroup(id) }
        }
        chip("未分组 ($ungroupedCount)", !favoritesOnly && activeGroupId == UNGROUPED_FILTER) {
            onSelectGroup(UNGROUPED_FILTER)
        }
        chip("+ 新建分组", false, onCreateGroup)
        return HorizontalScrollView(this).apply {
            isHorizontalScrollBarEnabled = false
            addView(row)
        }
    }

    private fun launchShareIntent(file: File, mime: String, title: String) {
        val uri = FileProvider.getUriForFile(this, "$packageName.fileprovider", file)
        val intent = Intent(Intent.ACTION_SEND).apply {
            type = mime
            putExtra(Intent.EXTRA_STREAM, uri)
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }
        startActivity(Intent.createChooser(intent, title))
    }

    private fun searchInputDialog(title: String, current: String, onApply: (String) -> Unit) {
        val input = EditText(this).apply {
            setSingleLine()
            setText(current)
            hint = "名称或 LUT ID"
            filters = arrayOf(InputFilter.LengthFilter(80))
        }
        NxDialogBuilder(this).setTitle(title).setView(input)
            .setNegativeButton("取消", null)
            .setNeutralButton("清除") { _, _ -> onApply("") }
            .setPositiveButton("搜索") { _, _ -> onApply(input.text.toString().trim()) }
            .show()
    }

    private fun pickGenericGroup(title: String, groups: List<Pair<String, String>>, action: (String, String) -> Unit) {
        if (groups.isEmpty()) {
            message = "还没有分组，请先新建"
            render()
            return
        }
        NxDialogBuilder(this).setTitle(title).setItems(groups.map { it.second }.toTypedArray()) { _, which ->
            action(groups[which].first, groups[which].second)
        }.setNegativeButton("取消", null).show()
    }

    private fun manageError(error: Exception): String {
        val detail = error.message.orEmpty()
        return when {
            "lut_manage_version_mismatch" in detail -> "相机上的 LUT 目录已变化，本次未写入；请刷新后重试"
            "lut_manage_not_found" in detail -> "相机上已找不到该 LUT，请刷新"
            "lut_manage_protected" in detail -> "原图微调是相机基准项，不能删除或改名"
            "lut_manage_selected" in detail -> "该 LUT 是当前选择，先切换到其他风格或恢复原厂再操作"
            "lut_manage_blend_referenced" in detail -> "该 LUT 仍被相机上的混合配方引用，不能删除"
            "lut_manage_label_invalid" in detail -> "名称无效：不能为空、含竖线或控制字符"
            "lut_manage_busy" in detail -> "相机上有另一个写卡操作正在进行，未做修改；请稍后重试"
            "lut_manage_durability_unconfirmed" in detail -> "写卡耐久未确认，已恢复原状态；请重试并避免断电"
            "lut_manage_cycle_invalid" in detail -> "相机上的 looks-cycle.txt 无法解析，未做修改"
            "lut_manage_backup_failed" in detail -> "无法把风格目录移入 .state/lut-backups，未做修改"
            "lut_manage_catalog_invalid" in detail -> "相机上的 looks.txt 无法解析，未做修改"
            "lut_manage_write_failed" in detail -> "相机无法安全写入 looks.txt，已保留原状态"
            else -> detail.ifBlank { "操作失败，请重试" }
        }
    }

    private fun refresh() = work {
        message = ""
        when (area) {
            Area.CARD -> {
                val target = cardLibrary ?: error("请先选择 SD 卡目录")
                useCardSnapshot(withContext(Dispatchers.IO) { target.refresh() })
            }
            Area.PHONE -> {
                reloadPhoneSnapshot()
            }
            Area.CAMERA -> {
                val camera = NxApp.camera ?: return@work
                camera.info()
                check(NxApp.camera === camera) { "相机连接已变化，请刷新" }
                check(camera.profile.looks) { "相机尚未提供 LUT 接口，请先启用机内 LUT 模块" }
                val result = ExposureControls.readLookTune(camera)
                check(NxApp.camera === camera) { "相机连接已变化，请刷新" }
                loadedCamera = camera
                state = result
                watchStatus(camera, result)
            }
        }
    }

    private suspend fun reloadPhoneSnapshot() {
        val snap = withContext(Dispatchers.IO) { library.snapshot() }
        phoneSnapshot = snap
        localLoaded = true
        val knownIds = snap.entries.mapTo(HashSet()) { it.id }
        selectedPhoneIds.retainAll(knownIds)
        if (phoneGroupFilter != null && phoneGroupFilter != UNGROUPED_FILTER &&
            snap.groups.none { it.id == phoneGroupFilter }) {
            phoneGroupFilter = null
        }
    }

    private fun openSavedCard() {
        val saved = preferences.getString("tree_uri", null) ?: run { render(); return }
        try {
            val uri = Uri.parse(saved)
            if (!hasPersistedCardAccess(uri)) {
                clearSavedCard("上次的 SD 卡授权已失效，请重新选择目录。")
                return
            }
            authorizeCard(uri, savedCard = true)
        } catch (error: Exception) {
            clearSavedCard("上次的 SD 卡授权已失效，请重新选择：${error.message ?: "无权访问"}")
        }
    }

    private fun authorizeCard(uri: Uri, savedCard: Boolean = false) {
        message = "正在读取 SD 卡目录…"
        work {
            try {
                val (target, snapshot) = withContext(Dispatchers.IO) {
                    if (!hasPersistedCardAccess(uri)) {
                        contentResolver.takePersistableUriPermission(
                            uri,
                            Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_WRITE_URI_PERMISSION,
                        )
                    }
                    val opened = CardLutLibrary.open(applicationContext, uri)
                    opened to opened.refresh()
                }
                preferences.edit().putString("tree_uri", uri.toString()).apply()
                cardQuery = ""
                cardFavoritesOnly = false
                cardGroupFilter = null
                selectedCardIds.clear()
                cardLibrary = target
                card = snapshot
                message = "已连接 SD 卡目录；所有修改仅限 nx300m-mod"
            } catch (error: CancellationException) {
                throw error
            } catch (error: Exception) {
                if (savedCard && !hasPersistedCardAccess(uri)) {
                    val reason = "上次的 SD 卡授权已失效，请重新选择：${error.message ?: "无权访问"}"
                    clearSavedCard(reason)
                    throw IllegalStateException(reason, error)
                }
                throw error
            }
        }
    }

    private fun hasPersistedCardAccess(uri: Uri) = contentResolver.persistedUriPermissions.any {
        it.uri == uri && it.isReadPermission && it.isWritePermission
    }

    private fun clearSavedCard(reason: String) {
        preferences.edit().remove("tree_uri").apply()
        cardLibrary = null
        card = null
        selectedCardIds.clear()
        message = reason
        render()
    }

    private fun useCardSnapshot(snapshot: CardLutLibrary.Snapshot) {
        card = snapshot
        val known = snapshot.looks.mapTo(HashSet(), CardLutLibrary.Look::id)
        selectedCardIds.retainAll(known)
        if (cardGroupFilter != null && cardGroupFilter != UNGROUPED_FILTER &&
            snapshot.groups.none { it.id == cardGroupFilter }) {
            cardGroupFilter = null
        }
    }

    private fun visibleCardLooks(): List<CardLutLibrary.Look> {
        val query = cardQuery.trim()
        return card?.looks.orEmpty().filter { look ->
            (!cardFavoritesOnly || look.favorite) &&
                when (cardGroupFilter) {
                    null -> true
                    UNGROUPED_FILTER -> look.groups.isEmpty()
                    else -> look.groups.any { it.id == cardGroupFilter }
                } &&
                (query.isEmpty() || look.label.contains(query, ignoreCase = true) || look.id.contains(query, ignoreCase = true))
        }
    }

    private fun clearCardFilters() {
        cardQuery = ""
        cardFavoritesOnly = false
        cardGroupFilter = null
        render()
    }

    private fun searchCard() {
        searchInputDialog("搜索卡内 LUT", cardQuery) { q ->
            cardQuery = q
            render()
        }
    }

    private fun setCardFavorites(favorite: Boolean) {
        if (selectedCardIds.isEmpty()) { message = "先勾选 LUT"; render(); return }
        val target = cardLibrary ?: return
        val ids = selectedCardIds.toSet()
        work {
            val updated = withContext(Dispatchers.IO) { target.setFavorites(ids, favorite) }
            useCardSnapshot(updated)
            message = if (favorite) "已收藏 ${ids.size} 款" else "已取消收藏 ${ids.size} 款"
        }
    }

    private fun assignSelectedGroups() {
        if (selectedCardIds.isEmpty()) { message = "先勾选 LUT"; render(); return }
        val snapshot = card ?: return
        if (snapshot.groups.isEmpty()) {
            inputDialog("新建 SD 卡分组并移入", "分组名称") { label ->
                val target = cardLibrary ?: return@inputDialog
                val ids = selectedCardIds.toSet()
                work {
                    val created = withContext(Dispatchers.IO) { target.createGroup(label) }
                    val groupId = created.groups.lastOrNull { it.label.equals(label.trim(), ignoreCase = true) }?.id
                    val updated = if (groupId != null) {
                        withContext(Dispatchers.IO) { target.assignGroups(ids, setOf(groupId)) }
                    } else created
                    useCardSnapshot(updated)
                    message = "已新建分组并归入 ${ids.size} 款"
                }
            }
            return
        }
        val selectedLooks = snapshot.looks.filter { it.id in selectedCardIds }
        val common = snapshot.groups.filter { group -> selectedLooks.all { look -> look.groups.any { it.id == group.id } } }
            .mapTo(HashSet(), CardLutFormat.Group::id)
        val checked = BooleanArray(snapshot.groups.size) { snapshot.groups[it].id in common }
        NxDialogBuilder(this).setTitle("分类选中（决定最终归属）")
            .setMultiChoiceItems(snapshot.groups.map(CardLutFormat.Group::label).toTypedArray(), checked) { _, which, value ->
                checked[which] = value
            }
            .setMessage("勾选结果会覆盖这 ${selectedLooks.size} 款 LUT 的自定义分类；全不勾选将从自定义分类移除。")
            .setNegativeButton("取消", null)
            .setPositiveButton("应用") { _, _ ->
                val ids = selectedCardIds.toSet()
                val groupIds = snapshot.groups.filterIndexed { index, _ -> checked[index] }
                    .mapTo(HashSet(), CardLutFormat.Group::id)
                val target = cardLibrary ?: return@setPositiveButton
                work {
                    val updated = withContext(Dispatchers.IO) { target.assignGroups(ids, groupIds) }
                    useCardSnapshot(updated)
                    message = "已更新 ${ids.size} 款 LUT 的分类"
                }
            }.show()
    }

    private fun manageGroups() {
        val items = arrayOf("新建分组", "重命名分组", "删除分组")
        NxDialogBuilder(this).setTitle("SD 卡 LUT 分组管理").setItems(items) { _, which ->
            when (which) {
                0 -> inputDialog("新建 LUT 分组", "分组名称") { label ->
                    val target = cardLibrary ?: return@inputDialog
                    work {
                        useCardSnapshot(withContext(Dispatchers.IO) { target.createGroup(label) })
                        message = "已新建分组 $label"
                    }
                }
                1 -> pickGroup("重命名分组") { group ->
                    inputDialog("重命名“${group.label}”", "分组名称", group.label) { label ->
                        val target = cardLibrary ?: return@inputDialog
                        work {
                            useCardSnapshot(withContext(Dispatchers.IO) { target.renameGroup(group.id, label) })
                            message = "分组已重命名为 $label"
                        }
                    }
                }
                2 -> pickGroup("删除分组") { group ->
                    val count = card?.count(group.id) ?: 0
                    NxDialogBuilder(this).setTitle("删除“${group.label}”？")
                        .setMessage("这会从 $count 款 LUT 移除此分组；LUT 文件和收藏不受影响。\r\n\r\n会更新的文件：lut-groups.json、lut-groups.txt")
                        .setNegativeButton("取消", null)
                        .setPositiveButton("删除") { _, _ ->
                            val target = cardLibrary ?: return@setPositiveButton
                            work {
                                useCardSnapshot(withContext(Dispatchers.IO) { target.deleteGroup(group.id) })
                                message = "已删除分组 ${group.label}"
                            }
                        }.show()
                }
            }
        }.setNegativeButton("取消", null).show()
    }

    private fun pickGroup(title: String, action: (CardLutFormat.Group) -> Unit) {
        val groups = card?.groups.orEmpty()
        if (groups.isEmpty()) { message = "还没有自定义分组"; render(); return }
        NxDialogBuilder(this).setTitle(title).setItems(groups.map { it.label }.toTypedArray()) { _, which ->
            action(groups[which])
        }.setNegativeButton("取消", null).show()
    }

    private fun inputDialog(title: String, hint: String, initial: String = "", action: (String) -> Unit) {
        val input = EditText(this).apply {
            setSingleLine(); setText(initial); selectAll(); this.hint = hint
            filters = arrayOf(InputFilter.LengthFilter(80))
        }
        val dialog = NxDialogBuilder(this).setTitle(title).setView(input)
            .setNegativeButton("取消", null).setPositiveButton("保存", null).create()
        dialog.setOnShowListener {
            dialog.getButton(android.content.DialogInterface.BUTTON_POSITIVE).setOnClickListener {
                val value = input.text.toString().trim()
                if (value.isEmpty() || value.any { it.isISOControl() || it == '|' }) input.error = "请输入有效名称"
                else { dialog.dismiss(); action(value) }
            }
        }
        dialog.show()
    }

    private fun openBlendDialog(editId: String? = null) {
        val target = cardLibrary ?: return
        work {
            val sources = withContext(Dispatchers.IO) {
                target.blendSources().map { source ->
                    BlendChoice("card:" + source.id, source.label, source.grid)
                } + library.blendSources().map { source ->
                    BlendChoice("phone:" + source.id, source.label, source.grid)
                }
            }
            if (sources.isEmpty() && editId == null) {
                message = "卡内没有保留 source.cube，手机仓库也没有可混合的 sRGB master。请先导入原始 .cube。"
                return@work
            }
            val recipe = editId?.let { withContext(Dispatchers.IO) { target.blendRecipe(it) } }
            showBlendDialog(target, sources, editId, recipe)
        }
    }

    private fun showBlendDialog(
        target: CardLutLibrary,
        sources: List<BlendChoice>,
        editId: String?,
        recipe: org.json.JSONObject?,
    ) {
        val content = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(page.dp(24), page.dp(6), page.dp(24), page.dp(4))
        }
        val aOptions = mutableListOf<Pair<String, String?>>("原图" to null)
        val bOptions = mutableListOf<Pair<String, String?>>("原图" to null)
        sources.forEach { source ->
            aOptions += "${source.label} · ${source.grid}³" to source.id
            bOptions += "${source.label} · ${source.grid}³" to source.id
        }
        if (recipe != null) {
            for ((options, key) in listOf(aOptions to "a", bOptions to "b")) {
                val source = recipe.optJSONObject(key) ?: continue
                val id = source.optString("id")
                if (options.none { it.second == id }) {
                    options += "${source.optString("label", id)} · 快照" to id
                }
            }
        }
        fun adapter(options: List<Pair<String, String?>>) = ArrayAdapter(
            this, android.R.layout.simple_spinner_item, options.map { it.first }
        ).apply { setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item) }
        val aSpinner = Spinner(this).apply { adapter = adapter(aOptions); contentDescription = "混合源 A" }
        val bSpinner = Spinner(this).apply { adapter = adapter(bOptions); contentDescription = "混合源 B" }
        content.addView(page.text("源 A", 13f, true))
        content.addView(aSpinner)
        content.addView(page.text("源 B", 13f, true))
        content.addView(bSpinner)

        val preferredA = recipe?.optJSONObject("a")?.optString("id")
            ?: selectedCardIds.firstOrNull { id -> sources.any { it.id == id } }
            ?: sources.firstOrNull()?.id
        val preferredB = recipe?.optJSONObject("b")?.optString("id")
            ?: sources.firstOrNull { it.id != preferredA }?.id
        aSpinner.setSelection(aOptions.indexOfFirst { it.second == preferredA }.coerceAtLeast(0))
        bSpinner.setSelection(bOptions.indexOfFirst { it.second == preferredB }.coerceAtLeast(0))
        val swap = MaterialButton(this).apply {
            text = "交换 A / B"; isAllCaps = false; isEnabled = editId == null
        }
        content.addView(swap)
        if (editId != null) {
            aSpinner.isEnabled = false
            bSpinner.isEnabled = false
        }

        val reference = ImageView(this).apply {
            scaleType = ImageView.ScaleType.CENTER_CROP
            setImageBitmap(syntheticBlendReference())
            contentDescription = "33 网格混合预览"
        }
        content.addView(reference, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, page.dp(190)))
        val choosePhoto = MaterialButton(this).apply { text = "选择参考照片"; isAllCaps = false }
        content.addView(choosePhoto)

        val ratioLabel = page.text("A 50% · B 50%", 16f)
        content.addView(ratioLabel)
        val initialRatio = ((recipe?.optDouble("amount_b", 0.5) ?: 0.5) * 100.0).toInt().coerceIn(0, 100)
        val ratio = Slider(this).apply {
            valueFrom = 0f; valueTo = 100f; stepSize = 1f; value = initialRatio.toFloat()
            contentDescription = "B 源混合比例"
        }
        content.addView(ratio)
        content.addView(page.text("拖动时更新 33³ master 预览；保存时才编译两张 9³ 相机表。", 12f, true))
        val name = EditText(this).apply {
            setSingleLine()
            hint = "混合风格名称"
            filters = arrayOf(InputFilter.LengthFilter(60))
            setText(if (editId == null) "混合风格" else recipe?.optString("label")
                ?.takeUnless { it.isBlank() } ?: editId.let { id -> card?.looks?.firstOrNull { it.id == id }?.label }
                ?: "混合风格")
            selectAll()
        }
        content.addView(name)
        val status = page.text("正在读取混合源…", 12f, true)
        content.addView(status)
        val dialog = NxDialogBuilder(this)
            .setTitle(if (editId == null) "创建混合风格" else "编辑混合配方")
            .setView(content)
            .setNegativeButton("取消", null)
            .setPositiveButton("保存", null)
            .create()
        var inputs: Pair<CubeLut.Data, CubeLut.Data>? = null
        var rawInputs: Pair<CardLutLibrary.BlendInput, CardLutLibrary.BlendInput>? = null
        var inputGeneration = 0
        var inputJob: Job? = null
        var previewJob: Job? = null
        var requestedSources: Pair<String?, String?>? = null
        var suppressSelectionLoads = false
        var referencePixels: IntArray? = null
        var referenceWidth = 480
        var referenceHeight = 260
        fun refreshLabel() {
            val value = ratio.value.toInt()
            ratioLabel.text = "A ${100 - value}% · B $value%"
        }
        fun currentBitmapPixels(): IntArray {
            val bitmap = (reference.drawable as? android.graphics.drawable.BitmapDrawable)?.bitmap
                ?: syntheticBlendReference()
            val pixels = IntArray(bitmap.width * bitmap.height)
            bitmap.getPixels(pixels, 0, bitmap.width, 0, 0, bitmap.width, bitmap.height)
            return pixels
        }
        referencePixels = currentBitmapPixels()
        fun schedulePreview() {
            val pair = inputs ?: return
            val generation = inputGeneration
            val amount = ratio.value / 100.0
            previewJob?.cancel()
            previewJob = lifecycleScope.launch {
                delay(140)
                val pixels = referencePixels ?: return@launch
                status.text = "正在更新 33³ 预览…"
                val output = withContext(Dispatchers.Default) {
                    val blended = CubeLut.blendLattice(pair.first, pair.second, amount)
                    CubeLut.applyArgb(blended, pixels)
                }
                if (generation == inputGeneration && dialog.isShowing) {
                    val bitmap = Bitmap.createBitmap(referenceWidth, referenceHeight, Bitmap.Config.ARGB_8888)
                    @Suppress("DEPRECATION")
                    bitmap.setPixels(output, 0, bitmap.width, 0, 0, bitmap.width, bitmap.height)
                    reference.setImageBitmap(bitmap)
                    status.text = "33³ master 预览；相机使用保存后的 9³ 近似。"
                }
            }
        }
        fun loadInputs() {
            val sourceChoice = Pair(
                aOptions[aSpinner.selectedItemPosition].second,
                bOptions[bSpinner.selectedItemPosition].second,
            )
            if (requestedSources == sourceChoice) return
            requestedSources = sourceChoice
            inputJob?.cancel()
            inputs = null
            rawInputs = null
            val generation = ++inputGeneration
            dialog.getButton(android.content.DialogInterface.BUTTON_POSITIVE)?.isEnabled = false
            status.text = "正在读取 A/B 源 LUT…"
            inputJob = lifecycleScope.launch {
                try {
                    val rawPair = withContext(Dispatchers.IO) {
                        if (editId != null) target.snapshotBlendInputs(editId)
                        else {
                            fun load(choiceId: String?): CardLutLibrary.BlendInput = when {
                                choiceId == null -> target.preparedBlendInput(null)
                                choiceId.startsWith("card:") -> target.preparedBlendInput(choiceId.removePrefix("card:"))
                                    .copy(id = choiceId)
                                choiceId.startsWith("phone:") -> library.preparedBlendInput(choiceId.removePrefix("phone:"))
                                else -> error("未知的混合源：$choiceId")
                            }
                            Pair(load(sourceChoice.first), load(sourceChoice.second))
                        }
                    }
                    if (generation == inputGeneration && dialog.isShowing) {
                        rawInputs = rawPair
                        inputs = Pair(CubeLut.resample(rawPair.first.data), CubeLut.resample(rawPair.second.data))
                        dialog.getButton(android.content.DialogInterface.BUTTON_POSITIVE)?.isEnabled = true
                        status.text = "混合源已就绪。"
                        schedulePreview()
                    }
                } catch (error: CancellationException) {
                    throw error
                } catch (error: Exception) {
                    if (generation == inputGeneration && dialog.isShowing) {
                        requestedSources = null
                        status.text = "混合源不可用：${error.message ?: "读取失败"}"
                    }
                }
            }
        }
        ratio.addOnChangeListener { _, _, fromUser ->
            refreshLabel()
            if (fromUser) schedulePreview()
        }
        swap.setOnClickListener {
            if (editId != null) return@setOnClickListener
            suppressSelectionLoads = true
            val a = aSpinner.selectedItemPosition
            val b = bSpinner.selectedItemPosition
            aSpinner.setSelection(b, false)
            bSpinner.setSelection(a, false)
            ratio.value = 100f - ratio.value
            requestedSources = null
            aSpinner.post {
                suppressSelectionLoads = false
                loadInputs()
            }
        }
        aSpinner.onItemSelectedListener = object : android.widget.AdapterView.OnItemSelectedListener {
            override fun onItemSelected(parent: android.widget.AdapterView<*>?, view: View?, position: Int, id: Long) {
                if (!suppressSelectionLoads && editId == null && dialog.isShowing) loadInputs()
            }
            override fun onNothingSelected(parent: android.widget.AdapterView<*>?) = Unit
        }
        bSpinner.onItemSelectedListener = object : android.widget.AdapterView.OnItemSelectedListener {
            override fun onItemSelected(parent: android.widget.AdapterView<*>?, view: View?, position: Int, id: Long) {
                if (!suppressSelectionLoads && editId == null && dialog.isShowing) loadInputs()
            }
            override fun onNothingSelected(parent: android.widget.AdapterView<*>?) = Unit
        }
        choosePhoto.setOnClickListener {
            blendPhotoAction = { uri ->
                lifecycleScope.launch {
                    status.text = "正在读取参考照片…"
                    val bitmap = withContext(Dispatchers.IO) { decodeBlendReference(uri) }
                    if (bitmap != null && dialog.isShowing) {
                        reference.setImageBitmap(bitmap)
                        referenceWidth = bitmap.width
                        referenceHeight = bitmap.height
                        referencePixels = IntArray(bitmap.width * bitmap.height).also { pixels ->
                            bitmap.getPixels(pixels, 0, bitmap.width, 0, 0, bitmap.width, bitmap.height)
                        }
                        schedulePreview()
                    } else if (dialog.isShowing) status.text = "无法读取这张参考照片。"
                }
            }
            blendPhotoPicker.launch(arrayOf("image/*"))
        }
        dialog.setOnShowListener {
            refreshLabel()
            if (editId != null) {
                recipe?.optJSONObject("a")?.let { source ->
                    aSpinner.setSelection(aOptions.indexOfFirst { it.second == source.optString("id") }.coerceAtLeast(0), false)
                }
                recipe?.optJSONObject("b")?.let { source ->
                    bSpinner.setSelection(bOptions.indexOfFirst { it.second == source.optString("id") }.coerceAtLeast(0), false)
                }
            }
            loadInputs()
            dialog.getButton(android.content.DialogInterface.BUTTON_POSITIVE).setOnClickListener {
                val sourcePair = inputs ?: return@setOnClickListener
                val sourceInputs = rawInputs ?: return@setOnClickListener
                val label = name.text.toString().trim()
                if (label.isEmpty() || label.any { it.isISOControl() || it == '|' }) {
                    name.error = "请输入有效名称"
                    return@setOnClickListener
                }
                val amount = ratio.value / 100.0
                val previewPixels = referencePixels
                val previewWidth = referenceWidth
                val previewHeight = referenceHeight
                dialog.dismiss()
                work {
                    val result = withContext(Dispatchers.IO) {
                        updateBusyMessage("正在生成参考缩略图")
                        val referenceData = previewPixels?.let { pixels ->
                            val blended = CubeLut.blendLattice(sourcePair.first, sourcePair.second, amount)
                            val mapped = CubeLut.applyArgb(blended, pixels)
                            val bitmap = Bitmap.createBitmap(previewWidth, previewHeight, Bitmap.Config.ARGB_8888)
                            bitmap.setPixels(mapped, 0, previewWidth, 0, 0, previewWidth, previewHeight)
                            ByteArrayOutputStream().use { output ->
                                bitmap.compress(Bitmap.CompressFormat.JPEG, 88, output)
                                output.toByteArray()
                            }
                        }
                        if (editId != null) target.updateBlend(editId, amount, label, referenceData) {
                            updateBusyMessage(it)
                        } else target.createBlendFromInputs(
                            sourceInputs.first, sourceInputs.second, amount, label, referenceData,
                        ) {
                            updateBusyMessage(it)
                        }
                    }
                    updateBusyMessage("正在回读 SD 卡 LUT 目录")
                    useCardSnapshot(withContext(Dispatchers.IO) { target.refresh() })
                    selectedCardIds.clear()
                    selectedCardIds += result.id
                    message = "已保存混合风格 ${result.label}，并归入“自制”"
                }
            }
        }
        dialog.setOnDismissListener {
            inputJob?.cancel()
            previewJob?.cancel()
            blendPhotoAction = null
        }
        dialog.show()
    }

    private fun syntheticBlendReference(): Bitmap {
        val width = 480
        val height = 260
        val bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)
        val pixels = IntArray(width * height)
        for (y in 0 until height) for (x in 0 until width) {
            var red = (45 + 190 * x / (width - 1.0)).toInt()
            var green = (35 + 190 * (1.0 - y / (height - 1.0))).toInt()
            var blue = (55 + 135 * (1.0 - x / (width - 1.0))).toInt()
            if (x in width * 2 / 3..width * 5 / 6 && y in height / 4..height * 3 / 4) {
                red = 202; green = 151; blue = 128
            }
            pixels[y * width + x] = (0xff shl 24) or (red shl 16) or (green shl 8) or blue
        }
        bitmap.setPixels(pixels, 0, width, 0, 0, width, height)
        return bitmap
    }

    private fun decodeBlendReference(uri: Uri): Bitmap? {
        val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        contentResolver.openInputStream(uri)?.use { BitmapFactory.decodeStream(it, null, bounds) }
        if (bounds.outWidth <= 0 || bounds.outHeight <= 0) return null
        var sample = 1
        while (maxOf(bounds.outWidth / sample, bounds.outHeight / sample) > 720) sample *= 2
        val decoded = contentResolver.openInputStream(uri)?.use { input ->
            BitmapFactory.decodeStream(input, null, BitmapFactory.Options().apply { inSampleSize = sample })
        } ?: return null
        val scale = minOf(1f, 520f / maxOf(decoded.width, decoded.height))
        return if (scale < 1f) Bitmap.createScaledBitmap(
            decoded,
            (decoded.width * scale).toInt().coerceAtLeast(1),
            (decoded.height * scale).toInt().coerceAtLeast(1),
            true,
        ) else decoded
    }

    private fun openReorderDialog(
        title: String,
        hint: String,
        entries: List<Pair<String, String>>,
        saveLabel: String,
        onSave: (List<String>) -> Unit,
    ) {
        if (entries.isEmpty()) { message = "没有可排序的 LUT"; render(); return }
        val original = entries.map { it.first }
        val working = entries.toMutableList()
        val rows = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        val content = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(page.dp(20), page.dp(4), page.dp(20), page.dp(4))
            addView(page.text(hint, 13f, true))
            addView(android.widget.ScrollView(this@LutLibraryActivity).apply {
                addView(rows)
            }, LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, page.dp(360)))
        }
        val dialog = NxDialogBuilder(this).setTitle(title).setView(content)
            .setNegativeButton("取消", null).setPositiveButton(saveLabel, null).create()
        fun rebuild() {
            rows.removeAllViews()
            working.forEachIndexed { index, entry ->
                val row = LinearLayout(this).apply {
                    orientation = LinearLayout.HORIZONTAL
                    gravity = Gravity.CENTER_VERTICAL
                    minimumHeight = page.dp(48)
                }
                row.addView(
                    page.text("${index + 1}. ${entry.second}", 15f),
                    LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f),
                )
                fun moveButton(label: String, enabled: Boolean, delta: Int) {
                    row.addView(MaterialButton(this@LutLibraryActivity).apply {
                        text = label; isAllCaps = false; textSize = 14f
                        insetTop = 0; insetBottom = 0; minWidth = 0
                        this.isEnabled = enabled && !busy
                        contentDescription = "第 ${index + 1} 项$label"
                        setOnClickListener {
                            val target = (index + delta).coerceIn(0, working.lastIndex)
                            if (target != index) {
                                val item = working.removeAt(index)
                                working.add(target, item)
                                rebuild()
                                dialog.getButton(android.content.DialogInterface.BUTTON_POSITIVE)
                                    ?.isEnabled = working.map { it.first } != original
                            }
                        }
                    }, LinearLayout.LayoutParams(page.dp(52), ViewGroup.LayoutParams.WRAP_CONTENT))
                }
                moveButton("↑", index > 0, -1)
                moveButton("↓", index < working.lastIndex, 1)
                rows.addView(row)
            }
        }
        rebuild()
        dialog.setOnShowListener {
            val save = dialog.getButton(android.content.DialogInterface.BUTTON_POSITIVE)
            save.isEnabled = false
            save.setOnClickListener {
                dialog.dismiss()
                onSave(working.map { it.first })
            }
        }
        dialog.show()
    }

    private fun openCardReorder() {
        val snapshot = card ?: return
        openReorderDialog(
            title = "SD 卡 LUT 顺序",
            hint = "保存会改写卡上的 nx300m-mod/looks.txt，相机菜单与 Custom 循环都按这个顺序读取。looks-cycle.txt 只调整相对顺序，成员不变。原厂关、原图微调、收藏与分组不受影响。",
            entries = snapshot.looks.map { it.id to it.label },
            saveLabel = "保存顺序",
        ) { ids ->
            val target = cardLibrary ?: return@openReorderDialog
            work {
                useCardSnapshot(withContext(Dispatchers.IO) { target.reorderLooks(ids) })
                message = "已保存 SD 卡 LUT 顺序（${ids.size} 项）"
            }
        }
    }

    private fun openCameraReorder() {
        val camera = NxApp.camera ?: return
        val snapshot = state?.takeIf { loadedCamera === camera } ?: return
        val version = snapshot.orderVersion ?: run {
            message = "相机未提供 LUT 顺序版本，请刷新后重试"
            render()
            return
        }
        openReorderDialog(
            title = "相机 LUT 顺序",
            hint = "保存会用带版本的接口改写相机卡上的 looks.txt；若相机上已被其他操作修改，会拒绝本次保存并保留旧顺序。不会应用 LUT、不会触发拍照。",
            entries = snapshot.looks.map { it.id to it.label },
            saveLabel = "写入相机",
        ) { ids ->
            work {
                try {
                    val result = camera.reorderLooks(version, ids)
                    check(NxApp.camera === camera) { "相机连接已变化，请刷新" }
                    loadedCamera = camera
                    state = result
                    cameraLocalSortOrder = emptyList()
                    message = "已把新顺序写入相机卡（${ids.size} 项）；未应用 LUT"
                } catch (error: CancellationException) {
                    throw error
                } catch (error: Exception) {
                    message = reorderError(error)
                }
            }
        }
    }

    private fun reorderError(error: Exception): String {
        val detail = error.message.orEmpty()
        return when {
            "lut_order_version_mismatch" in detail -> "相机上的 LUT 目录已变化，本次未写入，旧顺序保留；请刷新后重试"
            "lut_order_not_a_permutation" in detail -> "排序列表与相机目录不一致，本次未写入，旧顺序保留；请刷新后重试"
            "lut_order_busy" in detail -> "相机上有另一个写卡操作正在进行，本次未写入；请稍后重试"
            "lut_order_durability_unconfirmed" in detail -> "写卡耐久未确认，已恢复旧顺序；请重试并避免断电"
            "lut_order_cycle_invalid" in detail -> "相机上的 looks-cycle.txt 无法解析，本次未写入，旧顺序保留"
            "lut_order_catalog_invalid" in detail -> "相机上的 looks.txt 无法解析，本次未写入"
            "lut_order_write_failed" in detail -> "相机无法安全写入 looks.txt，已保留旧顺序"
            else -> detail.ifBlank { "保存顺序失败" }
        }
    }

    private fun cardLookActions(look: CardLutLibrary.Look) {
        val actions = buildList {
            if (look.isBlend) add("编辑混合配方")
            if (look.id != card?.protectedId) add("导出 .cube")
            if (look.id != card?.protectedId) add("分享 .cube")
            if (look.id != card?.protectedId) add("重命名")
            add("详细信息")
            if (look.id != card?.protectedId) add("删除并备份")
        }
        val detail = "${look.label}\n${look.id}\n分组：${look.groups.joinToString("、", transform = CardLutFormat.Group::label).ifEmpty { "未分组" }}\n收藏：${if (look.favorite) "是" else "否"}\n卡片目录：${if (look.directoryPresent) "已部署" else "缺失"}"
        NxDialogBuilder(this).setTitle(look.label).setItems(actions.toTypedArray()) { _, which ->
            when (actions[which]) {
                "编辑混合配方" -> openBlendDialog(look.id)
                "导出 .cube" -> {
                    exportId = look.id
                    exportFromCard = true
                    exporter.launch(look.label.replace(Regex("[\\\\/:*?\"<>|]"), "_") + ".cube")
                }
                "分享 .cube" -> shareCardSingle(look.id)
                "重命名" -> inputDialog("重命名 LUT", "LUT 名称", look.label) { label ->
                    val target = cardLibrary ?: return@inputDialog
                    work {
                        useCardSnapshot(withContext(Dispatchers.IO) { target.renameLook(look.id, label) })
                        message = "已重命名为 $label"
                    }
                }
                "详细信息" -> NxDialogBuilder(this).setTitle(look.label).setMessage(detail)
                    .setPositiveButton("确定", null).show()
                "删除并备份" -> NxDialogBuilder(this).setTitle("删除 ${look.label}？")
                    .setMessage("先把 looks/${look.id} 的完整目录备份到手机，再从相机目录移除。不会删除照片。")
                    .setNegativeButton("取消", null)
                    .setPositiveButton("删除") { _, _ ->
                        val target = cardLibrary ?: return@setPositiveButton
                        work {
                            useCardSnapshot(withContext(Dispatchers.IO) { target.deleteLook(look.id) })
                            message = "已移出相机目录，并备份到手机 card-lut-backups"
                        }
                    }.show()
            }
        }.setNegativeButton("取消", null).show()
    }

    private fun selectCameraLook(camera: NxCamera, snapshot: ExposureControls.LooksState, look: ExposureControls.Look) {
        val content = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(page.dp(24), page.dp(8), page.dp(24), page.dp(8))
        }
        var strength = snapshot.strength
        if (snapshot.strengthSupported) {
            val label = page.text("强度 $strength%")
            content.addView(label)
            content.addView(Slider(this).apply {
                valueFrom = 0f; valueTo = 100f; stepSize = 1f; value = strength.toFloat()
                contentDescription = "LUT 强度"
                addOnChangeListener { _, value, _ -> strength = value.toInt(); label.text = "强度 $strength%" }
            })
        } else content.addView(page.text("应用到相机", 15f))
        NxDialogBuilder(this).setTitle(look.label).setView(content).setNegativeButton("取消", null)
            .setPositiveButton("应用") { _, _ -> applyLook(camera, look.id, strength.takeIf { snapshot.strengthSupported }) }.show()
    }

    /**
     * Wireless import: pick a .cube, compile the direct and stock-composed
     * 9x9x9 tables on the phone, and publish them in one authenticated POST.
     * The job is cancellable from the busy card; a failed or cancelled run
     * keeps the picked file as pending so it can be retried (the camera
     * import is idempotent for identical tables).
     */
    private fun startWirelessImport(uri: Uri, name: String) {
        if (busy) return
        val camera = NxApp.camera ?: run {
            message = "尚未连接相机，无法无线导入"
            render()
            return
        }
        stopStatusRefresh()
        busy = true
        wirelessActive = true
        message = "正在读取 .cube：$name"
        render()
        wirelessJob = lifecycleScope.launch {
            try {
                val cubeBytes = withContext(Dispatchers.IO) {
                    contentResolver.openInputStream(uri)?.use { input ->
                        val out = ByteArrayOutputStream()
                        val buffer = ByteArray(64 * 1024)
                        var total = 0L
                        while (true) {
                            currentCoroutineContext().ensureActive()
                            val count = input.read(buffer)
                            if (count < 0) break
                            total += count
                            require(total <= 64L * 1024 * 1024) { "LUT 文件不能超过 64 MB" }
                            out.write(buffer, 0, count)
                        }
                        out.toByteArray()
                    } ?: error("无法读取文件")
                }
                updateBusyMessage("正在解析 .cube 格点：$name")
                val data = withContext(Dispatchers.IO) {
                    cubeBytes.inputStream().reader(Charsets.UTF_8).use(CubeLut::read)
                }
                val label = CardLutFormat.validateLookLabel(
                    data.title?.takeIf(String::isNotBlank)?.trim()
                        ?: name.substringBeforeLast('.', name).ifBlank { "导入 LUT" })
                check(NxApp.camera === camera) { "相机连接已变化，请刷新后重试" }
                check(camera.profile.looksImport) { "当前相机固件不支持无线导入 LUT，请更新相机端服务" }
                var currentState = state?.takeIf { loadedCamera === camera }
                if (currentState?.orderVersion == null) {
                    currentState = camera.readLooks()
                    check(NxApp.camera === camera) { "相机连接已变化，请刷新后重试" }
                    loadedCamera = camera
                    state = currentState
                }
                val version = currentState?.orderVersion
                    ?: error("当前 LUT 目录版本不可用，请刷新后重试")
                currentCoroutineContext().ensureActive()
                val result = camera.importWirelessLook(data, label, version) { phase ->
                    updateBusyMessage("$phase：$name")
                }
                check(NxApp.camera === camera) { "相机连接已变化，请刷新后重试" }
                loadedCamera = camera
                state = result
                pendingWirelessUri = null
                pendingWirelessName = ""
                message = "已无线导入「$label」到相机"
            } catch (error: CancellationException) {
                pendingWirelessUri = uri
                pendingWirelessName = name
                message = "已取消无线导入，可在上方重试"
            } catch (error: Exception) {
                pendingWirelessUri = uri
                pendingWirelessName = name
                message = error.message ?: "无线导入失败，可重试"
            } finally {
                busy = false
                wirelessActive = false
                wirelessJob = null
                render()
            }
        }
    }

    private fun applyLook(camera: NxCamera, id: String?, strength: Int?) = work {
        check(NxApp.camera === camera) { "相机连接已变化，请刷新" }
        val result = camera.selectLook(id, strength)
        check(NxApp.camera === camera) { "相机连接已变化，请刷新" }
        loadedCamera = camera
        state = result
        message = stageText(result)
        watchStatus(camera, result)
    }

    private fun pending(snapshot: ExposureControls.LooksState) = snapshot.writable &&
        snapshot.selectionValid && !snapshot.forwarded && snapshot.stage != "stock"

    /** Follow only this selection, while visible, for at most twelve seconds. */
    private fun watchStatus(camera: NxCamera, selected: ExposureControls.LooksState) {
        stopStatusRefresh()
        if (area != Area.CAMERA || !pending(selected) || !lifecycle.currentState.isAtLeast(Lifecycle.State.STARTED)) return
        val revision = statusRevision
        statusRefreshJob = lifecycleScope.launch {
            try {
                val completed = withTimeoutOrNull(12_000L) {
                    while (true) {
                        delay(750)
                        if (NxApp.camera !== camera || revision != statusRevision || area != Area.CAMERA) return@withTimeoutOrNull true
                        val next = ExposureControls.readLookTune(camera)
                        currentCoroutineContext().ensureActive()
                        if (NxApp.camera !== camera || revision != statusRevision) return@withTimeoutOrNull true
                        val changedSelection = next.stock != selected.stock || next.selectedId != selected.selectedId ||
                            next.strength != selected.strength || next.generation != selected.generation
                        val nextMessage = if (changedSelection) "相机上的 LUT 选择已变化" else stageText(next)
                        val changed = state != next || message != nextMessage
                        loadedCamera = camera
                        state = next
                        message = nextMessage
                        if (changed) render()
                        if (changedSelection || !pending(next)) return@withTimeoutOrNull true
                    }
                    @Suppress("UNREACHABLE_CODE")
                    false
                }
                if (completed == null && NxApp.camera === camera && revision == statusRevision) {
                    message = "选择已暂存，尚未收到原厂写表确认。可半按快门后刷新。"
                    render()
                }
            } catch (error: CancellationException) {
                throw error
            } catch (error: Exception) {
                if (NxApp.camera === camera && revision == statusRevision) {
                    message = "自动读取状态失败：${error.message ?: "请刷新重试"}"
                    render()
                }
            }
        }
    }

    private fun stageText(snapshot: ExposureControls.LooksState): String = when {
        !snapshot.selectionValid -> "当前选择无效，请重新选择"
        !snapshot.writable -> "相机 LUT 模块尚未就绪"
        snapshot.stage == "stock" -> "原厂色彩"
        snapshot.stage == "stock-restore-awaiting-stock-call" -> "已请求恢复，等待相机更新"
        snapshot.forwarded -> "已交给相机成像链"
        else -> "选择已暂存，等待相机更新"
    }

    private fun changeLocal(action: () -> Unit) = work {
        withContext(Dispatchers.IO) { action() }
        reloadPhoneSnapshot()
        if (message.isBlank()) message = ""
    }

    private fun updateBusyMessage(value: String) {
        if (isFinishing || isDestroyed) return
        runOnUiThread {
            if (busy && !isFinishing && !isDestroyed) {
                message = value
                render()
            }
        }
    }

    private fun renderBusy() {
        val row = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, page.dp(4), 0, page.dp(4))
        }
        val indicator = CircularProgressIndicator(this).apply {
            isIndeterminate = true
            setIndicatorColor(color(R.color.nx_primary))
            trackThickness = page.dp(3)
            contentDescription = "操作进行中"
        }
        row.addView(indicator, LinearLayout.LayoutParams(page.dp(32), page.dp(32)).apply {
            marginEnd = page.dp(14)
        })
        val label = message.ifBlank {
            when (area) {
                Area.CARD -> "正在读取 SD 卡…"
                Area.CAMERA -> "正在读取相机…"
                Area.PHONE -> "正在读取手机仓库…"
            }
        }
        row.addView(page.text(label, 14f, true).apply {
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
            accessibilityLiveRegion = View.ACCESSIBILITY_LIVE_REGION_POLITE
        })
        page.card().addView(row)
        if (wirelessActive) {
            page.card().addView(MaterialButton(this).apply {
                text = "取消导入"
                isAllCaps = false
                layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT)
                setOnClickListener { wirelessJob?.cancel() }
            })
        }
    }

    private fun work(action: suspend () -> Unit) {
        if (busy) return
        stopStatusRefresh()
        busy = true
        render()
        lifecycleScope.launch {
            try {
                action()
            } catch (error: CancellationException) {
                throw error
            } catch (error: Exception) {
                message = error.message ?: "操作失败，请重试"
            } finally {
                busy = false
                render()
            }
        }
    }

    private fun reportFailures(failures: List<String>, title: String) {
        if (failures.isEmpty()) return
        NxDialogBuilder(this).setTitle(title).setMessage(
            failures.take(8).joinToString("\n") +
                if (failures.size > 8) "\n另有 ${failures.size - 8} 项失败" else "",
        ).setPositiveButton("确定", null).show()
    }

    private fun displayName(uri: Uri, fallback: String): String {
        var name = uri.lastPathSegment?.substringAfterLast('/') ?: fallback
        contentResolver.query(uri, arrayOf(OpenableColumns.DISPLAY_NAME), null, null, null)?.use {
            if (it.moveToFirst()) name = it.getString(0) ?: name
        }
        return name
    }

    private fun button(parent: LinearLayout, label: String, enabled: Boolean = true, action: () -> Unit) {
        parent.addView(MaterialButton(this).apply {
            text = label; isAllCaps = false; isEnabled = enabled && !busy
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT)
            setOnClickListener { if (!busy) action() }
        })
    }

    private fun compactButton(parent: LinearLayout, label: String, enabled: Boolean = true, action: () -> Unit): MaterialButton {
        val button = MaterialButton(this).apply {
            text = label; isAllCaps = false; isEnabled = enabled && !busy
            textSize = 12f; insetTop = 0; insetBottom = 0
            setPadding(page.dp(6), page.dp(4), page.dp(6), page.dp(4))
            setOnClickListener { if (!busy) action() }
        }
        parent.addView(button, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f).apply {
            marginEnd = page.dp(4)
        })
        return button
    }

    private fun color(id: Int) = ContextCompat.getColor(this, id)

    private inner class PhoneLookAdapter(private val items: List<LutLibraryCodec.Entry>) :
        RecyclerView.Adapter<PhoneLookAdapter.Holder>() {
        init { setHasStableIds(true) }
        inner class Holder(
            val root: LinearLayout,
            val check: MaterialCheckBox,
            val labels: LinearLayout,
            val more: androidx.appcompat.widget.AppCompatImageButton,
        ) : RecyclerView.ViewHolder(root)

        override fun getItemId(position: Int) = items[position].id.hashCode().toLong()
        override fun getItemCount() = items.size
        override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): Holder {
            val root = LinearLayout(this@LutLibraryActivity).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                minimumHeight = page.dp(74)
                setPadding(page.dp(2), page.dp(5), page.dp(2), page.dp(5))
                val attrs = obtainStyledAttributes(intArrayOf(android.R.attr.selectableItemBackground))
                background = attrs.getDrawable(0); attrs.recycle()
            }
            val check = MaterialCheckBox(this@LutLibraryActivity).apply { contentDescription = "选择手机 LUT" }
            val labels = LinearLayout(this@LutLibraryActivity).apply { orientation = LinearLayout.VERTICAL }
            val more = androidx.appcompat.widget.AppCompatImageButton(this@LutLibraryActivity).apply {
                setImageResource(R.drawable.ic_gallery_more)
                imageTintList = android.content.res.ColorStateList.valueOf(color(R.color.nx_on_surface))
                setBackgroundColor(android.graphics.Color.TRANSPARENT)
                contentDescription = "更多操作"
            }
            root.addView(check, LinearLayout.LayoutParams(page.dp(48), page.dp(48)))
            root.addView(labels, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            root.addView(more, LinearLayout.LayoutParams(page.dp(48), page.dp(48)))
            return Holder(root, check, labels, more)
        }

        override fun onBindViewHolder(holder: Holder, position: Int) {
            val entry = items[position]
            holder.check.setOnCheckedChangeListener(null)
            holder.check.isChecked = entry.id in selectedPhoneIds
            holder.check.setOnCheckedChangeListener { _, checked ->
                if (checked) selectedPhoneIds += entry.id else selectedPhoneIds -= entry.id
                favoriteSelectedButton?.text = "收藏 ${selectedPhoneIds.size}"
                val all = items.isNotEmpty() && items.all { it.id in selectedPhoneIds }
                selectAllButton?.text = if (all) "取消全选" else "全选 (${items.size})"
            }
            holder.labels.removeAllViews()
            holder.labels.addView(page.text((if (entry.favorite) "★ " else "") + entry.label, 16f))
            val groupNames = entry.groupIds.mapNotNull { gid ->
                phoneSnapshot.groups.firstOrNull { it.id == gid }?.label
            }.joinToString("、").ifEmpty { "未分组" }
            holder.labels.addView(page.text("$groupNames · ${entry.grid}³ · ${entry.filename}", 12f, true))
            holder.root.setOnClickListener { holder.check.isChecked = !holder.check.isChecked }
            holder.more.setOnClickListener { phoneActions(entry) }
        }
    }

    private inner class CardLookAdapter(private val items: List<CardLutLibrary.Look>) :
        RecyclerView.Adapter<CardLookAdapter.Holder>() {
        init { setHasStableIds(true) }
        inner class Holder(
            val root: LinearLayout,
            val check: MaterialCheckBox,
            val labels: LinearLayout,
            val more: androidx.appcompat.widget.AppCompatImageButton,
        ) : RecyclerView.ViewHolder(root)

        override fun getItemId(position: Int) = items[position].id.hashCode().toLong()
        override fun getItemCount() = items.size
        override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): Holder {
            val root = LinearLayout(this@LutLibraryActivity).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                minimumHeight = page.dp(74)
                setPadding(page.dp(2), page.dp(5), page.dp(2), page.dp(5))
                val attrs = obtainStyledAttributes(intArrayOf(android.R.attr.selectableItemBackground))
                background = attrs.getDrawable(0); attrs.recycle()
            }
            val check = MaterialCheckBox(this@LutLibraryActivity).apply { contentDescription = "选择 LUT" }
            val labels = LinearLayout(this@LutLibraryActivity).apply { orientation = LinearLayout.VERTICAL }
            val more = androidx.appcompat.widget.AppCompatImageButton(this@LutLibraryActivity).apply {
                setImageResource(R.drawable.ic_gallery_more)
                imageTintList = android.content.res.ColorStateList.valueOf(color(R.color.nx_on_surface))
                setBackgroundColor(android.graphics.Color.TRANSPARENT)
                contentDescription = "更多操作"
            }
            root.addView(check, LinearLayout.LayoutParams(page.dp(48), page.dp(48)))
            root.addView(labels, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            root.addView(more, LinearLayout.LayoutParams(page.dp(48), page.dp(48)))
            return Holder(root, check, labels, more)
        }

        override fun onBindViewHolder(holder: Holder, position: Int) {
            val look = items[position]
            holder.check.setOnCheckedChangeListener(null)
            holder.check.isChecked = look.id in selectedCardIds
            holder.check.setOnCheckedChangeListener { _, checked ->
                if (checked) selectedCardIds += look.id else selectedCardIds -= look.id
                favoriteSelectedButton?.text = "收藏 ${selectedCardIds.size}"
                val all = items.isNotEmpty() && items.all { it.id in selectedCardIds }
                selectAllButton?.text = if (all) "取消全选" else "全选 (${items.size})"
            }
            holder.labels.removeAllViews()
            holder.labels.addView(page.text((if (look.favorite) "★ " else "") + look.label, 16f))
            val categories = look.groups.joinToString("、", transform = CardLutFormat.Group::label).ifEmpty { "未分组" }
            holder.labels.addView(page.text("$categories · ${if (look.directoryPresent) "目录已部署" else "目录缺失"}", 12f, true))
            holder.root.setOnClickListener { holder.check.isChecked = !holder.check.isChecked }
            holder.more.setOnClickListener { cardLookActions(look) }
        }
    }

    companion object {
        private const val UNGROUPED_FILTER = "__ungrouped__"
    }
}
