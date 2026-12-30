// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.ui

import android.content.Intent
import android.content.res.ColorStateList
import android.graphics.drawable.GradientDrawable
import android.os.Bundle
import android.animation.ValueAnimator
import android.os.Build
import android.provider.Settings
import android.view.Gravity
import android.view.View
import android.view.MenuItem
import android.view.ViewGroup
import android.view.animation.PathInterpolator
import android.widget.FrameLayout
import android.widget.EditText
import android.widget.ImageView
import android.widget.TextView
import android.widget.Toast
import androidx.activity.OnBackPressedCallback
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import androidx.core.view.ViewCompat
import androidx.core.view.WindowInsetsCompat
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.repeatOnLifecycle
import androidx.recyclerview.widget.GridLayoutManager
import androidx.recyclerview.widget.RecyclerView
import com.nxwa.nxconnect.NxApp
import com.nxwa.nxconnect.R
import com.nxwa.nxconnect.data.GeoTagStore
import com.nxwa.nxconnect.data.MediaGroup
import com.nxwa.nxconnect.databinding.ActivityGalleryBinding
import com.nxwa.nxconnect.net.NxCamera
import com.nxwa.nxconnect.transfer.CardOrigin
import com.nxwa.nxconnect.transfer.DownloadQueueSnapshot
import com.nxwa.nxconnect.transfer.DownloadQueueState
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/** Card source frozen while a directory listing is read, before it is displayed. */
internal data class FrozenListingSource(
    val camera: NxCamera,
    val cameraIdentity: String,
    val cardId: String?,
    val probeState: BatchDevelopRuntime.BatchProbeState,
    val valid: Boolean,
)

/**
 * A listing source freezes only when the probes bracketing the read agree:
 * same support state, and for a supported probe the same card token. A
 * failed probe or a token change mid-read freezes an invalid source — the
 * displayed list keeps browsing, but no selection from it may be batched.
 */
internal fun freezeListingSource(
    camera: NxCamera,
    beforeState: BatchDevelopRuntime.BatchProbeState,
    beforeCard: String?,
    afterState: BatchDevelopRuntime.BatchProbeState,
    afterCard: String?,
): FrozenListingSource {
    val valid = beforeState == afterState && when (beforeState) {
        BatchDevelopRuntime.BatchProbeState.SUPPORTED -> beforeCard == afterCard
        BatchDevelopRuntime.BatchProbeState.UNSUPPORTED -> true
        BatchDevelopRuntime.BatchProbeState.FAILED -> false
    }
    return FrozenListingSource(
        camera = camera,
        cameraIdentity = camera.downloadIdentity,
        cardId = if (afterState == BatchDevelopRuntime.BatchProbeState.SUPPORTED) afterCard else null,
        probeState = afterState,
        valid = valid,
    )
}

/** A rebuilt screen may only reuse a restored selection on the frozen source it was made from. */
internal fun restoredSourceMatches(
    restoredIdentity: String?,
    restoredCard: String?,
    restoredState: BatchDevelopRuntime.BatchProbeState?,
    restoredValid: Boolean,
    frozen: FrozenListingSource,
): Boolean =
    restoredIdentity == frozen.cameraIdentity && restoredCard == frozen.cardId &&
        restoredState == frozen.probeState && restoredValid == frozen.valid

/**
 * Click-time check of a displayed selection against its frozen listing
 * source: a known frozen token must be re-seen by a supported fresh probe
 * (loss, failure or a different token all reject); an explicitly
 * unsupported listing only passes while the probe stays explicitly
 * unsupported on the same connection.
 */
internal fun listingClickFailure(
    source: FrozenListingSource?,
    sameInstance: Boolean,
    identityMatches: Boolean,
    seenCard: String?,
    probeState: BatchDevelopRuntime.BatchProbeState,
): BatchDevelopRuntime.BatchSourceFailure? {
    if (source == null || !sameInstance || !identityMatches) {
        return BatchDevelopRuntime.BatchSourceFailure.CAMERA
    }
    if (!source.valid) return BatchDevelopRuntime.BatchSourceFailure.CARD
    if (source.cardId != null) {
        return if (
            probeState == BatchDevelopRuntime.BatchProbeState.SUPPORTED && seenCard == source.cardId
        ) {
            null
        } else {
            BatchDevelopRuntime.BatchSourceFailure.CARD
        }
    }
    if (probeState == BatchDevelopRuntime.BatchProbeState.FAILED) {
        return BatchDevelopRuntime.BatchSourceFailure.UNVERIFIED
    }
    return when (source.probeState) {
        BatchDevelopRuntime.BatchProbeState.UNSUPPORTED ->
            if (probeState == BatchDevelopRuntime.BatchProbeState.UNSUPPORTED) null
            else BatchDevelopRuntime.BatchSourceFailure.CARD
        BatchDevelopRuntime.BatchProbeState.SUPPORTED ->
            if (probeState == BatchDevelopRuntime.BatchProbeState.SUPPORTED && seenCard == null) null
            else BatchDevelopRuntime.BatchSourceFailure.CARD
        BatchDevelopRuntime.BatchProbeState.FAILED -> BatchDevelopRuntime.BatchSourceFailure.CARD
    }
}

/** Card basis of a frozen listing, for ordinary downloads (batch develop keeps its own gate). */
internal fun frozenCardOrigin(source: FrozenListingSource): CardOrigin = when {
    source.cardId != null -> CardOrigin.BOUND
    !source.valid -> CardOrigin.UNKNOWN
    source.probeState == BatchDevelopRuntime.BatchProbeState.UNSUPPORTED -> CardOrigin.UNSUPPORTED
    source.probeState == BatchDevelopRuntime.BatchProbeState.SUPPORTED -> CardOrigin.TOKENLESS
    else -> CardOrigin.UNKNOWN
}

/** Ordinary-download binding to the frozen displayed listing; never the mutable card cache. */
internal fun listingDownloadSource(source: FrozenListingSource?): MediaDownloads.DownloadSource? =
    source?.let {
        MediaDownloads.DownloadSource(
            camera = it.camera,
            cameraIdentity = it.cameraIdentity,
            cardIdentity = it.cardId,
            cardOrigin = frozenCardOrigin(it),
            valid = it.valid,
        )
    }

/**
 * Whether a committing listing may keep the selection made on the previous
 * displayed list: only the same frozen source (identity, token, probe state
 * and validity) keeps it. A cross-source or invalid commit, or a commit
 * flagged by a restored-source mismatch, clears the old selection instead.
 */
internal fun listingCommitKeepsSelection(
    previous: FrozenListingSource?,
    snapshot: FrozenListingSource,
    clearsSelection: Boolean,
): Boolean {
    if (clearsSelection || !snapshot.valid) return false
    if (previous == null) return true
    return previous.cameraIdentity == snapshot.cameraIdentity &&
        previous.cardId == snapshot.cardId &&
        previous.probeState == snapshot.probeState &&
        previous.valid == snapshot.valid
}

/** Camera browsing with platform app-bar scrolling and grouped photo rows. */
class GalleryActivity : AppCompatActivity() {
    private val browsingCamera = NxApp.camera
    private lateinit var b: ActivityGalleryBinding
    private lateinit var mediaAdapter: MediaAdapter
    private lateinit var folderAdapter: FolderAdapter
    private lateinit var dragSelection: GalleryDragSelection
    private var browsingTitle = "照片"
    private var all = emptyList<MediaGroup>()
    private var folders = emptyList<String>()
    private var tab = 0
    private var folder: String? = null
    private var query = ""
    private var loading = false
    private var loaded = false
    private var pendingRestore: Bundle? = null
    private var listingSource: FrozenListingSource? = null
    private var pendingListingSource: FrozenListingSource? = null
    private var pendingListingClearsSelection = false
    private var hasRestoredListingSource = false
    private var restoredListingIdentity: String? = null
    private var restoredListingCard: String? = null
    private var restoredListingState: BatchDevelopRuntime.BatchProbeState? = null
    private var restoredListingValid = false
    private var appBarFraction = 0f
    private var appBarOffset = 0
    private var compactHeader = false
    private var expandedTitleWidth = 0f
    private var selectingPreviously = false
    private lateinit var downloadAction: MenuItem
    private lateinit var downloadBadgeCount: TextView
    private lateinit var searchAction: MenuItem
    private lateinit var menuAction: MenuItem

    private val photoPicker = registerForActivityResult(androidx.activity.result.contract.ActivityResultContracts.OpenMultipleDocuments()) {
        LensMetadata.editCopies(this, it)
    }
    // Request coarse+fine together: on Android 12+ a fine-only request can be
    // downgraded to approximate-only, which must still enable the track.
    private val locationPermission = registerForActivityResult(androidx.activity.result.contract.ActivityResultContracts.RequestMultiplePermissions()) {
        if (GeoTagStore.hasPermission(this)) {
            GeoTagStore.enable(this)
            Toast.makeText(this, "照片定位已开启", Toast.LENGTH_SHORT).show()
        } else {
            Toast.makeText(this, "定位未开启", Toast.LENGTH_SHORT).show()
        }
    }
    private val viewerLauncher = registerForActivityResult(androidx.activity.result.contract.ActivityResultContracts.StartActivityForResult()) {
        if (it.resultCode == RESULT_OK && requireBrowsingCamera() != null) load()
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        b = ActivityGalleryBinding.inflate(layoutInflater)
        setContentView(b.root)
        EdgeToEdge.setup(this)
        expandedTitleWidth = b.galleryHeading.paint.measureText(b.galleryHeading.text.toString())
        b.galleryCollapsing.layoutParams = b.galleryCollapsing.layoutParams.apply {
            height = if (resources.configuration.orientation == android.content.res.Configuration.ORIENTATION_LANDSCAPE) 0
                else dp((resources.configuration.screenHeightDp * .38f).toInt().coerceIn(220, 340))
        }

        b.navigationDock.source = b.galleryContent
        listOf(b.tabPhotos, b.tabAlbums, b.tabFavorites, b.tabMenu).forEach { GalleryChrome.press(it) }
        b.root.addOnLayoutChangeListener { view, _, _, _, _, _, _, _, _ ->
            val available = (view.width - view.paddingLeft - view.paddingRight).coerceAtLeast(0)
            val width = minOf(dp(400), (available * .80f).toInt())
            if (width > 0 && b.navigationDock.layoutParams.width != width) {
                b.navigationDock.layoutParams = b.navigationDock.layoutParams.apply { this.width = width }
            }
            val barWidth = minOf(dp(440), (available - dp(32)).coerceAtLeast(0))
            if (barWidth > 0 && b.downloadStatusCard.layoutParams.width != barWidth) {
                b.downloadStatusCard.layoutParams = b.downloadStatusCard.layoutParams.apply { this.width = barWidth }
            }
        }

        ViewCompat.setOnApplyWindowInsetsListener(b.root) { view, insets ->
            val bars = insets.getInsets(WindowInsetsCompat.Type.systemBars() or WindowInsetsCompat.Type.displayCutout())
            view.setPadding(bars.left, bars.top, bars.right, bars.bottom)
            WindowInsetsCompat.CONSUMED
        }

        if (requireBrowsingCamera() == null) return
        lifecycleScope.launch {
            repeatOnLifecycle(Lifecycle.State.STARTED) {
                launch {
                    NxApp.connection.collect { if (it !== browsingCamera) finish() }
                }
                launch {
                    DownloadQueueState.snapshot.collect { renderDownloadStatus(it) }
                }
            }
        }

        pendingRestore = savedInstanceState
        if (
            savedInstanceState?.getBoolean("gallerySourcePresent") == true &&
                !savedInstanceState.getStringArrayList("gallerySelection").isNullOrEmpty()
        ) {
            hasRestoredListingSource = true
            restoredListingIdentity = savedInstanceState.getString("gallerySourceIdentity")
            restoredListingCard = savedInstanceState.getString("gallerySourceCard")
            restoredListingState = savedInstanceState.getString("gallerySourceState")?.let {
                runCatching { BatchDevelopRuntime.BatchProbeState.valueOf(it) }.getOrNull()
            }
            restoredListingValid = savedInstanceState.getBoolean("gallerySourceValid")
        }
        tab = savedInstanceState?.getInt("galleryTab", 0)?.coerceIn(0, 2) ?: 0
        folder = savedInstanceState?.getString("galleryFolder")
        query = savedInstanceState?.getString("galleryQuery").orEmpty()

        folderAdapter = FolderAdapter { row ->
            pendingRestore = null
            folder = row.name
            render(animateContent = true)
            b.galleryAppBar.setExpanded(true, motionEnabled())
        }
        mediaAdapter = MediaAdapter(
            { openViewer(it) },
            { entry -> if (!dragSelection.start(mediaAdapter.mediaPosition(entry.key))) mediaAdapter.enterSelection(entry) },
            { renderSelection() }
        )

        dragSelection = GalleryDragSelection(b.list, mediaAdapter)

        b.toolbar.setNavigationIconTint(ContextCompat.getColor(this, R.color.nx_on_surface))
        b.toolbar.setNavigationOnClickListener { back() }
        downloadAction = createDownloadActionItem()
        searchAction = b.toolbar.menu.add("搜索").apply {
            setIcon(R.drawable.ic_search)
            setShowAsAction(android.view.MenuItem.SHOW_AS_ACTION_ALWAYS)
            setOnMenuItemClickListener { search(); true }
        }
        menuAction = b.toolbar.menu.add("更多").apply {
            setIcon(R.drawable.ic_gallery_more)
            setShowAsAction(MenuItem.SHOW_AS_ACTION_ALWAYS)
            setOnMenuItemClickListener { menu(); true }
        }

        GalleryChrome.press(b.downloadStatusCard)
        b.downloadStatusCard.setOnClickListener { DownloadManagerSheet.show(this) }
        b.btnDismissDownloadStatus.setOnClickListener { DownloadQueueState.clearFinished() }

        b.swipe.setOnRefreshListener { load() }
        b.tabPhotos.setOnClickListener { chooseTab(0) }
        b.tabAlbums.setOnClickListener { chooseTab(1) }
        b.tabFavorites.setOnClickListener { chooseTab(2) }
        b.tabMenu.setOnClickListener { menu(b.tabMenu) }
        listOf(b.tabPhotos, b.tabAlbums, b.tabFavorites).forEachIndexed { index, view -> view.isSelected = index == tab }

        b.selectAllControl.setOnClickListener {
            if (!mediaAdapter.selectionMode) mediaAdapter.beginSelection()
            else if (mediaAdapter.mediaCount > 0 && mediaAdapter.selectedEntries().size == mediaAdapter.mediaCount) mediaAdapter.clearSelectedItems()
            else mediaAdapter.selectAll()
            renderSelection()
        }

        b.cancelSelection.setOnClickListener { dragSelection.stop(); mediaAdapter.clearSelection() }

        // 多选模式下批量补录镜头源信息
        b.btnBatchLens.setOnClickListener {
            val selected = mediaAdapter.selectedEntries().mapNotNull { group ->
                group.files.filter(PhotoEdits::supports).takeIf { it.isNotEmpty() }?.let { MediaGroup(it) }
            }
            val camera = requireBrowsingCamera() ?: return@setOnClickListener
            if (selected.isEmpty()) {
                Toast.makeText(this, "所选项目中没有可编辑的 JPEG 或 SRW 照片", Toast.LENGTH_SHORT).show()
                return@setOnClickListener
            }
            val sourceForDownload = listingDownloadSource(listingSource)
            LensMetadata.prompt(this, selected.size) { metadata ->
                if (NxApp.camera !== camera) {
                    Toast.makeText(this, "相机连接已改变，请重新编辑", Toast.LENGTH_SHORT).show()
                    return@prompt
                }
                // Edits land only under the source frozen at selection time: a
                // card swapped while this prompt was open cannot claim them,
                // and the choose() fresh check below still gates the download.
                val editScope = sourceForDownload?.let { PhotoEdits.scope(it) }
                selected.forEach { PhotoEdits.update(this, it, metadata, editScope) }
                MediaDownloads.choose(this, selected, sourceForDownload) { files, _ ->
                    if (NxApp.camera !== camera) {
                        Toast.makeText(this, "修改已保存在本地，请重连后下载", Toast.LENGTH_SHORT).show()
                        return@choose
                    }
                    // Read each file's merged edits; a shared override would discard earlier adjustments.
                    if (MediaDownloads.startDownload(this, camera, files, null, selected, sourceForDownload)) {
                        mediaAdapter.clearSelection()
                        renderSelection()
                        Toast.makeText(this, "已加入下载队列，镜头信息将写入副本", Toast.LENGTH_SHORT).show()
                    }
                }
            }
        }

        b.btnBatchDevelop.setOnClickListener {
            val camera = requireBrowsingCamera() ?: return@setOnClickListener
            val srwGroups = mediaAdapter.selectedEntries().filter { group -> group.files.any { it.ext == "srw" } }
            if (srwGroups.isEmpty()) {
                Toast.makeText(this, "所选项目中没有 SRW", Toast.LENGTH_SHORT).show()
                return@setOnClickListener
            }
            val source = listingSource
            if (source == null) {
                Toast.makeText(this, "来源已改变，请重新选择照片", Toast.LENGTH_SHORT).show()
                return@setOnClickListener
            }
            val button = b.btnBatchDevelop
            button.isEnabled = false
            lifecycleScope.launch {
                try {
                    val (probeState, seenCard) = probeListingCard(camera)
                    ensureActive()
                    if (requireBrowsingCamera() !== camera) return@launch
                    val failure = listingClickFailure(
                        source = source,
                        sameInstance = source.camera === camera,
                        identityMatches = camera.downloadIdentity == source.cameraIdentity,
                        seenCard = seenCard,
                        probeState = probeState,
                    )
                    if (failure != null) {
                        Toast.makeText(this@GalleryActivity, "来源已改变，请重新选择照片", Toast.LENGTH_SHORT).show()
                        return@launch
                    }
                    val session = com.nxwa.nxconnect.data.ViewerSessions.createBound(srwGroups, camera, source.cardId)
                    startActivity(
                        Intent(this@GalleryActivity, BatchDevelopActivity::class.java)
                            .putExtra(BatchDevelopActivity.EXTRA_SESSION, session),
                    )
                } finally {
                    button.isEnabled = true
                }
            }
        }

        b.btnDownload.setOnClickListener {
            val camera = requireBrowsingCamera() ?: return@setOnClickListener
            val selectedGroups = mediaAdapter.selectedEntries()
            val sourceForDownload = listingDownloadSource(listingSource)
            MediaDownloads.choose(this, selectedGroups, sourceForDownload) { files, metadata ->
                if (requireBrowsingCamera() !== camera) return@choose
                if (MediaDownloads.startDownload(this, camera, files, metadata, selectedGroups, sourceForDownload)) {
                    mediaAdapter.clearSelection()
                    renderSelection()
                    Toast.makeText(this, "已加入下载队列", Toast.LENGTH_SHORT).show()
                }
            }
        }

        b.galleryAppBar.addOnOffsetChangedListener(com.google.android.material.appbar.AppBarLayout.OnOffsetChangedListener { appBar, offset ->
            appBarOffset = offset
            appBarFraction = if (appBar.totalScrollRange > 0) -offset.toFloat() / appBar.totalScrollRange else 0f
            updateToolbarTitle()
        })
        b.swipe.setOnChildScrollUpCallback { _, _ -> appBarFraction > 0f || b.list.canScrollVertically(-1) }
        b.list.itemAnimator = null
        b.toolbar.post { updateToolbarTitle() }

        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackPressed() = back()
        })

        load()
    }

    override fun onResume() {
        super.onResume()
        if (requireBrowsingCamera() == null) return
        if (loaded && tab == 2) render()
    }

    private fun requireBrowsingCamera(): NxCamera? {
        val camera = browsingCamera
        if (camera == null || NxApp.camera !== camera) {
            finish()
            return null
        }
        return camera
    }

    override fun onStop() {
        if (::dragSelection.isInitialized) dragSelection.stop()
        super.onStop()
    }

    override fun onSaveInstanceState(outState: Bundle) {
        if (!::mediaAdapter.isInitialized) { super.onSaveInstanceState(outState); return }
        if (!loaded && pendingRestore != null) outState.putAll(pendingRestore!!)
        else {
            outState.putInt("galleryTab", tab)
            outState.putString("galleryFolder", folder)
            outState.putString("galleryQuery", query)
            outState.putParcelable("galleryScroll", b.list.layoutManager?.onSaveInstanceState())
            outState.putBoolean("gallerySelecting", mediaAdapter.selectionMode)
            outState.putStringArrayList("gallerySelection", ArrayList(mediaAdapter.selected))
            val src = listingSource
            outState.putBoolean("gallerySourcePresent", src != null)
            if (src != null) {
                outState.putString("gallerySourceIdentity", src.cameraIdentity)
                outState.putString("gallerySourceCard", src.cardId)
                outState.putString("gallerySourceState", src.probeState.name)
                outState.putBoolean("gallerySourceValid", src.valid)
            }
        }
        super.onSaveInstanceState(outState)
    }

    @Suppress("DEPRECATION")
    private fun restoreBrowsingState() {
        val saved = pendingRestore ?: return
        pendingRestore = null
        b.list.layoutManager?.onRestoreInstanceState(saved.getParcelable("galleryScroll"))
        mediaAdapter.restoreSelection(saved.getStringArrayList("gallerySelection").orEmpty(), saved.getBoolean("gallerySelecting"))
    }

    private fun listBottomPadding(): Int =
        if (::b.isInitialized && b.downloadStatusCard.visibility == View.VISIBLE) dp(164) else dp(88)

    private fun createDownloadActionItem(): MenuItem {
        val container = FrameLayout(this).apply {
            layoutParams = ViewGroup.LayoutParams(dp(48), dp(48))
            setBackgroundResource(R.drawable.bg_oneui_action_touch)
            contentDescription = "下载队列"
            isClickable = true
            isFocusable = true
            GalleryChrome.press(this)
            setOnClickListener { DownloadManagerSheet.show(this@GalleryActivity) }
        }
        val icon = ImageView(this).apply {
            setImageResource(R.drawable.ic_download)
            imageTintList = ColorStateList.valueOf(ContextCompat.getColor(this@GalleryActivity, R.color.nx_on_surface))
        }
        container.addView(icon, FrameLayout.LayoutParams(dp(24), dp(24), Gravity.CENTER))

        downloadBadgeCount = TextView(this).apply {
            minWidth = dp(16)
            height = dp(16)
            setPadding(dp(4), 0, dp(4), 0)
            gravity = Gravity.CENTER
            textSize = 9.5f
            typeface = android.graphics.Typeface.create("sans-serif-medium", android.graphics.Typeface.BOLD)
            setTextColor(ContextCompat.getColor(this@GalleryActivity, R.color.nx_on_primary))
            visibility = View.GONE
        }
        container.addView(downloadBadgeCount, FrameLayout.LayoutParams(
            ViewGroup.LayoutParams.WRAP_CONTENT,
            dp(16),
            Gravity.TOP or Gravity.END,
        ).apply {
            topMargin = dp(6)
            marginEnd = dp(4)
        })

        return b.toolbar.menu.add("下载队列").apply {
            actionView = container
            setShowAsAction(MenuItem.SHOW_AS_ACTION_ALWAYS)
            setOnMenuItemClickListener { DownloadManagerSheet.show(this@GalleryActivity); true }
        }
    }

    private fun renderDownloadStatus(snap: DownloadQueueSnapshot) {
        if (!::downloadBadgeCount.isInitialized) return
        when {
            snap.hasActive -> {
                downloadBadgeCount.visibility = View.VISIBLE
                downloadBadgeCount.text = snap.activeCount.toString()
                downloadBadgeCount.setTextColor(ContextCompat.getColor(this, R.color.nx_on_primary))
                downloadBadgeCount.background = GradientDrawable().apply {
                    cornerRadius = dp(8).toFloat()
                    setColor(ContextCompat.getColor(this@GalleryActivity, R.color.nx_primary))
                }
            }
            snap.failedCount > 0 -> {
                downloadBadgeCount.visibility = View.VISIBLE
                downloadBadgeCount.text = snap.failedCount.toString()
                downloadBadgeCount.setTextColor(ContextCompat.getColor(this, R.color.nx_on_error))
                downloadBadgeCount.background = GradientDrawable().apply {
                    cornerRadius = dp(8).toFloat()
                    setColor(ContextCompat.getColor(this@GalleryActivity, R.color.nx_error))
                }
            }
            snap.completedCount > 0 -> {
                downloadBadgeCount.visibility = View.VISIBLE
                downloadBadgeCount.text = "✓"
                downloadBadgeCount.setTextColor(ContextCompat.getColor(this, R.color.nx_on_primary))
                downloadBadgeCount.background = GradientDrawable().apply {
                    cornerRadius = dp(8).toFloat()
                    setColor(ContextCompat.getColor(this@GalleryActivity, R.color.nx_ok))
                }
            }
            else -> downloadBadgeCount.visibility = View.GONE
        }

        val wasVisible = b.downloadStatusCard.visibility == View.VISIBLE
        if (snap.tasks.isEmpty()) {
            b.downloadStatusCard.visibility = View.GONE
        } else {
            b.downloadStatusCard.visibility = View.VISIBLE
            when {
                snap.hasActive -> {
                    b.btnDismissDownloadStatus.visibility = View.GONE
                    b.downloadStatusProgress.visibility = View.VISIBLE
                    b.downloadStatusIcon.imageTintList = ColorStateList.valueOf(ContextCompat.getColor(this, R.color.nx_primary))
                    b.downloadStatusPercent.setTextColor(ContextCompat.getColor(this, R.color.nx_primary))
                    val current = snap.currentTask
                    if (current != null) {
                        b.downloadStatusTitle.text = if (snap.batchTotalCount > 1) {
                            "正在下载 ${(snap.batchFinishedCount + 1).coerceAtMost(snap.batchTotalCount)}/${snap.batchTotalCount} · ${current.displayName}"
                        } else {
                            "正在下载 · ${current.displayName}"
                        }
                        val bytesPart = if (current.totalBytes > 0L) {
                            "${DownloadQueueState.formatBytes(current.bytesRead)} / ${DownloadQueueState.formatBytes(current.totalBytes)}"
                        } else {
                            "已收 ${DownloadQueueState.formatBytes(current.bytesRead)}"
                        }
                        val speedPart = if (snap.currentSpeedBytesPerSec > 0L) {
                            " · ${DownloadQueueState.formatSpeed(snap.currentSpeedBytesPerSec)}"
                        } else ""
                        b.downloadStatusSubtitle.text = "$bytesPart$speedPart · 点击展开队列"
                        b.downloadStatusPercent.text = if (current.totalBytes > 0L) {
                            DownloadQueueState.formatPercent(current.progressPercent)
                        } else {
                            "传输中"
                        }
                    } else {
                        b.downloadStatusTitle.text = "准备下载 ${snap.pendingCount} 项"
                        b.downloadStatusSubtitle.text = "点击展开下载队列"
                        b.downloadStatusPercent.text = "等待中"
                    }
                    if (snap.overallIndeterminate || snap.currentTask == null) {
                        if (!b.downloadStatusProgress.isIndeterminate) b.downloadStatusProgress.isIndeterminate = true
                    } else {
                        if (b.downloadStatusProgress.isIndeterminate) b.downloadStatusProgress.isIndeterminate = false
                        b.downloadStatusProgress.progress = snap.overallPermille.coerceIn(0, 1000)
                    }
                }
                snap.failedCount > 0 -> {
                    b.btnDismissDownloadStatus.visibility = View.GONE
                    b.downloadStatusProgress.visibility = View.GONE
                    b.downloadStatusIcon.imageTintList = ColorStateList.valueOf(ContextCompat.getColor(this, R.color.nx_error))
                    b.downloadStatusTitle.text = "有 ${snap.failedCount} 项下载失败"
                    b.downloadStatusSubtitle.text = snap.firstError ?: "点击展开队列重试或查看原因"
                    b.downloadStatusPercent.text = "重试"
                    b.downloadStatusPercent.setTextColor(ContextCompat.getColor(this, R.color.nx_error))
                }
                else -> {
                    b.btnDismissDownloadStatus.visibility = View.VISIBLE
                    b.downloadStatusProgress.visibility = View.GONE
                    b.downloadStatusIcon.imageTintList = ColorStateList.valueOf(ContextCompat.getColor(this, R.color.nx_ok))
                    b.downloadStatusTitle.text = if (snap.completedCount > 0) {
                        "已完成 ${snap.completedCount} 项下载"
                    } else {
                        "已取消 ${snap.cancelledCount} 项下载"
                    }
                    b.downloadStatusSubtitle.text = "点击查看下载记录与详情"
                    b.downloadStatusPercent.text = "队列"
                    b.downloadStatusPercent.setTextColor(ContextCompat.getColor(this, R.color.nx_primary))
                }
            }
        }
        val nowVisible = b.downloadStatusCard.visibility == View.VISIBLE
        if (wasVisible != nowVisible) {
            b.list.setPadding(b.list.paddingLeft, b.list.paddingTop, b.list.paddingRight, listBottomPadding())
        }
    }

    private fun dp(value: Int) = (value * resources.displayMetrics.density).toInt()

    private fun chooseTab(value: Int) {
        if (tab == value && folder == null && query.isEmpty()) return
        pendingRestore = null
        tab = value
        folder = null
        query = ""
        mediaAdapter.clearSelection()

        render(animateContent = true)
        b.galleryAppBar.setExpanded(true, motionEnabled())
    }

    private fun back() {
        when {
            mediaAdapter.selectionMode -> { mediaAdapter.clearSelection(); renderSelection() }
            query.isNotEmpty() -> { pendingRestore = null; query = ""; render(animateContent = true) }
            folder != null -> { folder = null; render(animateContent = true) }
            else -> finish()
        }
    }

    /** Fresh probe outcome as values; the camera's mutable card cache is never the freeze basis. */
    private suspend fun probeListingCard(
        camera: NxCamera,
    ): Pair<BatchDevelopRuntime.BatchProbeState, String?> {
        var state = BatchDevelopRuntime.BatchProbeState.SUPPORTED
        var card: String? = null
        try {
            val snapshot = camera.mediaChanges()
            if (snapshot == null) {
                state = BatchDevelopRuntime.BatchProbeState.UNSUPPORTED
            } else {
                card = snapshot.cardId
            }
        } catch (error: CancellationException) {
            throw error
        } catch (_: Exception) {
            state = BatchDevelopRuntime.BatchProbeState.FAILED
        }
        return state to card
    }

    private fun load() {
        if (loading) return
        val camera = requireBrowsingCamera() ?: return
        loading = true
        b.loading.visibility = View.VISIBLE
        b.empty.visibility = View.GONE

        lifecycleScope.launch {
            try {
                val (beforeState, beforeCard) = probeListingCard(camera)
                if (requireBrowsingCamera() !== camera) return@launch
                val result = withContext(Dispatchers.IO) {
                    val names = camera.listFolders()
                    val files = names.flatMap { camera.listMedia(it) }
                    names to MediaGroup.group(files).sortedByDescending { it.key }
                }
                if (requireBrowsingCamera() !== camera) return@launch
                val (afterState, afterCard) = probeListingCard(camera)
                if (requireBrowsingCamera() !== camera) return@launch
                val frozen = freezeListingSource(camera, beforeState, beforeCard, afterState, afterCard)
                pendingListingClearsSelection = false
                if (hasRestoredListingSource) {
                    hasRestoredListingSource = false
                    if (
                        !restoredSourceMatches(
                            restoredListingIdentity, restoredListingCard,
                            restoredListingState, restoredListingValid, frozen,
                        )
                    ) {
                        pendingListingClearsSelection = true
                    }
                }
                pendingListingSource = frozen
                folders = result.first
                all = result.second
                loaded = true
                render()
            } catch (e: Exception) {
                if (e is kotlinx.coroutines.CancellationException) throw e
                if (requireBrowsingCamera() !== camera) return@launch
                b.empty.visibility = View.VISIBLE
                if (e is com.nxwa.nxconnect.net.CameraPairingRequired) {
                    b.emptyLabel.text = "相机尚未配对"
                    NxDialogBuilder(this@GalleryActivity)
                        .setTitle("相机尚未配对")
                        .setMessage("在相机「手机连接」中选择「配对手机」。旧版请开启「连接鉴权」并显示密钥。")
                        .setNegativeButton("取消", null)
                        .setPositiveButton("重新连接") { _, _ ->
                            if (NxApp.camera === camera) {
                                setResult(RESULT_OK, Intent().putExtra("reconnectCamera", camera.ip))
                                finish()
                            }
                        }.show()
                    return@launch
                }
                b.emptyLabel.text = "无法读取照片\n${e.message}\n下拉刷新重试"
            } finally {
                loading = false
                b.loading.visibility = View.GONE
                b.swipe.isRefreshing = false
            }
        }
    }

    private fun render(animateContent: Boolean = false) {
        if (requireBrowsingCamera() == null) return
        val albums = tab == 1 && folder == null
        val title = folder ?: when (tab) {
            1 -> "相册"
            2 -> "收藏"
            else -> "照片"
        }
        browsingTitle = title
        b.galleryHeading.text = title
        expandedTitleWidth = b.galleryHeading.paint.measureText(title)
        updateToolbarTitle()

        val columns = if (albums) (resources.configuration.screenWidthDp / 140).coerceIn(3, 8)
            else (resources.configuration.screenWidthDp / 105).coerceIn(4, 8)
        val grid = b.list.layoutManager as? GridLayoutManager
        if (grid == null) b.list.layoutManager = GridLayoutManager(this, columns)
        else if (grid.spanCount != columns) grid.spanCount = columns
        (b.list.layoutManager as GridLayoutManager).spanSizeLookup = object : GridLayoutManager.SpanSizeLookup() {
            override fun getSpanSize(position: Int) = if (!albums && mediaAdapter.isHeader(position)) columns else 1
        }
        b.list.setPadding(if (albums) dp(8) else 0, headerContentPadding(), if (albums) dp(8) else 0, listBottomPadding())
        val targetAdapter: RecyclerView.Adapter<*> = if (albums) folderAdapter else mediaAdapter
        val sourceForSubmit = pendingListingSource
        val clearsForSubmit = pendingListingClearsSelection
        val onCommitted: () -> Unit = committed@{
            if (b.list.adapter !== targetAdapter) return@committed
            var keepSelection = true
            if (sourceForSubmit != null) {
                keepSelection = listingCommitKeepsSelection(listingSource, sourceForSubmit, clearsForSubmit)
                listingSource = sourceForSubmit
                if (pendingListingSource === sourceForSubmit) pendingListingClearsSelection = false
                if (!keepSelection) {
                    if (::dragSelection.isInitialized) dragSelection.stop()
                    mediaAdapter.clearSelection()
                    pendingRestore = null
                    renderSelection()
                }
            }
            if (animateContent) {
                b.list.scrollToPosition(0)
                b.list.animate().cancel()
                if (motionEnabled()) {
                    b.list.alpha = 0f
                    b.list.translationY = dp(12).toFloat()
                    b.list.animate().alpha(1f).translationY(0f).setDuration(220).setInterpolator(PathInterpolator(.22f, .25f, 0f, 1f)).start()
                } else { b.list.alpha = 1f; b.list.translationY = 0f }
            }
            if (keepSelection) restoreBrowsingState()
        }

        if (albums) {
            if (b.list.adapter !== folderAdapter) b.list.adapter = folderAdapter
            folderAdapter.submitList(folders.map { name ->
                val items = all.filter { it.folder == name }
                FolderRow(name, items.size, items.firstOrNull())
            }) { onCommitted() }
        } else {
            if (b.list.adapter !== mediaAdapter) b.list.adapter = mediaAdapter
            val shown = all.filter {
                (folder == null || it.folder == folder) &&
                (tab != 2 || GalleryFavorites.contains(this, it)) &&
                (query.isEmpty() || it.displayName.contains(query, true))
            }
            mediaAdapter.submitList(shown, onCommitted)
            b.empty.visibility = if (shown.isEmpty()) View.VISIBLE else View.GONE
            b.emptyLabel.text = when {
                query.isNotEmpty() -> "未找到包含“$query”的照片"
                tab == 2 -> "尚未收藏照片\n浏览照片时点击心形图标即可收藏"
                else -> "相机中没有照片"
            }
        }

        if (albums) {
            b.empty.visibility = if (folders.isEmpty()) View.VISIBLE else View.GONE
            b.emptyLabel.text = "相机中没有相册目录"
        }

        listOf(b.tabPhotos, b.tabAlbums, b.tabFavorites).forEachIndexed { index, view ->
            view.isSelected = index == tab
            val color = androidx.core.content.ContextCompat.getColor(this,
                R.color.nx_on_surface)
            (view.getChildAt(0) as ImageView).setColorFilter(color)
            (view.getChildAt(1) as TextView).setTextColor(color)
            (view.getChildAt(1) as TextView).typeface = android.graphics.Typeface.create(
                if (index == tab) "sans-serif-medium" else "sans-serif", android.graphics.Typeface.NORMAL)
        }
        renderSelection()
    }

    private fun renderSelection() {
        val count = mediaAdapter.selectedCount
        val selecting = mediaAdapter.selectionMode
        if (selecting != selectingPreviously) {
            selectingPreviously = selecting
            if (!selecting) dragSelection.stop()
            animateBar(b.bottomBar, selecting)
            animateBar(b.navigationDock, !selecting)
            b.navigationDock.importantForAccessibility = View.IMPORTANT_FOR_ACCESSIBILITY_AUTO
        }
        configureToolbar(selecting)
        b.crumbRow.visibility = if (selecting) View.VISIBLE else View.GONE
        b.toolbar.visibility = if (selecting) View.GONE else View.VISIBLE
        val heading = if (selecting) "已选中 $count 个" else browsingTitle
        if (b.galleryHeading.text != heading) {
            b.galleryHeading.text = heading
            expandedTitleWidth = b.galleryHeading.paint.measureText(heading)
        }
        val topPadding = headerContentPadding()
        if (b.list.paddingTop != topPadding) b.list.setPadding(b.list.paddingLeft, topPadding, b.list.paddingRight, b.list.paddingBottom)
        b.swipe.isEnabled = !selecting
        downloadAction.isVisible = !selecting
        searchAction.isVisible = !selecting
        menuAction.isVisible = !selecting
        b.btnDownload.isEnabled = count > 0
        b.btnBatchDevelop.isEnabled = mediaAdapter.selectedEntries().any { group -> group.files.any { it.ext == "srw" } }
        b.btnBatchLens.isEnabled = count > 0
        val allSelected = count > 0 && count == mediaAdapter.mediaCount
        b.selectAllControl.isEnabled = mediaAdapter.mediaCount > 0
        b.selectAllControl.contentDescription = if (allSelected) "取消选择全部照片" else "选择全部照片"
        b.selectAllCheck.isSelected = allSelected
        b.selectAllCheck.imageAlpha = if (allSelected) 255 else 0
        b.selectAllText.text = "全部"
        b.selectionCompactTitle.text = "已选中 $count 个"
        updateToolbarTitle()
    }

    private fun updateToolbarTitle() {
        val selecting = mediaAdapter.selectionMode
        val range = b.galleryAppBar.totalScrollRange
        // The scrolling container extends below the viewport while expanded.
        val extra = (range + appBarOffset).coerceAtLeast(0)
        b.empty.translationY = -(extra + dp(88)) / 2f
        b.loading.translationY = b.empty.translationY
        val disabled = b.galleryCollapsing.layoutParams.height == 0
        val compact = disabled || (range > 0 && -appBarOffset >= range)
        if (compactHeader != compact) {
            compactHeader = compact
            configureToolbar(selecting)
        }
        val title = if (!selecting && compact) b.galleryHeading.text else ""
        if (b.toolbar.title != title) b.toolbar.title = title
        b.toolbar.translationY = if (selecting || compact) 0f
            else (b.galleryAppBar.height + appBarOffset - dp(56)).coerceAtLeast(0) + dp(4) * appBarFraction
        b.toolbar.translationX = if (selecting || compact) 0f else dp(12) * appBarFraction
        b.headingContainer.alpha = 1f
        b.crumbRow.translationY = if (compact) 0f else (b.galleryAppBar.height + appBarOffset - dp(56)).coerceAtLeast(0).toFloat()
        b.selectionCompactTitle.visibility = if (compact) View.VISIBLE else View.INVISIBLE
        b.headingContainer.visibility = if (compact) View.INVISIBLE else View.VISIBLE
        if (!compact && b.galleryHeading.width > 0) {
            val progress = appBarFraction.coerceIn(0f, 1f)
            val scale = 1f + (20f / 30f - 1f) * progress
            val expandedCenterY = b.headingContainer.top + b.galleryHeading.top + b.galleryHeading.height / 2f
            val expandedCenterX = b.headingContainer.left + b.galleryHeading.left + b.galleryHeading.width / 2f
            val titleWidth = expandedTitleWidth.coerceAtMost(b.galleryHeading.width.toFloat()) * (20f / 30f)
            val compactLeft = dp(if (selecting || folder != null || query.isNotEmpty()) 72 else 24)
            val available = (b.galleryAppBar.width - compactLeft - dp(164)).coerceAtLeast(0)
            val compactCenterX = compactLeft + minOf(titleWidth, available.toFloat()) / 2f
            b.headingContainer.translationY = -appBarOffset + (dp(28) - expandedCenterY) * progress
            b.galleryHeading.translationX = (compactCenterX - expandedCenterX) * progress
            b.galleryHeading.scaleX = scale
            b.galleryHeading.scaleY = scale
        }
        if (!selecting && !compact) b.toolbar.background?.alpha = (appBarFraction * 255).toInt().coerceIn(0, 255)
    }

    private fun headerContentPadding() = if (b.galleryCollapsing.layoutParams.height == 0) dp(56) else 0

    private fun configureToolbar(selecting: Boolean) {
        val nested = folder != null || query.isNotEmpty()
        val fullToolbar = selecting || compactHeader
        val targetWidth = if (fullToolbar) ViewGroup.LayoutParams.MATCH_PARENT else dp(if (nested) 200 else 152)
        val targetHeight = dp(if (fullToolbar) 56 else 48)
        val params = b.toolbar.layoutParams as FrameLayout.LayoutParams
        val margin = if (fullToolbar) 0 else dp(12)
        if (params.width != targetWidth || params.height != targetHeight || params.marginEnd != margin) {
            params.width = targetWidth; params.height = targetHeight; params.marginEnd = margin
            b.toolbar.layoutParams = params
        }
        when {
            selecting -> b.toolbar.setNavigationIcon(R.drawable.ic_gallery_close)
            nested -> b.toolbar.setNavigationIcon(R.drawable.ic_arrow_back)
            else -> b.toolbar.navigationIcon = null
        }
        b.toolbar.navigationContentDescription = if (selecting) "取消选择" else "返回"
        b.toolbar.setContentInsetsRelative(if (compactHeader && !nested && !selecting) dp(24) else 0, if (selecting) dp(88) else 0)
        b.toolbar.setBackgroundResource(if (fullToolbar) R.color.gallery_page else R.drawable.bg_oneui_floating_toolbar)
    }

    private fun motionEnabled() = if (Build.VERSION.SDK_INT >= 26) ValueAnimator.areAnimatorsEnabled()
        else Settings.Global.getFloat(contentResolver, Settings.Global.ANIMATOR_DURATION_SCALE, 1f) > 0f

    private fun animateBar(view: View, show: Boolean) {
        view.animate().cancel()
        if (!motionEnabled()) {
            view.visibility = if (show) View.VISIBLE else View.GONE
            view.alpha = 1f; view.translationY = 0f
            return
        }
        if (show) {
            view.visibility = View.VISIBLE
            view.alpha = 0f; view.translationY = dp(24).toFloat()
            view.animate().alpha(1f).translationY(0f).setDuration(220).setInterpolator(PathInterpolator(.22f, .25f, 0f, 1f)).withEndAction(null).start()
        } else {
            view.animate().alpha(0f).translationY(dp(24).toFloat()).setDuration(160).setInterpolator(PathInterpolator(.22f, .25f, 0f, 1f)).withEndAction {
                view.visibility = View.GONE
                view.alpha = 1f; view.translationY = 0f
            }.start()
        }
    }

    private fun search() {
        val input = EditText(this).apply {
            hint = "照片文件名 (如 SAM_4262)"
            setSingleLine()
            setText(query)
            setPadding(dp(24), dp(16), dp(24), dp(16))
        }
        NxDialogBuilder(this)
            .setTitle("搜索照片")
            .setView(input)
            .setPositiveButton("搜索") { _, _ ->
                pendingRestore = null
                mediaAdapter.clearSelection()
                query = input.text.toString().trim()
                tab = 0
                folder = null
                render(animateContent = true)
            }
            .setNeutralButton("清除") { _, _ ->
                pendingRestore = null
                query = ""
                render()
            }
            .setNegativeButton("取消", null)
            .show()
    }

    private fun menu(anchor: View = b.toolbar) {
        if (requireBrowsingCamera() == null) return
        val items = mutableListOf<Pair<String, () -> Unit>>()
        if (b.list.adapter === mediaAdapter && mediaAdapter.mediaCount > 0) {
            items.add("选择照片" to { mediaAdapter.beginSelection(); renderSelection() })
        }
        items.addAll(listOf(
            "下载队列" to { DownloadManagerSheet.show(this) },
            "相机设置" to {
                requireBrowsingCamera()?.let { camera ->
                    ExposureSettingsDialog(this, camera) {
                        startActivity(Intent(this, RemoteActivity::class.java).putExtra("open_stock_iso", true))
                    }.show(section = ExposureSettingsDialog.Section.CONTROLS)
                }
            },
            "刷新照片" to { load() },
            "批量补充镜头源信息" to { photoPicker.launch(arrayOf("image/jpeg")) },
            (if (GeoTagStore(this).isEnabled()) "照片定位：开" else "照片定位：关") to {
                if (GeoTagStore(this).isEnabled()) {
                    GeoTagStore.disable(this)
                    Toast.makeText(this, "照片定位已关闭", Toast.LENGTH_SHORT).show()
                } else if (GeoTagStore.hasPermission(this)) {
                    GeoTagStore.enable(this)
                    Toast.makeText(this, "照片定位已开启", Toast.LENGTH_SHORT).show()
                } else {
                    locationPermission.launch(arrayOf(
                        android.Manifest.permission.ACCESS_COARSE_LOCATION,
                        android.Manifest.permission.ACCESS_FINE_LOCATION,
                    ))
                }
            },
            "远程拍摄遥控" to { startActivity(Intent(this, RemoteActivity::class.java)) },
            "连接与外观设置" to { finish() }
        ))
        GalleryChrome.menu(this, anchor, items)
    }

    private fun openViewer(group: MediaGroup) {
        val camera = requireBrowsingCamera() ?: return
        if (!group.isImage) {
            val sourceForDownload = listingDownloadSource(listingSource)
            MediaDownloads.choose(this, listOf(group), sourceForDownload) { files, metadata ->
                if (requireBrowsingCamera() === camera &&
                    MediaDownloads.startDownload(this, camera, files, metadata, listOf(group), sourceForDownload)
                ) {
                    Toast.makeText(this, "已加入下载队列", Toast.LENGTH_SHORT).show()
                }
            }
            return
        }
        val images = mediaAdapter.currentList.filter { it.isImage }
        val index = images.indexOfFirst { it.key == group.key }
        if (index < 0) return
        val frozen = listingSource
        val session = if (frozen != null) {
            com.nxwa.nxconnect.data.ViewerSessions.createBound(
                images, camera, frozen.cardId, frozenCardOrigin(frozen), frozen.valid,
            )
        } else {
            com.nxwa.nxconnect.data.ViewerSessions.create(images)
        }
        try {
            viewerLauncher.launch(
                Intent(this, ViewerActivity::class.java)
                    .putExtra(ViewerActivity.EXTRA_SESSION, session)
                    .putExtra(ViewerActivity.EXTRA_INDEX, index)
                    .putExtra("source_key", group.key)
                    .apply { mediaAdapter.sourceBoundsFor(group.key)?.let { putExtra("source_bounds", it) } }
            )
        } catch (error: Exception) {
            com.nxwa.nxconnect.data.ViewerSessions.release(session)
            throw error
        }
    }
}
