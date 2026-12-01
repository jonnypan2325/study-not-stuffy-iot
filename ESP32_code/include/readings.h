#pragma once
// RAM ring of readings not yet confirmed uploaded, plus upload timing for STATUS.
#include <Arduino.h>

constexpr size_t READING_BUFFER_CAP = 1440;  // 2 h at one reading per 5 s
constexpr int8_t RSSI_UNKNOWN = 127;

enum : uint8_t { STATUS_GREEN = 0, STATUS_YELLOW = 1, STATUS_RED = 2 };

// 24 bytes. Temperature and humidity are tenths; devTs is 0 when the clock was unsynced.
struct Reading {
  int64_t devTs;
  uint32_t seq;
  uint32_t uptimeS;
  uint16_t co2;
  int16_t temp10;
  int16_t hum10;
  int8_t rssi;
  uint8_t status;
};

Reading readingRing[READING_BUFFER_CAP];
size_t readingHead = 0;
size_t readingCount = 0;
uint32_t readingsDropped = 0;
uint32_t lastTxMs = 0;

const Reading& readingAt(size_t i) {
  return readingRing[(readingHead + i) % READING_BUFFER_CAP];
}

void readingPush(const Reading& r) {
  if (readingCount == READING_BUFFER_CAP) {
    readingHead = (readingHead + 1) % READING_BUFFER_CAP;
    --readingCount;
    ++readingsDropped;
  }
  readingRing[(readingHead + readingCount) % READING_BUFFER_CAP] = r;
  ++readingCount;
}

void readingDropOldest(size_t n) {
  if (n > readingCount) n = readingCount;
  readingHead = (readingHead + n) % READING_BUFFER_CAP;
  readingCount -= n;
}

void readingDropNewest() {
  if (readingCount > 0) --readingCount;
}
