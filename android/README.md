# Plant Waterer Android app

Kotlin + Jetpack Compose app that controls the ESP32 plant waterer over Bluetooth LE.

## Open and run

1. Open this `android/` folder in Android Studio (File → Open). It downloads Gradle and the SDK pieces it needs.
2. Turn on USB debugging on your phone (Settings → About phone → tap Build number 7 times → Developer options → USB debugging) and plug it in.
3. Press Run. The emulator can't do Bluetooth LE, so use a real phone.

## Layout

- `ble/PlantProtocol.kt`: UUIDs and byte encoding. Must match the `#define`s in `../plantWateringSystem.ino`. The delay between waterings defaults to 1 minute and is adjustable from 0 to 1,440 minutes in 1-minute increments; 0 disables the cooldown.
- `ble/PlantBleClient.kt`: scanning, connecting, and a queue so only one GATT operation runs at a time.
- `PlantViewModel.kt`: glue between the BLE client and the UI.
- `ui/PlantApp.kt`: permission prompt, scan list, and dashboard (gauges, Water now, settings sliders, activity log).
