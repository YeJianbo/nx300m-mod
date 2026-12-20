// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.net

import java.nio.ByteBuffer
import java.nio.charset.CharacterCodingException
import java.nio.charset.CodingErrorAction
import java.nio.charset.StandardCharsets

/**
 * OTG 菜单升级计划：与 tools/update_release_card.py 的 load_update 逐项对齐。
 *
 * 纯逻辑：卡上状态全部由 [Inputs] 注入（摘要 / 类型 / 小文件内容），离线夹具可完整验证。
 * 任一条件不满足抛 [NxException] 且不产生任何写入计划；个人数据路径（looks.txt、
 * looks-cycle.txt、lenses.txt、looks/、.state/）被结构性排除在写入集合之外。
 */
object OtgUpgrade {
    const val MENU = "nx300m-mod/bin/nxui.arm"
    const val FN_MENU = "nx300m-mod/fn-panel/bin/nxui.arm"
    const val FN_FORWARDER = "nx300m-mod/fn-panel/mfw-panel-actions.sh"
    const val RESTART = "nx300m-mod/RESTART_SERVICE"
    const val RUNTIME_LIST = "nx300m-mod/runtime-files.list"
    const val FULL_UPGRADE_HINT = "请改用完整升级包（NX300M-MOD-Upgrade 或完整 SD 包）"

    val LEGACY_CONTROL_TARGETS = setOf(
        "nx300m-mod/lut-panel.sh",
        "nx300m-mod/smartfilter-preview.sh",
        "nx300m-mod/bin/smartfilter_probe_launcher.arm",
        "nx300m-mod/ipcs-diagnostic/bin/smartfilter_probe_launcher.arm",
    )
    val HELPER_TARGETS = setOf(
        "nx300m-mod/gui_debug.NX300M",
        "nx300m-mod/mfw-panel-actions.sh",
        "nx300m-mod/bin/body_status_probe.arm",
    )
    val MENU_TARGETS = setOf(
        "nx300m-mod/gui_mfw.NX300M",
        "nx300m-mod/fn-panel/gui_mfw.NX300M",
        "nx300m-mod/fn-panel/gui_debug.NX300M",
    )
    val CORE_RUNTIME = setOf(
        "common.sh", "start.sh", "stop.sh", "service.sh", "mfw-ram-stage.sh",
        "bin/ram_asset_verify.arm", "bin/nx-remote-controller.arm", "bin/nxui.arm",
        "fonts/fonts.conf.in", "mfw-services.sh", "mfw-panel.sh",
        "mfw-panel-actions.sh", "gui_mfw.NX300M",
    )
    private val USER_FILES = setOf(
        "nx300m-mod/looks.txt", "nx300m-mod/looks-cycle.txt", "nx300m-mod/lenses.txt",
    )
    private val RUNTIME_MARKERS = setOf("DISABLED", "NO_PANEL_SHORTCUT", "TRACE_HTTP", "RESTART_SERVICE")
    private val invalidRuntimeChar = Regex("[^A-Za-z0-9_./-]")

    enum class Stat { FILE, DIRECTORY, ABSENT }

    class CardView(
        /** 文件摘要；不存在返回 null；路径是目录时抛 NxException。 */
        val hashOf: (String) -> String?,
        /** 路径类型：普通文件 / 目录 / 不存在。 */
        val statOf: (String) -> Stat,
        /** 小文件内容（runtime-files.list）；不存在返回 null。 */
        val bytesOf: (String) -> ByteArray?,
    )

    data class Plan(
        val version: String,
        val schema: Int,
        val complete: Boolean,
        val menu11: Boolean,
        /** 按写入顺序排列的负载目标（不含 runtime-files.list 与 RESTART_SERVICE）。 */
        val payloadTargets: List<String>,
        /** 需要追加补齐时的新 runtime-files.list 内容；null 表示不改清单。 */
        val runtimeListBytes: ByteArray?,
        val requiresCount: Int,
    )

    fun validRuntimeEntry(line: String): Boolean {
        if (line.isEmpty() || invalidRuntimeChar.containsMatchIn(line)) return false
        val parts = line.split('/')
        if (parts.any { it.isEmpty() || it == "." || it == ".." }) return false
        if (parts[0] == ".state" || parts[0].startsWith(".runtime-")) return false
        return line !in RUNTIME_MARKERS
    }

    fun plan(pkg: ModRelease.Package, card: CardView): Plan {
        if (pkg.model != null && pkg.model != "NX300M") {
            throw NxException("升级包适用机型不符：${pkg.model}；没有写卡。")
        }
        if (pkg.firmware != null && pkg.firmware != "1.15") {
            throw NxException("升级包适用固件不符：${pkg.firmware}；没有写卡。")
        }
        // 基线先行核对：与桌面脚本一致，任何 requires 不符都在产生写入计划前拒绝。
        pkg.requires.forEach { (name, expected) ->
            val actual = card.hashOf(name)
            if (actual != expected) {
                throw NxException("版本不匹配或文件缺失：$name；没有写卡。")
            }
        }
        if (card.statOf(MENU) != Stat.FILE) {
            throw NxException("卡上缺少现有菜单程序；没有写卡。")
        }
        if (pkg.schema == 1) {
            guardPersonalData(setOf(MENU))
            if (pkg.payloadBytes[MENU] == null) throw NxException("升级包缺少菜单负载字节")
            return Plan(pkg.version, 1, complete = false, menu11 = false, listOf(MENU), null, pkg.requires.size)
        }
        val payloadTargets = pkg.payload.keys
        val completePayload = setOf(MENU) + LEGACY_CONTROL_TARGETS + HELPER_TARGETS
        val menuPayload = completePayload + MENU_TARGETS
        val legacyPayload = setOf(MENU) + LEGACY_CONTROL_TARGETS
        var complete = false
        var menu11 = false
        val replaceTargets: Set<String> = when (payloadTargets) {
            setOf(MENU, FN_MENU) -> setOf(MENU, FN_MENU)
            menuPayload -> {
                complete = true; menu11 = true
                LEGACY_CONTROL_TARGETS + HELPER_TARGETS + MENU_TARGETS
            }
            completePayload -> {
                complete = true
                LEGACY_CONTROL_TARGETS + HELPER_TARGETS
            }
            legacyPayload -> LEGACY_CONTROL_TARGETS
            else -> throw NxException("升级包目标文件集合不受支持；$FULL_UPGRADE_HINT；没有写卡。")
        }
        if (pkg.replaces.keys != replaceTargets) {
            throw NxException("升级清单替换集合与负载不匹配；没有写卡。")
        }
        val stampValid = pkg.runtimeHelpers != null &&
            pkg.runtimeHelpers.size == HELPER_TARGETS.size &&
            pkg.runtimeHelpers.toSet() == HELPER_TARGETS
        if ((complete && !stampValid) || (!complete && pkg.runtimeHelpers != null)) {
            throw NxException("菜单包未带齐机身状态页所需文件；$FULL_UPGRADE_HINT；没有写卡。")
        }
        if (menu11) {
            if (FN_FORWARDER !in pkg.requires) {
                throw NxException("菜单包缺少 Fn 转发脚本基线：$FN_FORWARDER；$FULL_UPGRADE_HINT；没有写卡。")
            }
            if (card.statOf(FN_FORWARDER) != Stat.FILE) {
                throw NxException("Fn 转发脚本在卡上不可用：$FN_FORWARDER；$FULL_UPGRADE_HINT；没有写卡。")
            }
        }
        // runtime-files.list 与 RAM 预检
        val stagedBytes = card.bytesOf(RUNTIME_LIST)
            ?: throw NxException("RAM 资源清单缺失，无法确认仅更新菜单的安全性；$FULL_UPGRADE_HINT；没有写卡。")
        val stagedText = decodeAsciiStrict(stagedBytes)
            ?: throw NxException("RAM 资源清单无效，无法补齐机身状态页文件；$FULL_UPGRADE_HINT；没有写卡。")
        val payloadRelative = payloadTargets.map { it.removePrefix("nx300m-mod/") }.toSet()
        var runtimeListBytes: ByteArray? = null
        if (complete) {
            if (stagedBytes.isNotEmpty() &&
                (stagedBytes.last() != '\n'.code.toByte() ||
                    stagedBytes.any { it == '\r'.code.toByte() || it == 0x0b.toByte() || it == 0x0c.toByte() ||
                        it == 0x1c.toByte() || it == 0x1d.toByte() || it == 0x1e.toByte() })) {
                throw NxException("RAM 资源清单无效，无法补齐机身状态文件；$FULL_UPGRADE_HINT；没有写卡。")
            }
            val stagedLines = if (stagedText.isEmpty()) emptyList()
                else stagedText.removeSuffix("\n").split('\n')
            val staged = stagedLines.toSet()
            if (stagedLines.isEmpty() || !(staged + payloadRelative).containsAll(CORE_RUNTIME)) {
                throw NxException("RAM 资源清单缺少核心运行文件，无法补齐机身状态页文件；$FULL_UPGRADE_HINT；没有写卡。")
            }
            if (staged.size != stagedLines.size || stagedLines.any { !validRuntimeEntry(it) }) {
                throw NxException("RAM 资源清单无效，无法补齐机身状态页文件；$FULL_UPGRADE_HINT；没有写卡。")
            }
            CORE_RUNTIME.minus(payloadRelative).sorted().forEach { relative ->
                if (card.statOf("nx300m-mod/$relative") != Stat.FILE) {
                    throw NxException("RAM 清单核心文件在卡上不可用：nx300m-mod/$relative；$FULL_UPGRADE_HINT；没有写卡。")
                }
            }
            val fnRelative = FN_FORWARDER.removePrefix("nx300m-mod/")
            val listRequired = payloadRelative + if (menu11) setOf(fnRelative) else emptySet()
            val missingStaged = (listRequired - staged).sorted()
            if (missingStaged.isNotEmpty()) {
                runtimeListBytes = (stagedLines + missingStaged).joinToString("\n", postfix = "\n")
                    .toByteArray(StandardCharsets.US_ASCII)
            }
        } else {
            val staged = stagedText.lineSequence().toSet()
            if (!staged.containsAll(payloadRelative)) {
                throw NxException("RAM 资源清单不匹配；没有写卡。")
            }
        }
        // 替换基线：与桌面脚本一致，null 接受项允许文件缺失，目录冒充文件直接拒绝。
        pkg.replaces.forEach { (name, accepted) ->
            when (card.statOf(name)) {
                Stat.DIRECTORY -> throw NxException(
                    "控制文件不是普通文件：$name；没有写卡。当前卡基线无法仅靠菜单升级，$FULL_UPGRADE_HINT。")
                Stat.ABSENT -> if (name !in pkg.replacesAllowAbsent) {
                    throw NxException("控制文件版本不匹配：$name；没有写卡。当前卡基线无法仅靠菜单升级，$FULL_UPGRADE_HINT。")
                }
                Stat.FILE -> {
                    val actual = card.hashOf(name)
                    if (actual !in accepted) {
                        throw NxException("控制文件版本不匹配：$name；没有写卡。当前卡基线无法仅靠菜单升级，$FULL_UPGRADE_HINT。")
                    }
                }
            }
        }
        guardPersonalData(payloadTargets)
        pkg.payloadTargetsBytesCheck()
        return Plan(
            pkg.version, pkg.schema, complete, menu11,
            payloadTargets.sorted(), runtimeListBytes, pkg.requires.size,
        )
    }

    private fun guardPersonalData(targets: Set<String>) {
        targets.forEach { target ->
            if (target in USER_FILES || target.contains("/looks/") || target.contains("/.state/") ||
                !target.startsWith("nx300m-mod/")) {
                throw NxException("升级计划包含不允许写入的路径：$target")
            }
        }
    }

    private fun ModRelease.Package.payloadTargetsBytesCheck() {
        if (payload.keys.any { it !in payloadBytes }) {
            throw NxException("升级包缺少负载字节，无法写入")
        }
    }

    private fun decodeAsciiStrict(bytes: ByteArray): String? = try {
        StandardCharsets.US_ASCII.newDecoder()
            .onMalformedInput(CodingErrorAction.REPORT)
            .onUnmappableCharacter(CodingErrorAction.REPORT)
            .decode(ByteBuffer.wrap(bytes)).toString()
    } catch (error: CharacterCodingException) {
        null
    }
}
