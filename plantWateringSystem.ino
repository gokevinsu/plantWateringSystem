#include <Preferences.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <BLEDescriptor.h>

const uint8_t triggerPin = 5;
const uint8_t echoPin = 6;
const uint8_t soilMoisturePin = 4;
const uint8_t pumpPin = 7;
const int dryValue = 2560;
const int wetValue = 1200;
int moisturePercent = 0;
long duration;
int distance;
int resevoirPercent = 0;
const int resevoirHeight = 16;
bool resevoirEmpty = false;

// Settings that the phone app can change. They are written from the BLE task
// and read in loop(), so they are marked volatile.
volatile int moistureThreshold = 30;
volatile int pumpDuration = 0;   // milliseconds
volatile int wateringDelayMinutes = 1;

const int maxPumpDuration = 30000;  // safety cap: 30 s per watering
const int maxWateringDelayMinutes = 1440;

// Flags set by BLE callbacks and handled in loop(). Callbacks run in the BLE
// task, so they only set flags; slow work (NVS writes, running the pump)
// happens in loop().
volatile bool settingsDirty = false;
volatile bool waterRequested = false;
volatile bool deviceConnected = false;
unsigned long lastWateringMillis = 0;
bool hasWatered = false;

// ---- BLE UUIDs (the phone app must use the same ones) ----
#define DEVICE_NAME          "PlantWaterer"
#define SERVICE_UUID         "772e2d6a-d0e6-4956-8be1-19c399f2ec58"
#define MOISTURE_UUID        "e3b68641-406e-4f5f-9073-bc6bfaa8f5c1"  // read, notify: uint8 percent
#define RESERVOIR_UUID       "e3518104-13de-4e01-8aad-20cbe0c47ebb"  // read, notify: [uint8 percent, uint8 empty]
#define PUMP_DURATION_UUID   "fc46f71f-5344-4181-92f1-68b115aaf85d"  // read, write: uint32 LE, ms
#define WATERING_DELAY_UUID  "b615f330-4e75-4aad-bd07-d9f494c9f5a1"  // read, write: uint32 LE, minutes
#define THRESHOLD_UUID       "a1800d6a-251c-4669-a292-e808e0340ed3"  // read, write: uint8 percent
#define WATER_NOW_UUID       "c8f1c636-e025-4a59-9489-f47e2c658d7d"  // write: any byte
#define STATUS_UUID          "0a7c8a2f-309f-4aea-b357-2a43a49ca312"  // read, notify: UTF-8 text

BLEServer *bleServer = nullptr;
BLECharacteristic *moistureChar = nullptr;
BLECharacteristic *reservoirChar = nullptr;
BLECharacteristic *pumpDurationChar = nullptr;
BLECharacteristic *wateringDelayChar = nullptr;
BLECharacteristic *thresholdChar = nullptr;
BLECharacteristic *waterNowChar = nullptr;
BLECharacteristic *statusChar = nullptr;

int lastSentMoisture = -1;
int lastSentReservoir = -1;
bool lastSentEmpty = false;

void savePumpSettings() {
  Preferences preferences;
  preferences.begin("pumpSettings", false);
  preferences.putInt("duration", pumpDuration);
  preferences.putInt("wateringDelay", wateringDelayMinutes);
  preferences.putInt("threshold", moistureThreshold);
  preferences.end();
}

void loadPumpSettings() {
  Preferences preferences;
  preferences.begin("pumpSettings", false);
  pumpDuration = preferences.getInt("duration", 3000);
  wateringDelayMinutes = constrain(preferences.getInt("wateringDelay", 1), 0, maxWateringDelayMinutes);
  moistureThreshold = preferences.getInt("threshold", 20);
  preferences.end();
}

// ---- Little-endian helpers ----
void setUint32(BLECharacteristic *c, uint32_t v) {
  uint8_t buf[4] = { (uint8_t)(v & 0xFF), (uint8_t)(v >> 8),
                     (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
  c->setValue(buf, sizeof(buf));
}

void setUint8(BLECharacteristic *c, uint8_t v) {
  c->setValue(&v, 1);
}

// Reads up to 4 little-endian bytes from a write. Returns false if empty.
bool readUint(BLECharacteristic *c, uint32_t &out) {
  size_t len = c->getLength();
  uint8_t *data = c->getData();
  if (len == 0 || data == nullptr) return false;
  if (len > 4) len = 4;
  out = 0;
  for (size_t i = 0; i < len; i++) {
    out |= ((uint32_t)data[i]) << (8 * i);
  }
  return true;
}

// Prints a status line and pushes it to the app. With dedupe, repeats of the
// same message (e.g. "reservoir is empty" every loop) are only notified once.
// Pump events pass dedupe=false so every watering reaches the app's history.
String lastStatus;

void sendStatus(const char *msg, bool dedupe = true) {
  Serial.println(msg);
  if (statusChar == nullptr || (dedupe && lastStatus == msg)) return;
  lastStatus = msg;
  statusChar->setValue((uint8_t *)msg, strlen(msg));
  if (deviceConnected) statusChar->notify();
}

// ---- BLE callbacks ----
class ServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer *server) override {
    deviceConnected = true;
  }
  void onDisconnect(BLEServer *server) override {
    deviceConnected = false;
    // Advertising stops when a phone connects; restart it so the app can reconnect.
    server->startAdvertising();
  }
};

class PumpDurationCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c) override {
    uint32_t v;
    if (!readUint(c, v)) return;
    pumpDuration = (int)min(v, (uint32_t)maxPumpDuration);
    setUint32(c, pumpDuration);
    settingsDirty = true;
  }
};

class WateringDelayCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c) override {
    uint32_t v;
    if (!readUint(c, v)) return;
    wateringDelayMinutes = (int)min(v, (uint32_t)maxWateringDelayMinutes);
    setUint32(c, wateringDelayMinutes);
    settingsDirty = true;
  }
};

class ThresholdCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c) override {
    uint32_t v;
    if (!readUint(c, v)) return;
    moistureThreshold = (int)min(v, (uint32_t)100);
    setUint8(c, moistureThreshold);
    settingsDirty = true;
  }
};

class WaterNowCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c) override {
    waterRequested = true;
  }
};

void addUserDescription(BLECharacteristic *characteristic, const char *name) {
  BLEDescriptor *description = new BLEDescriptor(BLEUUID((uint16_t)0x2901));
  description->setValue(String(name));
  characteristic->addDescriptor(description);
}

BLECharacteristic *addNotifyChar(BLEService *service, const char *uuid, const char *name, uint32_t props) {
  BLECharacteristic *c = service->createCharacteristic(uuid, props);
  c->addDescriptor(new BLE2902());  // lets the phone subscribe to notifications
  addUserDescription(c, name);
  return c;
}

void setupBLE() {
  BLEDevice::init(DEVICE_NAME);
  // Default BLE packets carry only 20 bytes, which cuts off status messages.
  // Allow larger packets; the phone app requests the same size on connect.
  BLEDevice::setMTU(185);
  bleServer = BLEDevice::createServer();
  bleServer->setCallbacks(new ServerCallbacks());

  // Characteristics and descriptors need more handles than the default 15.
  BLEService *service = bleServer->createService(BLEUUID(SERVICE_UUID), 32);

  moistureChar = addNotifyChar(service, MOISTURE_UUID, "Soil Moisture",
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
  reservoirChar = addNotifyChar(service, RESERVOIR_UUID, "Reservoir",
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
  statusChar = addNotifyChar(service, STATUS_UUID, "Status",
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);

  pumpDurationChar = service->createCharacteristic(PUMP_DURATION_UUID,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE);
  addUserDescription(pumpDurationChar, "Pump Duration");
  pumpDurationChar->setCallbacks(new PumpDurationCallbacks());

  wateringDelayChar = service->createCharacteristic(WATERING_DELAY_UUID,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE);
  addUserDescription(wateringDelayChar, "Delay Between Waterings");
  wateringDelayChar->setCallbacks(new WateringDelayCallbacks());

  thresholdChar = service->createCharacteristic(THRESHOLD_UUID,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE);
  addUserDescription(thresholdChar, "Moisture Threshold");
  thresholdChar->setCallbacks(new ThresholdCallbacks());

  waterNowChar = service->createCharacteristic(WATER_NOW_UUID,
      BLECharacteristic::PROPERTY_WRITE);
  addUserDescription(waterNowChar, "Water Now");
  waterNowChar->setCallbacks(new WaterNowCallbacks());

  // Initial values so reads return something meaningful right away.
  setUint8(moistureChar, 0);
  uint8_t res[2] = { 0, 0 };
  reservoirChar->setValue(res, sizeof(res));
  setUint32(pumpDurationChar, pumpDuration);
  setUint32(wateringDelayChar, wateringDelayMinutes);
  setUint8(thresholdChar, moistureThreshold);
  const char *ready = "ready";
  statusChar->setValue((uint8_t *)ready, strlen(ready));

  service->start();

  BLEAdvertising *advertising = BLEDevice::getAdvertising();
  advertising->addServiceUUID(SERVICE_UUID);
  advertising->setScanResponse(true);
  BLEDevice::startAdvertising();
  Serial.println("BLE advertising as " DEVICE_NAME);
}

void runPump() {
  digitalWrite(pumpPin, HIGH);
  delay(pumpDuration);
  digitalWrite(pumpPin, LOW);
  lastWateringMillis = millis();
  hasWatered = true;
}

bool wateringCooldownActive() {
  const uint32_t delayMs = (uint32_t)wateringDelayMinutes * 60UL * 1000UL;
  return hasWatered && (uint32_t)(millis() - lastWateringMillis) < delayMs;
}

void publishSensorValues() {
  if (moisturePercent != lastSentMoisture) {
    setUint8(moistureChar, moisturePercent);
    if (deviceConnected) moistureChar->notify();
    lastSentMoisture = moisturePercent;
  }
  if (resevoirPercent != lastSentReservoir || resevoirEmpty != lastSentEmpty) {
    uint8_t res[2] = { (uint8_t)resevoirPercent, (uint8_t)(resevoirEmpty ? 1 : 0) };
    reservoirChar->setValue(res, sizeof(res));
    if (deviceConnected) reservoirChar->notify();
    lastSentReservoir = resevoirPercent;
    lastSentEmpty = resevoirEmpty;
  }
}

void setup() {
  Serial.begin(115200);
  loadPumpSettings();
  pinMode(triggerPin, OUTPUT);
  pinMode(echoPin, INPUT);
  pinMode(soilMoisturePin, INPUT);
  pinMode(pumpPin, OUTPUT);
  digitalWrite(pumpPin, LOW);
  setupBLE();
}

void loop() {
  if (settingsDirty) {
    settingsDirty = false;
    savePumpSettings();
    Serial.printf("Settings saved: duration=%dms watering delay=%dmin threshold=%d%%\n",
                  pumpDuration, wateringDelayMinutes, moistureThreshold);
  }

  unsigned long sum = 0;
  for(int i = 0; i < 10; i++){
    sum += analogRead(soilMoisturePin);
    delay(10);
  }
  moisturePercent = map(sum / 10, dryValue, wetValue, 0, 100);
  moisturePercent = constrain(moisturePercent, 0, 100);

  digitalWrite(triggerPin, LOW);
  delayMicroseconds(2);
  digitalWrite(triggerPin, HIGH);
  delayMicroseconds(10);
  digitalWrite(triggerPin, LOW);
  duration = pulseIn(echoPin, HIGH);
  distance = duration * 0.034 / 2;
  resevoirPercent = map(distance, 3, resevoirHeight, 100, 0);
  resevoirPercent = constrain(resevoirPercent, 0, 100);
  resevoirPercent =  ((resevoirPercent + 2) / 10) * 10;
  resevoirEmpty = (resevoirPercent < 10);

  publishSensorValues();

  Serial.print("Moisture: ");
  Serial.print(moisturePercent);
  Serial.print("%");
  Serial.print(" | Reservoir: ");
  Serial.print(resevoirPercent);
  Serial.print("%");
  if (resevoirEmpty) {
    Serial.print(" | Reservoir is empty");
  }
  Serial.println();

  if (waterRequested) {
    waterRequested = false;
    // Manual watering is a deliberate request, so it ignores the cooldown.
    // It still refuses an empty reservoir so the pump can't run dry.
    if (resevoirEmpty) {
      sendStatus("Manual watering refused: reservoir is empty.");
    } else {
      sendStatus("Manual watering: pump on.", false);
      runPump();
      sendStatus("Manual watering: done.");
    }
  }

  if (moisturePercent < moistureThreshold) {
    if (resevoirEmpty) {
      sendStatus("Soil is dry but reservoir is empty. Cannot activate pump.");
    } else if (wateringCooldownActive()) {
      sendStatus("Automatic watering delayed: cooldown active.");
    } else {
      sendStatus("Soil is dry. Activating pump.", false);
      runPump();
    }
  }
}
