#pragma once
// One kept-alive TLS connection to RTDB. Each reading is one multi-path PATCH.
#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include "firebase_auth.h"
#include "iot_ca_certs.h"
#include "provision.h"
#include "watchdog.h"

// Defined in main.cpp.
extern Creds creds;

WiFiClientSecure uplinkClient;
HTTPClient uplinkHttp;

// Prints the mbedTLS error so a certificate failure is visible on serial
// (an X509 verify failure shows as -9984).
void reportTlsError(WiFiClientSecure& client) {
  char msg[128];
  const int code = client.lastError(msg, sizeof(msg));
  if (code != 0) Serial.printf("TLS error %d: %s\n", code, msg);
}

void uplinkInit() {
  uplinkHttp.setReuse(true);
  uplinkHttp.setTimeout(8000);
}

// Drops the kept-alive connection so the next request handshakes again with the chosen roots.
void uplinkUseWrongCa(bool wrong) {
  useWrongCa = wrong;
  uplinkClient.stop();
}

int uplinkPatchOnce(const char* body, size_t len) {
  wdtFeed();
  uplinkClient.setCACert(useWrongCa ? WRONG_CA_PEM : GOOGLE_ROOTS_PEM);
  uplinkClient.setHandshakeTimeout(8);
  const String url = creds.fbHost + "/devices/group12.json?auth=" + fbIdToken();
  if (!uplinkHttp.begin(uplinkClient, url)) return -1;
  uplinkHttp.addHeader("Content-Type", "application/json");
  const int code = uplinkHttp.PATCH((uint8_t*)body, len);
  if (code > 0) {
    uplinkHttp.getString();  // read the reply so the connection can be reused
  } else {
    reportTlsError(uplinkClient);
    uplinkClient.stop();  // a failed request may leave a half-open connection
  }
  uplinkHttp.end();
  return code;
}

// PATCHes the body to /devices/group12. Returns the HTTP code (negative on transport errors).
// On 401 the token is refreshed and the request is retried once.
int uplinkPatch(const char* body, size_t len) {
  int code = uplinkPatchOnce(body, len);
  if (code == 401) {
    fbForceRefresh();
    if (fbRefreshIfDue(creds)) code = uplinkPatchOnce(body, len);
  }
  return code;
}
