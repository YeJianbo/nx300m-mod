/*
 * Shared format selection; the existing file list and download path are preserved.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
package com.nxwa.nxconnect.ui

import android.view.LayoutInflater
import android.widget.Toast
import androidx.appcompat.app.AppCompatActivity
import androidx.core.content.ContextCompat
import com.google.android.material.card.MaterialCardView
import com.nxwa.nxconnect.R
import com.nxwa.nxconnect.NxApp
import com.nxwa.nxconnect.data.DownloadFormat
import com.nxwa.nxconnect.data.MediaEntry
import com.nxwa.nxconnect.data.MediaGroup
import com.nxwa.nxconnect.databinding.DialogDownloadFormatBinding
import com.nxwa.nxconnect.net.NxCamera
import com.nxwa.nxconnect.transfer.AutoTransferWatch
import com.nxwa.nxconnect.transfer.CardOrigin
import com.nxwa.nxconnect.transfer.CardProbeDecision
import com.nxwa.nxconnect.transfer.CardProbeState
import com.nxwa.nxconnect.transfer.DownloadConnectionTokens
import com.nxwa.nxconnect.transfer.DownloadService
import androidx.lifecycle.lifecycleScope
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.launch

object MediaDownloads {
    /**
     * The actual displayed-list source a selection was made on, frozen at
     * selection time. The mutable per-camera card cache is never consulted
     * to build or upgrade this binding.
     */
    data class DownloadSource(
        val camera: NxCamera,
        val cameraIdentity: String,
        val cardIdentity: String?,
        val cardOrigin: CardOrigin,
        val valid: Boolean,
    )
    private fun sizeText(files: List<MediaEntry>): String =
        if (files.all { it.size >= 0 }) MediaEntry.formatSize(files.sumOf { it.size }).orEmpty() else "大小未知"

    fun buildGroupLabels(files: List<MediaEntry>, groups: List<MediaGroup>): Map<String, String?> {
        if (files.isEmpty()) return emptyMap()
        val pathSet = files.map { it.relPath }.toSet()
        val labels = mutableMapOf<String, String?>()
        for (group in groups) {
            val pairedSelected = group.paired &&
                group.jpeg?.relPath in pathSet &&
                group.raw?.relPath in pathSet
            for (file in group.files) {
                if (file.relPath in pathSet) {
                    labels[file.relPath] = if (pairedSelected) "RAW+JPG" else file.kindLabel
                }
            }
        }
        for (file in files) {
            if (file.relPath !in labels) {
                labels[file.relPath] = file.kindLabel
            }
        }
        return labels
    }

    /**
     * Enqueues [files] bound to [source]. Returns false without enqueueing
     * when the source is missing/invalid or no longer matches this camera
     * instance and identity, so callers must not clear the selection or
     * claim the download was queued in that case.
     */
    fun startDownload(
        activity: AppCompatActivity,
        camera: NxCamera,
        files: List<MediaEntry>,
        lensMetadata: String? = null,
        groups: List<MediaGroup> = emptyList(),
        source: DownloadSource? = null,
    ): Boolean {
        if (files.isEmpty()) return false
        if (source == null || !source.valid || source.camera !== camera ||
            source.cameraIdentity != camera.downloadIdentity
        ) {
            Toast.makeText(activity, "来源已改变，请重新选择照片", Toast.LENGTH_SHORT).show()
            return false
        }
        // False when every file was already queued from this source; callers
        // then keep their selection instead of claiming a new enqueue.
        return DownloadService.start(
            ctx = activity,
            ip = camera.ip,
            cameraIdentity = source.cameraIdentity,
            cardIdentity = source.cardIdentity,
            cardOrigin = source.cardOrigin,
            connectionToken = DownloadConnectionTokens.tokenFor(camera),
            entries = files,
            lensMetadata = lensMetadata,
            groupLabelsByPath = buildGroupLabels(files, groups),
        )
    }

    /**
     * Fresh-probe check of [source] for this click; null means the source still holds.
     * Reused by the viewer for share/sync/restore: a probe failure is never a pass,
     * and a tokenless source never adopts a token that appears later.
     */
    internal suspend fun freshSourceFailure(camera: NxCamera, source: DownloadSource?): CardProbeDecision? {
        if (source == null || !source.valid || source.camera !== camera ||
            source.cameraIdentity != camera.downloadIdentity
        ) {
            return CardProbeDecision.MISMATCH
        }
        var probeState = CardProbeState.SUPPORTED
        var seenCard: String? = null
        try {
            val snapshot = camera.mediaChanges()
            if (snapshot == null) {
                probeState = CardProbeState.UNSUPPORTED
            } else {
                seenCard = snapshot.cardId
            }
        } catch (e: CancellationException) {
            throw e
        } catch (_: Exception) {
            probeState = CardProbeState.FAILED
        }
        val decision = AutoTransferWatch.downloadCardDecision(
            boundCardId = source.cardIdentity,
            origin = source.cardOrigin,
            seenToken = seenCard,
            probeState = probeState,
            sameConnection = source.camera === camera,
        )
        return decision.takeUnless { it == CardProbeDecision.ALLOW }
    }

    fun choose(
        activity: AppCompatActivity,
        groups: List<MediaGroup>,
        source: DownloadSource? = null,
        onDownload: (List<MediaEntry>, String?) -> Unit
    ) {
        if (groups.isEmpty()) return
        val camera = NxApp.camera ?: return
        val hasJpeg = groups.any { it.jpeg != null }
        val hasRaw = groups.any { it.raw != null }

        fun download(files: List<MediaEntry>) {
            // The chooser can outlive a connection; never apply old paths or edits to a new camera.
            if (NxApp.camera !== camera) {
                Toast.makeText(activity, "相机连接已改变，请重新选择下载", Toast.LENGTH_SHORT).show()
                return
            }
            // Re-verify the frozen displayed-list source against a fresh probe
            // at confirm time. On failure nothing is enqueued and the caller's
            // selection survives (the callback is never invoked).
            activity.lifecycleScope.launch {
                val failure = freshSourceFailure(camera, source)
                if (NxApp.camera !== camera) {
                    Toast.makeText(activity, "相机连接已改变，请重新选择下载", Toast.LENGTH_SHORT).show()
                    return@launch
                }
                if (failure != null) {
                    Toast.makeText(
                        activity,
                        if (failure == CardProbeDecision.MISMATCH) "来源已改变，请重新选择照片"
                        else "无法核对当前卡，请稍后重试",
                        Toast.LENGTH_SHORT,
                    ).show()
                    return@launch
                }
                // Migrate paired edits only for the actual RAWs being exported,
                // scoped to the same frozen source as this download.
                val editScope = source?.let { PhotoEdits.scope(it) }
                val paths = files.map { it.relPath }.toSet()
                groups.forEach { group ->
                    val raw = group.raw
                    if (raw?.ext == "srw" && raw.relPath in paths && PhotoEdits.get(activity, raw, editScope) == null &&
                        group.jpeg?.let { PhotoEdits.get(activity, it, editScope) } != null) {
                        PhotoEdits.update(activity, group, "{}", editScope)
                    }
                }
                onDownload(files, null)
            }
        }

        if (hasJpeg && hasRaw) {
            val dialog = NxBottomSheetDialog(activity)
            val binding = DialogDownloadFormatBinding.inflate(LayoutInflater.from(activity))
            dialog.setContentView(binding.root)

            val jpegFiles = groups.flatMap { it.downloadFiles(DownloadFormat.JPEG) }.distinctBy { it.relPath }
            val rawFiles = groups.flatMap { it.downloadFiles(DownloadFormat.RAW) }.distinctBy { it.relPath }
            val bothFiles = groups.flatMap { it.downloadFiles(DownloadFormat.BOTH) }.distinctBy { it.relPath }

            binding.txtJpegSize.text = "${jpegFiles.size} 个文件 · ${sizeText(jpegFiles)}"
            binding.txtRawSize.text = "${rawFiles.size} 个文件 · ${sizeText(rawFiles)}"
            binding.txtBothSize.text = "${bothFiles.size} 个文件 · ${sizeText(bothFiles)}"

            var selectedFormat = DownloadFormat.JPEG

            fun updateSelection(format: DownloadFormat) {
                selectedFormat = format
                binding.rbJpeg.isChecked = (format == DownloadFormat.JPEG)
                binding.rbRaw.isChecked = (format == DownloadFormat.RAW)
                binding.rbBoth.isChecked = (format == DownloadFormat.BOTH)

                fun highlightCard(card: MaterialCardView, selected: Boolean) {
                    val background = ContextCompat.getColor(
                        activity,
                        if (selected) R.color.nx_surface_variant else R.color.nx_surface
                    )
                    card.setCardBackgroundColor(background)
                    card.strokeWidth = 0
                }

                highlightCard(binding.cardJpeg, format == DownloadFormat.JPEG)
                highlightCard(binding.cardRaw, format == DownloadFormat.RAW)
                highlightCard(binding.cardBoth, format == DownloadFormat.BOTH)
            }

            updateSelection(DownloadFormat.JPEG)

            binding.cardJpeg.setOnClickListener { updateSelection(DownloadFormat.JPEG) }
            binding.cardRaw.setOnClickListener { updateSelection(DownloadFormat.RAW) }
            binding.cardBoth.setOnClickListener { updateSelection(DownloadFormat.BOTH) }

            NxMotion.touchBounce(binding.btnConfirmDownload)
            binding.btnCancelDownload.setOnClickListener { dialog.dismiss() }

            binding.btnConfirmDownload.setOnClickListener {
                dialog.dismiss()
                val targetFiles = when (selectedFormat) {
                    DownloadFormat.JPEG -> jpegFiles
                    DownloadFormat.RAW -> rawFiles
                    DownloadFormat.BOTH -> bothFiles
                }
                download(targetFiles)
            }

            dialog.show()
        } else {
            val allFiles = groups.flatMap { it.files }.distinctBy { it.relPath }
            download(allFiles)
        }
    }
}
