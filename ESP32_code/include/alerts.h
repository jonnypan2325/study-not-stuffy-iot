#pragma once
// Alert state for the newest reading: LEDs, buzzer pattern, snooze and the ntfy phone push.
// Header-only: main.cpp is the one translation unit.
#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include "events.h"
#include "iot_ca_certs.h"
#include "iot_pins.h"
#include "provision.h"
#include "readings.h"
#include "uplink.h"
#include "watchdog.h"
#include "wifi_mgr.h"

constexpr uint8_t ALERT_RED_READINGS = 3;  // about 15 s of RED
constexpr uint32_t SNOOZE_MIN = 10;
constexpr uint32_t PUSH_COOLDOWN_MIN = 15;
constexpr uint32_t PUSH_RETRY_MS = 30000;
constexpr uint32_t BUZZ_PERIOD_MS = 5000;
constexpr uint32_t BUZZ_ON_MS = 500;
constexpr uint32_t BUZZ_OFF_MS = 250;
constexpr uint16_t BUZZ_HZ = 2700;  // near a typical passive buzzer resonance, so louder
constexpr uint8_t BUZZ_STEPS = 5;  // tone, gap, tone, gap, tone

uint8_t alertStatus = STATUS_GREEN;
uint16_t alertPpm = 0;
uint8_t redStreak = 0;
uint8_t calmStreak = 0;  // consecutive non-RED readings
bool alertEpisode = false;  // from alert_start until calmStreak reaches ALERT_RED_READINGS
bool snoozeSet = false;
uint32_t snoozeUntilMs = 0;

bool pushAlertPending = false;
bool pushClearPending = false;
bool pushAlertSent = false;  // an alert push went out during this episode
bool pushHavePrev = false;
uint32_t lastAlertPushMs = 0;
bool pushTried = false;
uint32_t lastPushTryMs = 0;
uint32_t pushFailStreak = 0;

bool buzzRunning = false;
bool buzzWasWanted = false;
uint8_t buzzStep = 0;
uint32_t buzzStepEndMs = 0;
uint32_t buzzStartMs = 0;

void alertBegin() {
  const uint8_t outputs[] = {IoTPins::LED_1, IoTPins::LED_2, IoTPins::LED_3, IoTPins::BUZZER};
  for (uint8_t pin : outputs) {
    pinMode(pin, OUTPUT);
    digitalWrite(pin, LOW);
  }
}

void ledsShow(uint8_t status) {
  digitalWrite(IoTPins::LED_1, status == STATUS_RED);
  digitalWrite(IoTPins::LED_2, status == STATUS_YELLOW);
  digitalWrite(IoTPins::LED_3, status == STATUS_GREEN);
}

bool alertActive() {
  return alertStatus == STATUS_RED && redStreak >= ALERT_RED_READINGS;
}

// Also clears the flag once the snooze has run out.
bool alertSnoozed() {
  if (!snoozeSet) return false;
  if ((int32_t)(snoozeUntilMs - millis()) > 0) return true;
  snoozeSet = false;
  return false;
}

uint32_t snoozeMinutesLeft() {
  return ((snoozeUntilMs - millis()) + 59999UL) / 60000UL;
}

const char* alertName() {
  if (alertStatus != STATUS_RED) return "none";
  if (redStreak < ALERT_RED_READINGS) return "pending";
  return alertSnoozed() ? "snoozed" : "active";
}

// Call once per new reading, before anything that can block on the network.
void alertOnReading(uint8_t status, uint16_t ppm) {
  alertStatus = status;
  alertPpm = ppm;
  ledsShow(status);
  if (status == STATUS_RED) {
    if (redStreak < 255) ++redStreak;
    calmStreak = 0;
  } else {
    redStreak = 0;
    snoozeSet = false;
    if (calmStreak < 255) ++calmStreak;
  }

  if (!alertEpisode && alertActive()) {
    alertEpisode = true;
    pushAlertSent = false;
    pushAlertPending = true;
    pushClearPending = false;
    eventLog("alert_start", "ppm=%u", ppm);
  } else if (alertEpisode && calmStreak >= ALERT_RED_READINGS) {
    alertEpisode = false;
    pushAlertPending = false;
    // An all-clear only makes sense if the phone was told about the alert.
    pushClearPending = pushAlertSent;
    pushAlertSent = false;
    eventLog("alert_clear", "ppm=%u", ppm);
  }
}

void snoozePress() {
  if (alertStatus != STATUS_RED) return;
  snoozeSet = true;
  snoozeUntilMs = millis() + SNOOZE_MIN * 60000UL;
  eventLog("buzzer_snooze", "min=%lu", (unsigned long)SNOOZE_MIN);
}

// Stops a pattern in progress so a blocking network call cannot hold a tone on.
void buzzerHush() {
  if (!buzzRunning) return;
  noTone(IoTPins::BUZZER);
  buzzRunning = false;
  buzzStartMs = millis() - BUZZ_PERIOD_MS;  // a cut pattern restarts right after the call
}

// tone() hands off to a background task, so this only schedules the steps.
void buzzerService() {
  if (!(alertActive() && !alertSnoozed())) {
    buzzerHush();
    buzzWasWanted = false;
    return;
  }
  const uint32_t now = millis();
  if (!buzzRunning) {
    if (buzzWasWanted && now - buzzStartMs < BUZZ_PERIOD_MS) return;
    buzzWasWanted = true;
    buzzRunning = true;
    buzzStep = 0;
    buzzStartMs = now;
    buzzStepEndMs = now + BUZZ_ON_MS;
    tone(IoTPins::BUZZER, BUZZ_HZ);
    return;
  }
  if ((int32_t)(now - buzzStepEndMs) < 0) return;
  if (++buzzStep >= BUZZ_STEPS) {
    noTone(IoTPins::BUZZER);
    buzzRunning = false;
    return;
  }
  const bool on = buzzStep % 2 == 0;
  if (on) {
    tone(IoTPins::BUZZER, BUZZ_HZ);
  } else {
    noTone(IoTPins::BUZZER);
  }
  buzzStepEndMs = now + (on ? BUZZ_ON_MS : BUZZ_OFF_MS);
}

// Returns the HTTP code (negative on transport errors). The topic is part of the URL only.
int ntfyPost(const char* title, const char* priority, const char* tags, const char* body) {
  wdtFeed();
  WiFiClientSecure client;
  client.setCACert(useWrongCa ? WRONG_CA_PEM : NTFY_ROOT_CA_PEM);
  client.setHandshakeTimeout(8);
  HTTPClient https;
  if (!https.begin(client, "https://ntfy.sh/" + creds.ntfyTopic)) return -1;
  https.setTimeout(8000);
  https.addHeader("Title", title);
  https.addHeader("Priority", priority);
  https.addHeader("Tags", tags);
  const int code = https.POST((uint8_t*)body, strlen(body));
  https.end();
  if (code < 0) reportTlsError(client);
  return code;
}

// Sends the pending alert or all-clear push, at most one try per PUSH_RETRY_MS.
void pushService() {
  if (creds.ntfyTopic.length() == 0 || !wifiIsUp()) return;
  const bool alert = pushAlertPending && alertStatus == STATUS_RED;
  if (!alert && !pushClearPending) return;
  const uint32_t now = millis();
  if (pushTried && now - lastPushTryMs < PUSH_RETRY_MS) return;
  if (alert && pushHavePrev && now - lastAlertPushMs < PUSH_COOLDOWN_MIN * 60000UL) return;

  pushTried = true;
  lastPushTryMs = now;
  char body[80];
  if (alert) {
    snprintf(body, sizeof(body), "CO2 %u ppm in the study room - open a window", alertPpm);
  } else {
    snprintf(body, sizeof(body), "CO2 back to %u ppm", alertPpm);
  }
  buzzerHush();
  const int code = alert ? ntfyPost("Study room CO2 high", "high", "warning", body)
                         : ntfyPost("Study room CO2 back to normal", "default",
                                    "white_check_mark", body);
  const char* kind = alert ? "alert" : "clear";
  if (code == 200) {
    pushTried = false;
    pushFailStreak = 0;
    if (alert) {
      pushAlertPending = false;
      pushAlertSent = true;
      pushHavePrev = true;
      lastAlertPushMs = now;
    } else {
      pushClearPending = false;
    }
    eventLog("push_sent", "kind=%s http=%d", kind, code);
  } else {
    Serial.printf("[PUSH] failed: kind=%s http=%d\n", kind, code);
    if (pushFailStreak++ == 0) eventLog("push_fail", "kind=%s http=%d", kind, code);
  }
}
