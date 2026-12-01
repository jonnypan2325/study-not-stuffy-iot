#pragma once
// Device clock: NTP in UTC, local time rendered with the PST/PDT rule.
#include <Arduino.h>
#include <sys/time.h>
#include <time.h>

constexpr time_t CLOCK_SYNCED_AFTER_S = 1767225600;  // 2026-01-01T00:00:00Z
constexpr const char* TZ_RULE = "PST8PDT,M3.2.0,M11.1.0";

bool ntpStarted = false;

void clockStartNtp() {
  configTzTime(TZ_RULE, "time.google.com", "pool.ntp.org");
  ntpStarted = true;
}

bool clockSynced() {
  return time(nullptr) > CLOCK_SYNCED_AFTER_S;
}

// UTC epoch milliseconds, or 0 before the first sync.
int64_t clockNowMs() {
  if (!clockSynced()) return 0;
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

int64_t daysFromCivil(int64_t y, int64_t m, int64_t d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const int64_t yoe = y - era * 400;
  const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + doe - 719468;
}

// "2026-11-30T19:52:05-08:00". The offset comes from comparing the local fields with the UTC
// epoch, so it does not depend on the libc %z implementation. `out` needs 26 bytes.
void clockLocalIso(int64_t epochMs, char* out, size_t cap) {
  const time_t sec = (time_t)(epochMs / 1000);
  struct tm lt;
  localtime_r(&sec, &lt);
  const int64_t localAsUtc =
      daysFromCivil(lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday) * 86400 + lt.tm_hour * 3600 +
      lt.tm_min * 60 + lt.tm_sec;
  int offMin = (int)((localAsUtc - (int64_t)sec) / 60);
  const char sign = offMin < 0 ? '-' : '+';
  if (offMin < 0) offMin = -offMin;
  snprintf(out, cap, "%04d-%02d-%02dT%02d:%02d:%02d%c%02d:%02d", lt.tm_year + 1900, lt.tm_mon + 1,
           lt.tm_mday, lt.tm_hour, lt.tm_min, lt.tm_sec, sign, offMin / 60, offMin % 60);
}
