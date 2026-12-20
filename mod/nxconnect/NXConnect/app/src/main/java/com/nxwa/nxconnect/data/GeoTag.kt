// SPDX-License-Identifier: AGPL-3.0-or-later
package com.nxwa.nxconnect.data

import android.Manifest
import android.content.Context
import android.content.pm.PackageManager
import android.location.Location
import android.location.LocationListener
import android.location.LocationManager
import android.os.Bundle
import android.os.HandlerThread
import androidx.core.content.ContextCompat
import androidx.exifinterface.media.ExifInterface
import org.json.JSONArray
import org.json.JSONObject
import java.io.File
import java.text.SimpleDateFormat
import java.util.Locale
import java.util.TimeZone
import java.util.concurrent.Executors
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

data class GeoPoint(
    val timeMs: Long,
    val latitude: Double,
    val longitude: Double,
    val accuracyM: Float? = null,
) {
    init {
        require(latitude.isFinite() && longitude.isFinite()) { "坐标无效" }
        require(latitude in -90.0..90.0 && longitude in -180.0..180.0) { "坐标无效" }
        require(timeMs > 0L) { "定位时间无效" }
    }
}

/** Nearest recorded point within [TOLERANCE_MS]; no match returns null and the photo stays untagged. */
object GeoTagMatcher {
    const val TOLERANCE_MS = 120_000L

    fun match(captureMs: Long, points: List<GeoPoint>, toleranceMs: Long = TOLERANCE_MS): GeoPoint? {
        if (captureMs <= 0L || toleranceMs < 0L) return null
        var best: GeoPoint? = null
        var bestDelta = Long.MAX_VALUE
        for (point in points) {
            val delta = kotlin.math.abs(point.timeMs - captureMs)
            if (delta < bestDelta) {
                bestDelta = delta
                best = point
            }
        }
        return best.takeIf { bestDelta <= toleranceMs }
    }
}

/** The four EXIF capture-time attributes, read together so downloads and batch share one rule. */
data class CaptureExif(
    val dateTimeOriginal: String? = null,
    val offsetTimeOriginal: String? = null,
    val dateTime: String? = null,
    val offsetTime: String? = null,
)

/**
 * Evidence from one verified authenticated HTTP time sync on one camera
 * connection: the phone offset sent with the sync request and the phone UTC
 * instant it referred to. The camera renders that wall time locally, so a
 * photo taken after the sync carries a DateTimeOriginal in the synced wall
 * clock even when the file has no OffsetTimeOriginal. The same connection
 * only: a new NxCamera instance starts without a basis.
 */
data class SyncedClockBasis(
    val utcOffsetMinutes: Int,
    val basisEpochMs: Long,
    val timeZoneId: String,
) {
    init {
        require(utcOffsetMinutes in -720..840) { "校时偏移无效" }
        require(basisEpochMs > 0L) { "校时时刻无效" }
        require(timeZoneId.isNotBlank()) { "校时时区无效" }
    }
}

/**
 * Capture-time resolution shared by downloads and batch development.
 *
 * Listing mtime is the file's modification time on the card (st_mtim): copying a
 * card rewrites it, so it must never decide where an old photo was taken. GPS
 * matching uses only DateTimeOriginal: paired with its own valid offset when
 * present, or with a verified HTTP time-sync basis (see [resolveForGps]) for
 * files without an offset. DateTime is an edit/modify time and is never used
 * for GPS. A wall time without either basis is ambiguous and yields no GPS
 * instant; it is still usable as a local wall-clock stamp for the export.
 */
object CaptureTime {
    data class Resolved(val epochMs: Long, val offset: String?)

    private val dateTimeRegex = Regex("""^(\d{4}):(\d{2}):(\d{2}) (\d{2}):(\d{2}):(\d{2})$""")
    private val offsetRegex = Regex("""^([+-])(\d{2})(?::?(\d{2}))?$""")
    private const val MAX_FUTURE_SKEW_MS = 48L * 60 * 60 * 1000
    private const val SYNC_TOLERANCE_MS = 2_000L
    private const val FUTURE_SKEW_MS = 120_000L

    /** Normalizes an EXIF offset to "+HH:mm"; "-00:00" (unknown) and out-of-range values return null. */
    fun normalizeOffset(text: String?): String? {
        val value = text?.trim()?.takeIf { it.isNotBlank() } ?: return null
        val match = offsetRegex.matchEntire(value) ?: return null
        val sign = match.groupValues[1]
        val hours = match.groupValues[2].toInt()
        val minutes = match.groupValues[3].toIntOrNull() ?: 0
        if (hours > 14 || minutes > 59 || (hours == 14 && minutes != 0)) return null
        if (sign == "-" && hours == 0 && minutes == 0) return null
        return "%s%02d:%02d".format(sign, hours, minutes)
    }

    fun isValidOffset(text: String?): Boolean = normalizeOffset(text) != null

    private fun timeZoneForOffset(normalized: String): TimeZone =
        TimeZone.getTimeZone("GMT$normalized")

    private fun parseWall(text: String?, timeZone: TimeZone, nowMs: Long): Long? {
        val value = text?.trim()?.takeIf { it.isNotBlank() } ?: return null
        val match = dateTimeRegex.matchEntire(value) ?: return null
        val year = match.groupValues[1].toInt()
        if (year !in 1980..2100) return null
        val format = SimpleDateFormat("yyyy:MM:dd HH:mm:ss", Locale.US).apply {
            this.timeZone = timeZone
            isLenient = false
        }
        val parsed = runCatching { format.parse(value) }.getOrNull() ?: return null
        // Round-trip rejects rolled-over fields (Feb 30) and nonexistent DST-gap times.
        if (format.format(parsed) != value) return null
        return parsed.time.takeIf { it > 0L && it <= nowMs + MAX_FUTURE_SKEW_MS }
    }

    /**
     * Low-level EXIF wall-time parse. A valid [offsetText] pins the instant; a
     * present-but-invalid offset returns null instead of guessing local time.
     * With no offset the wall time is read in the phone's local timezone.
     */
    fun parseExifDateTime(
        text: String?,
        offsetText: String? = null,
        nowMs: Long = System.currentTimeMillis(),
    ): Long? {
        val offset = offsetText?.trim()?.takeIf { it.isNotBlank() }
        val timeZone = if (offset == null) {
            TimeZone.getDefault()
        } else {
            timeZoneForOffset(normalizeOffset(offset) ?: return null)
        }
        return parseWall(text, timeZone, nowMs)
    }

    fun formatExifDateTime(epochMs: Long, offsetText: String? = null): String {
        val timeZone = normalizeOffset(offsetText)?.let(::timeZoneForOffset) ?: TimeZone.getDefault()
        return SimpleDateFormat("yyyy:MM:dd HH:mm:ss", Locale.US)
            .apply { this.timeZone = timeZone }
            .format(java.util.Date(epochMs))
    }

    private fun strictPair(wall: String?, offset: String?, nowMs: Long): Resolved? {
        val normalized = normalizeOffset(offset) ?: return null
        val epochMs = parseWall(wall, timeZoneForOffset(normalized), nowMs) ?: return null
        return Resolved(epochMs, normalized)
    }

    /** GPS-grade instant from the file's own tags: DateTimeOriginal with a valid offset only. */
    fun resolveStrict(exif: CaptureExif, nowMs: Long = System.currentTimeMillis()): Resolved? =
        strictPair(exif.dateTimeOriginal, exif.offsetTimeOriginal, nowMs)

    private fun offsetTextForMinutes(utcOffsetMinutes: Int): String? {
        if (utcOffsetMinutes !in -720..840) return null
        val sign = if (utcOffsetMinutes < 0) "-" else "+"
        val abs = kotlin.math.abs(utcOffsetMinutes)
        return "%s%02d:%02d".format(sign, abs / 60, abs % 60)
    }

    /**
     * GPS-grade capture instant. An explicit valid OffsetTimeOriginal always
     * wins. Otherwise, only a DateTimeOriginal with no offset tag at all may
     * fall back to a verified time-sync basis, and only when the resulting
     * instant is at/after the sync (2 s tolerance), is not in the future
     * (2 minute skew), and the phone timezone still matches the sync-time
     * timezone and offset. Missing/invalid explicit offsets, a missing
     * DateTimeOriginal, timezone changes and clock jumps all yield null:
     * the phone's current timezone and the file mtime are never guessed.
     */
    fun resolveForGpsResolved(
        exif: CaptureExif,
        basis: SyncedClockBasis?,
        nowMs: Long = System.currentTimeMillis(),
    ): Resolved? {
        resolveStrict(exif, nowMs)?.let { return it }
        val original = exif.dateTimeOriginal?.trim()?.takeIf { it.isNotBlank() } ?: return null
        if (!exif.offsetTimeOriginal.isNullOrBlank()) return null
        val checked = basis ?: return null
        val offsetText = offsetTextForMinutes(checked.utcOffsetMinutes) ?: return null
        val captureMs = parseWall(original, timeZoneForOffset(offsetText), nowMs) ?: return null
        if (captureMs < checked.basisEpochMs - SYNC_TOLERANCE_MS) return null
        if (captureMs > nowMs + FUTURE_SKEW_MS) return null
        val zoneNow = TimeZone.getDefault()
        if (zoneNow.id != checked.timeZoneId) return null
        if (zoneNow.getOffset(captureMs) != checked.utcOffsetMinutes * 60_000) return null
        return Resolved(captureMs, offsetText)
    }

    fun resolveForGps(
        exif: CaptureExif,
        basis: SyncedClockBasis?,
        nowMs: Long = System.currentTimeMillis(),
    ): Long? = resolveForGpsResolved(exif, basis, nowMs)?.epochMs

    fun resolve(exif: CaptureExif, nowMs: Long = System.currentTimeMillis()): Long? =
        resolveStrict(exif, nowMs)?.epochMs

    /** [mtimeMs] is accepted for call-site compatibility but intentionally ignored. */
    fun resolve(
        mtimeMs: Long,
        exifDateTime: String?,
        offsetTimeOriginal: String? = null,
        dateTime: String? = null,
        offsetTime: String? = null,
        nowMs: Long = System.currentTimeMillis(),
    ): Long? = resolve(
        CaptureExif(exifDateTime, offsetTimeOriginal, dateTime, offsetTime),
        nowMs,
    )

    /** Wall time read as phone-local; only for reproducing the stamp on an export. Never for GPS. */
    fun resolveWall(exif: CaptureExif, nowMs: Long = System.currentTimeMillis()): Resolved? {
        val original = parseWall(exif.dateTimeOriginal, TimeZone.getDefault(), nowMs)
        if (original != null) return Resolved(original, null)
        val modified = parseWall(exif.dateTime, TimeZone.getDefault(), nowMs)
        return modified?.let { Resolved(it, null) }
    }

    /** Instant to stamp onto an exported copy: strict pair when available, else the wall time. */
    fun resolveForWrite(exif: CaptureExif, nowMs: Long = System.currentTimeMillis()): Resolved? =
        resolveStrict(exif, nowMs) ?: resolveWall(exif, nowMs)
}

/** Single GPS-matching rule for ordinary downloads and batch development. */
object GeoTagging {
    fun captureExif(exif: ExifInterface): CaptureExif = CaptureExif(
        dateTimeOriginal = exif.getAttribute(ExifInterface.TAG_DATETIME_ORIGINAL),
        offsetTimeOriginal = exif.getAttribute(ExifInterface.TAG_OFFSET_TIME_ORIGINAL),
        dateTime = exif.getAttribute(ExifInterface.TAG_DATETIME),
        offsetTime = exif.getAttribute(ExifInterface.TAG_OFFSET_TIME),
    )

    fun captureExif(file: File): CaptureExif = runCatching {
        captureExif(ExifInterface(file))
    }.getOrElse { CaptureExif() }

    fun isLiveAllowed(context: Context): Boolean =
        GeoTagStore(context).isEnabled() && GeoTagStore.hasPermission(context)

    /**
     * Returns the matched point only when the batch gate, the live 照片定位
     * switch and a valid location permission all still hold at call time.
     * Callers must resolve right before writing, not when a batch was frozen.
     */
    fun geoPointFor(context: Context, captureMs: Long?, batchEnabled: Boolean = true): GeoPoint? {
        if (!batchEnabled) return null
        val ms = captureMs?.takeIf { it > 0L } ?: return null
        if (!isLiveAllowed(context)) return null
        return GeoTagStore(context).nearest(ms)
    }
}

/**
 * Opt-in location track. Points are recorded only while the user enables 照片定位 and grants
 * location permission; the track lives in app-private storage and is matched by capture time.
 * The in-memory cache is process-wide; serialization of the full track is debounced
 * onto a background thread instead of running on every point on the calling thread.
 */
class GeoTagStore(context: Context) {
    private val appContext = context.applicationContext
    private val prefs = appContext.getSharedPreferences("geo_tag", Context.MODE_PRIVATE)
    private val pointsFile = File(appContext.filesDir, "geo_tag_points.json")

    @Synchronized
    fun isEnabled(): Boolean = prefs.getBoolean(KEY_ENABLED, false)

    @Synchronized
    fun setEnabled(enabled: Boolean) {
        prefs.edit().putBoolean(KEY_ENABLED, enabled).apply()
    }

    fun points(): List<GeoPoint> = synchronized(lock) { freshLocked(System.currentTimeMillis()) }

    fun add(point: GeoPoint) {
        val now = System.currentTimeMillis()
        if (point.timeMs > now + FUTURE_SKEW_MS || now - point.timeMs > MAX_AGE_MS) return
        synchronized(lock) {
            val kept = freshLocked(now).filter { it.timeMs != point.timeMs }
            sharedCached = (kept + point).sortedBy(GeoPoint::timeMs).takeLast(MAX_POINTS)
        }
        schedulePersist()
    }

    fun nearest(captureMs: Long?): GeoPoint? =
        captureMs?.let { GeoTagMatcher.match(it, points()) }

    /** Persists the current track off the calling thread; safe to call repeatedly. */
    fun flushPersistAsync() {
        runCatching { persistExecutor.execute { persistNow() } }
    }

    @Synchronized
    private fun freshLocked(nowMs: Long): List<GeoPoint> {
        val loaded = sharedCached ?: loadLocked().also { sharedCached = it }
        return loaded.filter { it.timeMs >= nowMs - MAX_AGE_MS && it.timeMs <= nowMs + FUTURE_SKEW_MS }
    }

    private fun loadLocked(): List<GeoPoint> {
        val raw = readPointsRaw()
        if (raw.isNullOrBlank()) return emptyList()
        val loaded = mutableListOf<GeoPoint>()
        runCatching {
            val array = JSONArray(raw)
            for (i in 0 until array.length()) {
                runCatching {
                    val row = array.getJSONArray(i)
                    loaded += GeoPoint(
                        timeMs = row.getLong(0),
                        latitude = row.getDouble(1),
                        longitude = row.getDouble(2),
                        accuracyM = if (row.length() > 3 && !row.isNull(3)) row.getDouble(3).toFloat() else null,
                    )
                }
            }
        }
        return loaded.sortedBy(GeoPoint::timeMs)
    }

    private fun readPointsRaw(): String? {
        val file = runCatching {
            if (pointsFile.isFile) pointsFile.readText(Charsets.UTF_8) else null
        }.getOrNull()
        if (!file.isNullOrBlank()) return file
        val legacy = prefs.getString(KEY_POINTS, null)?.takeIf { it.isNotBlank() } ?: return null
        runCatching { persistPoints(legacy) }.onSuccess {
            prefs.edit().remove(KEY_POINTS).apply()
        }
        return legacy
    }

    private fun schedulePersist() {
        if (!persistScheduled.compareAndSet(false, true)) return
        runCatching {
            persistExecutor.schedule(
                {
                    persistScheduled.set(false)
                    persistNow()
                },
                PERSIST_DELAY_SECONDS,
                TimeUnit.SECONDS,
            )
        }.onFailure { persistScheduled.set(false) }
    }

    private fun persistNow() {
        val snapshot = synchronized(lock) { sharedCached?.toList() ?: return }
        val array = JSONArray()
        for (item in snapshot) {
            array.put(
                JSONArray().put(item.timeMs).put(item.latitude).put(item.longitude)
                    .put(item.accuracyM?.toDouble() ?: JSONObject.NULL),
            )
        }
        persistPoints(array.toString())
    }

    private fun persistPoints(raw: String) {
        synchronized(fileLock) {
            val temp = File(pointsFile.parentFile, "${pointsFile.name}.tmp")
            temp.writeText(raw, Charsets.UTF_8)
            if (!temp.renameTo(pointsFile)) {
                pointsFile.delete()
                check(temp.renameTo(pointsFile)) { "无法保存定位轨迹" }
            }
        }
    }

    companion object {
        private val fileLock = Any()
        private const val KEY_ENABLED = "enabled"
        private const val KEY_POINTS = "points"
        private const val MAX_POINTS = 10_000
        private const val MAX_AGE_MS = 30L * 24 * 60 * 60 * 1000
        private const val FUTURE_SKEW_MS = 10L * 60 * 1000
        private const val PERSIST_DELAY_SECONDS = 15L

        private val lock = Any()
        private val persistScheduled = AtomicBoolean(false)
        private val persistExecutor = Executors.newSingleThreadScheduledExecutor { runnable ->
            Thread(runnable, "nx-geotag-persist").apply { isDaemon = true }
        }

        @Volatile
        private var sharedCached: List<GeoPoint>? = null

        fun hasPermission(context: Context): Boolean =
            ContextCompat.checkSelfPermission(context, Manifest.permission.ACCESS_FINE_LOCATION) ==
                PackageManager.PERMISSION_GRANTED ||
                ContextCompat.checkSelfPermission(context, Manifest.permission.ACCESS_COARSE_LOCATION) ==
                PackageManager.PERMISSION_GRANTED

        /** Enables the track and starts recording; the caller has already confirmed permission. */
        fun enable(context: Context) {
            GeoTagStore(context).setEnabled(true)
            GeoTagRecorder.start(context)
        }

        fun disable(context: Context) {
            val store = GeoTagStore(context)
            store.setEnabled(false)
            store.flushPersistAsync()
            GeoTagRecorder.stop(context)
        }
    }
}

/** Registers for location updates while the track is enabled; safe to call repeatedly. */
object GeoTagRecorder {
    private var listener: LocationListener? = null
    private var manager: LocationManager? = null
    private var workerThread: HandlerThread? = null

    @Synchronized
    fun start(context: Context) {
        val app = context.applicationContext
        if (!GeoTagStore(app).isEnabled() || !GeoTagStore.hasPermission(app)) {
            stop(app)
            return
        }
        val lm = app.getSystemService(Context.LOCATION_SERVICE) as? LocationManager ?: return
        if (listener != null && manager === lm) return
        stop(app)
        val store = GeoTagStore(app)
        val newListener = object : LocationListener {
            override fun onLocationChanged(location: Location) {
                runCatching {
                    store.add(
                        GeoPoint(
                            timeMs = location.time,
                            latitude = location.latitude,
                            longitude = location.longitude,
                            accuracyM = if (location.hasAccuracy()) location.accuracy else null,
                        ),
                    )
                }
            }

            override fun onLocationChanged(locations: List<Location>) = locations.forEach(::onLocationChanged)
            override fun onFlushComplete(requestCode: Int) = Unit
            override fun onProviderEnabled(provider: String) = Unit
            override fun onProviderDisabled(provider: String) = Unit
            @Deprecated("Deprecated in Java")
            override fun onStatusChanged(provider: String?, status: Int, extras: Bundle?) = Unit
        }
        val thread = workerThread ?: HandlerThread("nx-geotag").apply {
            start()
            workerThread = this
        }
        try {
            for (provider in listOf(LocationManager.GPS_PROVIDER, LocationManager.NETWORK_PROVIDER)) {
                if (!lm.allProviders.contains(provider)) continue
                runCatching {
                    lm.requestLocationUpdates(provider, 5_000L, 10f, newListener, thread.looper)
                    // Seed only a fresh fix; a stale last-known point must not enter the track.
                    val lastKnown = lm.getLastKnownLocation(provider)
                    if (lastKnown != null &&
                        System.currentTimeMillis() - lastKnown.time in 0..120_000L
                    ) {
                        newListener.onLocationChanged(lastKnown)
                    }
                }
            }
        } catch (error: SecurityException) {
            return
        }
        listener = newListener
        manager = lm
    }

    @Synchronized
    fun stop(context: Context) {
        val active = listener ?: return
        listener = null
        runCatching { manager?.removeUpdates(active) }
        manager = null
    }
}

/** Writes GPS EXIF into a JPEG copy and reads it back; the SRW original is never touched. */
object GeoTagExif {
    fun apply(exif: androidx.exifinterface.media.ExifInterface, point: GeoPoint) {
        exif.setLatLong(point.latitude, point.longitude)
        val utc = java.util.Date(point.timeMs)
        exif.setAttribute(
            androidx.exifinterface.media.ExifInterface.TAG_GPS_TIMESTAMP,
            SimpleDateFormat("HH:mm:ss", Locale.US).apply { timeZone = TimeZone.getTimeZone("UTC") }.format(utc),
        )
        exif.setAttribute(
            androidx.exifinterface.media.ExifInterface.TAG_GPS_DATESTAMP,
            SimpleDateFormat("yyyy:MM:dd", Locale.US).apply { timeZone = TimeZone.getTimeZone("UTC") }.format(utc),
        )
    }

    fun verify(exif: androidx.exifinterface.media.ExifInterface, point: GeoPoint) {
        val latLong = exif.latLong
            ?: error("定位写入后读回失败")
        check(
            kotlin.math.abs(latLong[0] - point.latitude) < 1e-5 &&
                kotlin.math.abs(latLong[1] - point.longitude) < 1e-5,
        ) { "定位写入后读回不一致" }
    }
}
