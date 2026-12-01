#pragma once
// ECDSA P-256 signing with the ATECC608A slot 0 key. The chip is only read and asked to
// sign: this file never writes the config or data zones and never creates or locks a key.
#include <Arduino.h>
#include <Wire.h>
#include <SparkFun_ATECCX08a_Arduino_Library.h>
#include <mbedtls/md.h>
#include "events.h"
#include "watchdog.h"

constexpr uint8_t ATECC_ADDR = 0x60;

// The library prints every signature to its debug stream. A sink keeps the serial log readable.
class NullStream : public Stream {
 public:
  size_t write(uint8_t) override { return 1; }
  int available() override { return 0; }
  int read() override { return -1; }
  int peek() override { return -1; }
};

NullStream atecDebugSink;
ATECCX08A atecc;
bool eccReady = false;
const char* eccFailReason = "not_started";
char eccSerialHex[2 * 9 + 1] = "";
char eccPubKeyHex[129] = "";
char eccPubFp[17] = "";
uint32_t eccSigsMade = 0;
uint32_t eccSigFails = 0;
uint32_t eccSigMsTotal = 0;

void toHex(const uint8_t* in, size_t n, char* out) {
  static const char DIGITS[] = "0123456789abcdef";
  for (size_t i = 0; i < n; ++i) {
    out[2 * i] = DIGITS[in[i] >> 4];
    out[2 * i + 1] = DIGITS[in[i] & 0x0f];
  }
  out[2 * n] = '\0';
}

bool sha256(const uint8_t* in, size_t len, uint8_t out[32]) {
  return mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), in, len, out) == 0;
}

// Must run after Wire.begin. Logs atecc_ok or atecc_fail; the device runs unsigned on failure.
void initSecureElement() {
  const char* fail = nullptr;
  if (!atecc.begin(ATECC_ADDR, Wire, atecDebugSink)) {
    fail = "not_found";
  } else if (!atecc.readConfigZone(false)) {
    fail = "config_read";
  } else if (atecc.serialNumber[0] != 0x01 || atecc.serialNumber[1] != 0x23 ||
             atecc.serialNumber[8] != 0xEE) {
    // A failed read leaves a zeroed config, which would look locked. The serial prefix rules that out.
    fail = "config_garbled";
  } else {
    toHex(atecc.serialNumber, 9, eccSerialHex);
    Serial.printf("ATECC608A serial %s\n", eccSerialHex);
    Serial.printf("  config locked: %s, data/OTP locked: %s, slot 0 locked: %s\n",
                  atecc.configLockStatus ? "yes" : "no", atecc.dataOTPLockStatus ? "yes" : "no",
                  atecc.slot0LockStatus ? "yes" : "no");
    if (!atecc.configLockStatus || !atecc.dataOTPLockStatus) {
      Serial.println("ATECC608A NOT PROVISIONED - ask a TA (do not lock it yourself)");
      fail = "not_provisioned";
    } else if (!atecc.generatePublicKey(0, false)) {
      fail = "pubkey";
    }
  }
  if (fail) {
    eccFailReason = fail;
    Serial.printf("ATECC608A unavailable (%s). Readings upload unsigned.\n", fail);
    eventLog("atecc_fail", "%s", fail);
    return;
  }

  uint8_t digest[32];
  toHex(atecc.publicKey64Bytes, 64, eccPubKeyHex);
  if (!sha256(atecc.publicKey64Bytes, 64, digest)) {
    eccFailReason = "fingerprint";
    eventLog("atecc_fail", "fingerprint");
    return;
  }
  toHex(digest, 8, eccPubFp);
  Serial.printf("Device public key (P-256, X||Y):\n%s\nfingerprint %s\n", eccPubKeyHex, eccPubFp);
  eccReady = true;
  eccFailReason = "";
  eventLog("atecc_ok", "fp=%s", eccPubFp);
}

// Signs SHA-256(msg) with slot 0. sigHex needs 129 bytes. Returns false on any chip error.
bool signMessage(const char* msg, char* sigHex) {
  if (!eccReady) return false;
  wdtFeed();
  const uint32_t t0 = millis();
  uint8_t digest[32];
  const bool ok = sha256((const uint8_t*)msg, strlen(msg), digest) &&
                  atecc.createSignature(digest, 0);
  if (ok) {
    toHex(atecc.signature, 64, sigHex);
    ++eccSigsMade;
    eccSigMsTotal += millis() - t0;
  } else {
    ++eccSigFails;
  }
  wdtFeed();
  return ok;
}
