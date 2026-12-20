// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.ui

import android.content.Intent
import android.net.Uri
import android.os.Bundle
import android.view.ViewGroup
import android.widget.LinearLayout
import android.widget.TextView
import androidx.activity.result.contract.ActivityResultContracts
import androidx.lifecycle.lifecycleScope
import com.google.android.material.button.MaterialButton
import com.nxwa.nxconnect.BuildConfig
import com.nxwa.nxconnect.NxApp
import com.nxwa.nxconnect.data.CardLutLibrary
import com.nxwa.nxconnect.data.CardTransfer
import com.nxwa.nxconnect.data.ConfigBundle
import com.nxwa.nxconnect.data.SafCardAccess
import com.nxwa.nxconnect.net.ExposureControls
import com.nxwa.nxconnect.net.InstallPackageInspector
import com.nxwa.nxconnect.net.ModManagement
import com.nxwa.nxconnect.net.ModRelease
import com.nxwa.nxconnect.net.ModUpdateClient
import com.nxwa.nxconnect.net.NxCamera
import com.nxwa.nxconnect.net.OtgUpgrade
import java.io.File
import java.security.MessageDigest
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.UUID
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/** Effect controls use existing APIs. Package import stays on the phone. */
class ModManagerActivity : OneUiInfoActivity() {
    private lateinit var page: OneUiInfoPage
    private lateinit var connection: TextView
    private lateinit var feedback: TextView
    private lateinit var modules: LinearLayout
    private lateinit var lookDetail: TextView
    private lateinit var packageDetail: TextView
    private lateinit var planDetail: TextView
    private lateinit var policyDetail: TextView
    private lateinit var chooseLook: MaterialButton
    private lateinit var disableLook: MaterialButton
    private lateinit var resetRecipe: MaterialButton
    private val buttons = mutableListOf<MaterialButton>()
    private var busy = false
    private var stockPicker = false
    private var looks: ExposureControls.LooksState? = null
    private var loadedCamera: NxCamera? = null
    private val updateClient = ModUpdateClient()
    private var releases: List<ModRelease.Release> = emptyList()
    private var downloaded: ModUpdateClient.Download? = null
    private lateinit var updateDetail: TextView
    private lateinit var inspectDownloaded: MaterialButton
    private lateinit var checkUpdates: MaterialButton
    private lateinit var importUpdate: MaterialButton
    private lateinit var otgButton: MaterialButton
    private lateinit var cardDetail: TextView
    private lateinit var journalDetail: TextView
    private lateinit var exportConfigButton: MaterialButton
    private lateinit var importConfigButton: MaterialButton
    private lateinit var resumeTxButton: MaterialButton
    private lateinit var rollbackTxButton: MaterialButton
    private lateinit var cleanupTxButton: MaterialButton
    private var cardLibrary: CardLutLibrary? = null
    private var pendingOtg: ModRelease.Package? = null
    private var pendingOtgName: String = ""
    private var activeTx: CardTransfer.Transaction? = null
    private val transfer: CardTransfer by lazy { CardTransfer.create(applicationContext) }
    private val cardPrefs by lazy { getSharedPreferences("lut_card", MODE_PRIVATE) }
    private val picker = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri != null) inspect(uri, stockPicker)
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        stockPicker = savedInstanceState?.getBoolean("stockPicker") ?: false
        page = OneUiInfoPage(this, "Mod 与固件")
        page.card().also { card ->
            connection = page.text("正在读取相机…").also(card::addView)
            feedback = page.text("", secondary = true).also(card::addView)
            button(card, "刷新状态") { refresh() }
        }
        modules = page.card("机内模块")
        page.card("启动配置").also { card ->
            policyDetail = page.text("连接后读取下次启动配置。", secondary = true).also(card::addView)
        }
        page.card("色彩效果").also { card ->
            lookDetail = page.text("读取 LUT 状态后可选择或关闭效果。", secondary = true).also(card::addView)
            chooseLook = button(card, "LUT 库") { chooseLut() }
            disableLook = button(card, "关闭 LUT，使用原厂色彩") {
                perform("正在关闭 LUT…") {
                    val state = onConnected { it.selectLook(null) }
                    feedback.text = if (state.forwarded) "原厂 LUT 选择已转发" else "已选择原厂 LUT；等待成像链处理"
                    loadCamera()
                }
            }
            resetRecipe = button(card, "恢复原厂配方") {
                val target = loadedCamera?.takeIf { it === NxApp.camera } ?: return@button
                NxDialogBuilder(this).setTitle("恢复原厂配方？")
                    .setMessage("将配方七项参数恢复为原厂中性值。LUT 选择单独管理。")
                    .setNegativeButton("取消", null).setPositiveButton("恢复") { _, _ ->
                        perform("正在恢复配方…") {
                            onConnected(target) { it.resetRecipe() }
                            feedback.text = "配方七项参数已读回原厂中性值"
                            loadCamera()
                        }
                    }.show()
            }
        }
        page.card("卡上配置").also { card ->
            cardDetail = page.text("尚未选择 SD 卡目录", secondary = true).also(card::addView)
            journalDetail = page.text("", secondary = true).also(card::addView)
            button(card, "选择 SD 卡目录") { cardTreePicker.launch(null) }
            exportConfigButton = button(card, "导出配置") { configExportCreator.launch("nx300m-config.zip") }
            exportConfigButton.isEnabled = false
            importConfigButton = button(card, "导入配置备份") { configImportPicker.launch(arrayOf("application/zip", "*/*")) }
            importConfigButton.isEnabled = false
            resumeTxButton = button(card, "继续未完成写入") { resumeActiveTx() }
            resumeTxButton.isEnabled = false
            rollbackTxButton = button(card, "回滚上次写入") { confirmRollback() }
            rollbackTxButton.isEnabled = false
            cleanupTxButton = button(card, "删除手机备份") { confirmCleanup() }
            cleanupTxButton.isEnabled = false
        }
        page.card("从 GitHub 更新 SD 卡 MOD").also { card ->
            updateDetail = page.text(
                "从 YeJianbo/nx300m-mod 的发布下载升级 ZIP。" +
                    "下载与 SHA-256 校验使用手机可访问互联网的网络；可先联网下载，再连相机热点。" +
                    "升级走手机 OTG 读卡器写 SD 卡，不写相机，不含原厂固件。",
                secondary = true).also(card::addView)
            checkUpdates = button(card, "检查 GitHub 更新") { checkUpdates() }
            inspectDownloaded = button(card, "检查已下载的升级包") { inspectDownloadedPackage() }
            inspectDownloaded.isEnabled = false
            importUpdate = button(card, "从文件导入升级包") { updatePicker.launch(arrayOf("*/*")) }
            otgButton = button(card, "通过 OTG 升级此卡") { showOtgPlan() }
            otgButton.isEnabled = false
        }
        page.card("安装包准备").also { card ->
            packageDetail = page.text("选择完整开发安装候选 tar.gz，或 NX300M 固件文件。导入只在手机读取检查，不会传入相机。", secondary = true).also(card::addView)
            button(card, "检查 Mod 安装候选") { stockPicker = false; picker.launch(arrayOf("*/*")) }
            button(card, "检查 NX300M 固件文件") { stockPicker = true; picker.launch(arrayOf("*/*")) }
        }
        page.card("准备与安装").also { card ->
            planDetail = page.text(defaultPlan(), secondary = true).also(card::addView)
        }
        refreshJournalUi()
        loadSavedCard()
        refresh()
    }

    private val updatePicker = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri != null) inspectUpdateFile(uri)
    }

    private val cardTreePicker = registerForActivityResult(ActivityResultContracts.OpenDocumentTree()) { uri ->
        if (uri != null) authorizeCard(uri)
    }
    private val configExportCreator = registerForActivityResult(ActivityResultContracts.CreateDocument("application/zip")) { uri ->
        if (uri != null) exportConfig(uri)
    }
    private val configImportPicker = registerForActivityResult(ActivityResultContracts.OpenDocument()) { uri ->
        if (uri != null) importConfig(uri)
    }

    private fun checkUpdates() = perform("正在读取 GitHub 发布…") {
        releases = updateClient.listReleases()
        if (releases.isEmpty()) {
            updateDetail.text = "该仓库没有可用的发布。"
            return@perform
        }
        val labels = releases.map { release ->
            val date = release.publishedAt?.take(10) ?: "日期未知"
            "${release.tag} · $date${if (release.prerelease) " · 预发布" else ""}"
        }
        updateDetail.text = "已读取 ${releases.size} 个发布；选择一项查看更新内容和升级包。"
        NxDialogBuilder(this).setTitle("GitHub 发布").setItems(labels.toTypedArray()) { _, which ->
            showRelease(releases[which])
        }.setNegativeButton("取消", null).show()
    }

    private fun showRelease(release: ModRelease.Release) {
        val notes = release.notes.trim().ifEmpty { "该发布没有更新说明。" }.take(4000)
        val assets = release.upgradeAssets()
        val checksum = release.checksumAsset()
        val detail = buildString {
            append(notes)
            append("\n\n——\n")
            if (checksum == null) append("该发布没有 SHA256SUMS.txt，无法校验下载内容。\n")
            if (assets.isEmpty()) append("该发布没有可下载的升级 ZIP。\n")
            else append("升级包：" + assets.joinToString("、") { it.name } + "\n")
            append("SD 卡上的 MOD 升级包，不是原厂固件。下载后可通过 OTG 写入所选 SD 卡。")
        }
        val builder = NxDialogBuilder(this).setTitle(release.name).setMessage(detail)
            .setNegativeButton("关闭", null)
        if (assets.isNotEmpty() && checksum != null) {
            builder.setPositiveButton("下载并校验") { _, _ -> downloadRelease(release, assets.first()) }
        }
        builder.show()
    }

    private fun downloadRelease(release: ModRelease.Release, asset: ModRelease.Asset) = perform("正在下载并校验 ${asset.name}…") {
        downloaded = null
        inspectDownloaded.isEnabled = false
        val result = updateClient.download(release, asset, cacheDir) { done, total ->
            runOnUiThread {
                if (!busy) return@runOnUiThread
                val progress = if (total > 0) "${done * 100 / total}%" else "${done / 1024} KiB"
                feedback.text = "正在下载并校验 ${asset.name}：$progress"
            }
        }
        downloaded = result
        inspectDownloaded.isEnabled = true
        pendingOtg = null
        updateDetail.text = "已下载：${result.file.name}\nSHA-256：${result.sha256}\n" +
            (if (result.cached) "复用手机缓存。" else "已按发布校验值校验。") +
            "\n下一步检查升级包内容，或在已选卡时通过 OTG 升级。"
        feedback.text = "升级包已校验并缓存在手机"
    }

    private fun inspectDownloadedPackage() {
        val item = downloaded ?: return
        perform("正在检查升级包内容…") {
            val pkg = withContext(Dispatchers.IO) {
                item.file.inputStream().use { ModRelease.inspectUpgradeZip(it) }
            }
            pendingOtg = pkg
            pendingOtgName = item.file.name
            updateDetail.text = pkg.summary + "\n\n来源：GitHub 发布，SHA-256 已与发布校验值一致。\n" +
                if (cardLibrary != null) "已选择卡，可通过 OTG 升级此卡。" else "选择 SD 卡目录后可通过 OTG 升级；也可按发布说明用电脑操作。"
            feedback.text = "升级包内容与清单一致"
            controls()
        }
    }

    private fun inspectUpdateFile(uri: Uri) = perform("正在检查所选升级包…") {
        val name = uri.lastPathSegment?.substringAfterLast('/').orEmpty()
        val hash = withContext(Dispatchers.IO) {
            contentResolver.openInputStream(uri)?.use { input ->
                val digest = MessageDigest.getInstance("SHA-256")
                val buffer = ByteArray(64 * 1024)
                while (true) {
                    val count = input.read(buffer)
                    if (count < 0) break
                    digest.update(buffer, 0, count)
                }
                digest.digest().joinToString("")
                    { "%02x".format(it.toInt() and 0xff) }
            } ?: error("无法读取所选文件")
        }
        pendingOtg = null
        val detail = withContext(Dispatchers.IO) {
            if (name.endsWith(".zip", true)) {
                try {
                    val pkg = contentResolver.openInputStream(uri)?.use { ModRelease.inspectUpgradeZip(it) }
                        ?: error("无法读取所选文件")
                    pendingOtg = pkg
                    pendingOtgName = name
                    pkg.summary
                } catch (failure: Exception) {
                    if (failure is kotlinx.coroutines.CancellationException) throw failure
                    contentResolver.openInputStream(uri)?.use { input ->
                        InstallPackageInspector.mod(input).let { it.title + "\n\n" + it.detail }
                    } ?: error("无法读取所选文件")
                }
            } else {
                contentResolver.openInputStream(uri)?.use { input ->
                    InstallPackageInspector.mod(input).let { it.title + "\n\n" + it.detail }
                } ?: error("无法读取所选文件")
            }
        }
        downloaded = null
        inspectDownloaded.isEnabled = false
        updateDetail.text = "文件：${name.ifBlank { "所选文件" }}\nSHA-256：$hash\n\n$detail\n\n" +
            "来源未校验：未与任何发布的 SHA256SUMS.txt 比对。" +
            if (pendingOtg != null && cardLibrary != null) "已选择卡，可通过 OTG 升级此卡。" else "未写入卡或相机。"
        feedback.text = "升级包本地检查完成"
    }

    override fun onSaveInstanceState(outState: Bundle) {
        outState.putBoolean("stockPicker", stockPicker)
        super.onSaveInstanceState(outState)
    }

    private fun button(parent: LinearLayout, title: String, action: () -> Unit): MaterialButton =
        MaterialButton(this).apply {
            text = title
            isAllCaps = false
            layoutParams = LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT)
                .apply { topMargin = page.dp(10) }
            setOnClickListener { if (!busy) action() }
            parent.addView(this)
            buttons.add(this)
        }

    private fun checkCurrent(camera: NxCamera) {
        check(NxApp.camera === camera) { "相机连接已变化，请刷新状态后重试" }
    }

    private suspend fun <T> onConnected(expected: NxCamera? = loadedCamera, action: suspend (NxCamera) -> T): T {
        val camera = expected ?: error("请先连接相机并刷新状态")
        checkCurrent(camera)
        return action(camera).also { checkCurrent(camera) }
    }

    private fun controls() {
        buttons.forEach { it.isEnabled = !busy }
        val current = loadedCamera?.takeIf { it === NxApp.camera }
        chooseLook.isEnabled = !busy
        disableLook.isEnabled = !busy && current != null && looks?.writable == true
        resetRecipe.isEnabled = !busy && current?.profile?.recipeStyle == true
        inspectDownloaded.isEnabled = !busy && downloaded != null
        exportConfigButton.isEnabled = !busy && cardLibrary != null
        importConfigButton.isEnabled = !busy && cardLibrary != null
        otgButton.isEnabled = !busy && cardLibrary != null && pendingOtg != null
        val tx = activeTx
        resumeTxButton.isEnabled = !busy && cardLibrary != null && tx != null &&
            tx.state in setOf(
                CardTransfer.STATE_PREPARED, CardTransfer.STATE_INTERRUPTED,
                CardTransfer.STATE_APPLYING, CardTransfer.STATE_ROLLING_BACK)
        rollbackTxButton.isEnabled = !busy && cardLibrary != null && tx != null &&
            tx.state != CardTransfer.STATE_ROLLED_BACK
        cleanupTxButton.isEnabled = !busy && tx != null
    }

    private fun perform(message: String, action: suspend () -> Unit) {
        if (busy) return
        busy = true
        feedback.text = message
        controls()
        lifecycleScope.launch {
            try { action() }
            catch (cancelled: CancellationException) { throw cancelled }
            catch (failure: Exception) {
                if (loadedCamera !== NxApp.camera) { loadedCamera = null; looks = null }
                feedback.text = failure.message ?: "操作未完成，请重试"
            }
            finally { busy = false; controls() }
        }
    }

    private fun refresh() = perform("正在读取…") {
        val complete = loadCamera()
        feedback.text = if (complete) "状态已刷新" else if (NxApp.camera == null) "请先连接相机" else "部分状态读取失败，请刷新重试"
    }

    private suspend fun loadCamera(): Boolean {
        loadedCamera = null
        looks = null
        connection.text = "正在读取相机…"
        modules.removeAllViews()
        modules.addView(page.text("正在读取模块状态…", secondary = true))
        lookDetail.text = "尚未读取 LUT 状态"
        policyDetail.text = "尚未读取启动配置"
        planDetail.text = defaultPlan()
        val camera = NxApp.camera
        if (camera == null) {
            connection.text = "尚未连接相机"
            modules.removeAllViews()
            modules.addView(page.text("连接后显示机内模块的文件与实际加载状态。", secondary = true))
            return false
        }
        var complete = true
        camera.info()
        checkCurrent(camera)
        try {
            val state = camera.readModStatus()
            checkCurrent(camera)
            connection.text = "${state.model} · 固件 ${state.firmware}\nSD 服务${if (state.sdComplete) "完整" else "资源不完整"} · ${state.root}"
            renderModules(state)
            renderPolicy(state)
        } catch (cancelled: CancellationException) { throw cancelled }
        catch (error: Exception) {
            checkCurrent(camera)
            complete = false
            connection.text = "已连接 ${camera.ip}:${camera.port}"
            modules.removeAllViews()
            modules.addView(page.text("当前服务未提供模块管理状态。请更新配套 remote 后刷新。", secondary = true))
            policyDetail.text = "启动配置读取失败：${error.message ?: "请刷新重试"}"
        }
        try {
            val plan = camera.readModInstallPlan()
            checkCurrent(camera)
            planDetail.text = "Mod\n" + plan.modSteps.mapIndexed { i, line -> "${i + 1}. $line" }.joinToString("\n\n") +
                "\n\n原厂固件\n" + plan.stockSteps.mapIndexed { i, line -> "${i + 1}. $line" }.joinToString("\n\n") +
                if (plan.stockFilePresent) "\n\nSD 根目录已发现 nx300m.bin；尚未核验其内容或来源。" else ""
        } catch (cancelled: CancellationException) { throw cancelled }
        catch (_: Exception) { checkCurrent(camera); complete = false; planDetail.text = defaultPlan() }
        var lookError: String? = null
        try {
            looks = if (camera.profile.looks) camera.readLooks() else null
            checkCurrent(camera)
        } catch (cancelled: CancellationException) { throw cancelled }
        catch (error: Exception) {
            checkCurrent(camera)
            complete = false
            looks = null
            lookError = "LUT 状态读取失败：${error.message ?: "请刷新重试"}"
        }
        lookDetail.text = looks?.let { state ->
            val selected = state.looks.firstOrNull { it.id == state.selectedId }?.label ?: "未识别的 LUT"
            (if (state.stock) "原厂 LUT" else selected) + "\n" +
                if (state.forwarded) "选择已转发 · ${state.stage}" else "选择状态：${state.stage}"
        } ?: lookError ?: "当前相机未提供可读取的 LUT 库"
        loadedCamera = camera
        return complete
    }

    private fun renderPolicy(state: ModManagement.Status) {
        val policy = state.launchPolicy
        if (policy == null) {
            policyDetail.text = "当前服务未提供启动配置；当前加载情况见机内模块。"
            return
        }
        val lines = mutableListOf<String>()
        policy.configuredProfile?.let { lines += "已配置：${ModManagement.profileLabel(it)}" }
        policy.nextProfile?.let { lines += "下次启动检查：${ModManagement.profileLabel(it)}" }
        if (policy.disabled == true) lines += "停用标记已开启，下次启动跳过项目模块。"
        if (policy.loaderAvailable == false) lines += "加载脚本不可用，下次启动不注入项目模块。"
        if (policy.filesComplete == false) {
            val names = policy.unavailableModules.map { id -> state.modules.firstOrNull { it.id == id }?.name ?: id }
            lines += "所选分组文件不完整" + if (names.isEmpty()) "" else "：${names.joinToString("、")}"
        }
        if (policy.filesComplete == null || policy.loaderAvailable == null) lines += "当前服务未提供完整的加载文件检查。"
        if (state.processVerified) lines += "当前已加载 ${state.modules.count { it.mapped == true }}/${state.modules.size} 项"
        else lines += "当前相机进程尚未确认"
        lines += "配置在相机程序下次启动时检查；休眠恢复会保留原有模块。"
        policyDetail.text = lines.joinToString("\n\n")
    }

    private fun renderModules(state: ModManagement.Status) {
        modules.removeAllViews()
        modules.addView(page.text(if (state.processVerified) "当前已加载 ${state.modules.count { it.mapped == true }} 项" else "相机进程状态待确认", 17f))
        state.modules.forEach { module ->
            val detail = when {
                module.ready == true -> "接口已就绪"
                module.mapped == true -> "相机进程已加载"
                module.mapped == false -> if (module.installed) "文件已安装，当前未加载" else "当前未加载，未发现内置文件"
                module.installed -> "文件已安装，进程状态未知"
                else -> "未发现内置文件，进程状态未知"
            }
            page.row(modules, module.name, detail)
        }
        modules.addView(page.text("模块文件与当前效果分别管理。进程内模块的更新或卸载需要重新加载相机程序，并处理对应休眠快照。", 13f, true))
    }

    private fun chooseLut() {
        OneUiTransitions.open(this, Intent(this, LutLibraryActivity::class.java)
            .putExtra("camera_tab", NxApp.camera?.profile?.looks == true))
    }

    private fun inspect(uri: Uri, stock: Boolean) = perform("正在读取并检查安装包…") {
        val result = withContext(Dispatchers.IO) {
            contentResolver.openInputStream(uri)?.use { input ->
                if (stock) InstallPackageInspector.firmware(input) else InstallPackageInspector.mod(input)
            } ?: error("无法读取所选文件")
        }
        try { contentResolver.takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION) }
        catch (_: SecurityException) { /* Some document providers grant only this session. */ }
        packageDetail.text = result.title + "\n\n" + result.detail
        feedback.text = "检查完成；未向相机发送或安装文件"
    }

    private fun hasPersistedCardAccess(uri: Uri): Boolean =
        contentResolver.persistedUriPermissions.any { it.uri == uri && it.isReadPermission && it.isWritePermission }

    private fun openCard(uri: Uri): CardLutLibrary {
        if (!hasPersistedCardAccess(uri)) {
            contentResolver.takePersistableUriPermission(
                uri, Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_WRITE_URI_PERMISSION)
        }
        return CardLutLibrary.open(applicationContext, uri).also { it.refresh() }
    }

    private fun loadSavedCard() {
        val saved = cardPrefs.getString("tree_uri", null) ?: return
        val uri = runCatching { Uri.parse(saved) }.getOrNull() ?: return
        if (!hasPersistedCardAccess(uri)) {
            cardPrefs.edit().remove("tree_uri").apply()
            return
        }
        lifecycleScope.launch {
            try {
                val lib = withContext(Dispatchers.IO) { openCard(uri) }
                cardLibrary = lib
                cardDetail.text = "已打开：${lib.cardLabel()}"
                controls()
            } catch (error: Exception) {
                cardDetail.text = "上次的 SD 卡授权已失效，请重新选择目录"
            }
        }
    }

    private fun authorizeCard(uri: Uri) = perform("正在打开 SD 卡目录…") {
        val lib = withContext(Dispatchers.IO) { openCard(uri) }
        cardPrefs.edit().putString("tree_uri", uri.toString()).apply()
        cardLibrary = lib
        cardDetail.text = "已打开：${lib.cardLabel()}"
        feedback.text = "SD 卡目录已就绪"
        controls()
    }

    private fun refreshJournalUi() {
        activeTx = runCatching {
            transfer.listTransactions().firstOrNull { it.state != CardTransfer.STATE_ROLLED_BACK }
        }.getOrNull()
        journalDetail.text = activeTx?.let { tx ->
            "上次写入：${txKindLabel(tx.kind)} · ${CardTransfer.stateLabel(tx.state)} · ${tx.createdAt}"
        } ?: ""
        controls()
    }

    private fun txKindLabel(kind: String): String = when (kind) {
        "config-import" -> "配置恢复"
        "otg-upgrade" -> "OTG 升级"
        else -> kind
    }

    private fun exportConfig(uri: Uri) {
        val lib = cardLibrary ?: run { feedback.text = "请先选择 SD 卡目录"; return }
        perform("正在导出配置…") {
            val summary = withContext(Dispatchers.IO) {
                val planned = lib.exportConfigPlannedFiles { phase ->
                    runOnUiThread { feedback.text = phase }
                }
                contentResolver.openOutputStream(uri, "wt")?.use { output ->
                    ConfigBundle.writeBundle(
                        output,
                        SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss", Locale.ROOT).format(Date()),
                        BuildConfig.VERSION_NAME,
                        planned,
                    ) { phase -> runOnUiThread { feedback.text = phase } }
                } ?: error("无法写入所选文件")
                planned.size to planned.sumOf { it.size }
            }
            feedback.text = "配置已导出：${summary.first} 个文件（${summary.second / 1024} KiB），不含连接密钥"
        }
    }

    private fun importConfig(uri: Uri) {
        val lib = cardLibrary ?: run { feedback.text = "请先选择 SD 卡目录"; return }
        if (busy) return
        busy = true
        feedback.text = "正在读取配置包…"
        controls()
        lifecycleScope.launch {
            var staging: File? = null
            try {
                staging = File(filesDir, "config-import-" + System.currentTimeMillis())
                val dir = staging
                val bundle = withContext(Dispatchers.IO) {
                    val read = contentResolver.openInputStream(uri)?.use { ConfigBundle.readBundle(it, dir) }
                        ?: error("无法读取所选文件")
                    ConfigBundle.validateSemantics(read.files.keys) { path ->
                        File(dir, path).takeIf { it.isFile }?.readText(Charsets.UTF_8)
                    }
                    read
                }
                val preview = withContext(Dispatchers.IO) {
                    val currentIds = lib.refresh().looks.map { it.id }
                    ConfigBundle.buildPreview(bundle, currentIds, { path, size ->
                        lib.configSha256(path, size)
                    }) { path -> File(dir, path).takeIf { it.isFile }?.readText(Charsets.UTF_8) }
                }
                busy = false
                controls()
                NxDialogBuilder(this@ModManagerActivity)
                    .setTitle("恢复配置到此卡")
                    .setMessage(
                        ConfigBundle.previewText(preview, lib.cardLabel()) +
                            "\n配置包时间：" + (bundle.createdAt ?: "未知"))
                    .setNegativeButton("取消") { _, _ -> dir.deleteRecursively() }
                    .setOnCancelListener { dir.deleteRecursively() }
                    .setPositiveButton("恢复") { _, _ -> applyConfigImport(dir, bundle, preview) }
                    .show()
            } catch (cancelled: CancellationException) {
                staging?.deleteRecursively()
                throw cancelled
            } catch (error: Exception) {
                staging?.deleteRecursively()
                busy = false
                controls()
                feedback.text = error.message ?: "配置包读取失败"
            }
        }
    }

    private fun applyConfigImport(staging: File, bundle: ConfigBundle.Bundle, preview: ConfigBundle.Preview) {
        val lib = cardLibrary ?: run { staging.deleteRecursively(); return }
        perform("正在备份并恢复配置…") {
            try {
                val access = SafCardAccess(lib)
                val writes = preview.conflicts.filter { it.status != ConfigBundle.FileStatus.SAME }
                    .sortedWith(compareBy({ configWriteRank(it.path) }, { it.path }))
                    .map { conflict ->
                        val meta = bundle.files.getValue(conflict.path)
                        CardTransfer.PlannedWrite(conflict.path, File(staging, conflict.path), meta.sha256, meta.size)
                    }
                check(writes.isNotEmpty()) { "卡上配置与配置包相同，无需恢复" }
                val tx = withContext(Dispatchers.IO) {
                    transfer.prepare("config-import", access, writes, bundle.createdAt ?: "") { phase ->
                        runOnUiThread { feedback.text = phase }
                    }
                }
                activeTx = tx
                withContext(Dispatchers.IO) {
                    transfer.apply(tx, access) { phase -> runOnUiThread { feedback.text = phase } }
                }
                feedback.text = "配置已恢复并回读通过。备份保留在手机，可回滚。"
                refreshJournalUi()
            } finally {
                staging.deleteRecursively()
            }
        }
    }

    private fun configWriteRank(path: String): Int = when {
        path.endsWith("/looks.txt") -> 90
        path.endsWith("/looks-cycle.txt") -> 80
        path.endsWith("/lenses.txt") -> 70
        path.contains("/.state/") -> 60
        else -> 10
    }

    private fun showOtgPlan() {
        val pkg = pendingOtg ?: return
        val lib = cardLibrary ?: run { feedback.text = "请先选择 SD 卡目录"; return }
        if (busy) return
        busy = true
        feedback.text = "正在核对升级包与卡…"
        controls()
        lifecycleScope.launch {
            try {
                val plan = withContext(Dispatchers.IO) {
                    OtgUpgrade.plan(pkg, OtgUpgrade.CardView(
                        hashOf = { path -> runCatching { lib.configSha256(path) }.getOrNull() },
                        statOf = { path ->
                            when (lib.configStat(path)) {
                                CardLutLibrary.ConfigStat.FILE -> OtgUpgrade.Stat.FILE
                                CardLutLibrary.ConfigStat.DIRECTORY -> OtgUpgrade.Stat.DIRECTORY
                                CardLutLibrary.ConfigStat.ABSENT -> OtgUpgrade.Stat.ABSENT
                            }
                        },
                        bytesOf = { path -> lib.configBytesOrNull(path) },
                    ))
                }
                val free = withContext(Dispatchers.IO) { lib.configFreeBytes() }
                val needed = plan.payloadTargets.sumOf { pkg.payloadBytes[it]?.size?.toLong() ?: 0L } +
                    (plan.runtimeListBytes?.size?.toLong() ?: 0L) + 64L
                busy = false
                controls()
                val blocked = when {
                    free == null -> "无法确认卡上剩余空间，已拒绝升级。"
                    free < needed -> "卡上空间不足：还需约 ${needed / 1024} KiB，剩余 ${free / 1024} KiB。"
                    else -> null
                }
                val message = buildString {
                    append("版本：").append(pkg.version).append('\n')
                    append("目标卡：").append(lib.cardLabel()).append('\n')
                    append("替换 ").append(plan.payloadTargets.size).append(" 个文件，基线 ")
                        .append(plan.requiresCount).append(" 项核对通过。\n")
                    if (plan.runtimeListBytes != null) append("将补齐 RAM 资源清单。\n")
                    append("来源文件：").append(pendingOtgName).append('\n')
                    if (blocked != null) append(blocked) else append("照片与卡上配置不受影响。")
                }
                val builder = NxDialogBuilder(this@ModManagerActivity)
                    .setTitle("升级此卡")
                    .setMessage(message)
                if (blocked == null) {
                    builder.setPositiveButton("升级") { _, _ -> applyOtg(pkg, plan) }
                    builder.setNegativeButton("取消", null)
                } else {
                    builder.setPositiveButton("关闭", null)
                }
                builder.show()
            } catch (cancelled: CancellationException) {
                throw cancelled
            } catch (error: Exception) {
                busy = false
                controls()
                feedback.text = error.message ?: "升级检查未通过"
            }
        }
    }

    private fun applyOtg(pkg: ModRelease.Package, plan: OtgUpgrade.Plan) {
        val lib = cardLibrary ?: run { feedback.text = "请先选择 SD 卡目录"; return }
        perform("正在备份并升级…") {
            val access = SafCardAccess(lib)
            val staging = File(filesDir, "otg-" + System.currentTimeMillis())
            try {
                val autoexecBefore = withContext(Dispatchers.IO) {
                    if (lib.autoexecAccessible()) lib.configSha256("autoexec.sh") else null
                }
                val writes = withContext(Dispatchers.IO) {
                    val list = mutableListOf<CardTransfer.PlannedWrite>()
                    plan.payloadTargets.forEach { target ->
                        val bytes = pkg.payloadBytes[target] ?: error("升级包缺少负载：$target")
                        val file = File(staging, target).apply { parentFile?.mkdirs(); writeBytes(bytes) }
                        list += CardTransfer.PlannedWrite(target, file, pkg.payload.getValue(target), bytes.size.toLong())
                    }
                    plan.runtimeListBytes?.let { bytes ->
                        val file = File(staging, OtgUpgrade.RUNTIME_LIST)
                            .apply { parentFile?.mkdirs(); writeBytes(bytes) }
                        list += CardTransfer.PlannedWrite(
                            OtgUpgrade.RUNTIME_LIST, file, ConfigBundle.sha256(bytes), bytes.size.toLong())
                    }
                    val restart = ("release-" + pkg.version + "-" +
                        UUID.randomUUID().toString().replace("-", "") + "\n").toByteArray(Charsets.US_ASCII)
                    val restartFile = File(staging, OtgUpgrade.RESTART)
                        .apply { parentFile?.mkdirs(); writeBytes(restart) }
                    list += CardTransfer.PlannedWrite(
                        OtgUpgrade.RESTART, restartFile, ConfigBundle.sha256(restart), restart.size.toLong())
                    list
                }
                val tx = withContext(Dispatchers.IO) {
                    transfer.prepare("otg-upgrade", access, writes, pkg.version) { phase ->
                        runOnUiThread { feedback.text = phase }
                    }
                }
                activeTx = tx
                refreshJournalUi()
                withContext(Dispatchers.IO) {
                    transfer.apply(tx, access) { phase -> runOnUiThread { feedback.text = phase } }
                }
                val autoexecAfter = withContext(Dispatchers.IO) {
                    if (autoexecBefore != null) lib.configSha256("autoexec.sh") else null
                }
                if (autoexecBefore != null && autoexecAfter != autoexecBefore) {
                    withContext(Dispatchers.IO) { runCatching { transfer.rollback(transfer.load(tx.id), access) } }
                    error("autoexec.sh 已变化，已回滚本次升级")
                }
                feedback.text = "升级已写入并回读通过：${pkg.version}。安全弹出卡，装回相机后生效。"
                refreshJournalUi()
            } finally {
                staging.deleteRecursively()
            }
        }
    }

    private fun resumeActiveTx() {
        val tx = activeTx ?: return
        val lib = cardLibrary ?: run { feedback.text = "请先选择 SD 卡目录"; return }
        perform("正在继续未完成写入…") {
            val access = SafCardAccess(lib)
            val loaded = transfer.load(tx.id)
            val rollingBack = loaded.state == CardTransfer.STATE_ROLLING_BACK ||
                loaded.inFlight?.direction == CardTransfer.DIR_ROLLBACK || loaded.rolledBack.isNotEmpty()
            withContext(Dispatchers.IO) {
                if (rollingBack) {
                    transfer.rollback(loaded, access) { phase ->
                        runOnUiThread { feedback.text = phase }
                    }
                } else {
                    transfer.resume(loaded, access) { phase ->
                        runOnUiThread { feedback.text = phase }
                    }
                }
            }
            feedback.text = if (rollingBack) "回滚已完成。" else "写入已完成并回读通过。"
            refreshJournalUi()
        }
    }

    private fun confirmRollback() {
        val tx = activeTx ?: return
        NxDialogBuilder(this).setTitle("回滚上次写入？")
            .setMessage("将卡恢复到 ${tx.createdAt} 备份时的状态。备份保留在手机上。")
            .setNegativeButton("取消", null)
            .setPositiveButton("回滚") { _, _ ->
                val lib = cardLibrary ?: run { feedback.text = "请先选择 SD 卡目录"; return@setPositiveButton }
                perform("正在回滚…") {
                    val access = SafCardAccess(lib)
                    withContext(Dispatchers.IO) {
                        transfer.rollback(transfer.load(tx.id), access) { phase ->
                            runOnUiThread { feedback.text = phase }
                        }
                    }
                    feedback.text = "已回滚到写入前的状态。"
                    refreshJournalUi()
                }
            }.show()
    }

    private fun confirmCleanup() {
        val tx = activeTx ?: return
        NxDialogBuilder(this).setTitle("删除手机备份？")
            .setMessage("删除 ${tx.createdAt} 的手机端备份后无法再回滚本次写入。")
            .setNegativeButton("取消", null)
            .setPositiveButton("删除") { _, _ ->
                perform("正在删除备份…") {
                    withContext(Dispatchers.IO) { transfer.cleanup(transfer.load(tx.id)) }
                    activeTx = null
                    journalDetail.text = ""
                    feedback.text = "手机备份已删除"
                    controls()
                }
            }.show()
    }

    private fun defaultPlan() = "Mod\n1. 检查完整九模块安装候选及原厂恢复文件。\n2. 将配套 nx300m-mod 目录准备到 SD 根目录。\n3. 机内 rootfs 增量与休眠快照需要已验证的机身安装入口；当前 App 没有远程刷机执行器。\n\n原厂固件\n1. 从三星对应 NX300M 支持页取得未修改的原包，核对型号和升级说明。\n2. 充足充电、备份照片，按说明准备 SD 根目录的 nx300m.bin。\n3. 在相机原厂固件更新入口执行，期间保持供电。Mod 候选不是原厂升级包。"
}
