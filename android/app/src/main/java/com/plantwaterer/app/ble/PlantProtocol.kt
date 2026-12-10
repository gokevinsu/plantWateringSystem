package com.plantwaterer.app.ble

import java.util.UUID

/**
 * The GATT layout exposed by the ESP32 firmware (plantWateringSystem.ino).
 * These UUIDs must match the #defines in the sketch.
 */
object PlantUuids {
    val SERVICE: UUID = UUID.fromString("772e2d6a-d0e6-4956-8be1-19c399f2ec58")

    /** read, notify: uint8 percent */
    val MOISTURE: UUID = UUID.fromString("e3b68641-406e-4f5f-9073-bc6bfaa8f5c1")
    /** read, notify: [uint8 percent, uint8 empty flag] */
    val RESERVOIR: UUID = UUID.fromString("e3518104-13de-4e01-8aad-20cbe0c47ebb")
    /** read, write: uint32 little-endian, milliseconds */
    val PUMP_DURATION: UUID = UUID.fromString("fc46f71f-5344-4181-92f1-68b115aaf85d")
    /** read, write: uint32 little-endian, minutes */
    val WATERING_DELAY: UUID = UUID.fromString("b615f330-4e75-4aad-bd07-d9f494c9f5a1")
    /** read, write: uint8 percent */
    val THRESHOLD: UUID = UUID.fromString("a1800d6a-251c-4669-a292-e808e0340ed3")
    /** write: any byte triggers a manual watering */
    val WATER_NOW: UUID = UUID.fromString("c8f1c636-e025-4a59-9489-f47e2c658d7d")
    /** read, notify: UTF-8 text */
    val STATUS: UUID = UUID.fromString("0a7c8a2f-309f-4aea-b357-2a43a49ca312")

    /** write: uint32 little-endian Unix time in seconds (UTC), sent on every connect */
    val TIME: UUID = UUID.fromString("700558aa-c4d5-4b81-9b21-e2fc0b396f95")
    /** write: [uint32 fromSeq, uint8 maxRecords]; read: [uint32 logId] + 20-byte records */
    val HISTORY: UUID = UUID.fromString("29f59b4c-20ac-4315-ad3b-5d6cc07f5a34")
    /** read, notify: uint32 seq of the newest watering record */
    val HISTORY_SEQ: UUID = UUID.fromString("068a1b10-07bb-4288-9267-9622d23dd19d")

    /** Standard Client Characteristic Configuration descriptor (turns notifications on/off). */
    val CCCD: UUID = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb")
}

object PlantLimits {
    const val MAX_PUMP_DURATION_MS = 30_000
    const val DEFAULT_WATERING_DELAY_MINUTES = 1
    const val MAX_WATERING_DELAY_MINUTES = 1_440
}

/** Encodes [value] as [size] little-endian bytes (the order the ESP32 expects). */
fun leBytes(value: Long, size: Int): ByteArray =
    ByteArray(size) { i -> (value shr (8 * i)).toByte() }

/** Decodes up to 4 little-endian unsigned bytes. */
fun ByteArray.leUInt(): Long {
    var result = 0L
    for (i in 0 until minOf(size, 4)) {
        result = result or ((this[i].toLong() and 0xFF) shl (8 * i))
    }
    return result
}
