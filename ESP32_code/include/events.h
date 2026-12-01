#pragma once
// RAM event queue. Events ride inside the next upload as events/b<boot>-e<n>, so a retry
// rewrites the same key. Events never carry secrets: callers pass fixed names and codes only.
#include <Arduino.h>
#include <stdarg.h>
#include "devclock.h"

constexpr size_t EVENT_QUEUE_CAP = 64;

struct Event {
  int64_t devTs;  // 0 before the first clock sync
  uint32_t num;
  uint32_t uptimeS;
  char type[16];
  char detail[72];
};

// Defined in main.cpp.
extern uint32_t bootCount;

Event eventQueue[EVENT_QUEUE_CAP];
size_t eventHead = 0;
size_t eventCount = 0;
uint32_t eventNext = 1;
uint32_t eventsDropped = 0;

const Event& eventAt(size_t i) {
  return eventQueue[(eventHead + i) % EVENT_QUEUE_CAP];
}

void eventLog(const char* type, const char* fmt, ...) {
  if (eventCount == EVENT_QUEUE_CAP) {
    eventHead = (eventHead + 1) % EVENT_QUEUE_CAP;
    --eventCount;
    ++eventsDropped;
  }
  Event& e = eventQueue[(eventHead + eventCount) % EVENT_QUEUE_CAP];
  ++eventCount;
  e.devTs = clockNowMs();
  e.num = eventNext++;
  e.uptimeS = millis() / 1000;
  snprintf(e.type, sizeof(e.type), "%s", type);
  va_list args;
  va_start(args, fmt);
  vsnprintf(e.detail, sizeof(e.detail), fmt, args);
  va_end(args);
  // Details go into hand-built JSON, so keep them free of quotes and control characters.
  for (char* p = e.detail; *p; ++p) {
    if (*p == '"' || *p == '\\' || (unsigned char)*p < 0x20) *p = '_';
  }
  Serial.printf("[EVENT] %s | %s\n", e.type, e.detail);
}

// Removes every event up to and including number `num`.
void eventsDropThrough(uint32_t num) {
  while (eventCount > 0 && eventAt(0).num <= num) {
    eventHead = (eventHead + 1) % EVENT_QUEUE_CAP;
    --eventCount;
  }
}
