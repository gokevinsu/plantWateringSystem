#include <Preferences.h>
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <BLEDescriptor.h>
#include <WiFi.h>
#include <time.h>
#include "secrets.h"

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
const unsigned long wifiConnectTimeoutMs = 15000;
const unsigned long ntpSyncTimeoutMs = 15000;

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
#define HISTORY_UUID         "29f59b4c-20ac-4315-ad3b-5d6cc07f5a34"  // write: [uint32 fromSeq, uint8 max]; read: [uint32 logId] + records
#define HISTORY_SEQ_UUID     "068a1b10-07bb-4288-9267-9622d23dd19d"  // read, notify: uint32 seq of newest record

BLEServer *bleServer = nullptr;
BLECharacteristic *moistureChar = nullptr;
BLECharacteristic *reservoirChar = nullptr;
BLECharacteristic *pumpDurationChar = nullptr;
BLECharacteristic *wateringDelayChar = nullptr;
BLECharacteristic *thresholdChar = nullptr;
BLECharacteristic *waterNowChar = nullptr;
BLECharacteristic *statusChar = nullptr;
BLECharacteristic *historyChar = nullptr;
BLECharacteristic *historySeqChar = nullptr;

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

// ---- Watering log ----
// Every pump run is recorded and kept in flash, so the phone app can download
// the full history even for waterings that happened while it was away.
//
// The ESP32 has no real-time clock. Startup NTP sets its clock when available;
// otherwise watering records retain a zero timestamp, which the app displays
// as unknown. Records from before a reboot that never got a time stay unknown.

struct __attribute__((packed)) WateringRecord {
  uint32_t seq;         // 1, 2, 3, ... never reused
  uint32_t unixTime;    // seconds since 1970 UTC, 0 = unknown
  uint32_t bootMillis;  // millis() when the pump started
  uint16_t bootId;      // which power-up it happened in
  uint16_t durationDs;  // pump run time in tenths of a second
  uint8_t flags;        // bit 0: manual (Water now)
  uint8_t reserved[3];
};
static_assert(sizeof(WateringRecord) == 20, "app expects 20-byte records");

const int LOG_CAPACITY = 100;
const uint8_t RECORD_FLAG_MANUAL = 0x01;
const uint8_t HISTORY_MAX_PER_READ = 8;  // 4 + 8 * 20 = 164 bytes, fits MTU 185

WateringRecord wateringLog[LOG_CAPACITY];  // oldest first
int logCount = 0;
uint32_t logNextSeq = 1;
uint32_t logId = 0;      // random per flash; lets the app notice a wiped log
uint16_t bootId = 0;
volatile bool logDirty = false;

bool timeSynced = false;
uint32_t syncUnixTime = 0;
uint32_t syncMillis = 0;

// History download cursor, set by the app before reading.
uint32_t historyFrom = 1;
uint8_t historyMax = HISTORY_MAX_PER_READ;

// The log is touched by loop() and by BLE callbacks (another task).
portMUX_TYPE logLock = portMUX_INITIALIZER_UNLOCKED;

void loadLog() {
  Preferences preferences;
  preferences.begin("wateringLog", false);
  logId = preferences.getUInt("id", 0);
  if (logId == 0) {
    logId = esp_random() | 1;  // never 0
    preferences.putUInt("id", logId);
  }
  bootId = preferences.getUShort("boot", 0) + 1;
  preferences.putUShort("boot", bootId);
  logNextSeq = preferences.getUInt("next", 1);
  size_t bytes = preferences.getBytesLength("records");
  if (bytes > 0 && bytes % sizeof(WateringRecord) == 0 && bytes <= sizeof(wateringLog)) {
    preferences.getBytes("records", wateringLog, bytes);
    logCount = bytes / sizeof(WateringRecord);
  }
  preferences.end();
  Serial.printf("Watering log: %d records, boot %u\n", logCount, bootId);
}

void saveLog() {
  static WateringRecord copy[LOG_CAPACITY];
  portENTER_CRITICAL(&logLock);
  int count = logCount;
  uint32_t next = logNextSeq;
  memcpy(copy, wateringLog, count * sizeof(WateringRecord));
  logDirty = false;
  portEXIT_CRITICAL(&logLock);

  Preferences preferences;
  preferences.begin("wateringLog", false);
  preferences.putBytes("records", copy, count * sizeof(WateringRecord));
  preferences.putUInt("next", next);
  preferences.end();
}

uint32_t currentUnixTime() {
  portENTER_CRITICAL(&logLock);
  uint32_t t = timeSynced ? syncUnixTime + (millis() - syncMillis) / 1000 : 0;
  portEXIT_CRITICAL(&logLock);
  return t;
}

void setSyncedTime(uint32_t unixTime, uint32_t nowMillis) {
  portENTER_CRITICAL(&logLock);
  syncUnixTime = unixTime;
  syncMillis = nowMillis;
  timeSynced = true;
  for (int i = 0; i < logCount; i++) {
    WateringRecord &r = wateringLog[i];
    if (r.unixTime == 0 && r.bootId == bootId) {
      r.unixTime = unixTime - (nowMillis - r.bootMillis) / 1000;
      logDirty = true;
    }
  }
  portEXIT_CRITICAL(&logLock);
}

void syncTimeFromWifi() {
  Serial.printf("Connecting to Wi-Fi '%s' for time sync", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

  unsigned long started = millis();
  while (WiFi.status() != WL_CONNECTED &&
         (uint32_t)(millis() - started) < wifiConnectTimeoutMs) {
    delay(250);
    Serial.print(".");
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("\nWi-Fi connected; waiting for NTP time.");
    configTzTime("PST8PDT,M3.2.0/2,M11.1.0/2", "pool.ntp.org", "time.nist.gov");

    started = millis();
    time_t now = time(nullptr);
    while (now < 1600000000 &&
           (uint32_t)(millis() - started) < ntpSyncTimeoutMs) {
      delay(250);
      now = time(nullptr);
    }

    if (now >= 1600000000) {
      setSyncedTime((uint32_t)now, millis());
      Serial.printf("Clock synchronized: %lu\n", (unsigned long)now);
    } else {
      Serial.println("NTP time sync timed out; watering times will be unknown.");
    }
  } else {
    Serial.println("\nWi-Fi connection timed out; watering times will be unknown.");
  }

  WiFi.disconnect(true, false);
  WiFi.mode(WIFI_OFF);
  Serial.println("Wi-Fi turned off.");
}

void recordWatering(bool manual, int durationMs, uint32_t startMillis, uint32_t startUnixTime) {
  WateringRecord r = {};
  r.unixTime = startUnixTime;
  r.bootMillis = startMillis;
  r.bootId = bootId;
  r.durationDs = (uint16_t)(durationMs / 100);
  r.flags = manual ? RECORD_FLAG_MANUAL : 0;

  portENTER_CRITICAL(&logLock);
  r.seq = logNextSeq++;
  if (logCount == LOG_CAPACITY) {
    memmove(&wateringLog[0], &wateringLog[1], (LOG_CAPACITY - 1) * sizeof(WateringRecord));
    logCount--;
  }
  wateringLog[logCount++] = r;
  portEXIT_CRITICAL(&logLock);

  saveLog();
  if (historySeqChar != nullptr) {
    setUint32(historySeqChar, r.seq);
    if (deviceConnected) historySeqChar->notify();
  }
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

// The app writes [uint32 fromSeq, uint8 maxRecords], then reads repeatedly.
// Each read returns [uint32 logId] followed by up to maxRecords records with
// seq >= fromSeq, and moves the cursor past them. A read with no records means
// the app has everything.
class HistoryCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *c) override {
    size_t len = c->getLength();
    uint8_t *data = c->getData();
    if (len < 4 || data == nullptr) return;
    uint32_t from = 0;
    for (int i = 0; i < 4; i++) from |= ((uint32_t)data[i]) << (8 * i);
    uint8_t maxRecords = len >= 5 ? data[4] : HISTORY_MAX_PER_READ;
    if (maxRecords < 1) maxRecords = 1;
    if (maxRecords > HISTORY_MAX_PER_READ) maxRecords = HISTORY_MAX_PER_READ;
    portENTER_CRITICAL(&logLock);
    historyFrom = from;
    historyMax = maxRecords;
    portEXIT_CRITICAL(&logLock);
  }

  void onRead(BLECharacteristic *c) override {
    uint8_t buf[4 + HISTORY_MAX_PER_READ * sizeof(WateringRecord)];
    for (int i = 0; i < 4; i++) buf[i] = (uint8_t)(logId >> (8 * i));
    size_t len = 4;
    portENTER_CRITICAL(&logLock);
    int added = 0;
    uint32_t lastSeq = 0;
    for (int i = 0; i < logCount && added < historyMax; i++) {
      if (wateringLog[i].seq < historyFrom) continue;
      memcpy(buf + len, &wateringLog[i], sizeof(WateringRecord));
      len += sizeof(WateringRecord);
      lastSeq = wateringLog[i].seq;
      added++;
    }
    if (added > 0) historyFrom = lastSeq + 1;
    portEXIT_CRITICAL(&logLock);
    c->setValue(buf, len);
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
  BLEService *service = bleServer->createService(BLEUUID(SERVICE_UUID), 48);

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

  historyChar = service->createCharacteristic(HISTORY_UUID,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_WRITE);
  addUserDescription(historyChar, "Watering History");
  historyChar->setCallbacks(new HistoryCallbacks());

  historySeqChar = addNotifyChar(service, HISTORY_SEQ_UUID, "Latest Watering",
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);

  // Initial values so reads return something meaningful right away.
  setUint8(moistureChar, 0);
  uint8_t res[2] = { 0, 0 };
  reservoirChar->setValue(res, sizeof(res));
  setUint32(pumpDurationChar, pumpDuration);
  setUint32(wateringDelayChar, wateringDelayMinutes);
  setUint8(thresholdChar, moistureThreshold);
  const char *ready = "ready";
  statusChar->setValue((uint8_t *)ready, strlen(ready));
  setUint32(historySeqChar, logNextSeq - 1);

  service->start();

  BLEAdvertising *advertising = BLEDevice::getAdvertising();
  advertising->addServiceUUID(SERVICE_UUID);
  advertising->setScanResponse(true);
  BLEDevice::startAdvertising();
  Serial.println("BLE advertising as " DEVICE_NAME);
}

void runPump(bool manual) {
  int runMs = pumpDuration;
  uint32_t startMillis = millis();
  uint32_t startUnixTime = currentUnixTime();
  digitalWrite(pumpPin, HIGH);
  delay(runMs);
  digitalWrite(pumpPin, LOW);
  lastWateringMillis = millis();
  hasWatered = true;
  recordWatering(manual, runMs, startMillis, startUnixTime);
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

void printCurrentTime() {
  uint32_t unixTime = currentUnixTime();
  if (unixTime == 0) {
    Serial.print("unknown");
    return;
  }

  time_t rawTime = unixTime;
  struct tm pacificTime;
  if (localtime_r(&rawTime, &pacificTime) == nullptr) {
    Serial.print("unknown");
    return;
  }

  char formattedTime[24];
  if (strftime(formattedTime, sizeof(formattedTime), "%Y-%m-%d %H:%M:%S %Z", &pacificTime) == 0) {
    Serial.print("unknown");
    return;
  }
  Serial.print(formattedTime);
}

void setup() {
  Serial.begin(115200);
  loadPumpSettings();
  loadLog();
  syncTimeFromWifi();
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
  if (logDirty) {
    saveLog();  // persist any records updated after time synchronization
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
  Serial.print(" | Time: ");
  printCurrentTime();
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
      runPump(true);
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
      runPump(false);
    }
  }
}
