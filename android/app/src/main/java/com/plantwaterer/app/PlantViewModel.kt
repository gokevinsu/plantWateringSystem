package com.plantwaterer.app

import android.app.Application
import androidx.lifecycle.AndroidViewModel
import androidx.lifecycle.viewModelScope
import com.plantwaterer.app.ble.FoundDevice
import com.plantwaterer.app.ble.PlantBleClient
import com.plantwaterer.app.ble.PlantState
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.launch

class PlantViewModel(app: Application) : AndroidViewModel(app) {
    private val ble = PlantBleClient(app)

    val state: StateFlow<PlantState> = ble.state
    val scanResults: StateFlow<List<FoundDevice>> = ble.scanResults
    val scanning: StateFlow<Boolean> = ble.scanning

    fun startScan() = ble.startScan()
    fun stopScan() = ble.stopScan()
    fun connect(address: String) = ble.connect(address)
    fun reconnect() = ble.reconnect()
    fun disconnect() = ble.disconnect()
    fun clearError() = ble.clearError()

    fun setPumpDuration(ms: Int) = launchBle { ble.setPumpDuration(ms) }
    fun setWateringDelay(minutes: Int) = launchBle { ble.setWateringDelay(minutes) }
    fun setThreshold(percent: Int) = launchBle { ble.setThreshold(percent) }
    fun waterNow() = launchBle { ble.waterNow() }

    private fun launchBle(block: suspend () -> Unit) {
        viewModelScope.launch {
            try {
                block()
            } catch (e: CancellationException) {
                throw e
            } catch (e: Exception) {
                ble.reportError(e.message ?: e.toString())
            }
        }
    }

    override fun onCleared() {
        ble.close()
    }
}
