/*
 * NXConnectForNX500 — 三星 NX500 相机的照片传输与遥控 App
 * Copyright (C) 2026 Katsiy and contributors
 *
 * 本程序是自由软件：你可以依据 GNU Affero 通用公共许可证第 3 版
 * （或任何更新版本）的条款重新分发和/或修改它。
 * 本程序按"有用"的目的分发，但不提供任何担保。
 * 详见随附的 LICENSE 文件，或 <https://www.gnu.org/licenses/>。
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
package com.nxwa.nxconnect.ui

import android.app.Dialog
import android.content.res.ColorStateList
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.Bundle
import android.text.TextUtils
import android.view.Gravity
import android.view.LayoutInflater
import android.view.View
import android.view.ViewGroup
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView
import androidx.core.content.ContextCompat
import androidx.fragment.app.FragmentActivity
import androidx.lifecycle.Lifecycle
import androidx.lifecycle.lifecycleScope
import androidx.lifecycle.repeatOnLifecycle
import androidx.recyclerview.widget.DiffUtil
import androidx.recyclerview.widget.LinearLayoutManager
import androidx.recyclerview.widget.ListAdapter
import androidx.recyclerview.widget.RecyclerView
import com.google.android.material.bottomsheet.BottomSheetDialogFragment
import com.google.android.material.card.MaterialCardView
import com.google.android.material.progressindicator.LinearProgressIndicator
import com.nxwa.nxconnect.R
import com.nxwa.nxconnect.transfer.DownloadQueueSnapshot
import com.nxwa.nxconnect.transfer.DownloadQueueState
import com.nxwa.nxconnect.transfer.DownloadService
import com.nxwa.nxconnect.transfer.DownloadTask
import com.nxwa.nxconnect.transfer.DownloadTaskStatus
import kotlinx.coroutines.launch

/**
 * App 内下载队列与传输进度管理面板。
 */
class DownloadManagerSheet : BottomSheetDialogFragment() {

    companion object {
        private const val TAG = "DownloadManagerSheet"

        fun show(activity: FragmentActivity) {
            if (activity.isFinishing || activity.isDestroyed) return
            val fm = activity.supportFragmentManager
            if (fm.isStateSaved) return
            if (fm.findFragmentByTag(TAG) != null) return
            DownloadManagerSheet().show(fm, TAG)
        }
    }

    private lateinit var summaryText: TextView
    private lateinit var overallProgress: LinearProgressIndicator
    private lateinit var btnRetryAll: TextView
    private lateinit var btnCancelAll: TextView
    private lateinit var btnClearDone: TextView
    private lateinit var actionsRow: LinearLayout
    private lateinit var emptyView: TextView
    private lateinit var listView: RecyclerView
    private lateinit var adapter: TaskAdapter

    private fun dp(value: Int): Int = (value * resources.displayMetrics.density).toInt()

    override fun onCreateDialog(savedInstanceState: Bundle?): Dialog {
        return NxBottomSheetDialog(requireContext())
    }

    override fun onCreateView(
        inflater: LayoutInflater,
        container: ViewGroup?,
        savedInstanceState: Bundle?,
    ): View {
        val ctx = requireContext()
        val root = LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
            setBackgroundResource(R.drawable.bg_oneui_dialog)
            setPadding(dp(20), dp(14), dp(20), dp(24))
            layoutParams = ViewGroup.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            )
        }

        // 顶部拖动手柄
        root.addView(View(ctx).apply {
            setBackgroundResource(R.drawable.bg_oneui_drag_handle)
        }, LinearLayout.LayoutParams(dp(36), dp(4)).apply {
            gravity = Gravity.CENTER_HORIZONTAL
            bottomMargin = dp(14)
        })

        // 标题栏
        val headerRow = LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        val titleCol = LinearLayout(ctx).apply {
            orientation = LinearLayout.VERTICAL
        }
        val titleView = TextView(ctx).apply {
            text = "下载任务管理"
            textSize = 20f
            typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
            setTextColor(ContextCompat.getColor(ctx, R.color.nx_on_surface))
        }
        summaryText = TextView(ctx).apply {
            textSize = 13f
            setTextColor(ContextCompat.getColor(ctx, R.color.nx_on_surface_variant))
            maxLines = 2
            ellipsize = TextUtils.TruncateAt.END
        }
        titleCol.addView(titleView)
        titleCol.addView(summaryText, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        ).apply { topMargin = dp(3) })
        headerRow.addView(titleCol, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))

        val closeBtn = ImageView(ctx).apply {
            setImageResource(R.drawable.ic_gallery_close)
            imageTintList = ColorStateList.valueOf(ContextCompat.getColor(ctx, R.color.nx_on_surface_variant))
            setBackgroundResource(R.drawable.bg_oneui_action_touch)
            setPadding(dp(10), dp(10), dp(10), dp(10))
            contentDescription = "关闭"
            NxMotion.touchBounce(this)
            setOnClickListener { dismiss() }
        }
        headerRow.addView(closeBtn, LinearLayout.LayoutParams(dp(42), dp(42)).apply {
            marginStart = dp(8)
        })
        root.addView(headerRow)

        // 总进度条
        overallProgress = LinearProgressIndicator(ctx).apply {
            max = 1000
            trackThickness = dp(5)
            trackCornerRadius = dp(3)
            setIndicatorColor(ContextCompat.getColor(ctx, R.color.nx_primary))
            trackColor = ContextCompat.getColor(ctx, R.color.nx_surface_container_highest)
            visibility = View.GONE
        }
        root.addView(overallProgress, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        ).apply { topMargin = dp(12) })

        // 批量操作栏
        actionsRow = LinearLayout(ctx).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.START or Gravity.CENTER_VERTICAL
            visibility = View.GONE
        }
        btnRetryAll = createPillButton("重试失败", R.color.nx_primary_container, R.color.nx_on_primary_container) {
            val retried = DownloadQueueState.retryAllFailed()
            if (retried.isNotEmpty()) {
                DownloadService.resume(requireContext())
            }
        }
        btnCancelAll = createPillButton("全部取消", R.color.nx_error_container, R.color.nx_on_error_container) {
            DownloadQueueState.cancelAllActive()
        }
        btnClearDone = createPillButton("清除已完成", R.color.nx_surface_variant, R.color.nx_on_surface) {
            DownloadQueueState.clearFinished()
        }
        actionsRow.addView(btnRetryAll, pillParams(endMargin = dp(8)))
        actionsRow.addView(btnCancelAll, pillParams(endMargin = dp(8)))
        actionsRow.addView(btnClearDone, pillParams())
        root.addView(actionsRow, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        ).apply { topMargin = dp(12) })

        // 空状态
        emptyView = TextView(ctx).apply {
            text = "当前没有下载任务\n在相册或大图页点击下载后，可在这里查看实时速度与进度"
            textSize = 14f
            gravity = Gravity.CENTER
            setLineSpacing(dp(4).toFloat(), 1f)
            setTextColor(ContextCompat.getColor(ctx, R.color.nx_on_surface_variant))
            setPadding(dp(16), dp(36), dp(16), dp(28))
            visibility = View.GONE
        }
        root.addView(emptyView, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        ))

        // 任务列表
        adapter = TaskAdapter(
            onCancel = { task -> DownloadQueueState.cancelTask(task.id) },
            onRetry = { task ->
                if (DownloadQueueState.retryTask(task.id) != null) {
                    DownloadService.resume(requireContext())
                }
            },
            onRemove = { task -> DownloadQueueState.removeTask(task.id) },
        )
        val maxListHeight = (resources.displayMetrics.heightPixels * 0.54f).toInt().coerceAtLeast(dp(220))
        listView = object : RecyclerView(ctx) {
            override fun onMeasure(widthSpec: Int, heightSpec: Int) {
                super.onMeasure(widthSpec, MeasureSpec.makeMeasureSpec(maxListHeight, MeasureSpec.AT_MOST))
            }
        }.apply {
            layoutManager = LinearLayoutManager(ctx)
            adapter = this@DownloadManagerSheet.adapter
            itemAnimator = null
            overScrollMode = View.OVER_SCROLL_NEVER
            isNestedScrollingEnabled = true
        }
        root.addView(listView, LinearLayout.LayoutParams(
            ViewGroup.LayoutParams.MATCH_PARENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
        ).apply {
            topMargin = dp(12)
        })

        return root
    }

    override fun onViewCreated(view: View, savedInstanceState: Bundle?) {
        super.onViewCreated(view, savedInstanceState)
        viewLifecycleOwner.lifecycleScope.launch {
            viewLifecycleOwner.repeatOnLifecycle(Lifecycle.State.STARTED) {
                DownloadQueueState.snapshot.collect { snap ->
                    render(snap)
                }
            }
        }
    }

    private fun pillParams(endMargin: Int = 0): LinearLayout.LayoutParams =
        LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT).apply {
            marginEnd = endMargin
        }

    private fun createPillButton(
        label: String,
        bgColorRes: Int,
        textColorRes: Int,
        onClick: () -> Unit,
    ): TextView {
        val ctx = requireContext()
        return TextView(ctx).apply {
            text = label
            textSize = 12f
            typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
            setTextColor(ContextCompat.getColor(ctx, textColorRes))
            gravity = Gravity.CENTER
            minHeight = dp(32)
            setPadding(dp(12), dp(6), dp(12), dp(6))
            background = GradientDrawable().apply {
                cornerRadius = dp(16).toFloat()
                setColor(ContextCompat.getColor(ctx, bgColorRes))
            }
            isClickable = true
            isFocusable = true
            NxMotion.touchBounce(this)
            setOnClickListener { onClick() }
        }
    }

    private fun render(snap: DownloadQueueSnapshot) {
        val current = snap.currentTask
        summaryText.text = when {
            snap.tasks.isEmpty() -> "暂无下载记录"
            snap.hasActive && current != null -> {
                val speed = if (snap.currentSpeedBytesPerSec > 0L) {
                    " · ${DownloadQueueState.formatSpeed(snap.currentSpeedBytesPerSec)}"
                } else ""
                val bytesSummary = if (snap.batchBytesTotal > 0L) {
                    " · ${DownloadQueueState.formatBytes(snap.batchBytesDone)} / ${DownloadQueueState.formatBytes(snap.batchBytesTotal)}"
                } else if (snap.batchBytesDone > 0L) {
                    " · 已收 ${DownloadQueueState.formatBytes(snap.batchBytesDone)}"
                } else ""
                val idx = (snap.batchFinishedCount + 1).coerceAtMost(snap.batchTotalCount.coerceAtLeast(1))
                val pct = if (snap.overallIndeterminate) "" else " ${DownloadQueueState.formatPercent(snap.overallPercent)}"
                "传输中 $idx/${snap.batchTotalCount.coerceAtLeast(1)}$pct$speed$bytesSummary"
            }
            snap.hasActive -> "等待中 ${snap.pendingCount} 项"
            else -> buildString {
                append("共 ${snap.tasks.size} 项")
                if (snap.completedCount > 0) append(" · 已完成 ${snap.completedCount}")
                if (snap.failedCount > 0) append(" · 失败 ${snap.failedCount}")
                if (snap.cancelledCount > 0) append(" · 已取消 ${snap.cancelledCount}")
            }
        }

        if (snap.hasActive) {
            overallProgress.visibility = View.VISIBLE
            if (snap.overallIndeterminate) {
                if (!overallProgress.isIndeterminate) overallProgress.isIndeterminate = true
            } else {
                if (overallProgress.isIndeterminate) overallProgress.isIndeterminate = false
                overallProgress.progress = snap.overallPermille.coerceIn(0, 1000)
            }
        } else {
            overallProgress.visibility = View.GONE
        }

        val showRetryAll = snap.failedCount > 0
        val showCancelAll = snap.activeCount > 0
        val showClearDone = snap.completedCount > 0 || snap.cancelledCount > 0
        btnRetryAll.visibility = if (showRetryAll) View.VISIBLE else View.GONE
        btnCancelAll.visibility = if (showCancelAll) View.VISIBLE else View.GONE
        btnClearDone.visibility = if (showClearDone) View.VISIBLE else View.GONE
        actionsRow.visibility = if (showRetryAll || showCancelAll || showClearDone) View.VISIBLE else View.GONE

        val ordered = snap.tasks.sortedWith(
            compareBy<DownloadTask> { taskOrderWeight(it.status) }
                .thenBy { if (it.isActive) it.createdAtMs else -(it.finishedAtMs ?: it.createdAtMs) },
        )

        emptyView.visibility = if (ordered.isEmpty()) View.VISIBLE else View.GONE
        listView.visibility = if (ordered.isEmpty()) View.GONE else View.VISIBLE
        adapter.submitList(ordered)
    }

    private fun taskOrderWeight(status: DownloadTaskStatus): Int = when (status) {
        DownloadTaskStatus.DOWNLOADING -> 0
        DownloadTaskStatus.PENDING -> 1
        DownloadTaskStatus.FAILED -> 2
        DownloadTaskStatus.CANCELLED -> 3
        DownloadTaskStatus.COMPLETED -> 4
    }

    private inner class TaskAdapter(
        private val onCancel: (DownloadTask) -> Unit,
        private val onRetry: (DownloadTask) -> Unit,
        private val onRemove: (DownloadTask) -> Unit,
    ) : ListAdapter<DownloadTask, TaskAdapter.VH>(DIFF) {

        inner class VH(
            val card: MaterialCardView,
            val title: TextView,
            val tagBadge: TextView,
            val percentBadge: TextView,
            val progressBar: LinearProgressIndicator,
            val detail: TextView,
            val primaryAction: TextView,
            val secondaryAction: TextView,
        ) : RecyclerView.ViewHolder(card)

        override fun onCreateViewHolder(parent: ViewGroup, viewType: Int): VH {
            val ctx = parent.context
            val card = MaterialCardView(ctx).apply {
                radius = dp(16).toFloat()
                cardElevation = 0f
                strokeWidth = dp(1)
                setStrokeColor(ColorStateList.valueOf(ContextCompat.getColor(ctx, R.color.nx_outline_variant)))
                setCardBackgroundColor(ContextCompat.getColor(ctx, R.color.nx_surface_container))
                layoutParams = RecyclerView.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT,
                    ViewGroup.LayoutParams.WRAP_CONTENT,
                ).apply { bottomMargin = dp(10) }
            }

            val box = LinearLayout(ctx).apply {
                orientation = LinearLayout.VERTICAL
                setPadding(dp(14), dp(12), dp(14), dp(12))
            }

            // 第一行：文件名 + 类型标签 + 百分比/状态
            val topRow = LinearLayout(ctx).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
            }
            val title = TextView(ctx).apply {
                textSize = 15f
                typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
                setTextColor(ContextCompat.getColor(ctx, R.color.nx_on_surface))
                maxLines = 1
                ellipsize = TextUtils.TruncateAt.MIDDLE
            }
            val tagBadge = TextView(ctx).apply {
                textSize = 10f
                typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
                setTextColor(ContextCompat.getColor(ctx, R.color.nx_on_primary_container))
                setPadding(dp(6), dp(2), dp(6), dp(2))
                background = GradientDrawable().apply {
                    cornerRadius = dp(6).toFloat()
                    setColor(ContextCompat.getColor(ctx, R.color.nx_primary_container))
                }
            }
            val percentBadge = TextView(ctx).apply {
                textSize = 13f
                typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
                gravity = Gravity.END
            }
            topRow.addView(title, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            topRow.addView(tagBadge, LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { marginStart = dp(6) })
            topRow.addView(percentBadge, LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { marginStart = dp(8) })
            box.addView(topRow)

            // 进度条
            val progressBar = LinearProgressIndicator(ctx).apply {
                max = 1000
                trackThickness = dp(4)
                trackCornerRadius = dp(2)
                setIndicatorColor(ContextCompat.getColor(ctx, R.color.nx_primary))
                trackColor = ContextCompat.getColor(ctx, R.color.nx_surface_container_highest)
            }
            box.addView(progressBar, LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = dp(8) })

            // 第三行：字节/速度/错误信息 + 操作按钮
            val bottomRow = LinearLayout(ctx).apply {
                orientation = LinearLayout.HORIZONTAL
                gravity = Gravity.CENTER_VERTICAL
            }
            val detail = TextView(ctx).apply {
                textSize = 12f
                maxLines = 2
                ellipsize = TextUtils.TruncateAt.END
            }
            val primaryAction = TextView(ctx).apply {
                textSize = 12f
                typeface = Typeface.create("sans-serif-medium", Typeface.BOLD)
                gravity = Gravity.CENTER
                minHeight = dp(30)
                setPadding(dp(10), dp(4), dp(10), dp(4))
                setBackgroundResource(R.drawable.bg_gallery_touch)
                isClickable = true
                isFocusable = true
            }
            val secondaryAction = TextView(ctx).apply {
                textSize = 12f
                typeface = Typeface.create("sans-serif-medium", Typeface.NORMAL)
                gravity = Gravity.CENTER
                minHeight = dp(30)
                setPadding(dp(8), dp(4), dp(8), dp(4))
                setBackgroundResource(R.drawable.bg_gallery_touch)
                isClickable = true
                isFocusable = true
            }
            bottomRow.addView(detail, LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f))
            bottomRow.addView(secondaryAction, LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { marginStart = dp(6) })
            bottomRow.addView(primaryAction, LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { marginStart = dp(4) })
            box.addView(bottomRow, LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,
                ViewGroup.LayoutParams.WRAP_CONTENT,
            ).apply { topMargin = dp(6) })

            card.addView(box)
            return VH(card, title, tagBadge, percentBadge, progressBar, detail, primaryAction, secondaryAction)
        }

        override fun onBindViewHolder(holder: VH, position: Int) {
            bind(holder, getItem(position), fullBind = true)
        }

        override fun onBindViewHolder(holder: VH, position: Int, payloads: MutableList<Any>) {
            val item = getItem(position)
            if (payloads.isNotEmpty() && payloads.all { it === DIFF.PAYLOAD_PROGRESS }) {
                bind(holder, item, fullBind = false)
            } else {
                bind(holder, item, fullBind = true)
            }
        }

        private fun bind(holder: VH, item: DownloadTask, fullBind: Boolean) {
            val ctx = holder.card.context
            if (fullBind) {
                holder.title.text = item.displayName
                val badge = item.groupLabel ?: item.entry.kindLabel
                if (badge.isNotBlank()) {
                    holder.tagBadge.visibility = View.VISIBLE
                    holder.tagBadge.text = badge
                } else {
                    holder.tagBadge.visibility = View.GONE
                }
            }

            when (item.status) {
                DownloadTaskStatus.PENDING -> {
                    holder.percentBadge.text = "等待中"
                    holder.percentBadge.setTextColor(ContextCompat.getColor(ctx, R.color.nx_on_surface_variant))
                    holder.progressBar.visibility = View.VISIBLE
                    if (holder.progressBar.isIndeterminate) holder.progressBar.isIndeterminate = false
                    holder.progressBar.progress = 0
                    holder.detail.setTextColor(ContextCompat.getColor(ctx, R.color.nx_on_surface_variant))
                    holder.detail.text = if (item.totalBytes > 0L) {
                        "队列等待中 · ${DownloadQueueState.formatBytes(item.totalBytes)}"
                    } else {
                        "队列等待中"
                    }
                    holder.secondaryAction.visibility = View.GONE
                    holder.primaryAction.visibility = View.VISIBLE
                    holder.primaryAction.text = "取消"
                    holder.primaryAction.setTextColor(ContextCompat.getColor(ctx, R.color.nx_error))
                    holder.primaryAction.setOnClickListener { onCancel(item) }
                }

                DownloadTaskStatus.DOWNLOADING -> {
                    holder.percentBadge.setTextColor(ContextCompat.getColor(ctx, R.color.nx_primary))
                    holder.progressBar.visibility = View.VISIBLE
                    if (item.totalBytes > 0L) {
                        holder.percentBadge.text = DownloadQueueState.formatPercent(item.progressPercent)
                        if (holder.progressBar.isIndeterminate) holder.progressBar.isIndeterminate = false
                        holder.progressBar.progress = item.progressPermille.coerceIn(0, 1000)
                    } else {
                        holder.percentBadge.text = "下载中"
                        if (!holder.progressBar.isIndeterminate) holder.progressBar.isIndeterminate = true
                    }
                    holder.detail.setTextColor(ContextCompat.getColor(ctx, R.color.nx_on_surface_variant))
                    val bytesText = if (item.totalBytes > 0L) {
                        "${DownloadQueueState.formatBytes(item.bytesRead)} / ${DownloadQueueState.formatBytes(item.totalBytes)}"
                    } else {
                        "已收 ${DownloadQueueState.formatBytes(item.bytesRead)}"
                    }
                    val speedText = DownloadQueueState.formatSpeed(item.speedBytesPerSec)
                    holder.detail.text = "$bytesText · $speedText"
                    holder.secondaryAction.visibility = View.GONE
                    holder.primaryAction.visibility = View.VISIBLE
                    holder.primaryAction.text = "取消"
                    holder.primaryAction.setTextColor(ContextCompat.getColor(ctx, R.color.nx_error))
                    holder.primaryAction.setOnClickListener { onCancel(item) }
                }

                DownloadTaskStatus.COMPLETED -> {
                    holder.percentBadge.text = "100%"
                    holder.percentBadge.setTextColor(ContextCompat.getColor(ctx, R.color.nx_ok))
                    holder.progressBar.visibility = View.GONE
                    holder.detail.setTextColor(ContextCompat.getColor(ctx, R.color.nx_on_surface_variant))
                    val size = if (item.bytesRead > 0L) DownloadQueueState.formatBytes(item.bytesRead)
                    else if (item.totalBytes > 0L) DownloadQueueState.formatBytes(item.totalBytes)
                    else null
                    holder.detail.text = buildString {
                        append("已完成")
                        if (size != null) append(" · $size")
                        if (!item.savedPath.isNullOrBlank()) append(" · ${item.savedPath}")
                    }
                    holder.secondaryAction.visibility = View.GONE
                    holder.primaryAction.visibility = View.VISIBLE
                    holder.primaryAction.text = "移除"
                    holder.primaryAction.setTextColor(ContextCompat.getColor(ctx, R.color.nx_on_surface_variant))
                    holder.primaryAction.setOnClickListener { onRemove(item) }
                }

                DownloadTaskStatus.FAILED -> {
                    holder.percentBadge.text = "失败"
                    holder.percentBadge.setTextColor(ContextCompat.getColor(ctx, R.color.nx_error))
                    holder.progressBar.visibility = View.GONE
                    holder.detail.setTextColor(ContextCompat.getColor(ctx, R.color.nx_error))
                    holder.detail.text = item.errorMessage?.takeIf { it.isNotBlank() } ?: "下载失败"
                    holder.secondaryAction.visibility = View.VISIBLE
                    holder.secondaryAction.text = "移除"
                    holder.secondaryAction.setTextColor(ContextCompat.getColor(ctx, R.color.nx_on_surface_variant))
                    holder.secondaryAction.setOnClickListener { onRemove(item) }
                    holder.primaryAction.visibility = View.VISIBLE
                    holder.primaryAction.text = "重试"
                    holder.primaryAction.setTextColor(ContextCompat.getColor(ctx, R.color.nx_primary))
                    holder.primaryAction.setOnClickListener { onRetry(item) }
                }

                DownloadTaskStatus.CANCELLED -> {
                    holder.percentBadge.text = "已取消"
                    holder.percentBadge.setTextColor(ContextCompat.getColor(ctx, R.color.nx_on_surface_variant))
                    holder.progressBar.visibility = View.GONE
                    holder.detail.setTextColor(ContextCompat.getColor(ctx, R.color.nx_on_surface_variant))
                    holder.detail.text = "已取消下载"
                    holder.secondaryAction.visibility = View.VISIBLE
                    holder.secondaryAction.text = "移除"
                    holder.secondaryAction.setTextColor(ContextCompat.getColor(ctx, R.color.nx_on_surface_variant))
                    holder.secondaryAction.setOnClickListener { onRemove(item) }
                    holder.primaryAction.visibility = View.VISIBLE
                    holder.primaryAction.text = "重试"
                    holder.primaryAction.setTextColor(ContextCompat.getColor(ctx, R.color.nx_primary))
                    holder.primaryAction.setOnClickListener { onRetry(item) }
                }
            }
        }
    }

    private object DIFF : DiffUtil.ItemCallback<DownloadTask>() {
        val PAYLOAD_PROGRESS = Any()

        override fun areItemsTheSame(oldItem: DownloadTask, newItem: DownloadTask): Boolean =
            oldItem.id == newItem.id

        override fun areContentsTheSame(oldItem: DownloadTask, newItem: DownloadTask): Boolean =
            oldItem == newItem

        override fun getChangePayload(oldItem: DownloadTask, newItem: DownloadTask): Any? {
            return if (oldItem.status == newItem.status &&
                oldItem.status == DownloadTaskStatus.DOWNLOADING
            ) PAYLOAD_PROGRESS else null
        }
    }
}
