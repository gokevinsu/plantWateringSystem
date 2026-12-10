package com.plantwaterer.app.ble

import android.content.Context
import org.json.JSONArray
import org.json.JSONObject
import java.io.File

/**
 * One time the pump ran, as recorded by the ESP32.
 *
 * [logId] identifies the ESP32's log (it changes if the ESP32's flash is wiped),
 * and [seq] is the record number within it, so (logId, seq) is unique.
 * [timeMillis] is null when the ESP32 didn't know the time (it had rebooted and
 * the phone hadn't connected yet).
 */
data class WateringEvent(
    val logId: Long,
    val seq: Long,
    val timeMillis: Long?,
    val manual: Boolean,
    val durationMs: Int,
)

/** What the phone has downloaded so far. Events are newest first. */
data class WateringHistory(
    val logId: Long = 0,
    val lastSeq: Long = 0,
    val events: List<WateringEvent> = emptyList(),
)

/** Decodes the 20-byte records the firmware sends (struct WateringRecord in the sketch). */
object WateringRecordFormat {
    const val SIZE = 20
    const val HEADER_SIZE = 4  // uint32 logId before the records
    const val MAX_PER_READ = 8
    private const val FLAG_MANUAL = 0x01

    fun parse(logId: Long, data: ByteArray, offset: Int): List<WateringEvent> {
        val events = mutableListOf<WateringEvent>()
        var i = offset
        while (i + SIZE <= data.size) {
            val seq = data.copyOfRange(i, i + 4).leUInt()
            val unixTime = data.copyOfRange(i + 4, i + 8).leUInt()
            val durationDs = data.copyOfRange(i + 14, i + 16).leUInt()
            val flags = data[i + 16].toInt() and 0xFF
            events += WateringEvent(
                logId = logId,
                seq = seq,
                timeMillis = if (unixTime == 0L) null else unixTime * 1000,
                manual = flags and FLAG_MANUAL != 0,
                durationMs = (durationDs * 100).toInt(),
            )
            i += SIZE
        }
        return events
    }
}

/** Saves the downloaded history to a JSON file in the app's private storage. */
class WateringHistoryStore(context: Context) {
    private val file = File(context.filesDir, "watering_history.json")

    fun load(): WateringHistory = try {
        if (!file.exists()) WateringHistory() else {
            val root = JSONObject(file.readText())
            val array = root.getJSONArray("events")
            val events = (0 until array.length()).map { i ->
                val o = array.getJSONObject(i)
                WateringEvent(
                    logId = o.getLong("logId"),
                    seq = o.getLong("seq"),
                    timeMillis = if (o.isNull("time")) null else o.getLong("time"),
                    manual = o.getBoolean("manual"),
                    durationMs = o.getInt("durationMs"),
                )
            }
            WateringHistory(root.getLong("logId"), root.getLong("lastSeq"), events)
        }
    } catch (e: Exception) {
        WateringHistory()  // unreadable file: start fresh rather than crash
    }

    fun save(history: WateringHistory) {
        val array = JSONArray()
        history.events.forEach { e ->
            array.put(
                JSONObject()
                    .put("logId", e.logId)
                    .put("seq", e.seq)
                    .put("time", e.timeMillis ?: JSONObject.NULL)
                    .put("manual", e.manual)
                    .put("durationMs", e.durationMs)
            )
        }
        val root = JSONObject()
            .put("logId", history.logId)
            .put("lastSeq", history.lastSeq)
            .put("events", array)
        // Write to a temp file first so a crash mid-write can't corrupt the history.
        val tmp = File(file.parentFile, file.name + ".tmp")
        tmp.writeText(root.toString())
        tmp.renameTo(file)
    }
}
