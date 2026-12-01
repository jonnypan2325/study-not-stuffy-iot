#include <Arduino.h>
#include <WiFi.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <SensirionI2CScd4x.h>
#include <esp_system.h>
#include "iot_pins.h"
#include "iot_display.h"
#include "iot_ca_certs.h"
#include "watchdog.h"
#include "devclock.h"
#include "events.h"
#include "readings.h"
#include "signing.h"
#include "provision.h"
#include "firebase_auth.h"
#include "uplink.h"
#include "wifi_mgr.h"
#include "alerts.h"

SensirionI2CScd4x scd4x;
uint32_t seq = 0;
uint32_t bootCount = 0;
Creds creds;
constexpr uint32_t BUTTON_DEBOUNCE_MS = 30;
constexpr uint32_t MEASUREMENT_INTERVAL_MS = 5000;
// SCD41 automatic self-calibration assumes 400 ppm is seen at least weekly. A room that stays
// occupied would be calibrated against the wrong baseline, so it stays off. Not persisted.
constexpr bool SCD_AUTO_SELF_CALIBRATION = false;
#define FW_BUILD __DATE__ " " __TIME__
uint32_t lastMeasurementCheckMs = 0;

// Set by the serial command "CA WRONG" to prove the device rejects an untrusted chain.
bool useWrongCa = false;

constexpr uint16_t RED_ABOVE_PPM = 1200;
constexpr uint16_t YELLOW_FROM_PPM = 800;
constexpr uint16_t FIRST_RED_PPM = RED_ABOVE_PPM + 1;
constexpr size_t SAMPLE_COUNT = 37;          // 3 min at the normal sampling interval
constexpr size_t MIN_FORECAST_SAMPLES = 25;  // forecast once 2 min of data exist
constexpr float FLAT_RATE_PPM_MIN = 2.0f;    // about the slope's noise; below this, call it flat
constexpr float MAX_FORECAST_MIN = 120.0f;
constexpr float OUTDOOR_PPM = 420.0f;  // fresh air the room decays toward (measured 2026-11-30)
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

const Co2Sample& sampleFromOldest(size_t i) {
  return samples[(nextSample + SAMPLE_COUNT - samplesUsed + i) % SAMPLE_COUNT];
}

// Least-squares slope of the stored samples in ppm per minute. Fitting every sample instead of
// subtracting two of them makes the rate about 8 times less sensitive to sensor noise.
bool co2SlopePerMin(float& slope) {
  if (samplesUsed < 3) return false;
  const uint32_t t0 = sampleFromOldest(0).timeMs;
  double tMean = 0, yMean = 0;
  for (size_t i = 0; i < samplesUsed; ++i) {
    tMean += (double)(sampleFromOldest(i).timeMs - t0);
    yMean += sampleFromOldest(i).ppm;
  }
  tMean /= samplesUsed;
  yMean /= samplesUsed;
  double sxy = 0, sxx = 0;
  for (size_t i = 0; i < samplesUsed; ++i) {
    const double dt = (double)(sampleFromOldest(i).timeMs - t0) - tMean;
    sxy += dt * (sampleFromOldest(i).ppm - yMean);
    sxx += dt * dt;
  }
  if (sxx <= 0) return false;
  slope = (float)(sxy / sxx * 60000.0);
  return true;
}

// Falling CO2 decays exponentially toward outdoor air, so a straight line would promise the
// target too early. Minutes to fall from c to target at the current (negative) rate, or -1.
float minutesToFallTo(float c, float rate, float target) {
  if (rate >= 0 || c <= target || target <= OUTDOOR_PPM || c <= OUTDOOR_PPM) return -1;
  const float tau = (c - OUTDOOR_PPM) / -rate;
  return tau * logf((c - OUTDOOR_PPM) / (target - OUTDOOR_PPM));
}

String minutesText(const char* label, float minutes) {
  if (minutes < 1) return String(label) + " <1 min";
  if (minutes > MAX_FORECAST_MIN) return String(label) + " >2 h";
  return String(label) + " ~" + String(minutes, 0) + " min";
}

void showCo2Forecast() {
  if (!iotEnsureDisplay()) return;

  if (samplesUsed == 0) {
    iotDisplayLines("Waiting for CO2 data");
    return;
  }

  const Co2Sample& latest = sampleFromOldest(samplesUsed - 1);
  const String current = String("CO2: ") + latest.ppm + " ppm";
  if (millis() - latest.timeMs > 15000) {
    iotDisplayLines(current, "Reading is stale");
    return;
  }

  const bool alreadyRed = latest.ppm >= FIRST_RED_PPM;
  const uint32_t elapsedMs = latest.timeMs - sampleFromOldest(0).timeMs;
  float rate = 0;
  // A long gap between samples (e.g. a stall) would distort the fit, so wait for fresh data.
  if (samplesUsed < MIN_FORECAST_SAMPLES || elapsedMs > (SAMPLE_COUNT + 6) * 5000UL ||
      !co2SlopePerMin(rate)) {
    iotDisplayLines(current, "Collecting trend...", alreadyRed ? "Already RED" : "");
    return;
  }

  const String trend = String("Rate: ") + (rate > 0 ? "+" : "") + String(rate, 1) + " ppm/min";
  if (rate <= -FLAT_RATE_PPM_MIN && latest.ppm >= YELLOW_FROM_PPM) {
    const String green = minutesText("GREEN in", minutesToFallTo(latest.ppm, rate, YELLOW_FROM_PPM - 1));
    const String belowRed =
        alreadyRed ? minutesText("Below RED", minutesToFallTo(latest.ppm, rate, RED_ABOVE_PPM)) : "";
    iotDisplayLines(current, trend, alreadyRed ? belowRed : green, alreadyRed ? green : "");
    return;
  }
  String estimate;
  if (alreadyRed) {
    estimate = "Already RED";
  } else if (rate < FLAT_RATE_PPM_MIN) {
    estimate = rate <= -FLAT_RATE_PPM_MIN ? "CO2 falling" : "CO2 steady";
  } else {
    estimate = minutesText("RED in", (FIRST_RED_PPM - latest.ppm) / rate);
  }
  iotDisplayLines(current, trend, estimate);
}

struct ButtonState {
  int last = HIGH;
  int stable = HIGH;
  uint32_t changeMs = 0;
};

// True once per debounced press.
bool buttonPressed(uint8_t pin, ButtonState& b) {
  const int reading = digitalRead(pin);
  const uint32_t now = millis();
  if (reading != b.last) {
    b.last = reading;
    b.changeMs = now;
  }
  if (reading != b.stable && now - b.changeMs >= BUTTON_DEBOUNCE_MS) {
    b.stable = reading;
    return reading == LOW;
  }
  return false;
}

// What the OLED shows between button screens: the newest reading and the alert state.
bool liveHave = false;
uint16_t liveCo2 = 0;
int16_t liveTemp10 = 0;
int16_t liveHum10 = 0;
uint32_t liveGen = 0;  // bumps with every reading so the screen redraws

bool overlayActive = false;  // a button screen is up and the live view waits
uint32_t overlayUntilMs = 0;
uint32_t button1QuietUntilMs = 0;
constexpr uint32_t FORECAST_SHOW_MS = 10000;
constexpr uint32_t CONFIRM_RESULT_SHOW_MS = 3000;
constexpr uint32_t BUTTON1_QUIET_MS = 1000;

void showOverlayFor(uint32_t ms) {
  overlayActive = true;
  overlayUntilMs = millis() + ms;
}

// Called when a confirm prompt ends: its Button 1 press is not a snooze, and the result stays up.
void noteConfirmEnded() {
  button1QuietUntilMs = millis() + BUTTON1_QUIET_MS;
  showOverlayFor(CONFIRM_RESULT_SHOW_MS);
}

void checkButton2() {
  static ButtonState b;
  if (buttonPressed(IoTPins::BUTTON_2, b)) {
    Serial.println("Button 2 pressed");
    showCo2Forecast();
    showOverlayFor(FORECAST_SHOW_MS);
  }
}

void checkButton1() {
  static ButtonState b;
  if ((int32_t)(button1QuietUntilMs - millis()) > 0) {
    b.last = b.stable = digitalRead(IoTPins::BUTTON_1);
    return;
  }
  if (buttonPressed(IoTPins::BUTTON_1, b)) {
    Serial.println("Button 1 pressed");
    snoozePress();
  }
}

void drawLive(const char* alertLine, const char* netLine) {
  static const char* const STATUS_WORDS[] = {"GREEN", "YELLOW", "RED"};
  auto& d = iotDisplay();
  d.clearDisplay();
  d.setTextColor(SSD1306_WHITE);
  d.setTextSize(1);
  if (!liveHave) {
    d.setCursor(0, 0);
    d.print("Waiting for CO2...");
  } else {
    d.setTextSize(2);
    d.setCursor(0, 0);
    d.print(liveCo2);
    d.setTextSize(1);
    d.print(" ppm");
    d.setTextSize(2);
    d.setCursor(0, 20);
    d.print(STATUS_WORDS[alertStatus]);
    d.setTextSize(1);
    d.setCursor(0, 40);
    d.printf("%d.%dC  %d.%d%%", liveTemp10 / 10, abs(liveTemp10 % 10), liveHum10 / 10,
             abs(liveHum10 % 10));
  }
  d.setCursor(0, 48);
  d.print(alertLine);
  d.setCursor(0, 56);
  d.print(netLine);
  d.display();
}

// Redraws only when the reading or one of the two small status lines changed.
void displayService() {
  static uint32_t drawnGen = UINT32_MAX;
  static char drawnAlert[24] = "";
  static char drawnNet[24] = "";
  if (overlayActive) {
    if ((int32_t)(millis() - overlayUntilMs) < 0) return;
    overlayActive = false;
    drawnGen = UINT32_MAX;
  }

  char alertLine[24] = "";
  if (alertSnoozed()) {
    snprintf(alertLine, sizeof(alertLine), "SNOOZED %lum%s", (unsigned long)snoozeMinutesLeft(),
             pushAlertSent ? " PUSH SENT" : "");
  } else if (alertActive()) {
    snprintf(alertLine, sizeof(alertLine), "BUZZ%s", pushAlertSent ? " PUSH SENT" : "");
  } else if (pushAlertSent) {
    snprintf(alertLine, sizeof(alertLine), "PUSH SENT");
  }
  char netLine[24];
  if (readingCount > 0) {
    snprintf(netLine, sizeof(netLine), "%s buf %u", wifiIsUp() ? "WiFi up" : "WiFi DOWN",
             (unsigned)readingCount);
  } else {
    snprintf(netLine, sizeof(netLine), "%s", wifiIsUp() ? "WiFi up" : "WiFi DOWN");
  }

  if (drawnGen == liveGen && strcmp(drawnAlert, alertLine) == 0 &&
      strcmp(drawnNet, netLine) == 0) {
    return;
  }
  if (!iotEnsureDisplay()) return;
  drawLive(alertLine, netLine);
  drawnGen = liveGen;
  snprintf(drawnAlert, sizeof(drawnAlert), "%s", alertLine);
  snprintf(drawnNet, sizeof(drawnNet), "%s", netLine);
}

// Sign-in failures retry at most this often; sampling continues meanwhile.
constexpr uint32_t SIGN_IN_RETRY_MS = 30000;
uint32_t lastSignInTryMs = 0;
bool signInTried = false;

constexpr size_t BODY_CAP = 16384;
constexpr size_t BODY_SOFT_MAX = 14000;  // stop adding items past this, each item is under 700 B
constexpr size_t MAX_BACKFILL_PER_PATCH = 20;
constexpr size_t MAX_EVENTS_PER_PATCH = 16;
char bodyBuf[BODY_CAP];

struct BodyWriter {
  char* buf;
  size_t cap;
  size_t len = 0;
  bool overflow = false;
  BodyWriter(char* b, size_t c) : buf(b), cap(c) {}
  void add(const char* fmt, ...) __attribute__((format(printf, 2, 3))) {
    if (overflow) return;
    va_list args;
    va_start(args, fmt);
    const int n = vsnprintf(buf + len, cap - len, fmt, args);
    va_end(args);
    if (n < 0 || (size_t)n >= cap - len) {
      overflow = true;
      return;
    }
    len += n;
  }
};

// Sampled when the reading is taken; only the live reading carries them.
struct Health {
  uint32_t heapFree;
  uint32_t heapMin;
  bool hasTxPrev;
  uint32_t txMsPrev;
};
bool txSeen = false;

void formatKey(char* key, size_t cap, uint32_t seqNo) {
  snprintf(key, cap, "b%04lu-s%06lu", (unsigned long)bootCount, (unsigned long)seqNo);
}

void addTenths(BodyWriter& w, int v) {
  w.add("%s%d.%d", v < 0 ? "-" : "", abs(v) / 10, abs(v) % 10);
}

void addTime(BodyWriter& w, int64_t devTs) {
  if (devTs > 0) {
    char iso[28];
    clockLocalIso(devTs, iso, sizeof(iso));
    w.add(",\"dev_ts\":%lld,\"dev_time\":\"%s\"", (long long)devTs, iso);
  } else {
    w.add(",\"time_synced\":false");
  }
}

// The exact bytes that get signed. Same values and formatting as the JSON fields.
void canonicalMsg(char* out, size_t cap, const Reading& r) {
  static const char* const STATUS_NAMES[] = {"GREEN", "YELLOW", "RED"};
  snprintf(out, cap, "group12-esp32-01|%lu|%lu|%u|%s%d.%d|%s%d.%d|%s|%lld",
           (unsigned long)bootCount, (unsigned long)r.seq, r.co2, r.temp10 < 0 ? "-" : "",
           abs(r.temp10) / 10, abs(r.temp10) % 10, r.hum10 < 0 ? "-" : "", abs(r.hum10) / 10,
           abs(r.hum10) % 10, STATUS_NAMES[r.status], (long long)r.devTs);
}

struct Signed {
  char msg[96];
  char sig[129];
  bool ok;
};

// Signed when the reading goes into a body, because the ring has no room for signatures.
// After one failure the rest of the body is left unsigned instead of waiting on a dead chip.
void signReading(const Reading& r, Signed& s, bool& chipGaveUp) {
  s.ok = false;
  if (!eccReady || chipGaveUp) return;
  canonicalMsg(s.msg, sizeof(s.msg), r);
  s.ok = signMessage(s.msg, s.sig);
  if (!s.ok) chipGaveUp = true;
}

void addReading(BodyWriter& w, const Reading& r, bool backfill, const Health* h,
                const Signed& sg, const char* alert = nullptr) {
  static const char* const STATUS_NAMES[] = {"GREEN", "YELLOW", "RED"};
  w.add("{\"device_id\":\"group12-esp32-01\",\"boot\":%lu,\"seq\":%lu,\"co2_ppm\":%u,\"temp_c\":",
        (unsigned long)bootCount, (unsigned long)r.seq, r.co2);
  addTenths(w, r.temp10);
  w.add(",\"humidity_pct\":");
  addTenths(w, r.hum10);
  w.add(",\"status\":\"%s\",\"uptime_s\":%lu,\"server_ts\":{\".sv\":\"timestamp\"}",
        STATUS_NAMES[r.status], (unsigned long)r.uptimeS);
  if (r.rssi != RSSI_UNKNOWN) w.add(",\"wifi_rssi\":%d", r.rssi);
  addTime(w, r.devTs);
  if (sg.ok) {
    w.add(",\"msg\":\"%s\",\"sig\":\"%s\"", sg.msg, sg.sig);
  } else {
    w.add(",\"sig_err\":true");
  }
  if (alert) w.add(",\"alert\":\"%s\"", alert);
  if (h) {
    w.add(",\"heap_free\":%lu,\"heap_min\":%lu", (unsigned long)h->heapFree,
          (unsigned long)h->heapMin);
    if (h->hasTxPrev) w.add(",\"tx_ms_prev\":%lu", (unsigned long)h->txMsPrev);
  }
  if (backfill) w.add(",\"backfill\":true");
  w.add("}");
}

void addEvent(BodyWriter& w, const Event& e) {
  w.add("\"events/b%04lu-e%06lu\":{\"type\":\"%s\",\"detail\":\"%s\",\"boot\":%lu,\"uptime_s\":%lu,"
        "\"server_ts\":{\".sv\":\"timestamp\"}",
        (unsigned long)bootCount, (unsigned long)e.num, e.type, e.detail, (unsigned long)bootCount,
        (unsigned long)e.uptimeS);
  if (e.devTs > 0) {
    char iso[28];
    clockLocalIso(e.devTs, iso, sizeof(iso));
    w.add(",\"dev_ts\":%lld,\"dev_time\":\"%s\"", (long long)e.devTs, iso);
  }
  w.add("}");
}

struct BodyStats {
  size_t backfilled = 0;
  size_t events = 0;
  uint32_t lastEventNum = 0;
  bool pubkey = false;
};

bool pubkeyPublished = false;

// Newest reading first (latest + its history key), then the oldest buffered readings, then
// events. Returns the body length, or 0 if there is nothing to send or it did not fit.
size_t buildBody(bool withReadings, const Health& health, BodyStats& stats) {
  BodyWriter w(bodyBuf, BODY_CAP);
  w.add("{");
  bool first = true;
  char key[24];
  if (withReadings && readingCount > 0) {
    const char* alertNow = alertName();
    const Reading& newest = readingAt(readingCount - 1);
    formatKey(key, sizeof(key), newest.seq);
    bool chipGaveUp = false;
    Signed sg;
    signReading(newest, sg, chipGaveUp);
    w.add("\"latest\":");
    addReading(w, newest, false, &health, sg, alertNow);
    w.add(",\"history/%s\":", key);
    addReading(w, newest, false, &health, sg, alertNow);
    first = false;
    const size_t older = readingCount - 1;
    const size_t want = older < MAX_BACKFILL_PER_PATCH ? older : MAX_BACKFILL_PER_PATCH;
    for (size_t i = 0; i < want && w.len < BODY_SOFT_MAX; ++i) {
      const Reading& r = readingAt(i);
      formatKey(key, sizeof(key), r.seq);
      signReading(r, sg, chipGaveUp);
      w.add(",\"history/%s\":", key);
      addReading(w, r, true, nullptr, sg);
      ++stats.backfilled;
    }
  }
  for (size_t i = 0; i < eventCount && i < MAX_EVENTS_PER_PATCH && w.len < BODY_SOFT_MAX; ++i) {
    if (!first) w.add(",");
    first = false;
    addEvent(w, eventAt(i));
    ++stats.events;
    stats.lastEventNum = eventAt(i).num;
  }
  if (eccReady && !pubkeyPublished) {
    if (!first) w.add(",");
    first = false;
    w.add("\"pubkey\":{\"pubkey\":\"%s\",\"pubkey_fp\":\"%s\"}", eccPubKeyHex, eccPubFp);
    stats.pubkey = true;
  }
  w.add("}");
  if (w.overflow || first) return 0;
  return w.len;
}

void flushEventsBestEffort() {
  if (eventCount == 0 || !wifiIsUp() || !fbHasValidToken()) return;
  BodyStats stats;
  const size_t len = buildBody(false, Health{}, stats);
  if (len == 0) return;
  if (uplinkPatch(bodyBuf, len) == 200) {
    eventsDropThrough(stats.lastEventNum);
    if (stats.pubkey) pubkeyPublished = true;
  }
}

uint32_t uploadFailStreak = 0;

void tryUpload(const Health& health) {
  if (readingCount == 0) return;
  const Reading& newest = readingAt(readingCount - 1);
  char key[24];
  formatKey(key, sizeof(key), newest.seq);

  if (!wifiIsUp()) {
    Serial.printf("[PATCH] skipped (wifi down) | %s | buffered %u | CO2: %u ppm\n", key,
                  (unsigned)readingCount, newest.co2);
    return;
  }
  if (!fbHasValidToken()) {
    Serial.printf("[PATCH] skipped (not signed in) | %s | buffered %u | CO2: %u ppm\n", key,
                  (unsigned)readingCount, newest.co2);
    return;
  }
  if (!fbRefreshIfDue(creds)) {
    Serial.printf("[PATCH] skipped (token expired) | %s | buffered %u | CO2: %u ppm\n", key,
                  (unsigned)readingCount, newest.co2);
    return;
  }

  BodyStats stats;
  const size_t len = buildBody(true, health, stats);
  if (len == 0) {
    Serial.printf("[PATCH] skipped (body build failed) | %s\n", key);
    return;
  }
  const uint16_t co2 = newest.co2;
  const uint32_t t0 = millis();
  const int code = uplinkPatch(bodyBuf, len);
  lastTxMs = millis() - t0;
  txSeen = true;

  if (code == 200) {
    readingDropOldest(stats.backfilled);
    readingDropNewest();
    if (stats.events > 0) eventsDropThrough(stats.lastEventNum);
    if (stats.pubkey) pubkeyPublished = true;
    if (uploadFailStreak > 0) {
      eventLog("upload_fail", "recovered after n=%lu", (unsigned long)uploadFailStreak);
      uploadFailStreak = 0;
    }
    Serial.printf("[PATCH] HTTP %d | %s | +%u backfilled, %u events | %lu ms | CO2: %u ppm\n",
                  code, key, (unsigned)stats.backfilled, (unsigned)stats.events,
                  (unsigned long)lastTxMs, co2);
  } else {
    if (uploadFailStreak++ == 0) eventLog("upload_fail", "first http=%d", code);
    Serial.printf("[PATCH] HTTP %d | %s | kept %u buffered | %lu ms | CO2: %u ppm\n", code, key,
                  (unsigned)readingCount, (unsigned long)lastTxMs, co2);
  }
}

void storeAndUpload(uint16_t co2, float tempC, float humPct) {
  Reading r{};
  r.devTs = clockNowMs();
  r.seq = ++seq;
  r.uptimeS = millis() / 1000;
  r.co2 = co2;
  r.temp10 = (int16_t)lroundf(tempC * 10.0f);
  r.hum10 = (int16_t)lroundf(humPct * 10.0f);
  r.rssi = wifiIsUp() ? (int8_t)constrain(WiFi.RSSI(), -126, 0) : RSSI_UNKNOWN;
  r.status = co2 > RED_ABOVE_PPM ? STATUS_RED : (co2 >= YELLOW_FROM_PPM ? STATUS_YELLOW : STATUS_GREEN);

  Health health{ESP.getFreeHeap(), ESP.getMinFreeHeap(), txSeen, lastTxMs};
  readingPush(r);
  liveHave = true;
  liveCo2 = r.co2;
  liveTemp10 = r.temp10;
  liveHum10 = r.hum10;
  ++liveGen;
  alertOnReading(r.status, r.co2);
  buzzerHush();
  tryUpload(health);
}

void authService() {
  if (!wifiIsUp() || fbHasValidToken()) return;
  if (signInTried && millis() - lastSignInTryMs < SIGN_IN_RETRY_MS) return;
  signInTried = true;
  lastSignInTryMs = millis();
  fbSignIn(creds);
}

// Drops are reported at most every 5 minutes so an overflow cannot flood the queue.
void reportDrops() {
  static uint32_t lastReportMs = 0;
  static bool reported = false;
  if (readingsDropped == 0 && eventsDropped == 0) return;
  if (reported && millis() - lastReportMs < 300000) return;
  reported = true;
  lastReportMs = millis();
  const uint32_t r = readingsDropped, e = eventsDropped;
  readingsDropped = 0;
  eventsDropped = 0;
  eventLog("buffer_overflow", "readings=%lu events=%lu", (unsigned long)r, (unsigned long)e);
}

const char* resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON: return "POWERON";
    case ESP_RST_EXT: return "EXT";
    case ESP_RST_SW: return "SW";
    case ESP_RST_PANIC: return "PANIC";
    case ESP_RST_INT_WDT: return "INT_WDT";
    case ESP_RST_TASK_WDT: return "TASK_WDT";
    case ESP_RST_WDT: return "WDT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    case ESP_RST_BROWNOUT: return "BROWNOUT";
    case ESP_RST_SDIO: return "SDIO";
    default: return "UNKNOWN";
  }
}

void setup() {
  Serial.begin(115200);
  wdtBegin();
  pinMode(IoTPins::BUTTON_1, INPUT_PULLUP);
  pinMode(IoTPins::BUTTON_2, INPUT_PULLUP);
  alertBegin();
  delay(500);

  // Default ESP32 I2C pins: SDA = 21, SCL = 22
  Wire.begin(21, 22);
  scd4x.begin(Wire);

  // Settings can only change while periodic measurement is stopped.
  scd4x.stopPeriodicMeasurement();
  delay(500);
  const int16_t ascErr = scd4x.setAutomaticSelfCalibration(SCD_AUTO_SELF_CALIBRATION ? 1 : 0);
  char ascText[16];
  if (ascErr != 0) {
    snprintf(ascText, sizeof(ascText), "err%d", ascErr);
  } else {
    snprintf(ascText, sizeof(ascText), "%s", SCD_AUTO_SELF_CALIBRATION ? "on" : "off");
  }

  int16_t err = scd4x.startPeriodicMeasurement();
  if (err != 0) {
    Serial.printf("SCD40 start error: %d\n", err);
  } else {
    Serial.println("SCD40 started successfully. Waiting 5s for first measurement...");
  }

  bootCount = bumpBootCount();
  Serial.printf("Boot #%lu\n", (unsigned long)bootCount);
  eventLog("boot", "reset=%s fw=%s asc=%s", resetReasonName(esp_reset_reason()), FW_BUILD,
           ascText);
  initSecureElement();
  consoleBegin(bootCount);
  if (!loadCreds(creds)) waitForCredentials();
  Serial.println(
      "Console: STATUS | PROVISION | FORGET | CA WRONG | CA GOOD (any time)");

  uplinkInit();
  wifiStart();
  lastMeasurementCheckMs = millis();
}

void loop() {
  wdtFeed();
  consolePoll();
  checkButton1();
  checkButton2();
  if (wifiService()) uplinkClient.stop();

  static bool timeSyncLogged = false;
  if (!timeSyncLogged && clockSynced()) {
    timeSyncLogged = true;
    eventLog("time_sync", "ntp");
  }

  const uint32_t now = millis();
  if (now - lastMeasurementCheckMs >= MEASUREMENT_INTERVAL_MS) {
    lastMeasurementCheckMs = now;

    bool dataReady = false;
    scd4x.getDataReadyFlag(dataReady);
    if (!dataReady) {
      Serial.println("Data not ready yet...");
    } else {
      uint16_t co2 = 0;
      float tempC = 0.0f;
      float humPct = 0.0f;
      const int16_t err = scd4x.readMeasurement(co2, tempC, humPct);
      if (err != 0 || co2 == 0) {
        Serial.printf("Read error or invalid CO2 (err=%d, co2=%u)\n", err, co2);
      } else {
        recordCo2(co2);
        storeAndUpload(co2, tempC, humPct);
      }
    }
  }

  displayService();
  pushService();
  buzzerService();
  authService();
  reportDrops();
  delay(5);
}
