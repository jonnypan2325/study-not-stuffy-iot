#pragma once
// Firebase Auth for the device user: sign-in and token refresh over REST.
// Tokens live in RAM only. Nothing here prints a key, password or token.
#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include "iot_ca_certs.h"
#include "provision.h"

constexpr uint32_t TOKEN_REFRESH_MARGIN_MS = 5UL * 60UL * 1000UL;
constexpr uint32_t REFRESH_RETRY_MS = 30000;

String authIdToken;
String authRefreshToken;
String authUid;
uint32_t authExpiresAtMs = 0;
bool authForceRefresh = false;
uint32_t authLastRefreshTryMs = 0;
bool authRefreshTried = false;

void fbForceRefresh() {
  authForceRefresh = true;
}

const String& fbIdToken() {
  return authIdToken;
}

int32_t fbMsLeft() {
  return (int32_t)(authExpiresAtMs - millis());
}

// True while a token is held and has not expired.
bool fbHasValidToken() {
  return authIdToken.length() > 0 && fbMsLeft() > 0;
}

String formEncode(const String& in) {
  String out;
  for (size_t i = 0; i < in.length(); ++i) {
    const char c = in[i];
    if (isalnum((unsigned char)c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += c;
    } else {
      char buf[4];
      snprintf(buf, sizeof(buf), "%%%02X", (unsigned char)c);
      out += buf;
    }
  }
  return out;
}

// Short error name from {"error":{"message":"INVALID_PASSWORD : ..."}}. Never returns tokens.
String authErrorReason(const String& body) {
  JsonDocument filter;
  filter["error"]["message"] = true;
  JsonDocument doc;
  if (deserializeJson(doc, body, DeserializationOption::Filter(filter))) return "no reason given";
  String msg = doc["error"]["message"] | "no reason given";
  const int space = msg.indexOf(' ');
  if (space > 0) msg = msg.substring(0, space);
  if (msg.length() > 40) msg = msg.substring(0, 40);
  return msg;
}

// One short-lived TLS connection per call, so the RTDB connection stays alive.
// Returns the HTTP code; on success `response` holds the body.
int authPost(const String& url, const char* contentType, const String& body, String& response) {
  WiFiClientSecure client;
  client.setCACert(useWrongCa ? WRONG_CA_PEM : GOOGLE_ROOTS_PEM);
  HTTPClient https;
  response = "";
  if (!https.begin(client, url)) return -1;
  https.setTimeout(10000);
  https.addHeader("Content-Type", contentType);
  const int code = https.POST(body);
  if (code > 0) response = https.getString();
  https.end();
  if (code < 0) {
    char msg[128];
    const int tlsCode = client.lastError(msg, sizeof(msg));
    if (tlsCode != 0) Serial.printf("TLS error %d: %s\n", tlsCode, msg);
  }
  return code;
}

void authLogFailure(int code, const String& response) {
  if (code < 0) {
    Serial.printf("[AUTH] failed: HTTP %d %s\n", code, HTTPClient::errorToString(code).c_str());
  } else {
    Serial.printf("[AUTH] failed: HTTP %d %s\n", code, authErrorReason(response).c_str());
  }
}

bool fbSignIn(const Creds& c) {
  if (c.apiKey.length() == 0 || c.devEmail.length() == 0 || c.devPass.length() == 0) {
    Serial.println("[AUTH] failed: api_key, dev_email or dev_pass missing (run PROVISION)");
    return false;
  }
  JsonDocument req;
  req["email"] = c.devEmail;
  req["password"] = c.devPass;
  req["returnSecureToken"] = true;
  String body;
  serializeJson(req, body);

  String response;
  const int code = authPost(
      "https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=" + c.apiKey,
      "application/json", body, response);
  body = "";
  if (code != 200) {
    authLogFailure(code, response);
    return false;
  }

  JsonDocument filter;
  filter["idToken"] = true;
  filter["refreshToken"] = true;
  filter["expiresIn"] = true;
  filter["localId"] = true;
  JsonDocument doc;
  if (deserializeJson(doc, response, DeserializationOption::Filter(filter)) ||
      !doc["idToken"].is<const char*>()) {
    Serial.println("[AUTH] failed: HTTP 200 unreadable reply");
    return false;
  }
  authIdToken = doc["idToken"].as<String>();
  authRefreshToken = doc["refreshToken"].as<String>();
  authUid = doc["localId"].as<String>();
  const uint32_t expiresIn = String(doc["expiresIn"] | "3600").toInt();
  authExpiresAtMs = millis() + expiresIn * 1000UL;
  authForceRefresh = false;
  Serial.printf("[AUTH] signed in (uid %s), token valid %lu s\n", authUid.c_str(),
                (unsigned long)expiresIn);
  return true;
}

bool fbRefresh(const Creds& c) {
  const String form =
      "grant_type=refresh_token&refresh_token=" + formEncode(authRefreshToken);
  String response;
  const int code = authPost("https://securetoken.googleapis.com/v1/token?key=" + c.apiKey,
                            "application/x-www-form-urlencoded", form, response);
  if (code != 200) {
    authLogFailure(code, response);
    return false;
  }
  JsonDocument filter;
  filter["id_token"] = true;
  filter["refresh_token"] = true;
  filter["expires_in"] = true;
  JsonDocument doc;
  if (deserializeJson(doc, response, DeserializationOption::Filter(filter)) ||
      !doc["id_token"].is<const char*>()) {
    Serial.println("[AUTH] failed: HTTP 200 unreadable reply");
    return false;
  }
  authIdToken = doc["id_token"].as<String>();
  if (doc["refresh_token"].is<const char*>()) authRefreshToken = doc["refresh_token"].as<String>();
  const uint32_t expiresIn = String(doc["expires_in"] | "3600").toInt();
  authExpiresAtMs = millis() + expiresIn * 1000UL;
  authForceRefresh = false;
  Serial.println("[AUTH] refreshed");
  return true;
}

// Refreshes when under 5 min remain or when forced, falling back to a full sign-in.
// Returns true if a usable token is held afterwards. Does nothing before the first sign-in.
bool fbRefreshIfDue(const Creds& c) {
  if (authIdToken.length() == 0) return false;
  const bool forced = authForceRefresh;
  const bool due = forced || fbMsLeft() < (int32_t)TOKEN_REFRESH_MARGIN_MS;
  if (due) {
    // After a failure, wait 30 s before trying again so a dead auth host costs one try per
    // half minute, not one per reading. The old token stays usable until it expires.
    const bool throttled = authRefreshTried && !forced &&
                           millis() - authLastRefreshTryMs < REFRESH_RETRY_MS;
    if (!throttled) {
      authRefreshTried = true;
      authLastRefreshTryMs = millis();
      if (authRefreshToken.length() > 0 && fbRefresh(c)) {
        authRefreshTried = false;
      } else if (fbSignIn(c)) {
        authRefreshTried = false;
      }
    }
  }
  return fbHasValidToken();
}
