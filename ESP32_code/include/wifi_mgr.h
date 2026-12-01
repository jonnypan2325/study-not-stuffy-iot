#pragma once
// Non-blocking Wi-Fi. wifiService() runs every loop pass; nothing here waits for a connection.
#include <Arduino.h>
#include <WiFi.h>
#include "events.h"
#include "provision.h"

constexpr uint32_t WIFI_BACKOFF_MS[] = {2000, 5000, 10000};
constexpr uint32_t WIFI_ATTEMPT_TIMEOUT_MS = 15000;

extern Creds creds;

// Written by the Wi-Fi event task, read by the loop task.
volatile uint8_t wifiLastReason = 0;
volatile uint32_t wifiLastDisconnectMs = 0;

bool wifiWasUp = false;
bool wifiAttemptActive = false;
uint32_t wifiAttemptStartMs = 0;
uint32_t wifiNextAttemptMs = 0;
uint32_t wifiDownSinceMs = 0;
uint8_t wifiBackoffIdx = 0;
uint16_t wifiAttemptsThisOutage = 0;

bool wifiIsUp() {
  return WiFi.status() == WL_CONNECTED;
}

void wifiBeginAttempt() {
  WiFi.disconnect();
  WiFi.begin(creds.wifiSsid.c_str(), creds.wifiPass.c_str());
  wifiAttemptActive = true;
  wifiAttemptStartMs = millis();
  ++wifiAttemptsThisOutage;
}

void wifiScheduleRetry() {
  wifiAttemptActive = false;
  const uint8_t idx = wifiBackoffIdx < 2 ? wifiBackoffIdx : 2;
  wifiNextAttemptMs = millis() + WIFI_BACKOFF_MS[idx];
  if (wifiBackoffIdx < 255) ++wifiBackoffIdx;
}

void wifiStart() {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(false);
  WiFi.onEvent([](arduino_event_id_t, arduino_event_info_t info) {
    wifiLastReason = info.wifi_sta_disconnected.reason;
    wifiLastDisconnectMs = millis();
  }, ARDUINO_EVENT_WIFI_STA_DISCONNECTED);
  wifiDownSinceMs = millis();
  Serial.printf("Connecting to SSID: %s\n", creds.wifiSsid.c_str());
  wifiBeginAttempt();
}

// Returns true on the pass where the link went down, so the caller can drop its TLS session.
bool wifiService() {
  if (wifiIsUp()) {
    if (!wifiWasUp) {
      wifiWasUp = true;
      wifiAttemptActive = false;
      eventLog("wifi_up", "outage_s=%lu attempts=%u last_reason=%u",
               (unsigned long)((millis() - wifiDownSinceMs) / 1000), wifiAttemptsThisOutage,
               (unsigned)wifiLastReason);
      wifiBackoffIdx = 0;
      wifiAttemptsThisOutage = 0;
      Serial.printf("Wi-Fi up, IP %s\n", WiFi.localIP().toString().c_str());
      if (!ntpStarted) clockStartNtp();
    }
    return false;
  }

  if (wifiWasUp) {
    wifiWasUp = false;
    wifiDownSinceMs = millis();
    wifiBackoffIdx = 0;
    wifiAttemptsThisOutage = 0;
    eventLog("wifi_down", "reason=%u", (unsigned)wifiLastReason);
    WiFi.disconnect();
    wifiScheduleRetry();
    return true;
  }

  if (wifiAttemptActive) {
    const wl_status_t st = WiFi.status();
    const bool failedStatus = st == WL_CONNECT_FAILED || st == WL_NO_SSID_AVAIL;
    // Events from our own WiFi.disconnect() just before begin() are not failures.
    const bool failedEvent = wifiLastDisconnectMs > wifiAttemptStartMs + 250;
    const bool timedOut = millis() - wifiAttemptStartMs > WIFI_ATTEMPT_TIMEOUT_MS;
    if (failedStatus || failedEvent || timedOut) wifiScheduleRetry();
  } else if ((int32_t)(millis() - wifiNextAttemptMs) >= 0) {
    wifiBeginAttempt();
  }
  return false;
}
