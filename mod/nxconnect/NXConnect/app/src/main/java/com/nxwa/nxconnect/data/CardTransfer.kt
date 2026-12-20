// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.data

import android.content.Context
import java.io.File
import java.security.MessageDigest
import java.text.SimpleDateFormat
import java.util.Date
import java.util.Locale
import java.util.UUID

/** 卡文件访问面：事务引擎只依赖它，SAF 实现在 [SafCardAccess]。 */
interface CardFileAccess {
    /** 目标卡身份：同一张卡重插不变，换卡必变。 */
    fun fingerprint(): String

    fun label(): String

    /** 卡上可用字节；未知返回 null（引擎拒绝写入）。 */
    fun freeBytes(): Long?

    fun stat(path: String): CardLutLibrary.ConfigStat

    fun size(path: String): Long?

    /** 摘要；不存在返回 null。 */
    fun sha256(path: String): String?

    /** 把卡上文件抄到手机暂存文件，返回其摘要。 */
    fun copyTo(path: String, target: File): String

    /** 把手机暂存文件写入卡并回读校验摘要（只用于本事务临时文件，不直接截断目标）。 */
    fun writeFrom(path: String, source: File, expectedSha256: String)

    /** 同目录改名；目标名必须不存在，成功后双向核实。 */
    fun rename(path: String, newName: String): Boolean

    /** 只删普通文件并回读确认缺失；目录拒绝（deleteDocument 对目录是递归删除）。 */
    fun deleteFile(path: String): Boolean

    /** 卡上文件内容是否恰为 [source] 的前缀（含全等）。 */
    fun matchesPrefix(path: String, source: File): Boolean
}

class SafCardAccess(private val card: CardLutLibrary) : CardFileAccess {
    override fun fingerprint(): String = card.cardFingerprint()
    override fun label(): String = card.cardLabel()
    override fun freeBytes(): Long? = card.configFreeBytes()
    override fun stat(path: String): CardLutLibrary.ConfigStat = card.configStat(path)
    override fun size(path: String): Long? = card.configSize(path)
    override fun sha256(path: String): String? =
        runCatching { card.configSha256(path) }.getOrNull()
    override fun copyTo(path: String, target: File): String = card.copyConfigToFile(path, target)
    override fun writeFrom(path: String, source: File, expectedSha256: String) =
        card.writeConfigFromFile(path, source, expectedSha256)
    override fun rename(path: String, newName: String): Boolean = card.renameConfig(path, newName)
    override fun deleteFile(path: String): Boolean = card.deleteConfigFile(path)
    override fun matchesPrefix(path: String, source: File): Boolean =
        card.configMatchesPrefix(path, source)
}

class TransferException(message: String) : Exception(message)

/**
 * 卡写入事务日志（T07/T08）：任何写卡动作先在手机上备齐回滚材料再动手。
 *
 * 可恢复写入协议（防 wt 截断半写）：每项写入先把 inFlight（路径、方向、
 * 同目录临时名、被移开文件的名、源/原摘要）落盘，再写同目录临时文件并
 * 回读校验，随后改名发布（目标先改名到 displaced 名，临时文件改名为目标名，
 * 最后删 displaced）。任一步中断后，resolveInFlight 只按 journal 记录的
 * 三个名字与各自摘要收敛：已发布则清理收尾，未发布则恢复原文件，中间态
 * 补完发布；任何与记录不符的内容都拒绝，不把外部改动当半写处理。
 * 回滚中断后状态停留在 rolling-back，只能继续回滚方向。
 * 回滚从不删除目录（空目录保留），删文件一律经 deleteFile 回读确认。
 */
class CardTransfer(private val root: File) {

    data class PlannedWrite(
        val path: String,
        /** 手机上的新内容文件（prepare 时移入/抄入事务目录）。 */
        val source: File,
        val sha256: String,
        val size: Long,
    )

    data class TxFile(
        val path: String,
        val newSha256: String,
        val newSize: Long,
        val existed: Boolean,
        val oldSha256: String?,
    )

    data class InFlight(
        val path: String,
        val direction: String,
        val tempName: String,
        val displacedName: String?,
        val sourceSha: String,
        /** 写入开始时目标文件摘要；目标原本不存在时为 null。旧版半写恢复时为当时的半写摘要。 */
        val beforeSha: String?,
    ) {
        fun tempPath(): String = sibling(path, tempName)
        fun displacedPath(): String? = displacedName?.let { sibling(path, it) }
        companion object {
            fun sibling(path: String, name: String): String {
                val parent = path.substringBeforeLast('/', "")
                return if (parent.isEmpty()) name else "$parent/$name"
            }
        }
    }

    data class Transaction(
        val rootDir: File,
        val id: String,
        val kind: String,
        val state: String,
        val fingerprint: String,
        val cardLabel: String,
        val createdAt: String,
        /** 写入顺序（调用方决定，如目录最后、RESTART 最后）。 */
        val files: List<TxFile>,
        val dirsCreated: List<String>,
        val done: Set<String>,
        val detail: String = "",
        val inFlight: InFlight? = null,
        val rolledBack: Set<String> = emptySet(),
    ) {
        val dir: File get() = File(rootDir, id)
        fun stagedFile(path: String): File = File(dir, "new/$path")
        fun backupFile(path: String): File = File(dir, "backup/$path")
    }

    init {
        root.mkdirs()
    }

    fun listTransactions(): List<Transaction> = root.listFiles()
        ?.filter { it.isDirectory }
        ?.mapNotNull { dir ->
            val journal = File(dir, "journal.json")
            runCatching { parseJournal(journal.readText(Charsets.UTF_8)) }.getOrNull()
        }
        ?.sortedByDescending(Transaction::createdAt)
        ?: emptyList()

    fun load(id: String): Transaction {
        val journal = File(File(root, id), "journal.json")
        require(journal.isFile) { "事务记录不存在：$id" }
        return parseJournal(journal.readText(Charsets.UTF_8))
    }

    /** 备齐回滚材料并落盘。校验：路径互不重复、目标卡指纹、空间。未通过不写卡。 */
    fun prepare(
        kind: String,
        card: CardFileAccess,
        writes: List<PlannedWrite>,
        detail: String = "",
        onProgress: (String) -> Unit = {},
    ): Transaction {
        require(writes.isNotEmpty()) { "没有需要写入的文件" }
        require(writes.map(PlannedWrite::path).distinct().size == writes.size) { "写入清单有重复文件" }
        val free = card.freeBytes()
            ?: throw TransferException("无法确认卡上剩余空间，已拒绝写入")
        val txId = "tx-" + SimpleDateFormat("yyyyMMdd'T'HHmmssSSS", Locale.ROOT).format(Date()) +
            "-" + UUID.randomUUID().toString().take(6)
        val dir = File(root, txId)
        val newDir = File(dir, "new").apply { mkdirs() }
        val backupDir = File(dir, "backup").apply { mkdirs() }
        try {
            val fingerprint = card.fingerprint()
            // 先只读核对目标与空间；通过后才移动暂存文件、抄备份（失败不毁调用方暂存）。
            val files = ArrayList<TxFile>()
            val dirsCreated = LinkedHashSet<String>()
            var neededBytes = 0L
            writes.forEach { write ->
                require(write.source.isFile) { "暂存文件缺失：${write.path}" }
                require(sha256File(write.source) == write.sha256) { "暂存文件摘要不一致：${write.path}" }
                when (card.stat(write.path)) {
                    CardLutLibrary.ConfigStat.DIRECTORY ->
                        throw TransferException("卡上路径不是普通文件：${write.path}")
                    CardLutLibrary.ConfigStat.FILE -> {
                        val oldSha = card.sha256(write.path)
                            ?: throw TransferException("卡上文件消失：${write.path}")
                        files += TxFile(write.path, write.sha256, write.size, existed = true, oldSha256 = oldSha)
                        if (oldSha != write.sha256) {
                            // 发布瞬间同目录并存新临时文件与被移开的旧文件，按两者之和预留。
                            neededBytes += write.size + (card.size(write.path) ?: write.size)
                        }
                    }
                    CardLutLibrary.ConfigStat.ABSENT -> {
                        files += TxFile(write.path, write.sha256, write.size, existed = false, oldSha256 = null)
                        neededBytes += write.size
                        ancestorDirs(write.path).forEach { ancestor ->
                            if (card.stat(ancestor) == CardLutLibrary.ConfigStat.ABSENT) {
                                dirsCreated += ancestor
                            }
                        }
                    }
                }
            }
            if (free < neededBytes) {
                throw TransferException(
                    "卡上空间不足：还需约 ${neededBytes / 1024} KiB，剩余 ${free / 1024} KiB")
            }
            files.forEach { file ->
                onProgress("备份当前文件：${file.path}")
                val staged = File(newDir, file.path)
                staged.parentFile?.mkdirs()
                val write = writes.first { it.path == file.path }
                moveOrCopy(write.source, staged)
                if (file.existed) {
                    val backup = File(backupDir, file.path)
                    backup.parentFile?.mkdirs()
                    val copiedSha = card.copyTo(file.path, backup)
                    require(copiedSha == file.oldSha256) { "备份时卡上文件发生变化：${file.path}" }
                }
            }
            val tx = Transaction(
                rootDir = root,
                id = txId,
                kind = kind,
                state = STATE_PREPARED,
                fingerprint = fingerprint,
                cardLabel = card.label(),
                createdAt = SimpleDateFormat("yyyy-MM-dd'T'HH:mm:ss", Locale.ROOT).format(Date()),
                files = files,
                dirsCreated = dirsCreated.toList(),
                done = files.filter { it.existed && it.oldSha256 == it.newSha256 }.map(TxFile::path).toSet(),
                detail = detail,
            )
            save(tx)
            return tx
        } catch (error: Throwable) {
            // 尚未写卡：整目录删除，不留无法恢复的半截事务。
            dir.deleteRecursively()
            throw error
        }
    }

    /** 执行（或继续）写入。回滚方向的事务拒绝正向；计划外内容拒绝并停留在 interrupted。 */
    fun apply(
        tx: Transaction,
        card: CardFileAccess,
        resume: Boolean = false,
        onProgress: (String) -> Unit = {},
    ): Transaction {
        checkFingerprint(tx, card)
        if (tx.state == STATE_ROLLING_BACK || tx.state == STATE_ROLLED_BACK ||
            tx.inFlight?.direction == DIR_ROLLBACK || tx.rolledBack.isNotEmpty()) {
            throw TransferException("事务已进入回滚，不能继续正向写入")
        }
        val legacyResume = resume && tx.inFlight == null &&
            tx.state in setOf(STATE_INTERRUPTED, STATE_APPLYING)
        var current = tx.copy(state = STATE_APPLYING)
        save(current)
        try {
            current = resolveInFlight(current, card)
            if (resume) recheckDoneForward(current, card)
            tx.files.forEach { file ->
                if (file.path in current.done) return@forEach
                if (card.stat(file.path) == CardLutLibrary.ConfigStat.DIRECTORY) {
                    throw TransferException("卡上路径不是普通文件：${file.path}")
                }
                val nowSha = card.sha256(file.path)
                val beforeSha: String? = when {
                    nowSha == file.newSha256 -> {
                        current = current.copy(done = current.done + file.path)
                        save(current)
                        return@forEach
                    }
                    !file.existed && nowSha == null -> null
                    file.existed && nowSha == file.oldSha256 -> file.oldSha256
                    legacyResume && nowSha != null &&
                        card.matchesPrefix(file.path, current.stagedFile(file.path)) -> nowSha
                    else -> throw TransferException(
                        "文件已变化，无法继续：${file.path}；卡上内容不是备份中的版本")
                }
                onProgress("写入：${file.path}")
                current = publishWrite(
                    current, card, file, DIR_APPLY,
                    current.stagedFile(file.path), file.newSha256, beforeSha, onProgress,
                )
            }
            tx.files.forEach { file ->
                if (card.sha256(file.path) != file.newSha256) {
                    throw TransferException("写入后回读不一致：${file.path}，事务未完成")
                }
            }
            val committed = current.copy(state = STATE_COMMITTED, inFlight = null)
            save(committed)
            return committed
        } catch (error: Throwable) {
            persistWithState(current, STATE_INTERRUPTED)
            throw error
        }
    }

    fun resume(tx: Transaction, card: CardFileAccess, onProgress: (String) -> Unit = {}): Transaction =
        apply(tx, card, resume = true, onProgress = onProgress)

    /**
     * 回滚到 prepare 时的状态：旧文件经备份完整性核实后按发布协议写回，
     * 本事务新建文件经摘要与普通文件核实后删除并回读确认缺失。
     * 从不删除目录（本事务新建的空目录保留）。中断后停留在 rolling-back，
     * 只能继续回滚。出现计划外修改逐项拒绝，不覆盖新修改。
     */
    fun rollback(
        tx: Transaction,
        card: CardFileAccess,
        onProgress: (String) -> Unit = {},
    ): Transaction {
        checkFingerprint(tx, card)
        if (tx.state == STATE_ROLLED_BACK) return tx
        val legacyRollback = tx.inFlight == null &&
            tx.state in setOf(STATE_INTERRUPTED, STATE_APPLYING)
        var current = tx.copy(state = STATE_ROLLING_BACK)
        save(current)
        try {
            current = resolveInFlight(current, card)
            recheckDoneRollback(current, card)
            tx.files.asReversed().forEach { file ->
                if (file.path in current.rolledBack) return@forEach
                if (card.stat(file.path) == CardLutLibrary.ConfigStat.DIRECTORY) {
                    throw TransferException("卡上路径不是普通文件，拒绝处理：${file.path}")
                }
                val nowSha = card.sha256(file.path)
                if (file.existed) {
                    verifyBackup(current, file)
                    if (nowSha == file.oldSha256) {
                        current = current.copy(rolledBack = current.rolledBack + file.path)
                        save(current)
                        return@forEach
                    }
                    val beforeSha = when {
                        nowSha == file.newSha256 -> file.newSha256
                        legacyRollback && nowSha != null &&
                            card.matchesPrefix(file.path, current.backupFile(file.path)) -> nowSha
                        else -> throw TransferException("文件已被修改，拒绝覆盖：${file.path}")
                    }
                    onProgress("恢复：${file.path}")
                    current = publishWrite(
                        current, card, file, DIR_ROLLBACK,
                        current.backupFile(file.path), file.oldSha256!!, beforeSha, onProgress,
                    )
                } else {
                    when {
                        nowSha == null -> {
                            current = current.copy(rolledBack = current.rolledBack + file.path)
                            save(current)
                        }
                        nowSha != file.newSha256 ->
                            throw TransferException("新建文件已被修改，拒绝删除：${file.path}")
                        else -> {
                            onProgress("删除新建：${file.path}")
                            if (!card.deleteFile(file.path)) {
                                throw TransferException("删除新建文件失败或无法确认缺失：${file.path}")
                            }
                            current = current.copy(rolledBack = current.rolledBack + file.path)
                            save(current)
                        }
                    }
                }
            }
            // 不删除本事务新建目录：deleteDocument 对非空目录是递归删除，
            // 目录里可能已有用户新文件。空目录保留在卡上，无害。
            val rolled = current.copy(state = STATE_ROLLED_BACK, inFlight = null)
            save(rolled)
            return rolled
        } catch (error: Throwable) {
            persistWithState(current, STATE_ROLLING_BACK)
            throw error
        }
    }

    fun cleanup(tx: Transaction) {
        tx.dir.deleteRecursively()
    }

    // ---- 可恢复发布 ----

    /**
     * 先落盘 inFlight，再写同目录临时文件、改名发布、清理被移开的旧文件。
     * 成功返回 inFlight=null 且当前方向完成集已更新的新事务。
     */
    private fun publishWrite(
        current: Transaction,
        card: CardFileAccess,
        file: TxFile,
        direction: String,
        sourceFile: File,
        sourceSha: String,
        beforeSha: String?,
        onProgress: (String) -> Unit,
    ): Transaction {
        if (!sourceFile.isFile || sha256File(sourceFile) != sourceSha) {
            throw TransferException("本地${if (direction == DIR_APPLY) "暂存" else "备份"}摘要不符，拒绝写入：${file.path}")
        }
        val uniq = current.id.removePrefix("tx-").replace("-", "").take(10) + "-" +
            sha256Text(file.path).take(8)
        val tempName = ".nx-tx-$uniq.new"
        val displacedName = if (beforeSha != null) ".nx-tx-$uniq.old" else null
        val tempPath = InFlight.sibling(file.path, tempName)
        val displacedPath = displacedName?.let { InFlight.sibling(file.path, it) }
        val inFlight = InFlight(file.path, direction, tempName, displacedName, sourceSha, beforeSha)
        var cur = current.copy(inFlight = inFlight)
        save(cur)
        try {
            ensureTempFile(card, tempPath, sourceFile, sourceSha)
            if (displacedPath != null) {
                val targetSha = card.sha256(file.path)
                val displacedSha = card.sha256(displacedPath)
                when {
                    card.stat(file.path) == CardLutLibrary.ConfigStat.FILE && targetSha == beforeSha -> {
                        if (!card.rename(file.path, displacedName!!)) {
                            throw TransferException("替换前移开现文件失败：${file.path}")
                        }
                    }
                    card.stat(file.path) == CardLutLibrary.ConfigStat.ABSENT && displacedSha == beforeSha -> {
                        // 上一轮已在发布中间态：displaced 已经是原文件，直接续走。
                    }
                    else -> throw TransferException("文件已变化，拒绝替换：${file.path}")
                }
            } else if (card.stat(file.path) != CardLutLibrary.ConfigStat.ABSENT) {
                throw TransferException("目标路径已被占用，拒绝发布：${file.path}")
            }
            if (!card.rename(tempPath, file.path.substringAfterLast('/'))) {
                throw TransferException("发布文件失败：${file.path}")
            }
            if (card.sha256(file.path) != sourceSha) {
                throw TransferException("发布后回读不一致：${file.path}")
            }
            if (displacedPath != null) {
                if (card.sha256(displacedPath) != beforeSha) {
                    throw TransferException("被移开的文件摘要不符，拒绝清理：${displacedPath}")
                }
                if (!card.deleteFile(displacedPath)) {
                    throw TransferException("清理被移开的旧文件失败：${displacedPath}")
                }
            }
            cur = if (direction == DIR_APPLY) {
                cur.copy(inFlight = null, done = cur.done + file.path)
            } else {
                cur.copy(inFlight = null, rolledBack = cur.rolledBack + file.path)
            }
            save(cur)
            return cur
        } catch (error: Throwable) {
            save(cur) // inFlight 已在磁盘，保留不动供恢复收敛
            throw error
        }
    }

    /** 同目录临时文件：完整则复用，本事务前缀半写则覆写重来，与记录不符则拒绝。 */
    private fun ensureTempFile(
        card: CardFileAccess,
        tempPath: String,
        sourceFile: File,
        sourceSha: String,
    ) {
        when (card.stat(tempPath)) {
            CardLutLibrary.ConfigStat.DIRECTORY ->
                throw TransferException("临时路径不是普通文件：$tempPath")
            CardLutLibrary.ConfigStat.FILE -> {
                val sha = card.sha256(tempPath)
                if (sha == sourceSha) return
                if (sha == null || !card.matchesPrefix(tempPath, sourceFile)) {
                    throw TransferException("临时文件内容不属于本事务，拒绝继续：$tempPath")
                }
                card.writeFrom(tempPath, sourceFile, sourceSha)
            }
            CardLutLibrary.ConfigStat.ABSENT -> card.writeFrom(tempPath, sourceFile, sourceSha)
        }
        if (card.sha256(tempPath) != sourceSha) {
            throw TransferException("临时文件回读不一致：$tempPath")
        }
    }

    /**
     * 中断恢复收敛：按 inFlight 记录的三个名字与摘要分类处理。
     * 已发布→清理收尾并按原方向标记完成；未发布→删除已核实的本事务临时文件；
     * 发布中间态→补完发布或恢复原文件。认不出属于本事务的内容一律拒绝。
     */
    private fun resolveInFlight(current: Transaction, card: CardFileAccess): Transaction {
        val inf = current.inFlight ?: return current
        val file = current.files.firstOrNull { it.path == inf.path }
            ?: throw TransferException("事务记录与文件清单不符：${inf.path}")
        val sourceFile = if (inf.direction == DIR_APPLY) {
            current.stagedFile(inf.path)
        } else {
            verifyBackup(current, file)
            current.backupFile(inf.path)
        }
        if (!sourceFile.isFile || sha256File(sourceFile) != inf.sourceSha) {
            throw TransferException("本地内容摘要不符，拒绝恢复：${inf.path}")
        }
        val tempPath = inf.tempPath()
        val displacedPath = inf.displacedPath()
        val targetStat = card.stat(inf.path)
        val targetSha = if (targetStat == CardLutLibrary.ConfigStat.FILE) card.sha256(inf.path) else null
        val tempStat = card.stat(tempPath)
        val tempSha = if (tempStat == CardLutLibrary.ConfigStat.FILE) card.sha256(tempPath) else null
        val displacedStat = displacedPath?.let { card.stat(it) } ?: CardLutLibrary.ConfigStat.ABSENT
        val displacedSha = displacedPath?.let {
            if (displacedStat == CardLutLibrary.ConfigStat.FILE) card.sha256(it) else null
        }
        if (targetStat == CardLutLibrary.ConfigStat.DIRECTORY ||
            tempStat == CardLutLibrary.ConfigStat.DIRECTORY ||
            displacedStat == CardLutLibrary.ConfigStat.DIRECTORY) {
            throw TransferException("卡上路径不是普通文件，拒绝恢复：${inf.path}")
        }

        fun markDone(): Transaction {
            var next = current.copy(inFlight = null)
            next = if (inf.direction == DIR_APPLY) {
                next.copy(done = next.done + inf.path)
            } else {
                next.copy(rolledBack = next.rolledBack + inf.path)
            }
            save(next)
            return next
        }

        fun clearPending(): Transaction {
            val next = current.copy(inFlight = null)
            save(next)
            return next
        }

        fun tempOurs(): Boolean =
            tempStat == CardLutLibrary.ConfigStat.ABSENT ||
                tempSha == inf.sourceSha ||
                (tempStat == CardLutLibrary.ConfigStat.FILE && card.matchesPrefix(tempPath, sourceFile))

        fun deleteTempIfOurs() {
            if (tempStat == CardLutLibrary.ConfigStat.ABSENT) return
            if (!tempOurs()) {
                throw TransferException("临时文件内容不属于本事务，拒绝恢复：${inf.path}")
            }
            if (!card.deleteFile(tempPath)) {
                throw TransferException("清理临时文件失败：${inf.path}")
            }
        }

        fun deleteDisplacedVerified() {
            if (displacedPath == null) return
            if (displacedSha != inf.beforeSha) {
                throw TransferException("被移开的文件摘要不符，拒绝清理：${inf.path}")
            }
            if (!card.deleteFile(displacedPath)) {
                throw TransferException("清理被移开的旧文件失败：${inf.path}")
            }
        }

        return when {
            // 已发布：目标即源内容，清 temp/displaced（均已核实）后按原方向标记。
            targetStat == CardLutLibrary.ConfigStat.FILE && targetSha == inf.sourceSha -> {
                deleteTempIfOurs()
                deleteDisplacedVerified()
                markDone()
            }
            // 发布中间态：目标缺席，原文件在 displaced。
            targetStat == CardLutLibrary.ConfigStat.ABSENT && displacedPath != null &&
                displacedSha == inf.beforeSha -> {
                if (tempStat == CardLutLibrary.ConfigStat.FILE && tempSha == inf.sourceSha) {
                    if (!card.rename(tempPath, inf.path.substringAfterLast('/'))) {
                        throw TransferException("补完发布失败：${inf.path}")
                    }
                    if (card.sha256(inf.path) != inf.sourceSha) {
                        throw TransferException("补完发布后回读不一致：${inf.path}")
                    }
                    deleteDisplacedVerified()
                    markDone()
                } else {
                    // 临时文件缺失或只是半写：恢复原文件，放弃本次发布。
                    if (!tempOurs()) {
                        throw TransferException("临时文件内容不属于本事务，拒绝恢复：${inf.path}")
                    }
                    if (!card.rename(displacedPath, inf.path.substringAfterLast('/'))) {
                        throw TransferException("恢复原文件失败：${inf.path}")
                    }
                    if (card.sha256(inf.path) != inf.beforeSha) {
                        throw TransferException("恢复原文件后回读不一致：${inf.path}")
                    }
                    deleteTempIfOurs()
                    clearPending()
                }
            }
            // 未发布且目标本来不存在。
            targetStat == CardLutLibrary.ConfigStat.ABSENT && inf.beforeSha == null &&
                displacedPath == null -> {
                deleteTempIfOurs()
                clearPending()
            }
            // 未发布：目标还是原内容，displaced 不存在。
            targetStat == CardLutLibrary.ConfigStat.FILE && targetSha == inf.beforeSha &&
                displacedStat == CardLutLibrary.ConfigStat.ABSENT -> {
                deleteTempIfOurs()
                clearPending()
            }
            else -> throw TransferException("文件状态无法确认属于本事务，拒绝恢复：${inf.path}")
        }
    }

    private fun verifyBackup(current: Transaction, file: TxFile) {
        val backup = current.backupFile(file.path)
        if (!backup.isFile || sha256File(backup) != file.oldSha256) {
            throw TransferException("备份摘要不符，拒绝回滚：${file.path}")
        }
    }

    /** resume 前复核已完成正向项，仍为本事务写入结果才算数。 */
    private fun recheckDoneForward(current: Transaction, card: CardFileAccess) {
        current.done.forEach { path ->
            val file = current.files.firstOrNull { it.path == path }
                ?: throw TransferException("事务记录与文件清单不符：$path")
            if (card.sha256(path) != file.newSha256) {
                throw TransferException("已完成项复核不一致，拒绝继续：$path")
            }
        }
    }

    /** rollback 前复核已完成项：正向项须仍为新/旧任一已知版本，回滚项须仍为旧版本。 */
    private fun recheckDoneRollback(current: Transaction, card: CardFileAccess) {
        current.done.forEach { path ->
            val file = current.files.firstOrNull { it.path == path }
                ?: throw TransferException("事务记录与文件清单不符：$path")
            val now = card.sha256(path)
            if (now != file.newSha256 && now != file.oldSha256) {
                throw TransferException("已完成项复核不一致，拒绝回滚：$path")
            }
        }
        current.rolledBack.forEach { path ->
            val file = current.files.firstOrNull { it.path == path }
                ?: throw TransferException("事务记录与文件清单不符：$path")
            val now = card.sha256(path)
            val ok = if (file.existed) now == file.oldSha256 else now == null
            if (!ok) throw TransferException("已回滚项复核不一致，拒绝继续回滚：$path")
        }
    }

    private fun checkFingerprint(tx: Transaction, card: CardFileAccess) {
        if (card.fingerprint() != tx.fingerprint) {
            throw TransferException("打开的不是执行写入时的卡，已拒绝")
        }
    }

    /** 中断时以磁盘上最新 journal 为准补记状态（inFlight 不丢失）。 */
    private fun persistWithState(current: Transaction, state: String) {
        runCatching {
            val loaded = load(current.id)
            save(loaded.copy(state = state))
        }.onFailure {
            runCatching { save(current.copy(state = state)) }
        }
    }

    private fun ancestorDirs(path: String): List<String> {
        val parts = path.split('/')
        return (1 until parts.size).map { index -> parts.subList(0, index).joinToString("/") }
    }

    private fun moveOrCopy(source: File, target: File) {
        if (source.renameTo(target)) return
        source.inputStream().use { input -> target.outputStream().use { output -> input.copyTo(output) } }
    }

    private fun sha256File(file: File): String {
        val digest = MessageDigest.getInstance("SHA-256")
        file.inputStream().use { input ->
            val buffer = ByteArray(64 * 1024)
            while (true) {
                val count = input.read(buffer)
                if (count < 0) break
                digest.update(buffer, 0, count)
            }
        }
        return digest.digest().joinToString("") { "%02x".format(it.toInt() and 0xff) }
    }

    private fun sha256Text(text: String): String = sha256FileBytes(text.toByteArray(Charsets.UTF_8))

    private fun sha256FileBytes(bytes: ByteArray): String =
        MessageDigest.getInstance("SHA-256").digest(bytes)
            .joinToString("") { "%02x".format(it.toInt() and 0xff) }

    private fun save(tx: Transaction) {
        tx.dir.mkdirs()
        val json = journalJson(tx)
        val temp = File(tx.dir, "journal.json.tmp")
        temp.writeText(json, Charsets.UTF_8)
        val target = File(tx.dir, "journal.json")
        if (!temp.renameTo(target)) {
            temp.copyTo(target, overwrite = true)
            temp.delete()
        }
    }

    private fun journalJson(tx: Transaction): String = buildString {
        append("{\n")
        append("  \"schema\": 2,\n")
        append("  \"id\": ").append(jsonString(tx.id)).append(",\n")
        append("  \"kind\": ").append(jsonString(tx.kind)).append(",\n")
        append("  \"state\": ").append(jsonString(tx.state)).append(",\n")
        append("  \"fingerprint\": ").append(jsonString(tx.fingerprint)).append(",\n")
        append("  \"card_label\": ").append(jsonString(tx.cardLabel)).append(",\n")
        append("  \"created_at\": ").append(jsonString(tx.createdAt)).append(",\n")
        append("  \"detail\": ").append(jsonString(tx.detail)).append(",\n")
        append("  \"done\": [")
        append(tx.done.joinToString(", ") { jsonString(it) })
        append("],\n")
        append("  \"rolled_back\": [")
        append(tx.rolledBack.joinToString(", ") { jsonString(it) })
        append("],\n")
        val inf = tx.inFlight
        append("  \"in_flight\": ")
        if (inf == null) {
            append("null,\n")
        } else {
            append("{\"path\": ").append(jsonString(inf.path))
                .append(", \"direction\": ").append(jsonString(inf.direction))
                .append(", \"temp_name\": ").append(jsonString(inf.tempName))
                .append(", \"displaced_name\": ")
                .append(inf.displacedName?.let(::jsonString) ?: "null")
                .append(", \"source_sha256\": ").append(jsonString(inf.sourceSha))
                .append(", \"before_sha256\": ")
                .append(inf.beforeSha?.let(::jsonString) ?: "null")
                .append("},\n")
        }
        append("  \"dirs_created\": [")
        append(tx.dirsCreated.joinToString(", ") { jsonString(it) })
        append("],\n")
        append("  \"files\": [\n")
        tx.files.forEachIndexed { index, file ->
            append("    {\"path\": ").append(jsonString(file.path))
                .append(", \"new_sha256\": ").append(jsonString(file.newSha256))
                .append(", \"new_size\": ").append(file.newSize)
                .append(", \"existed\": ").append(file.existed)
                .append(", \"old_sha256\": ")
                .append(file.oldSha256?.let(::jsonString) ?: "null")
                .append('}')
            if (index < tx.files.size - 1) append(',')
            append('\n')
        }
        append("  ]\n}\n")
    }

    private fun parseJournal(raw: String): Transaction {
        val root = MiniJson.parseObject(raw) // 与外层属性同名，构造时用 this.root
        val schema = MiniJson.int(root, "schema")
        require(schema == 1 || schema == 2) { "事务记录版本不受支持" }
        val files = (MiniJson.arr(root["files"]) ?: error("事务记录缺少文件清单")).map { item ->
            val obj = MiniJson.obj(item) ?: error("事务记录文件项无效")
            TxFile(
                path = MiniJson.str(obj, "path") ?: error("事务记录缺少路径"),
                newSha256 = MiniJson.str(obj, "new_sha256") ?: error("事务记录缺少摘要"),
                newSize = MiniJson.long(obj, "new_size") ?: 0L,
                existed = obj["existed"] == true,
                oldSha256 = MiniJson.str(obj, "old_sha256"),
            )
        }
        val inFlight = MiniJson.obj(root["in_flight"])?.let { obj ->
            InFlight(
                path = MiniJson.str(obj, "path") ?: error("事务记录在飞项缺少路径"),
                direction = MiniJson.str(obj, "direction") ?: DIR_APPLY,
                tempName = MiniJson.str(obj, "temp_name") ?: error("事务记录在飞项缺少临时名"),
                displacedName = MiniJson.str(obj, "displaced_name"),
                sourceSha = MiniJson.str(obj, "source_sha256") ?: error("事务记录在飞项缺少摘要"),
                beforeSha = MiniJson.str(obj, "before_sha256"),
            )
        }
        return Transaction(
            rootDir = this.root,
            id = MiniJson.str(root, "id") ?: error("事务记录缺少 ID"),
            kind = MiniJson.str(root, "kind") ?: "unknown",
            state = MiniJson.str(root, "state") ?: STATE_PREPARED,
            fingerprint = MiniJson.str(root, "fingerprint") ?: "",
            cardLabel = MiniJson.str(root, "card_label") ?: "",
            createdAt = MiniJson.str(root, "created_at") ?: "",
            files = files,
            dirsCreated = MiniJson.stringList(root["dirs_created"]),
            done = MiniJson.stringList(root["done"]).toSet(),
            detail = MiniJson.str(root, "detail") ?: "",
            inFlight = inFlight,
            rolledBack = MiniJson.stringList(root["rolled_back"]).toSet(),
        )
    }

    companion object {
        const val STATE_PREPARED = "prepared"
        const val STATE_APPLYING = "applying"
        const val STATE_INTERRUPTED = "interrupted"
        const val STATE_ROLLING_BACK = "rolling-back"
        const val STATE_COMMITTED = "committed"
        const val STATE_ROLLED_BACK = "rolled-back"
        const val DIR_APPLY = "apply"
        const val DIR_ROLLBACK = "rollback"

        fun stateLabel(state: String): String = when (state) {
            STATE_PREPARED -> "已备份，尚未写入"
            STATE_APPLYING -> "写入中"
            STATE_INTERRUPTED -> "已中断，可继续或回滚"
            STATE_ROLLING_BACK -> "回滚中断中，可继续回滚"
            STATE_COMMITTED -> "已完成"
            STATE_ROLLED_BACK -> "已回滚"
            else -> state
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

        fun create(context: Context) = CardTransfer(File(context.filesDir, "card-transfers"))
    }
}
