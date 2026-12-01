#pragma once
// NVS credentials and the serial console. Header-only: main.cpp is the one translation unit.
#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include "devclock.h"
#include "events.h"
#include "iot_display.h"
#include "iot_pins.h"
#include "readings.h"
#include "watchdog.h"

// Defined in main.cpp; the console flips it for the CA WRONG / CA GOOD demo.
extern bool useWrongCa;

// Defined in uplink.h: sets useWrongCa and drops the kept-alive connection.
void uplinkUseWrongCa(bool wrong);
// Defined in main.cpp: sends queued events once, best effort, before a deliberate reboot.
void flushEventsBestEffort();
// Defined in main.cpp: called when a confirm prompt ends so its Button 1 press is not a snooze.
void noteConfirmEnded();

// Credentials live in "sns". The boot counter lives in "sns_boot" so FORGET never resets it:
// boot numbers must stay unique for the lifetime of the board.
constexpr const char* NVS_CREDS_NS = "sns";
constexpr const char* NVS_BOOT_NS = "sns_boot";
constexpr uint32_t PROVISION_FIELD_TIMEOUT_MS = 60000;
constexpr uint32_t PROVISION_PROMPT_REPEAT_MS = 5000;
constexpr uint32_t CONFIRM_WINDOW_MS = 10000;
constexpr uint32_t CONFIRM_HOLD_MS = 50;

struct Creds {
  String wifiSsid, wifiPass, fbHost, apiKey, devEmail, devPass, ntfyTopic;
};

bool loadCreds(Creds& c) {
  Preferences prefs;
  prefs.begin(NVS_CREDS_NS, true);
  c.wifiSsid = prefs.getString("wifi_ssid", "");
  c.wifiPass = prefs.getString("wifi_pass", "");
  c.fbHost = prefs.getString("fb_host", "");
  c.apiKey = prefs.getString("api_key", "");
  c.devEmail = prefs.getString("dev_email", "");
  c.devPass = prefs.getString("dev_pass", "");
  c.ntfyTopic = prefs.getString("ntfy_topic", "");
  prefs.end();
  return c.wifiSsid.length() > 0 && c.fbHost.length() > 0;
}

void saveCreds(const Creds& c) {
  Preferences prefs;
  prefs.begin(NVS_CREDS_NS, false);
  prefs.putString("wifi_ssid", c.wifiSsid);
  prefs.putString("wifi_pass", c.wifiPass);
  prefs.putString("fb_host", c.fbHost);
  prefs.putString("api_key", c.apiKey);
  prefs.putString("dev_email", c.devEmail);
  prefs.putString("dev_pass", c.devPass);
  prefs.putString("ntfy_topic", c.ntfyTopic);
  prefs.end();
}

void forgetCreds() {
  Preferences prefs;
  prefs.begin(NVS_CREDS_NS, false);
  prefs.clear();
  prefs.end();
}

// Increments and returns the persistent boot number. Call once per boot.
uint32_t bumpBootCount() {
  Preferences prefs;
  prefs.begin(NVS_BOOT_NS, false);
  const uint32_t boot = prefs.getUInt("boot", 0) + 1;
  prefs.putUInt("boot", boot);
  prefs.end();
  return boot;
}

// Blocking line read for the PROVISION prompts. Never echoes. Returns false on timeout.
bool readLineBlocking(String& out, uint32_t timeoutMs) {
  out = "";
  const uint32_t start = millis();
  while (millis() - start < timeoutMs) {
    wdtFeed();
    while (Serial.available() > 0) {
      const char c = Serial.read();
      if (c == '\n' || c == '\r') {
        if (out.length() == 0) continue;  // skip the second half of a CRLF
        return true;
      }
      if ((c == 0x08 || c == 0x7f) && out.length() > 0) {
        out.remove(out.length() - 1);
      } else if (c >= 0x20 && out.length() < 128) {
        out += c;
      }
    }
    delay(10);
  }
  return false;
}

// One entry per prompted field.
enum class FieldKind { Plain, Url, Topic };
struct ProvisionField {
  const char* prompt;
  FieldKind kind;
  String Creds::*dest;
};
const ProvisionField PROVISION_FIELDS[] = {
    {"wifi_ssid?", FieldKind::Plain, &Creds::wifiSsid},
    {"wifi_pass?", FieldKind::Plain, &Creds::wifiPass},
    {"fb_host? (https://..., no trailing slash)", FieldKind::Url, &Creds::fbHost},
    {"api_key? (Firebase web API key)", FieldKind::Plain, &Creds::apiKey},
    {"dev_email? (device user)", FieldKind::Plain, &Creds::devEmail},
    {"dev_pass? (device user password)", FieldKind::Plain, &Creds::devPass},
    {"ntfy_topic? (- for none)", FieldKind::Topic, &Creds::ntfyTopic},
};

// Returns an error message, or nullptr if the value is acceptable.
const char* validateField(const ProvisionField& f, const String& v) {
  if (v.length() == 0) return "must not be empty";
  if (f.kind == FieldKind::Url) {
    if (!v.startsWith("https://")) return "must start with https://";
    if (v.endsWith("/")) return "must not end with /";
  }
  if (f.kind == FieldKind::Topic && v != "-") {
    if (v.length() > 64) return "must be 1 to 64 characters";
    for (size_t i = 0; i < v.length(); ++i) {
      const char c = v[i];
      if (!isalnum((unsigned char)c) && c != '_' && c != '-') return "use letters, digits, _ and -";
    }
  }
  return nullptr;
}

// Prompts for every field, saves, and reboots. Aborts without saving on a timeout.
void runProvision() {
  Serial.println("=== Provisioning (typed secrets are not echoed or stored in logs) ===");
  Creds c;
  for (const ProvisionField& f : PROVISION_FIELDS) {
    while (true) {
      Serial.println(f.prompt);
      String value;
      if (!readLineBlocking(value, PROVISION_FIELD_TIMEOUT_MS)) {
        Serial.println("Timed out. Nothing saved.");
        return;
      }
      const char* err = validateField(f, value);
      if (err == nullptr) {
        // A lone "-" skips the topic, which turns phone push off.
        if (f.kind == FieldKind::Topic && value == "-") value = "";
        c.*(f.dest) = value;
        break;
      }
      Serial.printf("Invalid: %s\n", err);
    }
  }
  saveCreds(c);
  Serial.println("Saved. Rebooting.");
  flushEventsBestEffort();
  Serial.flush();
  delay(200);
  ESP.restart();
}

void printStatus(uint32_t bootCount) {
  Creds c;
  loadCreds(c);
  Serial.println("--- STATUS ---");
  Serial.printf("ssid: %s\n", c.wifiSsid.length() ? c.wifiSsid.c_str() : "(missing)");
  Serial.printf("fbHost: %s\n", c.fbHost.length() ? c.fbHost.c_str() : "(missing)");
  Serial.printf("password: %s\n", c.wifiPass.length() > 0 ? "set" : "missing");
  Serial.printf("api_key: %s\n", c.apiKey.length() > 0 ? "set" : "missing");
  Serial.printf("dev_email: %s\n", c.devEmail.length() ? c.devEmail.c_str() : "(missing)");
  Serial.printf("dev_pass: %s\n", c.devPass.length() > 0 ? "set" : "missing");
  Serial.printf("ntfy_topic: %s\n", c.ntfyTopic.length() > 0 ? "set" : "missing");
  Serial.printf("boot: %lu\n", (unsigned long)bootCount);
  Serial.printf("uptime_s: %lu\n", (unsigned long)(millis() / 1000));
  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("wifi: connected, ip %s, rssi %d dBm\n", WiFi.localIP().toString().c_str(),
                  WiFi.RSSI());
  } else {
    Serial.printf("wifi: not connected (status %d)\n", (int)WiFi.status());
  }
  Serial.printf("ca: %s\n", useWrongCa ? "WRONG" : "GOOD");
  Serial.printf("free_heap: %u\n", (unsigned)ESP.getFreeHeap());
  Serial.printf("heap_min: %u\n", (unsigned)ESP.getMinFreeHeap());
  if (clockSynced()) {
    char iso[28];
    clockLocalIso(clockNowMs(), iso, sizeof(iso));
    Serial.printf("time: synced, %s\n", iso);
  } else {
    Serial.println("time: not synced");
  }
  Serial.printf("buffered_readings: %u\n", (unsigned)readingCount);
  Serial.printf("event_queue: %u (dropped %lu)\n", (unsigned)eventCount,
                (unsigned long)eventsDropped);
  Serial.printf("last_tx_ms: %lu\n", (unsigned long)lastTxMs);
  if (eccReady) {
    Serial.printf("atecc: ok, pubkey fp %s\n", eccPubFp);
  } else {
    Serial.printf("atecc: fail (%s)\n", eccFailReason);
  }
  Serial.printf("signatures: %lu made, %lu failed, avg %lu ms\n", (unsigned long)eccSigsMade,
                (unsigned long)eccSigFails,
                (unsigned long)(eccSigsMade ? eccSigMsTotal / eccSigsMade : 0));
}

// Physical-presence check: a command that can stop collection runs only if someone presses
// Button 1 at the device. Software on a computer attached over USB cannot press it.
// The button must be released first, so a stuck or held button does not count.
bool confirmWithButton1(const char* action) {
  pinMode(IoTPins::BUTTON_1, INPUT_PULLUP);
  Serial.printf("Press Button 1 within %lu s to confirm %s.\n",
                (unsigned long)(CONFIRM_WINDOW_MS / 1000), action);
  const bool oled = iotEnsureDisplay();
  if (oled) iotDisplayLines("Confirm:", action, "Press Button 1", "within 10 s");

  bool released = digitalRead(IoTPins::BUTTON_1) == HIGH;
  bool pressing = false;
  uint32_t pressStart = 0;
  bool confirmed = false;
  const uint32_t start = millis();
  while (millis() - start < CONFIRM_WINDOW_MS) {
    wdtFeed();
    const bool down = digitalRead(IoTPins::BUTTON_1) == LOW;
    if (!down) {
      released = true;
      pressing = false;
    } else if (released) {
      if (!pressing) {
        pressing = true;
        pressStart = millis();
      } else if (millis() - pressStart >= CONFIRM_HOLD_MS) {
        confirmed = true;
        break;
      }
    }
    delay(5);
  }
  Serial.println(confirmed ? "Confirmed." : "Not confirmed (no button press). Nothing changed.");
  eventLog("console", "%s %s", action, confirmed ? "confirmed" : "not confirmed");
  if (oled) iotDisplayLines(action, confirmed ? "Confirmed" : "Cancelled");
  noteConfirmEnded();
  return confirmed;
}

// Boot number is stored here once by setup() so STATUS can show it.
uint32_t consoleBootCount = 0;

void handleCommand(const String& line) {
  if (line == "STATUS") {
    printStatus(consoleBootCount);
  } else if (line == "FORGET") {
    if (!confirmWithButton1("FORGET")) return;
    forgetCreds();
    Serial.println("Credentials erased. Rebooting.");
    flushEventsBestEffort();
    Serial.flush();
    delay(200);
    ESP.restart();
  } else if (line == "PROVISION") {
    if (!confirmWithButton1("PROVISION")) return;
    runProvision();
  } else if (line == "CA WRONG") {
    if (!confirmWithButton1("CA WRONG")) return;
    uplinkUseWrongCa(true);
    Serial.println("CA set: WRONG root (DigiCert Global Root G2); uploads should fail");
  } else if (line == "CA GOOD") {
    eventLog("console", "CA GOOD");
    uplinkUseWrongCa(false);
    Serial.println("CA set: GOOD roots (GTS Root R1 + R4)");
  } else if (line.length() > 0) {
    Serial.println(
        "Commands: STATUS | FORGET | PROVISION | CA WRONG | CA GOOD");
  }
}

// Non-blocking: collects whatever has arrived and acts when Enter completes a line.
void consolePoll() {
  static String line;
  while (Serial.available() > 0) {
    const char c = Serial.read();
    if (c == '\n' || c == '\r') {
      String done = line;
      line = "";
      done.trim();
      handleCommand(done);
    } else if (line.length() < 64) {
      line += c;
    }
  }
}

void consoleBegin(uint32_t bootCount) {
  consoleBootCount = bootCount;
}

// With no stored credentials there is nothing to connect to: serve the console and wait.
// PROVISION reboots the board, so this returns only by restarting.
void waitForCredentials() {
  Serial.println("No credentials stored. Type PROVISION to set them.");
  uint32_t lastPromptMs = millis();
  while (true) {
    wdtFeed();
    consolePoll();
    if (millis() - lastPromptMs >= PROVISION_PROMPT_REPEAT_MS) {
      lastPromptMs = millis();
      Serial.println("Waiting for credentials. Type PROVISION.");
    }
    delay(10);
  }
}
