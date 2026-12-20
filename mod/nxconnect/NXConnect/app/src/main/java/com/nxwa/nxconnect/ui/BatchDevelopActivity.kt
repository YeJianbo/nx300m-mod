// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.ui

import android.Manifest
import android.content.Context
import android.graphics.Bitmap
import android.os.Bundle
import android.view.Gravity
import android.view.View
import android.view.ViewGroup
import android.widget.AdapterView
import android.widget.ArrayAdapter
import android.widget.LinearLayout
import android.widget.Spinner
import android.widget.TextView
import android.widget.Toast
import androidx.activity.result.contract.ActivityResultContracts
import androidx.lifecycle.lifecycleScope
import com.google.android.material.button.MaterialButton
import com.google.android.material.materialswitch.MaterialSwitch
import com.nxwa.nxconnect.data.BatchDevelopQueueStore
import com.nxwa.nxconnect.data.BatchItem
import com.nxwa.nxconnect.data.BatchItemStatus
import com.nxwa.nxconnect.data.CardLutLibrary
import com.nxwa.nxconnect.data.CaptureTime
import com.nxwa.nxconnect.data.CxoFilmChoice
import com.nxwa.nxconnect.data.CxoFilmProcessor
import com.nxwa.nxconnect.data.FrozenDevelopRecipe
import com.nxwa.nxconnect.data.GeoTagStore
import com.nxwa.nxconnect.data.GeoTagging
import com.nxwa.nxconnect.data.LinearRawReader
import com.nxwa.nxconnect.data.LutLibrary
import com.nxwa.nxconnect.data.MediaEntry
import com.nxwa.nxconnect.data.NxRawDecoder
import com.nxwa.nxconnect.data.RawDecodeException
import com.nxwa.nxconnect.data.RawRecipe
import com.nxwa.nxconnect.data.RawRecipeStore
import com.nxwa.nxconnect.data.RawRenderParams
import com.nxwa.nxconnect.data.RawRenderPipeline
import com.nxwa.nxconnect.data.ViewerSessions
import com.nxwa.nxconnect.net.NxCamera
import com.nxwa.nxconnect.transfer.MediaStoreWriter
import com.nxwa.nxconnect.NxApp
import java.io.File
import java.util.UUID
import java.util.concurrent.Executors
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.asCoroutineDispatcher
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.isActive
import kotlinx.coroutines.job
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext

/**
 * 相册多选 SRW 后按冻结配方逐张下载、显影、导出 JPEG。单张失败不阻断后续，
 * 暂停、取消、失败重试都在本页操作；原 SRW 只读下载到缓存副本，不回写。
 *
 * The queue itself lives in [BatchDevelopRuntime] at process scope: leaving this
 * page (or rotating) does not stop running items, and re-entering shows the
 * same batch with pause / retry / cancel controls.
 */
class BatchDevelopActivity : OneUiInfoActivity() {
    private lateinit var page: OneUiInfoPage
    private lateinit var recipes: RawRecipeStore
    private lateinit var recipeSpinner: Spinner
    private lateinit var qualitySpinner: Spinner
    private lateinit var gpsSwitch: MaterialSwitch
    private lateinit var gpsStatus: TextView
    private lateinit var frozenStatus: TextView
    private lateinit var progressText: TextView
    private lateinit var listContainer: LinearLayout
    private lateinit var startButton: MaterialButton
    private lateinit var pauseButton: MaterialButton
    private lateinit var cancelButton: MaterialButton
    private lateinit var retryFailedButton: MaterialButton

    private val queue: BatchDevelopQueueStore = BatchDevelopRuntime.store
    private val sessionId: String? get() = intent.getStringExtra(EXTRA_SESSION)
    private var entries: List<MediaEntry> = emptyList()
    private var sessionBinding: ViewerSessions.Binding? = null

    @Volatile
    private var recipeRows: List<RawRecipe> = emptyList()

    @Volatile
    private var filmCatalog: List<CxoFilmChoice> = emptyList()

    private val batchStarted: Boolean get() = queue.frozen != null

    // Coarse+fine together: Android 12+ may downgrade a fine-only request to
    // approximate-only, which still counts as permission for the track.
    private val locationPermission = registerForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions(),
    ) {
        val granted = GeoTagStore.hasPermission(this)
        if (granted) GeoTagStore.enable(this)
        if (::gpsSwitch.isInitialized) gpsSwitch.isChecked = granted
        updateGpsStatus()
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        recipes = RawRecipeStore(applicationContext)
        sessionBinding = sessionId?.let { ViewerSessions.binding(it) }
        entries = sessionId?.let { ViewerSessions.get(it) }.orEmpty()
            .mapNotNull { group -> group.files.firstOrNull { it.ext == "srw" } }
            .distinctBy { it.relPath }
        queue.onChanged = {
            if (!isDestroyed) runOnUiThread {
                if (!isDestroyed && ::listContainer.isInitialized) renderItems()
            }
        }
        buildUi()
        if (batchStarted) {
            recipeSpinner.isEnabled = false
            qualitySpinner.isEnabled = false
        }
        lifecycleScope.launch {
            val loadedRecipes = withContext(Dispatchers.IO) {
                runCatching { recipes.list() }.getOrDefault(emptyList())
            }
            recipeRows = loadedRecipes
            withContext(Dispatchers.IO) {
                runCatching {
                    filmCatalog = BatchDevelopRuntime.filmProcessor(applicationContext).loadCatalog()
                }
            }
            if (::recipeSpinner.isInitialized) {
                recipeSpinner.adapter = ArrayAdapter(
                    this@BatchDevelopActivity,
                    android.R.layout.simple_spinner_dropdown_item,
                    listOf("默认参数") + recipeRows.map { it.name },
                )
            }
            renderItems()
        }
        renderItems()
    }

    override fun onResume() {
        super.onResume()
        if (::gpsSwitch.isInitialized) syncGpsSwitch()
    }

    override fun onDestroy() {
        queue.onChanged = null
        if (isFinishing) {
            // The process-scope worker keeps running after this page finishes;
            // only the session list is released. Idle cache is cleaned when no
            // item is active (the worker also cleans up when it drains).
            sessionId?.let { ViewerSessions.release(it) }
            if (!queue.hasActive()) BatchDevelopRuntime.cleanupIdleCache()
        }
        super.onDestroy()
    }

    private fun buildUi() {
        page = OneUiInfoPage(this, "批量显影")
        val setup = page.card("显影")
        val existingCount = queue.snapshot().size
        page.text(
            if (existingCount > 0) "共 $existingCount 张 SRW"
            else if (entries.isEmpty()) "未选择 SRW" else "已选 ${entries.size} 张 SRW",
            14f, true,
        ).also(setup::addView)
        recipeSpinner = spinner(setup, "配方") { }
        qualitySpinner = spinner(setup, "导出") { }
        qualitySpinner.adapter = ArrayAdapter(
            this, android.R.layout.simple_spinner_dropdown_item,
            listOf("快速 · 半尺寸", "精细 · 完整分辨率"),
        )
        frozenStatus = page.text("", 13f, true).apply { setPadding(0, page.dp(6), 0, 0) }
        setup.addView(frozenStatus)

        val gpsCard = page.card("照片定位")
        val gpsRow = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        gpsCard.addView(gpsRow)
        gpsSwitch = MaterialSwitch(this).apply {
            text = "写入拍摄位置"
            contentDescription = "照片定位"
            layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
            setOnCheckedChangeListener { _, checked ->
                if (checked) {
                    if (GeoTagStore.hasPermission(this@BatchDevelopActivity)) {
                        GeoTagStore.enable(this@BatchDevelopActivity)
                    } else {
                        isChecked = false
                        locationPermission.launch(
                            arrayOf(
                                Manifest.permission.ACCESS_COARSE_LOCATION,
                                Manifest.permission.ACCESS_FINE_LOCATION,
                            ),
                        )
                    }
                } else {
                    GeoTagStore.disable(this@BatchDevelopActivity)
                }
                updateGpsStatus()
            }
        }
        gpsRow.addView(gpsSwitch)
        gpsStatus = page.text("", 12f, true)
        gpsCard.addView(gpsStatus)

        val controls = page.card()
        startButton = actionButton("开始显影") { startBatch() }
        pauseButton = actionButton("暂停") { togglePause() }
        cancelButton = actionButton("取消未完成") { queue.cancelAllRemaining() }
        retryFailedButton = actionButton("重试失败项") {
            if (queue.retryAllFailed() > 0) BatchDevelopRuntime.ensureWorker(this)
        }
        controls.addView(startButton)
        controls.addView(pauseButton)
        controls.addView(cancelButton)
        controls.addView(retryFailedButton)

        progressText = page.text("", 14f, true).apply { setPadding(0, page.dp(10), 0, 0) }
        controls.addView(progressText)

        val listCard = page.card("队列")
        listContainer = LinearLayout(this).apply { orientation = LinearLayout.VERTICAL }
        listCard.addView(listContainer)
        syncGpsSwitch()
    }

    private fun spinner(parent: LinearLayout, description: String, onSelected: () -> Unit): Spinner =
        Spinner(this).apply {
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT,
            )
            contentDescription = description
            adapter = ArrayAdapter(
                this@BatchDevelopActivity, android.R.layout.simple_spinner_dropdown_item,
                mutableListOf("默认参数"),
            )
            onItemSelectedListener = object : AdapterView.OnItemSelectedListener {
                override fun onItemSelected(p: AdapterView<*>?, v: View?, position: Int, id: Long) {
                    if (!batchStarted) onSelected()
                    updateFrozenStatus()
                }

                override fun onNothingSelected(p: AdapterView<*>?) = Unit
            }
            parent.addView(this)
        }

    private fun actionButton(label: String, action: () -> Unit): MaterialButton =
        MaterialButton(this).apply {
            text = label
            isAllCaps = false
            layoutParams = LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = page.dp(4) }
            setOnClickListener { action() }
        }

    private fun syncGpsSwitch() {
        val store = GeoTagStore(this)
        val effective = store.isEnabled() && GeoTagStore.hasPermission(this)
        if (store.isEnabled() && !GeoTagStore.hasPermission(this)) store.setEnabled(false)
        if (gpsSwitch.isChecked != effective) gpsSwitch.isChecked = effective
        updateGpsStatus()
    }

    private fun updateGpsStatus() {
        if (!::gpsStatus.isInitialized) return
        val enabled = GeoTagStore(this).isEnabled()
        gpsStatus.text = when {
            enabled -> "记录中"
            GeoTagStore.hasPermission(this) -> "未开启"
            else -> "未开启"
        }
    }

    private fun selectedRecipe(position: Int = recipeSpinner.selectedItemPosition): RawRecipe? =
        recipeRows.getOrNull(position - 1)

    private fun updateFrozenStatus() {
        if (!::frozenStatus.isInitialized) return
        if (batchStarted) {
            val frozen = queue.frozen
            frozenStatus.text = frozen?.label.orEmpty()
            return
        }
        val recipe = selectedRecipe()
        frozenStatus.text = recipe?.let {
            listOfNotNull(it.lutLabel, it.filmLabel).joinToString(" · ")
                .ifBlank { "无 LUT · 无胶片" }
        }.orEmpty()
    }

    private fun togglePause() {
        queue.setPaused(!queue.isPaused())
        renderItems()
    }

    private fun startBatch() {
        val existing = queue.snapshot()
        if (queue.frozen != null && existing.isNotEmpty() &&
            (queue.hasActive() || queue.isPaused())
        ) {
            if (NxApp.camera == null) {
                Toast.makeText(this, "相机未连接", Toast.LENGTH_SHORT).show()
                return
            }
            queue.setPaused(false)
            BatchDevelopRuntime.ensureWorker(this)
            renderItems()
            return
        }
        if (entries.isEmpty()) {
            Toast.makeText(this, "未选择 SRW", Toast.LENGTH_SHORT).show()
            return
        }
        // The selection's source is fixed at gallery time: a cleared/replaced
        // session or any other current connection never rebinds this batch.
        val binding = sessionBinding
        val sid = sessionId
        if (binding == null || sid == null || ViewerSessions.binding(sid) != binding) {
            Toast.makeText(this, "来源已改变，请从相册重新选择照片", Toast.LENGTH_SHORT).show()
            return
        }
        val camera = binding.camera
        if (NxApp.camera !== camera) {
            Toast.makeText(this, "相机连接已改变，请从相册重新选择照片", Toast.LENGTH_SHORT).show()
            return
        }
        // Freeze the UI selections on the main thread before any background work.
        val selectedPosition = recipeSpinner.selectedItemPosition
        val fullResolution = qualitySpinner.selectedItemPosition == 1
        val gpsOn = gpsSwitch.isChecked
        lifecycleScope.launch {
            try {
                val frozen = withContext(Dispatchers.IO) {
                    buildFrozen(selectedPosition, fullResolution, gpsOn)
                }
                if (!isActive) return@launch
                check(NxApp.camera === camera) { "相机连接已改变，请从相册重新选择照片" }
                var probeState = BatchDevelopRuntime.BatchProbeState.SUPPORTED
                var seenCard: String? = null
                try {
                    val snapshot = camera.mediaChanges()
                    if (snapshot == null) {
                        probeState = BatchDevelopRuntime.BatchProbeState.UNSUPPORTED
                    } else {
                        seenCard = snapshot.cardId
                    }
                } catch (error: CancellationException) {
                    throw error
                } catch (_: Exception) {
                    probeState = BatchDevelopRuntime.BatchProbeState.FAILED
                }
                check(NxApp.camera === camera) { "相机连接已改变，请从相册重新选择照片" }
                when (BatchDevelopRuntime.startCardFailure(binding.cardIdentity, seenCard, probeState)) {
                    BatchDevelopRuntime.BatchSourceFailure.CAMERA ->
                        error("相机连接已改变，请从相册重新选择照片")
                    BatchDevelopRuntime.BatchSourceFailure.CARD ->
                        error("卡已改变，请从相册重新选择照片")
                    BatchDevelopRuntime.BatchSourceFailure.UNVERIFIED ->
                        error("无法确认当前连接的卡，请从相册重新选择照片")
                    null -> Unit
                }
                val cardId = binding.cardIdentity
                BatchDevelopRuntime.prepareNewBatch(this@BatchDevelopActivity, camera, cardId)
                queue.enqueue(frozen, entries)
                recipeSpinner.isEnabled = false
                qualitySpinner.isEnabled = false
                updateFrozenStatus()
                BatchDevelopRuntime.ensureWorker(this@BatchDevelopActivity)
                renderItems()
            } catch (error: CancellationException) {
                throw error
            } catch (error: Throwable) {
                Toast.makeText(
                    this@BatchDevelopActivity,
                    "无法开始：${error.message ?: "配方读取失败"}",
                    Toast.LENGTH_LONG,
                ).show()
            }
        }
    }

    private fun buildFrozen(selectedPosition: Int, fullResolution: Boolean, gpsOn: Boolean): FrozenDevelopRecipe {
        val recipe = selectedRecipe(selectedPosition)
        val lut = recipe?.lutId?.let { id ->
            if (recipe.lutScope == "card") {
                val tree = getSharedPreferences("lut_card", MODE_PRIVATE)
                    .getString("tree_uri", null)?.let { android.net.Uri.parse(it) }
                    ?: error("SD 卡 LUT 目录已断开")
                CardLutLibrary.open(applicationContext, tree).preparedBlendInput(id).data
            } else {
                LutLibrary(applicationContext).preparedBlendInput(id).data
            }
        }
        val catalog = filmCatalog.takeIf { it.isNotEmpty() }
            ?: BatchDevelopRuntime.filmProcessor(applicationContext).loadCatalog()
                .also { filmCatalog = it }
        val film = recipe?.filmId?.let { id ->
            catalog.firstOrNull { it.id == id } ?: error("配方胶片已不可用")
        }
        return FrozenDevelopRecipe(
            params = recipe?.params ?: RawRenderParams(),
            lut = lut,
            lutLabel = recipe?.lutLabel?.takeIf { lut != null },
            film = film,
            filmStrength = recipe?.filmStrength ?: 100,
            fullResolution = fullResolution,
            gpsEnabled = gpsOn,
            label = recipe?.name ?: "默认参数",
        )
    }

    private fun renderItems() {
        if (!::listContainer.isInitialized) return
        val items = queue.snapshot()
        listContainer.removeAllViews()
        for (item in items) {
            val row = LinearLayout(this).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
                layoutParams = LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT,
                ).apply { topMargin = page.dp(8) }
            }
            val texts = LinearLayout(this).apply {
                orientation = LinearLayout.VERTICAL
                layoutParams = LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f)
            }
            texts.addView(page.text(item.entry.name, 14f, true))
            texts.addView(page.text(statusLine(item), 12f, true))
            row.addView(texts)
            when (item.status) {
                BatchItemStatus.FAILED, BatchItemStatus.CANCELLED -> {
                    row.addView(smallButton("重试") {
                        if (queue.retry(item.id)) BatchDevelopRuntime.ensureWorker(this)
                        renderItems()
                    })
                }
                BatchItemStatus.PENDING, BatchItemStatus.DOWNLOADING, BatchItemStatus.DEVELOPING -> {
                    row.addView(smallButton("取消") {
                        queue.requestCancel(item.id)
                        renderItems()
                    })
                }
                BatchItemStatus.COMPLETED -> Unit
            }
            listContainer.addView(row)
        }
        if (items.isEmpty()) {
            listContainer.addView(page.text("队列为空", 13f, true))
        }
        val completed = items.count { it.status == BatchItemStatus.COMPLETED }
        val failed = items.count { it.status == BatchItemStatus.FAILED }
        val cancelled = items.count { it.status == BatchItemStatus.CANCELLED }
        progressText.text = if (items.isEmpty()) "" else "成功 $completed · 失败 $failed · 取消 $cancelled · 共 ${items.size}"
        val running = BatchDevelopRuntime.isWorkerActive()
        startButton.isEnabled = (entries.isNotEmpty() || items.isNotEmpty()) && !running
        pauseButton.isEnabled = running || queue.isPaused()
        pauseButton.text = if (queue.isPaused()) "继续" else "暂停"
        cancelButton.isEnabled = items.any { it.isActive }
        retryFailedButton.isEnabled = failed > 0 && !running
        retryFailedButton.visibility = if (failed > 0) View.VISIBLE else View.GONE
        updateFrozenStatus()
    }

    private fun statusLine(item: BatchItem): String = when (item.status) {
        BatchItemStatus.PENDING -> "等待"
        BatchItemStatus.DOWNLOADING -> "下载中"
        BatchItemStatus.DEVELOPING -> "显影中"
        BatchItemStatus.COMPLETED -> buildString {
            append("已导出")
            if (item.gpsApplied == true) append(" · 有定位")
            else if (queue.frozen?.gpsEnabled == true) append(" · 无定位记录")
            item.outputPath?.let { append(" · $it") }
        }
        BatchItemStatus.FAILED -> item.errorMessage ?: "失败"
        BatchItemStatus.CANCELLED -> "已取消"
    }

    private fun smallButton(label: String, action: () -> Unit): MaterialButton =
        MaterialButton(this).apply {
            text = label
            isAllCaps = false
            setOnClickListener { action() }
        }

    companion object {
        const val EXTRA_SESSION = "batch_session"
    }
}

/**
 * Process-scope batch worker. The store, render thread, film processor and the
 * batch-private SRW cache directory all outlive any single Activity instance,
 * so rotation and leaving to the gallery do not interrupt queued work and the
 * native film resources are never closed under an in-flight render.
 */
internal object BatchDevelopRuntime {
    private class PausedException : Exception("已暂停")
    private class BatchCancelledException : Exception("已取消")
    private class SourceChangedException(message: String) : Exception(message)

    private const val CAMERA_CHANGED_MESSAGE = "当前连接的相机与队列不一致，请连接原相机或重新选择照片"
    private const val CARD_CHANGED_MESSAGE = "当前连接的卡与队列不一致，请连接原卡或重新选择照片"
    private const val UNVERIFIED_CARD_MESSAGE = "无法确认当前连接的卡，请连接原相机或重新选择照片"

    val store = BatchDevelopQueueStore()

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private val renderExecutor = Executors.newSingleThreadExecutor { runnable ->
        Thread(runnable, "nx-batch-render").apply {
            isDaemon = true
            priority = Thread.NORM_PRIORITY - 1
        }
    }
    private val renderDispatcher = renderExecutor.asCoroutineDispatcher()

    @Volatile
    private var filmProcessorInstance: CxoFilmProcessor? = null

    @Volatile
    private var workerJob: Job? = null

    @Volatile
    var boundCameraIdentity: String? = null
        private set

    @Volatile
    var boundCardIdentity: String? = null
        private set

    @Volatile
    private var boundCameraInstance: NxCamera? = null

    @Volatile
    private var batchDir: File? = null

    fun isWorkerActive(): Boolean = workerJob?.isActive == true

    @Synchronized
    fun filmProcessor(context: Context): CxoFilmProcessor =
        filmProcessorInstance ?: CxoFilmProcessor(context.applicationContext)
            .also { filmProcessorInstance = it }

    /** Starts a fresh batch: previous queue and cache are dropped, camera/card are bound. */
    @Synchronized
    fun prepareNewBatch(context: Context, camera: NxCamera, cardId: String?) {
        store.reset()
        batchDir?.deleteRecursively()
        batchDir = null
        boundCameraIdentity = camera.downloadIdentity
        boundCardIdentity = cardId
        boundCameraInstance = camera
        batchDirectory(context)
    }

    @Synchronized
    private fun batchDirectory(context: Context): File {
        batchDir?.takeIf { it.isDirectory }?.let { return it }
        val dir = File(
            File(context.applicationContext.cacheDir, "batch-develop"),
            UUID.randomUUID().toString(),
        ).apply { mkdirs() }
        batchDir = dir
        return dir
    }

    /** Deletes cached SRW copies once no item is active; queue records stay viewable. */
    @Synchronized
    fun cleanupIdleCache() {
        if (store.hasActive()) return
        batchDir?.deleteRecursively()
        batchDir = null
    }

    fun ensureWorker(context: Context) {
        if (isWorkerActive()) return
        val app = context.applicationContext
        workerJob = scope.launch { workerLoop(app) }
    }

    internal enum class BatchSourceFailure { CAMERA, CARD, UNVERIFIED }

    /** Outcome of this attempt's media-changes probe: a valid snapshot, an explicit 404/501, or a failed probe. */
    internal enum class BatchProbeState { SUPPORTED, UNSUPPORTED, FAILED }

    /**
     * Pure bind check: the queued batch may only run on its bound connection.
     * A missing/different camera binding, or a disconnected instance, is a
     * camera failure even when the card token matches. A bound card must be
     * re-confirmed by this attempt's fresh probe; an unbound (unknown) card
     * passes here (per-chunk check against the cached token) only while no
     * token has appeared — appearance is rejected by the fresh gate below.
     */
    internal fun sourceFailure(
        boundCameraIdentity: String?,
        currentCameraIdentity: String,
        sameConnection: Boolean,
        boundCardIdentity: String?,
        seenCardIdentity: String?,
    ): BatchSourceFailure? {
        if (boundCameraIdentity == null || boundCameraIdentity != currentCameraIdentity || !sameConnection) {
            return BatchSourceFailure.CAMERA
        }
        if (boundCardIdentity != null && seenCardIdentity != boundCardIdentity) {
            return BatchSourceFailure.CARD
        }
        return null
    }

    /**
     * Fresh-probe gate for one worker attempt. A bound card must be re-seen
     * by a supported probe, on the bound camera, whatever connection instance
     * serves it. With no bound card token, a different connection instance
     * than the bound one is unverified — even when the stable camera identity
     * matches — and its card is never adopted first here; only the bound
     * instance itself may pass with an explicitly tokenless/unsupported probe.
     * A token appearing after a tokenless bind is a changed source, never an
     * implicit upgrade. A failed probe is unknown, never explicit support.
     */
    internal fun freshSourceFailure(
        boundCameraIdentity: String?,
        currentCameraIdentity: String,
        sameConnection: Boolean,
        boundCardIdentity: String?,
        seenCardIdentity: String?,
        probeState: BatchProbeState,
        sameBoundInstance: Boolean,
    ): BatchSourceFailure? {
        if (boundCameraIdentity == null || boundCameraIdentity != currentCameraIdentity || !sameConnection) {
            return BatchSourceFailure.CAMERA
        }
        if (boundCardIdentity != null) {
            return if (probeState == BatchProbeState.SUPPORTED && seenCardIdentity == boundCardIdentity) {
                null
            } else {
                BatchSourceFailure.CARD
            }
        }
        if (!sameBoundInstance || probeState == BatchProbeState.FAILED) {
            return BatchSourceFailure.UNVERIFIED
        }
        if (probeState == BatchProbeState.SUPPORTED && seenCardIdentity != null) {
            return BatchSourceFailure.UNVERIFIED
        }
        return null
    }

    /**
     * Start-time card gate against the token captured at gallery selection:
     * a captured token must be re-seen by a supported probe; without one, an
     * explicitly unsupported or stably tokenless supported probe passes, a
     * failed probe is unverified, and a newly appeared token is never
     * adopted for the tokenless selection.
     */
    internal fun startCardFailure(
        selectionCardIdentity: String?,
        seenCardIdentity: String?,
        probeState: BatchProbeState,
    ): BatchSourceFailure? {
        if (selectionCardIdentity != null) {
            return if (probeState == BatchProbeState.SUPPORTED && seenCardIdentity == selectionCardIdentity) {
                null
            } else {
                BatchSourceFailure.CARD
            }
        }
        if (probeState == BatchProbeState.FAILED) return BatchSourceFailure.UNVERIFIED
        if (probeState == BatchProbeState.SUPPORTED && seenCardIdentity != null) {
            return BatchSourceFailure.UNVERIFIED
        }
        return null
    }

    /**
     * Cache-reuse gate, evaluated only after this attempt's fresh verify passed:
     * a card bound before the attempt and re-confirmed by the probe may reuse
     * the cached SRW on the bound camera; an unknown card may reuse it only on
     * the very connection instance the batch was bound to, never across a new
     * connection (the runtime then re-downloads instead).
     */
    internal fun sourceReuseAllowed(
        boundCameraIdentity: String?,
        currentCameraIdentity: String,
        sameConnection: Boolean,
        cardKnownBeforeAttempt: Boolean,
        sameInstanceAsBound: Boolean,
    ): Boolean {
        if (boundCameraIdentity == null || boundCameraIdentity != currentCameraIdentity || !sameConnection) {
            return false
        }
        return if (cardKnownBeforeAttempt) true else sameInstanceAsBound
    }

    private fun sameConnection(camera: NxCamera): Boolean =
        NxApp.camera === camera && camera.isCurrentConnection()

    /**
     * Fresh media-changes probe for this attempt (bound card refresh): a stale
     * cached token never passes a bound card. The probe outcome is kept apart
     * — supported, explicitly unsupported (404/501), or failed — so a failure
     * never counts as explicit support, and a tokenless batch on a new
     * connection instance is rejected instead of adopting its card. The
     * camera binding is never adopted here.
     */
    private suspend fun verifyBoundSource(camera: NxCamera, item: BatchItem) {
        if (store.isCancelRequested(item.id)) throw BatchCancelledException()
        var probeState = BatchProbeState.SUPPORTED
        var seenCard: String? = null
        try {
            val snapshot = camera.mediaChanges()
            if (snapshot == null) {
                probeState = BatchProbeState.UNSUPPORTED
            } else {
                seenCard = snapshot.cardId
            }
        } catch (error: CancellationException) {
            throw error
        } catch (_: Exception) {
            probeState = BatchProbeState.FAILED
        }
        when (
            freshSourceFailure(
                boundCameraIdentity, camera.downloadIdentity, sameConnection(camera),
                boundCardIdentity, seenCard, probeState, boundCameraInstance === camera,
            )
        ) {
            BatchSourceFailure.CAMERA -> throw SourceChangedException(CAMERA_CHANGED_MESSAGE)
            BatchSourceFailure.CARD -> throw SourceChangedException(CARD_CHANGED_MESSAGE)
            BatchSourceFailure.UNVERIFIED -> throw SourceChangedException(UNVERIFIED_CARD_MESSAGE)
            null -> Unit
        }
    }

    private suspend fun workerLoop(appContext: Context) {
        try {
            while (currentCoroutineContext().isActive) {
                if (store.isPaused()) {
                    delay(150)
                    continue
                }
                val settled = store.settleCancelRequested()
                if (settled.isNotEmpty()) {
                    batchDir?.let { dir -> settled.forEach { File(dir, "$it.srw").delete() } }
                    continue
                }
                val item = store.nextPending()
                if (item == null) {
                    if (!store.hasActive()) break
                    delay(150)
                    continue
                }
                val camera = NxApp.camera
                if (camera == null) {
                    delay(500)
                    continue
                }
                processItem(appContext, camera, item)
            }
        } finally {
            cleanupIdleCache()
        }
    }

    private suspend fun processItem(appContext: Context, camera: NxCamera, item: BatchItem) {
        val frozen = checkNotNull(store.frozen)
        var reader: LinearRawReader? = null
        var bitmap: Bitmap? = null
        var target: MediaStoreWriter.Target? = null
        val temp = File(batchDirectory(appContext), item.id + ".srw")
        try {
            if (!store.markActive(item.id, BatchItemStatus.DOWNLOADING)) return
            val cardKnownBeforeAttempt = boundCardIdentity != null
            verifyBoundSource(camera, item)
            val reused = canReuse(temp, item.entry, camera, cardKnownBeforeAttempt)
            if (!reused) {
                temp.delete()
                temp.outputStream().buffered().use { output ->
                    camera.downloadMedia(
                        entry = item.entry,
                        ensureCurrent = {
                            checkCamera(camera, item)
                            if (store.isPaused()) throw PausedException()
                        },
                        onProgress = { _, _ -> },
                        onChunk = { bytes, count ->
                            checkCamera(camera, item)
                            if (store.isPaused()) throw PausedException()
                            output.write(bytes, 0, count)
                        },
                    )
                }
                if (item.entry.size > 0L) {
                    check(temp.length() == item.entry.size) { "下载不完整" }
                }
                verifyBoundSource(camera, item)
            }
            if (store.isPaused()) throw PausedException()
            if (!store.markActive(item.id, BatchItemStatus.DEVELOPING)) {
                if (store.isCancelRequested(item.id)) throw BatchCancelledException()
                return
            }

            val captureExif = GeoTagging.captureExif(temp)
            // Explicit EXIF offset wins; offset-less SRW originals use this
            // connection's verified time-sync basis (post-sync photos only).
            val gpsCapture = CaptureTime.resolveForGpsResolved(captureExif, camera.syncedClockBasis)
            val stampCapture = gpsCapture ?: CaptureTime.resolveForWrite(captureExif)

            var fallbackHalf = false
            try {
                val opened = withContext(Dispatchers.IO) {
                    NxRawDecoder.openLinear(temp, halfSize = !frozen.fullResolution)
                }
                reader = opened
                bitmap = Bitmap.createBitmap(opened.width, opened.height, Bitmap.Config.ARGB_8888)
            } catch (error: Throwable) {
                if (!frozen.fullResolution || !isMemoryFailure(error)) throw error
                // Close the full-size reader before reopening at half size.
                reader?.close()
                reader = null
                bitmap?.recycle()
                bitmap = null
                fallbackHalf = true
                val opened = withContext(Dispatchers.IO) { NxRawDecoder.openLinear(temp, halfSize = true) }
                reader = opened
                bitmap = Bitmap.createBitmap(opened.width, opened.height, Bitmap.Config.ARGB_8888)
            }
            val source = checkNotNull(reader)
            val targetBitmap = checkNotNull(bitmap)
            val selfJob = currentCoroutineContext().job
            val completed = withContext(renderDispatcher) {
                renderReaderInBands(source, targetBitmap, frozen, filmProcessor(appContext)) {
                    selfJob.isActive && !store.isCancelRequested(item.id) && !store.isPaused()
                }
            }
            if (!completed) {
                if (store.isPaused()) throw PausedException()
                throw BatchCancelledException()
            }
            source.close()
            reader = null

            if (store.isCancelRequested(item.id)) throw BatchCancelledException()
            verifyBoundSource(camera, item)
            val created = withContext(Dispatchers.IO) {
                MediaStoreWriter.createImageTarget(appContext, safeOutputName(item.entry.name))
            }
            target = created
            // Resolve GPS at publish time: the live switch and permission are
            // re-checked here (and again inside finish), never as frozen.
            val geoAtWrite = GeoTagging.geoPointFor(
                appContext, gpsCapture?.epochMs, batchEnabled = frozen.gpsEnabled,
            )
            val gpsWritten = withContext(Dispatchers.IO) {
                val jpeg = checkNotNull(bitmap)
                try {
                    check(jpeg.compress(Bitmap.CompressFormat.JPEG, 94, created.output ?: error("JPEG 输出不可用"))) {
                        "JPEG 编码失败"
                    }
                    ensureActive()
                    checkCamera(camera, item)
                    MediaStoreWriter.finish(
                        appContext, created,
                        geoPoint = geoAtWrite,
                        captureTimeMs = stampCapture?.epochMs,
                        captureOffset = stampCapture?.offset,
                    )
                } catch (error: Throwable) {
                    runCatching { MediaStoreWriter.abort(appContext, created) }
                    throw error
                }
            }
            target = null
            val published = store.markCompleted(item.id, created.displayPath, gpsApplied = gpsWritten)
            if (!published) {
                store.markCancelled(item.id)
                NxApp.log("批量显影 ${item.entry.name} 发布时已取消")
            }
            temp.delete()
            if (fallbackHalf) NxApp.log("批量显影 ${item.entry.name} 已回退半尺寸")
        } catch (error: PausedException) {
            target?.let { runCatching { MediaStoreWriter.abort(appContext, it) } }
            store.requeue(item.id)
        } catch (error: BatchCancelledException) {
            target?.let { runCatching { MediaStoreWriter.abort(appContext, it) } }
            temp.delete()
            store.markCancelled(item.id)
        } catch (error: CancellationException) {
            target?.let { runCatching { MediaStoreWriter.abort(appContext, it) } }
            if (store.isCancelRequested(item.id)) {
                temp.delete()
                store.markCancelled(item.id)
            } else {
                store.requeue(item.id)
            }
            throw error
        } catch (error: SourceChangedException) {
            target?.let { runCatching { MediaStoreWriter.abort(appContext, it) } }
            temp.delete()
            store.markFailed(item.id, error.message ?: "来源已改变")
        } catch (error: Throwable) {
            target?.let { runCatching { MediaStoreWriter.abort(appContext, it) } }
            if (store.isCancelRequested(item.id)) {
                temp.delete()
                store.markCancelled(item.id)
            } else {
                if (item.entry.size <= 0L || !temp.isFile || temp.length() != item.entry.size) {
                    temp.delete()
                }
                store.markFailed(item.id, error.message ?: "显影失败")
            }
        } finally {
            reader?.close()
            bitmap?.recycle()
        }
    }

    /**
     * A cached SRW is reusable only inside its own batch-private directory for
     * the complete same-size source, after this attempt's fresh verify passed
     * and [sourceReuseAllowed] accepts the camera/card provenance. A rejected
     * cache is re-downloaded from the verified bound source, never developed
     * as-is from a different camera/card.
     */
    private fun canReuse(
        file: File, entry: MediaEntry, camera: NxCamera, cardKnownBeforeAttempt: Boolean,
    ): Boolean {
        if (!file.isFile || entry.size <= 0L || file.length() != entry.size) return false
        return sourceReuseAllowed(
            boundCameraIdentity = boundCameraIdentity,
            currentCameraIdentity = camera.downloadIdentity,
            sameConnection = sameConnection(camera),
            cardKnownBeforeAttempt = cardKnownBeforeAttempt,
            sameInstanceAsBound = boundCameraInstance === camera,
        )
    }

    /** Cheap per-chunk check against the last fresh probe; no network here. */
    private fun checkCamera(camera: NxCamera, item: BatchItem) {
        if (store.isCancelRequested(item.id)) throw BatchCancelledException()
        if (boundCardIdentity == null && camera.cardIdentity != null) {
            throw SourceChangedException(UNVERIFIED_CARD_MESSAGE)
        }
        when (
            sourceFailure(
                boundCameraIdentity, camera.downloadIdentity, sameConnection(camera),
                boundCardIdentity, camera.cardIdentity,
            )
        ) {
            BatchSourceFailure.CAMERA -> throw SourceChangedException(CAMERA_CHANGED_MESSAGE)
            BatchSourceFailure.CARD -> throw SourceChangedException(CARD_CHANGED_MESSAGE)
            BatchSourceFailure.UNVERIFIED -> throw SourceChangedException(UNVERIFIED_CARD_MESSAGE)
            null -> Unit
        }
    }

    private fun renderReaderInBands(
        reader: LinearRawReader,
        bitmap: Bitmap,
        frozen: FrozenDevelopRecipe,
        filmProcessor: CxoFilmProcessor,
        shouldContinue: () -> Boolean,
    ): Boolean {
        val width = reader.width
        val rowsPerBand = (262_144 / width).coerceIn(16, 256)
        val linear = ShortArray(width * rowsPerBand * 3)
        val output = IntArray(width * rowsPerBand)
        var y = 0
        while (y < bitmap.height) {
            if (!shouldContinue()) return false
            val rows = minOf(rowsPerBand, bitmap.height - y)
            val count = width * rows
            if (rows == rowsPerBand) {
                reader.readBand(y, rows, linear)
            } else {
                val tail = ShortArray(count * 3)
                reader.readBand(y, rows, tail)
                tail.copyInto(linear, 0, 0, count * 3)
            }
            if (!RawRenderPipeline.renderInto(
                    linear, output, reader.displayCurve, frozen.params, frozen.lut,
                    count = count, shouldContinue = shouldContinue,
                )
            ) return false
            val bandPixels = if (count == output.size) output else output.copyOf(count)
            if (!filmProcessor.renderInPlace(bandPixels, width, frozen.film, frozen.filmStrength, shouldContinue)) {
                return false
            }
            bitmap.setPixels(bandPixels, 0, width, 0, y, width, rows)
            y += rows
        }
        return true
    }

    private fun safeOutputName(source: String): String {
        val base = source.substringBeforeLast('.').replace(Regex("[\\\\/:*?\"<>|]"), "_").take(96)
        return "${base.ifBlank { "NX300M" }}_NXDevelop.jpg"
    }

    private fun isMemoryFailure(error: Throwable): Boolean {
        var current: Throwable? = error
        while (current != null) {
            if (current is OutOfMemoryError ||
                (current is RawDecodeException && current.resultCode == -100007)
            ) return true
            current = current.cause
        }
        return false
    }
}
