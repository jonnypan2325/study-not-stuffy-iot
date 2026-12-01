#pragma once
// Task watchdog on the loop task. Every long wait in the firmware calls wdtFeed().
#include <Arduino.h>
#include <esp_task_wdt.h>

// Longest single blocking call is a network request (about 20 s), well under this.
constexpr uint32_t WDT_TIMEOUT_S = 60;

void wdtBegin() {
  esp_task_wdt_init(WDT_TIMEOUT_S, true);
  esp_task_wdt_add(nullptr);
}

inline void wdtFeed() {
  esp_task_wdt_reset();
}
