package com.plantwaterer.app.ble

import android.annotation.SuppressLint
import android.bluetooth.BluetoothAdapter
import android.bluetooth.BluetoothDevice
import android.bluetooth.BluetoothGatt
import android.bluetooth.BluetoothGattCallback
import android.bluetooth.BluetoothGattCharacteristic
import android.bluetooth.BluetoothGattDescriptor
import android.bluetooth.BluetoothManager
import android.bluetooth.BluetoothProfile
import android.bluetooth.BluetoothStatusCodes
import android.bluetooth.le.ScanCallback
import android.bluetooth.le.ScanFilter
import android.bluetooth.le.ScanResult
import android.bluetooth.le.ScanSettings
import android.content.Context
import android.os.Build
import android.os.ParcelUuid
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.update
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withTimeout
import java.io.IOException
import java.util.UUID

enum class ConnectionState { Disconnected, Connecting, Connected }

data class FoundDevice(val address: String, val name: String?, val rssi: Int)

data class PlantState(
    val connection: ConnectionState = ConnectionState.Disconnected,
    val deviceName: String? = null,
    val lastAddress: String? = null,
    val moisture: Int? = null,
    val reservoirPercent: Int? = null,
    val reservoirEmpty: Boolean = false,
    val pumpDurationMs: Int? = null,
    val wateringDelayMinutes: Int? = null,
    val threshold: Int? = null,
    /** Waterings downloaded from the ESP32, newest first. Saved on the phone. */
    val wateringLog: List<WateringEvent> = emptyList(),
    val error: String? = null,
)

/**
 * Talks to the PlantWaterer ESP32 over BLE.
 *
 * Android can only run one GATT operation (read, write, descriptor write) at a
 * time; starting a second before the first finishes silently fails. Every
 * operation therefore goes through [runOp], which holds a mutex and waits for
 * the matching callback before letting the next one start.
 *
 * Permissions (BLUETOOTH_SCAN / BLUETOOTH_CONNECT) are requested by the UI
 * before any of these methods are called.
 */
@SuppressLint("MissingPermission")
class PlantBleClient(context: Context) {
    private val appContext = context.applicationContext
    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.Default)
    private val adapter: BluetoothAdapter? =
        appContext.getSystemService(BluetoothManager::class.java)?.adapter

    private val _state = MutableStateFlow(PlantState())
    val state: StateFlow<PlantState> = _state.asStateFlow()

    private val _scanResults = MutableStateFlow<List<FoundDevice>>(emptyList())
    val scanResults: StateFlow<List<FoundDevice>> = _scanResults.asStateFlow()

    private val _scanning = MutableStateFlow(false)
    val scanning: StateFlow<Boolean> = _scanning.asStateFlow()

    @Volatile private var gatt: BluetoothGatt? = null
    private var scanTimeout: Job? = null

    private val historyStore = WateringHistoryStore(appContext)
    private val historyMutex = Mutex()
    private var history = historyStore.load()  // guarded by historyMutex after init
    @Volatile private var mtu = 23

    init {
        _state.update { it.copy(wateringLog = history.events) }
    }

    private val opMutex = Mutex()
    @Volatile private var pendingOp: CompletableDeferred<ByteArray?>? = null

    // ---------------------------------------------------------------- scanning

    private val scanCallback = object : ScanCallback() {
        override fun onScanResult(callbackType: Int, result: ScanResult) {
            val found = FoundDevice(
                address = result.device.address,
                name = result.scanRecord?.deviceName ?: result.device.name,
                rssi = result.rssi,
            )
            _scanResults.update { list ->
                (list.filterNot { it.address == found.address } + found).sortedByDescending { it.rssi }
            }
        }

        override fun onScanFailed(errorCode: Int) {
            _scanning.value = false
            reportError("Scan failed (code $errorCode)")
        }
    }

    fun startScan() {
        if (_scanning.value) return
        val scanner = adapter?.takeIf { it.isEnabled }?.bluetoothLeScanner
        if (scanner == null) {
            reportError("Bluetooth is off. Turn it on and try again.")
            return
        }
        clearError()
        _scanResults.value = emptyList()
        // Only report devices advertising the plant service.
        val filter = ScanFilter.Builder().setServiceUuid(ParcelUuid(PlantUuids.SERVICE)).build()
        val settings = ScanSettings.Builder().setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY).build()
        scanner.startScan(listOf(filter), settings, scanCallback)
        _scanning.value = true
        scanTimeout?.cancel()
        scanTimeout = scope.launch {
            delay(10_000)
            stopScan()
        }
    }

    fun stopScan() {
        scanTimeout?.cancel()
        if (!_scanning.value) return
        _scanning.value = false
        adapter?.bluetoothLeScanner?.stopScan(scanCallback)
    }

    // -------------------------------------------------------------- connection

    fun connect(address: String) {
        stopScan()
        val device = adapter?.getRemoteDevice(address) ?: return
        closeGatt()
        val name = _scanResults.value.firstOrNull { it.address == address }?.name
            ?: _state.value.deviceName
        _state.value = PlantState(
            connection = ConnectionState.Connecting,
            deviceName = name,
            lastAddress = address,
            wateringLog = _state.value.wateringLog,
        )
        mtu = 23
        gatt = device.connectGatt(appContext, false, gattCallback, BluetoothDevice.TRANSPORT_LE)
    }

    fun reconnect() {
        _state.value.lastAddress?.let(::connect)
    }

    fun disconnect() {
        closeGatt()
        _state.update { it.copy(connection = ConnectionState.Disconnected) }
    }

    fun close() {
        stopScan()
        closeGatt()
        scope.cancel()
    }

    private fun closeGatt() {
        pendingOp?.completeExceptionally(IOException("Disconnected"))
        gatt?.let {
            it.disconnect()
            it.close()
        }
        gatt = null
    }

    // ------------------------------------------------------------ public API

    suspend fun setPumpDuration(ms: Int) = writeSetting(
        PlantUuids.PUMP_DURATION,
        leBytes(ms.coerceIn(0, PlantLimits.MAX_PUMP_DURATION_MS).toLong(), 4),
    )

    suspend fun setWateringDelay(minutes: Int) = writeSetting(
        PlantUuids.WATERING_DELAY,
        leBytes(minutes.coerceIn(0, PlantLimits.MAX_WATERING_DELAY_MINUTES).toLong(), 4),
    )

    suspend fun setThreshold(percent: Int) = writeSetting(
        PlantUuids.THRESHOLD,
        leBytes(percent.coerceIn(0, 100).toLong(), 1),
    )

    suspend fun waterNow() = writeSetting(PlantUuids.WATER_NOW, byteArrayOf(1), readBack = false)

    fun reportError(message: String) = _state.update { it.copy(error = message) }

    fun clearError() = _state.update { it.copy(error = null) }

    private suspend fun writeSetting(uuid: UUID, bytes: ByteArray, readBack: Boolean = true) {
        val g = gatt ?: throw IOException("Not connected")
        val c = g.getService(PlantUuids.SERVICE)?.getCharacteristic(uuid)
            ?: throw IOException("Characteristic $uuid not found")
        runOp { writeCharacteristic(g, c, bytes) }
        // The firmware stores the clamped value, so read it back to show what was actually saved.
        if (readBack) runOp { g.readCharacteristic(c) }?.let { handleValue(uuid, it) }
    }

    // --------------------------------------------------------- GATT plumbing

    /** Runs one GATT operation and waits for its callback. Returns read data, or null for writes. */
    private suspend fun runOp(start: () -> Boolean): ByteArray? = opMutex.withLock {
        val deferred = CompletableDeferred<ByteArray?>()
        pendingOp = deferred
        try {
            if (!start()) throw IOException("Bluetooth operation could not start")
            withTimeout(5_000) { deferred.await() }
        } finally {
            pendingOp = null
        }
    }

    private fun finishOp(value: ByteArray?, status: Int, what: String) {
        val op = pendingOp ?: return
        if (status == BluetoothGatt.GATT_SUCCESS) op.complete(value)
        else op.completeExceptionally(IOException("$what failed (status $status)"))
    }

    @Suppress("DEPRECATION")
    private fun writeCharacteristic(g: BluetoothGatt, c: BluetoothGattCharacteristic, bytes: ByteArray): Boolean =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            g.writeCharacteristic(c, bytes, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT) ==
                BluetoothStatusCodes.SUCCESS
        } else {
            c.writeType = BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT
            c.value = bytes
            g.writeCharacteristic(c)
        }

    @Suppress("DEPRECATION")
    private fun writeDescriptor(g: BluetoothGatt, d: BluetoothGattDescriptor, bytes: ByteArray): Boolean =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            g.writeDescriptor(d, bytes) == BluetoothStatusCodes.SUCCESS
        } else {
            d.value = bytes
            g.writeDescriptor(d)
        }

    private suspend fun enableNotifications(g: BluetoothGatt, c: BluetoothGattCharacteristic) {
        g.setCharacteristicNotification(c, true)
        val cccd = c.getDescriptor(PlantUuids.CCCD) ?: return
        runOp { writeDescriptor(g, cccd, BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE) }
    }

    /** After services are discovered: subscribe to live values and read the current settings. */
    private suspend fun setUp(g: BluetoothGatt) {
        val service = g.getService(PlantUuids.SERVICE)
        if (service == null) {
            reportError("This device doesn't have the PlantWaterer service.")
            disconnect()
            return
        }
        try {
            // Give the ESP32 the time first so it can date waterings (it has no clock).
            service.getCharacteristic(PlantUuids.TIME)?.let { c ->
                runOp { writeCharacteristic(g, c, leBytes(System.currentTimeMillis() / 1000, 4)) }
            }
            for (uuid in listOf(
                PlantUuids.MOISTURE, PlantUuids.RESERVOIR, PlantUuids.STATUS, PlantUuids.HISTORY_SEQ,
            )) {
                service.getCharacteristic(uuid)?.let { enableNotifications(g, it) }
            }
            // STATUS isn't read here: its stored value is an old message, not a new event.
            for (uuid in listOf(
                PlantUuids.MOISTURE, PlantUuids.RESERVOIR,
                PlantUuids.PUMP_DURATION, PlantUuids.WATERING_DELAY, PlantUuids.THRESHOLD,
            )) {
                val c = service.getCharacteristic(uuid) ?: continue
                runOp { g.readCharacteristic(c) }?.let { handleValue(uuid, it) }
            }
            _state.update { it.copy(connection = ConnectionState.Connected, error = null) }
        } catch (e: Exception) {
            reportError("Setup failed: ${e.message}")
            disconnect()
            return
        }
        syncHistorySafely(g)
    }

    private suspend fun syncHistorySafely(g: BluetoothGatt) {
        try {
            syncHistory(g)
        } catch (e: Exception) {
            reportError("Couldn't download watering history: ${e.message}")
        }
    }

    /**
     * Downloads waterings the phone hasn't seen yet and saves them. The ESP32
     * returns a few records per read; keep reading until a read has none.
     */
    private suspend fun syncHistory(g: BluetoothGatt) = historyMutex.withLock {
        // Older firmware without the history characteristic: nothing to do.
        val c = g.getService(PlantUuids.SERVICE)?.getCharacteristic(PlantUuids.HISTORY) ?: return@withLock
        // Keep each read within one packet: ATT header (3) + logId (4) + records.
        val perRead = ((mtu - 3 - WateringRecordFormat.HEADER_SIZE) / WateringRecordFormat.SIZE)
            .coerceIn(1, WateringRecordFormat.MAX_PER_READ)

        var logId = history.logId
        var from = history.lastSeq + 1
        var restarted = false
        val fresh = mutableListOf<WateringEvent>()
        while (true) {
            runOp { writeCharacteristic(g, c, leBytes(from, 4) + byteArrayOf(perRead.toByte())) }
            val data = runOp { g.readCharacteristic(c) } ?: break
            if (data.size < WateringRecordFormat.HEADER_SIZE) break
            val deviceLogId = data.copyOfRange(0, 4).leUInt()
            if (deviceLogId != logId) {
                if (restarted) break
                // A different log (first sync, or the ESP32's flash was wiped):
                // start from its first record. Old events stay in the history.
                logId = deviceLogId
                from = 1
                restarted = true
                fresh.clear()
                continue
            }
            val records = WateringRecordFormat.parse(logId, data, WateringRecordFormat.HEADER_SIZE)
            if (records.isEmpty()) break
            fresh += records
            from = records.last().seq + 1
        }

        if (fresh.isEmpty() && logId == history.logId) return@withLock
        val merged = (fresh.asReversed() + history.events)
            .distinctBy { it.logId to it.seq }
            .take(MAX_SAVED_EVENTS)
        history = WateringHistory(logId = logId, lastSeq = from - 1, events = merged)
        historyStore.save(history)
        _state.update { it.copy(wateringLog = merged) }
    }

    private fun handleValue(uuid: UUID, v: ByteArray) {
        when (uuid) {
            PlantUuids.MOISTURE -> if (v.isNotEmpty()) {
                _state.update { it.copy(moisture = v[0].toInt() and 0xFF) }
            }
            PlantUuids.RESERVOIR -> if (v.isNotEmpty()) {
                _state.update {
                    it.copy(
                        reservoirPercent = v[0].toInt() and 0xFF,
                        reservoirEmpty = v.size >= 2 && v[1].toInt() != 0,
                    )
                }
            }
            PlantUuids.PUMP_DURATION -> _state.update { it.copy(pumpDurationMs = v.leUInt().toInt()) }
            PlantUuids.WATERING_DELAY ->
                _state.update { it.copy(wateringDelayMinutes = v.leUInt().toInt()) }
            PlantUuids.THRESHOLD -> _state.update { it.copy(threshold = v.leUInt().toInt()) }
            // A new watering was recorded on the ESP32: fetch it.
            PlantUuids.HISTORY_SEQ -> gatt?.let { g -> scope.launch { syncHistorySafely(g) } }
        }
    }

    private val gattCallback = object : BluetoothGattCallback() {
        override fun onConnectionStateChange(g: BluetoothGatt, status: Int, newState: Int) {
            if (newState == BluetoothProfile.STATE_CONNECTED && status == BluetoothGatt.GATT_SUCCESS) {
                // Ask for bigger packets so status messages aren't cut at 20 bytes.
                // Service discovery continues in onMtuChanged.
                if (!g.requestMtu(185)) g.discoverServices()
            } else {
                // Lost the connection (out of range, ESP32 reset) or failed to connect.
                g.close()
                if (gatt === g) gatt = null
                pendingOp?.completeExceptionally(IOException("Disconnected"))
                _state.update {
                    it.copy(
                        connection = ConnectionState.Disconnected,
                        error = if (status != BluetoothGatt.GATT_SUCCESS) {
                            "Connection lost (status $status)"
                        } else it.error,
                    )
                }
            }
        }

        override fun onMtuChanged(g: BluetoothGatt, mtu: Int, status: Int) {
            if (status == BluetoothGatt.GATT_SUCCESS) this@PlantBleClient.mtu = mtu
            g.discoverServices()
        }

        override fun onServicesDiscovered(g: BluetoothGatt, status: Int) {
            if (status != BluetoothGatt.GATT_SUCCESS) {
                reportError("Service discovery failed (status $status)")
                disconnect()
                return
            }
            scope.launch { setUp(g) }
        }

        // Android 13+ delivers values in these overloads...
        override fun onCharacteristicRead(
            g: BluetoothGatt, c: BluetoothGattCharacteristic, value: ByteArray, status: Int,
        ) = finishOp(value, status, "Read")

        override fun onCharacteristicChanged(
            g: BluetoothGatt, c: BluetoothGattCharacteristic, value: ByteArray,
        ) = handleValue(c.uuid, value)

        // ...older versions use these. The SDK check avoids handling a value twice.
        @Deprecated("Used on Android 12 and older")
        @Suppress("DEPRECATION")
        override fun onCharacteristicRead(g: BluetoothGatt, c: BluetoothGattCharacteristic, status: Int) {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU) {
                finishOp(c.value ?: ByteArray(0), status, "Read")
            }
        }

        @Deprecated("Used on Android 12 and older")
        @Suppress("DEPRECATION")
        override fun onCharacteristicChanged(g: BluetoothGatt, c: BluetoothGattCharacteristic) {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU) {
                handleValue(c.uuid, c.value ?: return)
            }
        }

        override fun onCharacteristicWrite(g: BluetoothGatt, c: BluetoothGattCharacteristic, status: Int) =
            finishOp(null, status, "Write")

        override fun onDescriptorWrite(g: BluetoothGatt, d: BluetoothGattDescriptor, status: Int) =
            finishOp(null, status, "Subscribe")
    }

    private companion object {
        const val MAX_SAVED_EVENTS = 1000
    }
}
