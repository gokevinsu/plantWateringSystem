package com.plantwaterer.app.ui

import android.Manifest
import android.content.Context
import android.content.pm.PackageManager
import android.os.Build
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.result.contract.ActivityResultContracts
import androidx.compose.foundation.clickable
import androidx.compose.foundation.layout.Arrangement
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.PaddingValues
import androidx.compose.foundation.layout.Row
import androidx.compose.foundation.layout.Spacer
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.foundation.layout.fillMaxWidth
import androidx.compose.foundation.layout.height
import androidx.compose.foundation.layout.padding
import androidx.compose.foundation.layout.size
import androidx.compose.foundation.lazy.LazyColumn
import androidx.compose.foundation.lazy.items
import androidx.compose.foundation.rememberScrollState
import androidx.compose.foundation.text.KeyboardActions
import androidx.compose.foundation.text.KeyboardOptions
import androidx.compose.foundation.verticalScroll
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Button
import androidx.compose.material3.Card
import androidx.compose.material3.CircularProgressIndicator
import androidx.compose.material3.ExperimentalMaterial3Api
import androidx.compose.material3.LinearProgressIndicator
import androidx.compose.material3.MaterialTheme
import androidx.compose.material3.OutlinedButton
import androidx.compose.material3.OutlinedTextField
import androidx.compose.material3.Scaffold
import androidx.compose.material3.Slider
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.material3.TopAppBar
import androidx.compose.runtime.Composable
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableFloatStateOf
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.remember
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.text.input.ImeAction
import androidx.compose.ui.text.input.KeyboardType
import androidx.compose.ui.platform.LocalContext
import androidx.compose.ui.unit.dp
import androidx.core.content.ContextCompat
import androidx.lifecycle.compose.collectAsStateWithLifecycle
import androidx.lifecycle.viewmodel.compose.viewModel
import com.plantwaterer.app.PlantViewModel
import com.plantwaterer.app.ble.ConnectionState
import com.plantwaterer.app.ble.FoundDevice
import com.plantwaterer.app.ble.PlantLimits
import com.plantwaterer.app.ble.PlantState
import com.plantwaterer.app.ble.WateringEvent
import java.time.Instant
import java.time.ZoneId
import java.time.format.DateTimeFormatter
import java.time.format.FormatStyle
import kotlin.math.roundToInt

private fun blePermissions(): Array<String> =
    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
        arrayOf(Manifest.permission.BLUETOOTH_SCAN, Manifest.permission.BLUETOOTH_CONNECT)
    } else {
        arrayOf(Manifest.permission.ACCESS_COARSE_LOCATION, Manifest.permission.ACCESS_FINE_LOCATION)
    }

private fun hasBlePermissions(context: Context) = blePermissions().all {
    ContextCompat.checkSelfPermission(context, it) == PackageManager.PERMISSION_GRANTED
}

@OptIn(ExperimentalMaterial3Api::class)
@Composable
fun PlantApp(vm: PlantViewModel = viewModel()) {
    val context = LocalContext.current
    var permitted by remember { mutableStateOf(hasBlePermissions(context)) }
    val permissionLauncher = rememberLauncherForActivityResult(
        ActivityResultContracts.RequestMultiplePermissions()
    ) { results -> permitted = results.values.all { it } }

    val state by vm.state.collectAsStateWithLifecycle()
    val scanResults by vm.scanResults.collectAsStateWithLifecycle()
    val scanning by vm.scanning.collectAsStateWithLifecycle()

    Scaffold(
        topBar = { TopAppBar(title = { Text(state.deviceName ?: "Plant Waterer") }) },
    ) { padding ->
        Column(Modifier.padding(padding).fillMaxSize().padding(horizontal = 16.dp)) {
            state.error?.let { ErrorBanner(it, onDismiss = vm::clearError) }

            when {
                !permitted -> PermissionScreen(onRequest = { permissionLauncher.launch(blePermissions()) })
                state.connection == ConnectionState.Disconnected -> ScanScreen(
                    scanning = scanning,
                    results = scanResults,
                    canReconnect = state.lastAddress != null,
                    onScan = vm::startScan,
                    onStop = vm::stopScan,
                    onConnect = vm::connect,
                    onReconnect = vm::reconnect,
                )
                else -> DashboardScreen(
                    state = state,
                    onDisconnect = vm::disconnect,
                    onWaterNow = vm::waterNow,
                    onPumpDuration = vm::setPumpDuration,
                    onWateringDelay = vm::setWateringDelay,
                    onThreshold = vm::setThreshold,
                )
            }
        }
    }
}

@Composable
private fun ErrorBanner(message: String, onDismiss: () -> Unit) {
    Row(
        Modifier.fillMaxWidth().padding(vertical = 8.dp),
        verticalAlignment = Alignment.CenterVertically,
    ) {
        Text(message, color = MaterialTheme.colorScheme.error, modifier = Modifier.weight(1f))
        TextButton(onClick = onDismiss) { Text("Dismiss") }
    }
}

@Composable
private fun PermissionScreen(onRequest: () -> Unit) {
    Column(Modifier.padding(top = 24.dp), verticalArrangement = Arrangement.spacedBy(16.dp)) {
        Text("This app needs Bluetooth permission to find and control your plant waterer.")
        Button(onClick = onRequest) { Text("Grant permission") }
    }
}

@Composable
private fun ScanScreen(
    scanning: Boolean,
    results: List<FoundDevice>,
    canReconnect: Boolean,
    onScan: () -> Unit,
    onStop: () -> Unit,
    onConnect: (String) -> Unit,
    onReconnect: () -> Unit,
) {
    Column(Modifier.fillMaxSize(), verticalArrangement = Arrangement.spacedBy(12.dp)) {
        Row(horizontalArrangement = Arrangement.spacedBy(8.dp), verticalAlignment = Alignment.CenterVertically) {
            if (scanning) {
                OutlinedButton(onClick = onStop) { Text("Stop") }
                CircularProgressIndicator(Modifier.size(24.dp))
            } else {
                Button(onClick = onScan) { Text("Scan") }
                if (canReconnect) OutlinedButton(onClick = onReconnect) { Text("Reconnect") }
            }
        }
        if (results.isEmpty()) {
            Text(
                if (scanning) "Looking for plant waterers…"
                else "Tap Scan to find your plant waterer. Make sure it's powered on and nearby.",
                style = MaterialTheme.typography.bodyMedium,
            )
        }
        LazyColumn(verticalArrangement = Arrangement.spacedBy(8.dp), contentPadding = PaddingValues(bottom = 16.dp)) {
            items(results, key = { it.address }) { device ->
                Card(Modifier.fillMaxWidth().clickable { onConnect(device.address) }) {
                    Column(Modifier.padding(16.dp)) {
                        Text(device.name ?: "Unnamed device", style = MaterialTheme.typography.titleMedium)
                        Text("${device.address}  ·  ${device.rssi} dBm", style = MaterialTheme.typography.bodySmall)
                    }
                }
            }
        }
    }
}

@Composable
private fun DashboardScreen(
    state: PlantState,
    onDisconnect: () -> Unit,
    onWaterNow: () -> Unit,
    onPumpDuration: (Int) -> Unit,
    onWateringDelay: (Int) -> Unit,
    onThreshold: (Int) -> Unit,
) {
    Column(
        Modifier.fillMaxSize().verticalScroll(rememberScrollState()).padding(bottom = 16.dp),
        verticalArrangement = Arrangement.spacedBy(12.dp),
    ) {
        Row(verticalAlignment = Alignment.CenterVertically) {
            if (state.connection == ConnectionState.Connecting) {
                CircularProgressIndicator(Modifier.size(20.dp))
                Spacer(Modifier.size(8.dp))
                Text("Connecting…", Modifier.weight(1f))
            } else {
                Text("Connected", Modifier.weight(1f), color = MaterialTheme.colorScheme.primary)
            }
            OutlinedButton(onClick = onDisconnect) { Text("Disconnect") }
        }

        if (state.connection != ConnectionState.Connected) return@Column

        Gauge("Soil moisture", state.moisture, note = state.threshold?.let { "waters below $it%" })
        Gauge(
            "Reservoir",
            state.reservoirPercent,
            note = if (state.reservoirEmpty) "empty — refill it" else null,
            warn = state.reservoirEmpty,
        )

        Button(
            onClick = onWaterNow,
            enabled = !state.reservoirEmpty,
            modifier = Modifier.fillMaxWidth(),
        ) { Text("Water now") }

        Text("Settings", style = MaterialTheme.typography.titleMedium)

        SettingSlider(
            label = "Pump duration",
            value = state.pumpDurationMs?.let { it / 1000f },
            range = 0f..(PlantLimits.MAX_PUMP_DURATION_MS / 1000f),
            steps = PlantLimits.MAX_PUMP_DURATION_MS / 500 - 1, // 0.5 s increments
            display = { "%.1f s".format(it) },
            onCommit = { onPumpDuration((it * 1000).roundToInt()) },
        )
        WateringDelayField(
            value = state.wateringDelayMinutes,
            onApply = onWateringDelay,
        )
        SettingSlider(
            label = "Water when moisture is below",
            value = state.threshold?.toFloat(),
            range = 0f..100f,
            steps = 99,
            display = { "${it.roundToInt()}%" },
            onCommit = { onThreshold(it.roundToInt()) },
        )

        var showHistory by remember { mutableStateOf(false) }
        OutlinedButton(onClick = { showHistory = true }, modifier = Modifier.fillMaxWidth()) {
            Text("Watering history (${state.wateringLog.size})")
        }
        if (showHistory) WateringHistoryDialog(state.wateringLog, onDismiss = { showHistory = false })
    }
}

@Composable
private fun WateringDelayField(value: Int?, onApply: (Int) -> Unit) {
    var input by remember(value) { mutableStateOf(value?.toString().orEmpty()) }
    val minutes = input.toIntOrNull()
    val validMinutes = minutes?.takeIf { it in 0..PlantLimits.MAX_WATERING_DELAY_MINUTES }

    Column {
        OutlinedTextField(
            value = input,
            onValueChange = { input = it.filter(Char::isDigit) },
            label = { Text("Delay between waterings (minutes)") },
            supportingText = { Text("Enter 0–${PlantLimits.MAX_WATERING_DELAY_MINUTES}; 0 disables the cooldown.") },
            keyboardActions = KeyboardActions(onDone = { validMinutes?.let(onApply) }),
            keyboardOptions = KeyboardOptions(
                keyboardType = KeyboardType.Number,
                imeAction = ImeAction.Done,
            ),
            enabled = value != null,
            singleLine = true,
            isError = input.isNotEmpty() && validMinutes == null,
            modifier = Modifier.fillMaxWidth(),
        )
        Button(
            onClick = { validMinutes?.let(onApply) },
            enabled = value != null && validMinutes != null && validMinutes != value,
            modifier = Modifier.align(Alignment.End),
        ) { Text("Apply") }
    }
}

private val historyTimeFormat: DateTimeFormatter =
    DateTimeFormatter.ofLocalizedDateTime(FormatStyle.MEDIUM, FormatStyle.SHORT)

@Composable
private fun WateringHistoryDialog(events: List<WateringEvent>, onDismiss: () -> Unit) {
    AlertDialog(
        onDismissRequest = onDismiss,
        confirmButton = { TextButton(onClick = onDismiss) { Text("Close") } },
        title = { Text("Watering history") },
        text = {
            if (events.isEmpty()) {
                Text("No waterings recorded yet. The plant waterer keeps its own log, so waterings show up here the next time the app connects.")
            } else {
                LazyColumn(verticalArrangement = Arrangement.spacedBy(10.dp)) {
                    items(events) { event ->
                        val time = event.timeMillis?.let {
                            Instant.ofEpochMilli(it).atZone(ZoneId.systemDefault()).format(historyTimeFormat)
                        } ?: "Time unknown (plant waterer had restarted)"
                        val kind = if (event.manual) "Manual" else "Automatic"
                        val length = " · %.1f s".format(event.durationMs / 1000f)
                        Column {
                            Text(time, style = MaterialTheme.typography.bodyMedium)
                            Text(
                                "$kind$length",
                                style = MaterialTheme.typography.bodySmall,
                                color = MaterialTheme.colorScheme.onSurfaceVariant,
                            )
                        }
                    }
                }
            }
        },
    )
}

@Composable
private fun Gauge(label: String, percent: Int?, note: String? = null, warn: Boolean = false) {
    Card(Modifier.fillMaxWidth()) {
        Column(Modifier.padding(16.dp)) {
            Row {
                Text(label, Modifier.weight(1f), style = MaterialTheme.typography.titleMedium)
                Text(percent?.let { "$it%" } ?: "—", style = MaterialTheme.typography.titleMedium)
            }
            Spacer(Modifier.height(8.dp))
            LinearProgressIndicator(
                progress = { (percent ?: 0) / 100f },
                modifier = Modifier.fillMaxWidth(),
                color = if (warn) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.primary,
            )
            note?.let {
                Spacer(Modifier.height(4.dp))
                Text(
                    it,
                    style = MaterialTheme.typography.bodySmall,
                    color = if (warn) MaterialTheme.colorScheme.error else MaterialTheme.colorScheme.onSurfaceVariant,
                )
            }
        }
    }
}

/**
 * A slider that only sends to the ESP32 when the user lets go, so dragging
 * doesn't flood the BLE link with writes.
 */
@Composable
private fun SettingSlider(
    label: String,
    value: Float?,
    range: ClosedFloatingPointRange<Float>,
    steps: Int = 0,
    display: (Float) -> String,
    onCommit: (Float) -> Unit,
) {
    var position by remember(value) { mutableFloatStateOf(value ?: range.start) }
    Column {
        Row {
            Text(label, Modifier.weight(1f))
            Text(if (value == null) "—" else display(position))
        }
        Slider(
            value = position,
            onValueChange = { position = it },
            onValueChangeFinished = { onCommit(position) },
            valueRange = range,
            steps = steps,
            enabled = value != null,
        )
    }
}
