#include <Preferences.h>

const uint8_t triggerPin = 5;
const uint8_t echoPin = 6;
const uint8_t soilMoisturePin = 4;
const uint8_t pumpPin = 7;
const int dryValue = 2560;
const int wetValue = 1200;
const int moistureThreshold = 30;
int moisturePercent = 0;
long duration;
int distance;
int pumpSpeed = 0;
int pumpDuration = 0;
int resevoirPercent = 0;
const int resevoirHeight = 16; 
bool resevoirEmpty = false;

void savePumpSettings() {
  Preferences preferences;
  preferences.begin("pumpSettings", false);
  preferences.putInt("speed", pumpSpeed);
  preferences.putInt("duration", pumpDuration);
  preferences.end();
}

void loadPumpSettings() {
  Preferences preferences;
  preferences.begin("pumpSettings", false);
  pumpSpeed = preferences.getInt("speed", 0);
  pumpDuration = preferences.getInt("duration", 0);
  preferences.end();
}

void setup() {
  loadPumpSettings();
  pinMode(triggerPin, OUTPUT);
  pinMode(echoPin, INPUT);
  pinMode(soilMoisturePin, INPUT);
  ledcAttach(pumpPin, 500, 12);
  Serial.begin(115200);
}

void loop() {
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
  if(moisturePercent < moistureThreshold && !resevoirEmpty) {
    Serial.println("Soil is dry. Activating pump.");
    ledcWrite(pumpPin, pumpSpeed);
    delay(pumpDuration);
    ledcWrite(pumpPin, 0);
  }
  if (moisturePercent < moistureThreshold && resevoirEmpty) {
    Serial.println("Soil is dry but reservoir is empty. Cannot activate pump.");
  }
}
