#include <Arduino.h>
#include <WiFi.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <SensirionI2CScd4x.h>
#include "iot_pins.h"
#include "iot_display.h"
#include "iot_ca_certs.h"
#include "provision.h"
#include "firebase_auth.h"
#include "uplink.h"

SensirionI2CScd4x scd4x;
uint32_t seq = 0;
uint32_t bootCount = 0;
Creds creds;
constexpr uint32_t BUTTON_DEBOUNCE_MS = 30;
constexpr uint32_t MEASUREMENT_INTERVAL_MS = 5000;
uint32_t lastMeasurementCheckMs = 0;

// Set by the serial command "CA WRONG" to prove the device rejects an untrusted chain.
bool useWrongCa = false;

constexpr uint16_t FIRST_RED_PPM = 1201;
constexpr size_t SAMPLE_COUNT = 13;  // One minute at the normal sampling interval.
struct Co2Sample {
  uint32_t timeMs;
  uint16_t ppm;
};
Co2Sample samples[SAMPLE_COUNT];
size_t nextSample = 0;
size_t samplesUsed = 0;

void recordCo2(uint16_t ppm) {
  samples[nextSample] = {millis(), ppm};
  nextSample = (nextSample + 1) % SAMPLE_COUNT;
  if (samplesUsed < SAMPLE_COUNT) ++samplesUsed;
}

void showCo2Forecast() {
  if (!iotEnsureDisplay()) return;

  if (samplesUsed == 0) {
    iotDisplayLines("Waiting for CO2 data");
    return;
  }

  const Co2Sample& latest = samples[(nextSample + SAMPLE_COUNT - 1) % SAMPLE_COUNT];
  const String current = String("CO2: ") + latest.ppm + " ppm";
  if (millis() - latest.timeMs > 15000) {
    iotDisplayLines(current, "Reading is stale");
    return;
  }

  const bool alreadyRed = latest.ppm >= FIRST_RED_PPM;
  // Once the buffer is full, nextSample points to the oldest reading.
  const Co2Sample& oldest = samples[nextSample];
  const uint32_t elapsedMs = latest.timeMs - oldest.timeMs;
  if (samplesUsed < SAMPLE_COUNT || elapsedMs == 0 || elapsedMs > 90000) {
    iotDisplayLines(current, "Collecting trend...", alreadyRed ? "Already RED" : "");
    return;
  }

  const float rate = (int(latest.ppm) - int(oldest.ppm)) * 60000.0f / elapsedMs;
  const String trend = String("Rate: ") + (rate > 0 ? "+" : "") + String(rate, 1) + " ppm/min";
  String estimate;
  if (alreadyRed) {
    estimate = "Already RED";
  } else if (rate <= 0) {
    estimate = "CO2 flat or falling";
  } else {
    const float minutes = (FIRST_RED_PPM - latest.ppm) / rate;
    estimate = minutes < 1 ? String("RED in <1 min")
                           : String("RED in ~") + String(minutes, 0) + " min";
  }
  iotDisplayLines(current, trend, estimate);
}

void checkButton2() {
  static int lastReading = HIGH;
  static int stableReading = HIGH;
  static uint32_t lastChangeMs = 0;

  const int reading = digitalRead(IoTPins::BUTTON_2);
  const uint32_t now = millis();
  if (reading != lastReading) {
    lastReading = reading;
    lastChangeMs = now;
  }

  if (reading != stableReading && now - lastChangeMs >= BUTTON_DEBOUNCE_MS) {
    stableReading = reading;
    if (stableReading == LOW) {
      Serial.println("Button 2 pressed");
      showCo2Forecast();
    }
  }
}

void connectWiFi() {
  if (WiFi.status() == WL_CONNECTED) return;
  
  Serial.printf("\nConnecting to SSID: %s\n", creds.wifiSsid.c_str());
  WiFi.mode(WIFI_STA); // Explicitly set station mode
  WiFi.begin(creds.wifiSsid.c_str(), creds.wifiPass.c_str());

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED) {
    // Poll the console every 50 ms so STATUS and FORGET work while Wi-Fi is failing.
    for (int i = 0; i < 10; ++i) {
      delay(50);
      consolePoll();
    }
    Serial.print(".");
    attempts++;
    
    // If it takes more than 15 seconds, print status and retry
    if (attempts > 30) {
      Serial.printf("\nConnection status code: %d (Refer to wl_status_t)", WiFi.status());
      Serial.println("\nRetrying Wi-Fi connection...");
      WiFi.disconnect();
      WiFi.begin(creds.wifiSsid.c_str(), creds.wifiPass.c_str());
      attempts = 0;
    }
  }
  
  Serial.print("\nConnected! IP Address: ");
  Serial.println(WiFi.localIP());
}

// Sign-in failures retry at most this often; sampling continues meanwhile.
constexpr uint32_t SIGN_IN_RETRY_MS = 30000;
uint32_t lastSignInTryMs = 0;

void sendToFirebase(uint16_t co2, float tempC, float humPct) {
  if (WiFi.status() != WL_CONNECTED) {
    connectWiFi();
  }

  // seq advances even when the upload is skipped, so a gap stays visible in history.
  const uint32_t thisSeq = ++seq;

  // Determine threshold status
  const char* status = "GREEN";
  if (co2 > 1200) status = "RED";
  else if (co2 >= 800) status = "YELLOW";

  char key[24];
  snprintf(key, sizeof(key), "b%04lu-s%06lu", (unsigned long)bootCount, (unsigned long)thisSeq);

  if (!fbHasValidToken()) {
    if (millis() - lastSignInTryMs >= SIGN_IN_RETRY_MS) {
      lastSignInTryMs = millis();
      fbSignIn(creds);
    }
    if (!fbHasValidToken()) {
      Serial.printf("[PATCH] skipped (not signed in) | %s | CO2: %u ppm\n", key, co2);
      return;
    }
  }
  if (!fbRefreshIfDue(creds)) {
    Serial.printf("[PATCH] skipped (token expired) | %s | CO2: %u ppm\n", key, co2);
    return;
  }

  // One request writes latest and a history entry keyed by boot+seq, so a retry overwrites
  // the same key instead of adding a duplicate.
  JsonDocument reading;
  reading["device_id"] = "group12-esp32-01";
  reading["boot"] = bootCount;
  reading["seq"] = thisSeq;
  reading["co2_ppm"] = co2;
  reading["temp_c"] = roundf(tempC * 10.0f) / 10.0f;
  reading["humidity_pct"] = roundf(humPct * 10.0f) / 10.0f;
  reading["status"] = status;
  reading["wifi_rssi"] = WiFi.RSSI();
  reading["server_ts"][".sv"] = "timestamp";  // Firebase fills in UTC ms

  JsonDocument doc;
  doc["latest"] = reading;
  doc[String("history/") + key] = reading;
  String body;
  serializeJson(doc, body);

  const int httpCode = uplinkPatch(body);
  Serial.printf("[PATCH] HTTP %d | %s | CO2: %u ppm | Temp: %.1f C\n", httpCode, key, co2, tempC);
}

void setup() {
  Serial.begin(115200);
  pinMode(IoTPins::BUTTON_1, INPUT_PULLUP);
  pinMode(IoTPins::BUTTON_2, INPUT_PULLUP);
  delay(500);

  // Default ESP32 I2C pins: SDA = 21, SCL = 22
  Wire.begin(21, 22);
  scd4x.begin(Wire);

  // Stop any ongoing measurement before starting periodic mode
  scd4x.stopPeriodicMeasurement();
  delay(500);
  
  int16_t err = scd4x.startPeriodicMeasurement();
  if (err != 0) {
    Serial.printf("SCD40 start error: %d\n", err);
  } else {
    Serial.println("SCD40 started successfully. Waiting 5s for first measurement...");
  }

  bootCount = bumpBootCount();
  Serial.printf("Boot #%lu\n", (unsigned long)bootCount);
  consoleBegin(bootCount);
  if (!loadCreds(creds)) waitForCredentials();
  Serial.println("Console: STATUS | PROVISION | FORGET | TOKEN REFRESH | CA WRONG | CA GOOD (any time)");

  connectWiFi();
  uplinkInit();
  lastSignInTryMs = millis();
  fbSignIn(creds);
  lastMeasurementCheckMs = millis();
}

void loop() {
  consolePoll();
  checkButton2();

  const uint32_t now = millis();
  if (now - lastMeasurementCheckMs < MEASUREMENT_INTERVAL_MS) return;
  lastMeasurementCheckMs = now;

  bool dataReady = false;
  uint16_t error = scd4x.getDataReadyFlag(dataReady);
  if (!dataReady) {
    Serial.println("Data not ready yet...");
    return;
  }

  uint16_t co2 = 0;
  float tempC = 0.0f;
  float humPct = 0.0f;

  int16_t err = scd4x.readMeasurement(co2, tempC, humPct);
  if (err != 0 || co2 == 0) {
    Serial.printf("Read error or invalid CO2 (err=%d, co2=%u)\n", err, co2);
    return;
  }

  recordCo2(co2);
  sendToFirebase(co2, tempC, humPct);
}
