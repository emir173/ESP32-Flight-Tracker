// ============================================================
//  ESP32 FLIGHT TRACKER — Network Client (WiFi + OpenSky HTTPS)
//
//  Responsibilities:
//    - Connect / Reconnect to WiFi
//    - Send HTTPS request to OpenSky Network API
//    - Parse JSON and populate g_aircraft[] array
//
//  OpenSky API:
//    GET https://opensky-network.org/api/states/all?lamin=..&lomin=..&lamax=..&lomax=..
//    Response: {"time":..., "states":[[icao,callsign,country,...,lon,lat,...], ...]}
//    (OpenSky sends no Content-Length; the body ends when the server closes.)
//
//  TLS (OPENSKY_TLS_VERIFY in flight_config.h):
//    1 → certificates are checked against the CA bundle built into
//        arduino-esp32 3.3.12+ (useBuiltinCACertBundle). Needs a valid clock:
//        until NTP has synced, fetches are skipped (return false at once).
//    0 → no verification (setInsecure).
//
//  Authentication (priority OAuth2 > Basic > anonymous, see flight_config.h):
//    - OAuth2: POST grant_type=client_credentials to OPENSKY_AUTH_HOST,
//      cache access_token until (expires_in - OPENSKY_TOKEN_MARGIN_S),
//      send "Authorization: Bearer <token>". HTTP 401 → new token, one retry.
//      Token request rejected → no token requests for OPENSKY_TOKEN_RETRY_MS.
//    - Basic: legacy accounts only (OpenSky says it is no longer accepted).
//    - Anonymous: no Authorization header.
//
//  Rate limiting (never sleeps):
//    - HTTP 429 → back off for OPENSKY_BACKOFF_MS, or the server's
//      X-Rate-Limit-Retry-After-Seconds / Retry-After value
//    - HTTP 5xx, or 401/403 without OAuth2 → back off for OPENSKY_BACKOFF_MS
//    - No credentials → at most one real request per OPENSKY_ANON_POLL_MS
//  Skipped calls return false immediately. The only waits are the network
//  timeouts of the (at most three) HTTPS requests in one call.
//
//  Selected aircraft (netServiceFlightDetail, fills g_flightDetail):
//    GET https://opensky-network.org/api/tracks/all?icao24=<hex>&time=0
//      Response: {"icao24":..,"path":[[time,lat,lon,baro_alt,track,on_ground],..]}
//      Same authentication as the map request, but its own credit bucket:
//      the anonymous OPENSKY_ANON_POLL_MS throttle does not apply, and a 429
//      here backs off path requests only (the map back-off is untouched).
//      Longer paths are thinned to FLIGHT_PATH_MAX_POINTS (first and last
//      point kept). Refetched every FLIGHT_PATH_REFRESH_MS while selected.
//    GET https://api.adsbdb.com/v0/callsign/<CALLSIGN>   (ROUTE_LOOKUP_*)
//      Response: {"response":{"flightroute":{"origin":{"iata_code":..,
//      "icao_code":..,"latitude":..,"longitude":..},"destination":{..}}}}
//      404 = unknown callsign. Once per selection, no authentication.
//    At most one of these requests per call, strictly one after the other
//    (never two TLS connections at once); after an error one retry follows
//    FLIGHT_PATH_RETRY_MS later. Both reuse the map response buffer.
// ============================================================

#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <esp_heap_caps.h>
#include <esp_arduino_version.h>
#include <math.h>
#include <time.h>
#include "flight_internal.h"

// Older flight_config.h without the TLS option → verify by default
#ifndef OPENSKY_TLS_VERIFY
#define OPENSKY_TLS_VERIFY 1
#endif

#if !defined(ESP_ARDUINO_VERSION) || ESP_ARDUINO_VERSION < ESP_ARDUINO_VERSION_VAL(3, 0, 0)
#error "ESP32 Flight Tracker requires esp32 Arduino core 3.x (tested on 3.3.12)."
#endif
#if OPENSKY_TLS_VERIFY && ESP_ARDUINO_VERSION < ESP_ARDUINO_VERSION_VAL(3, 3, 12)
#error "OPENSKY_TLS_VERIFY 1 requires esp32 Arduino core >= 3.3.12 (update Boards Manager or set OPENSKY_TLS_VERIFY 0 in flight_config.h)."
#endif

// Compile-time checks on flight_config.h values used by the network layer
static_assert((DATA_BBOX_LAT_MIN) >= -90.0f && (DATA_BBOX_LAT_MAX) <= 90.0f &&
              (DATA_BBOX_LAT_MIN) < (DATA_BBOX_LAT_MAX),
    "flight_config.h: DATA_BBOX_LAT_MIN / DATA_BBOX_LAT_MAX must be in [-90, 90] with MIN < MAX");
static_assert((DATA_BBOX_LON_MIN) >= -180.0f && (DATA_BBOX_LON_MAX) <= 180.0f &&
              (DATA_BBOX_LON_MIN) < (DATA_BBOX_LON_MAX),
    "flight_config.h: DATA_BBOX_LON_MIN / DATA_BBOX_LON_MAX must be in [-180, 180] with MIN < MAX");
static_assert((MAX_AIRCRAFT) >= 1,
    "flight_config.h: MAX_AIRCRAFT must be at least 1");
static_assert((FLIGHT_PATH_MAX_POINTS) >= 2,
    "flight_config.h: FLIGHT_PATH_MAX_POINTS must be at least 2");

// Network timeouts. NetworkClientSecure::setTimeout() takes MILLISECONDS
// in core 3.x; setHandshakeTimeout() takes SECONDS (default would be 120 s).
#define NET_TLS_HANDSHAKE_TIMEOUT_S  15
// No Content-Length (OpenSky's normal case): while the connection is still
// open, a pause this long without new bytes ends the read. A peer close
// with an empty buffer ends it immediately.
#define NET_READ_IDLE_TIMEOUT_MS     2000
#define NET_READ_TOTAL_TIMEOUT_MS    15000
#define NET_BUF_SIZE                 500000

// volatile: WiFi event callback runs in a different task, shared with main thread
static volatile bool s_wifiConnected = false;
static volatile bool s_wifiEventDisc = false;      // disconnect flag (from callback)
static volatile bool s_wifiEventConnected = false; // connect flag (from callback)
static volatile uint8_t s_wifiDiscReason = 0;     // last disconnect reason (from callback)
static bool s_ntpRequested = false;
static bool s_ntpSynced = false;
static bool s_wifiEventRegistered = false;         // WiFi.onEvent registered once
static uint32_t s_lastReconnectAttempt = 0;
static uint32_t s_wifiBeginMs = 0;          // millis() of the first WiFi.begin()
static bool     s_wifiEverConnected = false;
static bool     s_wifiDiagnosed = false;     // timeout diagnosis runs only once

// ─── OpenSky rate limiting state (only touched by netFetchAircraft) ───
static bool     s_backoffActive = false;
static uint32_t s_backoffUntil = 0;          // millis() deadline, compared overflow-safe
static bool     s_anonRequested = false;     // false until first anonymous request → first call never throttled
static uint32_t s_lastAnonRequestMs = 0;

// ─── Authentication mode — priority OAuth2 > Basic > anonymous ───
// A mode is used only if BOTH of its values are filled in.
enum NetAuthMode { AUTH_ANON, AUTH_BASIC, AUTH_OAUTH2 };

static NetAuthMode netAuthMode() {
    if (OPENSKY_CLIENT_ID[0] != '\0' && OPENSKY_CLIENT_SECRET[0] != '\0') return AUTH_OAUTH2;
    if (OPENSKY_USER[0] != '\0' && OPENSKY_PASS[0] != '\0') return AUTH_BASIC;
    return AUTH_ANON;
}

static const char *netAuthModeName(NetAuthMode m) {
    switch (m) {
        case AUTH_OAUTH2: return "OAuth2 (client credentials)";
        case AUTH_BASIC:  return "Basic Auth (legacy)";
        default:          return "anonymous";
    }
}

// Log a clear warning for half-filled credential pairs (the pair is then
// ignored and the next mode is used). Called once, with the first fetch.
static void netWarnCredentials() {
    bool id = OPENSKY_CLIENT_ID[0] != '\0', secret = OPENSKY_CLIENT_SECRET[0] != '\0';
    bool user = OPENSKY_USER[0] != '\0', pass = OPENSKY_PASS[0] != '\0';
    if (id != secret) {
        Serial.printf("[NET] WARNING: only OPENSKY_CLIENT_%s is set, OPENSKY_CLIENT_%s is "
                      "empty → OAuth2 is NOT used. Fill in both (flight_config.h or "
                      "flight_secrets.h).\n", id ? "ID" : "SECRET", id ? "SECRET" : "ID");
    }
    if (user != pass) {
        Serial.printf("[NET] WARNING: only OPENSKY_%s is set, OPENSKY_%s is empty → "
                      "Basic Auth is NOT used. Fill in both or leave both empty.\n",
                      user ? "USER" : "PASS", user ? "PASS" : "USER");
    }
}

// true while a back-off (429 / 5xx / auth rejected) is running. Signed
// difference keeps the comparison correct across the 49.7-day millis() wrap
// (durations < 24 days).
static bool netInBackoff() {
    if (!s_backoffActive) return false;
    if ((int32_t)(s_backoffUntil - millis()) > 0) return true;
    s_backoffActive = false;
    return false;
}

// Start a non-blocking back-off. retrySec > 0 (server hint) is used when it
// is longer than OPENSKY_BACKOFF_MS, capped at OPENSKY_BACKOFF_MAX_MS.
static void netStartBackoff(long retrySec, const char *why) {
    uint32_t backoffMs = OPENSKY_BACKOFF_MS;
    if (retrySec > 0) {
        if ((unsigned long)retrySec > OPENSKY_BACKOFF_MAX_MS / 1000UL) {
            backoffMs = OPENSKY_BACKOFF_MAX_MS;
        } else if ((uint32_t)retrySec * 1000UL > backoffMs) {
            backoffMs = (uint32_t)retrySec * 1000UL;
        }
    }
    s_backoffUntil = millis() + backoffMs;
    s_backoffActive = true;
    Serial.printf("[NET] %s — backing off for %lu s (non-blocking)\n",
                  why, (unsigned long)(backoffMs / 1000UL));
}

// Retry hint from the response: OpenSky's own header first, then the
// standard Retry-After (seconds form; an HTTP-date gives 0 → ignored).
static long netRetryAfterSec(HTTPClient &http) {
    long s = http.header("X-Rate-Limit-Retry-After-Seconds").toInt();
    if (s <= 0) s = http.header("Retry-After").toInt();
    return s > 0 ? s : 0;
}

// TLS verification needs the real time (certificate validity dates).
// false = skip this fetch (logged, rate limited). Always true when
// OPENSKY_TLS_VERIFY is 0.
static bool netTlsReady() {
#if OPENSKY_TLS_VERIFY
    if (time(nullptr) >= 1700000000) return true;   // clock set (after 2023-11)
    // Right after WiFi connects NTP usually needs well under a second.
    // We run in the background fetch task, so wait briefly instead of
    // skipping (a skipped first fetch would only retry after 15 s).
    for (int i = 0; i < 50; i++) {                   // up to 5 s
        vTaskDelay(pdMS_TO_TICKS(100));
        if (time(nullptr) >= 1700000000) return true;
    }
    static uint32_t lastLogMs = 0;
    static bool logged = false;
    if (!logged || millis() - lastLogMs > 30000) {
        logged = true;
        lastLogMs = millis();
        Serial.println("[NET] TLS verify: clock not set yet (waiting for NTP) — "
                       "fetch skipped");
    }
    return false;
#else
    return true;
#endif
}

// Common TLS client setup for the token and the data request
static void netSetupTls(WiFiClientSecure &client, uint32_t timeoutMs) {
#if OPENSKY_TLS_VERIFY
    client.useBuiltinCACertBundle();   // CA bundle compiled into the core
#else
    client.setInsecure();
#endif
    client.setTimeout(timeoutMs);                         // milliseconds (core 3.x)
    client.setHandshakeTimeout(NET_TLS_HANDSHAKE_TIMEOUT_S);  // seconds
}

// After a failed connection (code < 0): print the TLS layer's error, which
// tells a certificate problem apart from a plain network error.
static void netLogTlsError(WiFiClientSecure &client) {
    char err[96];
    int e = client.lastError(err, sizeof(err));
    if (e == 0) return;
    Serial.printf("[NET] TLS error %d: %s\n", e, err);
#if OPENSKY_TLS_VERIFY
    Serial.println("[NET] If this is a certificate error and your network inspects "
                   "TLS traffic, set OPENSKY_TLS_VERIFY to 0 in flight_config.h");
#endif
}

// ─── OAuth2 token cache (only touched by the fetch task) ───
// OpenSky access tokens are JWTs of roughly 1-1.5 KB; 3 KB leaves headroom.
static char     s_token[3072];
static bool     s_tokenValid = false;
static uint32_t s_tokenRenewAt = 0;        // millis(): renew from here on (expiry - margin)
static bool     s_tokenRetryWait = false;  // token request was rejected → pause
static uint32_t s_tokenRetryAt = 0;

// Token present and not inside the renewal margin
static bool netTokenUsable() {
    return s_tokenValid && (int32_t)(s_tokenRenewAt - millis()) > 0;
}

// Append a literal (already form-safe) string. false = dst too small.
static bool netFormAppendRaw(char *dst, size_t dstSize, size_t &len, const char *s) {
    size_t n = strlen(s);
    if (len + n >= dstSize) return false;
    memcpy(dst + len, s, n);
    len += n;
    dst[len] = '\0';
    return true;
}

// Append a value, application/x-www-form-urlencoded (RFC 3986 unreserved
// characters stay, everything else becomes %XX). false = dst too small.
static bool netFormAppendEncoded(char *dst, size_t dstSize, size_t &len, const char *s) {
    static const char hex[] = "0123456789ABCDEF";
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        bool plain = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                     (c >= '0' && c <= '9') ||
                     c == '-' || c == '_' || c == '.' || c == '~';
        size_t need = plain ? 1 : 3;
        if (len + need >= dstSize) return false;
        if (plain) {
            dst[len++] = (char)c;
        } else {
            dst[len++] = '%';
            dst[len++] = hex[c >> 4];
            dst[len++] = hex[c & 0x0F];
        }
    }
    dst[len] = '\0';
    return true;
}

// Position after `"key"` + optional spaces + ':' + optional spaces, or nullptr
static const char *netJsonValue(const char *json, const char *quotedKey) {
    const char *p = strstr(json, quotedKey);
    if (!p) return nullptr;
    p += strlen(quotedKey);
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    if (*p != ':') return nullptr;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    return p;
}

// Parse {"access_token":"...","expires_in":1800,...} into the token cache
static bool netParseToken(const char *json) {
    const char *p = netJsonValue(json, "\"access_token\"");
    if (!p || *p != '"') {
        Serial.println("[NET] OAuth2: no access_token in response");
        return false;
    }
    p++;
    const char *end = strchr(p, '"');   // JWT = base64url + '.', never escaped
    if (!end || end == p) {
        Serial.println("[NET] OAuth2: malformed access_token");
        return false;
    }
    size_t n = (size_t)(end - p);
    if (n >= sizeof(s_token)) {
        Serial.print("[NET] OAuth2: access_token too long (");
        Serial.print((unsigned)n);
        Serial.println(" chars)");
        return false;
    }
    memcpy(s_token, p, n);
    s_token[n] = '\0';

    // Lifetime: OpenSky documents 30 min; use the server's value if present
    long expiresIn = 1800;
    const char *e = netJsonValue(json, "\"expires_in\"");
    if (e) {
        long v = strtol(e, nullptr, 10);
        if (v > 0) expiresIn = v;
    }
    if (expiresIn > 86400) expiresIn = 86400;
    long useFor = expiresIn - OPENSKY_TOKEN_MARGIN_S;
    if (useFor < expiresIn / 2) useFor = expiresIn / 2;   // very short lifetimes

    s_tokenRenewAt = millis() + (uint32_t)useFor * 1000UL;
    s_tokenValid = true;
    Serial.print("[NET] OAuth2 token received (");
    Serial.print((unsigned)n);
    Serial.print(" chars), expires in ");
    Serial.print(expiresIn);
    Serial.print(" s, renewal after ");
    Serial.print(useFor);
    Serial.println(" s");
    return true;
}

// ─── Static PSRAM buffers — allocate once, reuse ───
// Doing malloc/free on every poll causes heap fragmentation → crashes
static char *s_netBuf = nullptr;     // NET_BUF_SIZE (500KB) HTTP response buffer
static bool s_buffersAllocated = false;
// No chunk cleaner needed — chunked encoding is avoided via HTTP/1.0

static bool ensureBuffers() {
    if (s_buffersAllocated) return true;
    // 32-bit aligned: memcpy uses word-aligned optimization
    s_netBuf = (char*)heap_caps_malloc(NET_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_32BIT);
    if (!s_netBuf) {
        Serial.println("[NET] PSRAM buffer allocation FAILED!");
        return false;
    }
    s_buffersAllocated = true;
    Serial.println("[NET] PSRAM buffer allocated (500KB)");
    return true;
}

#define NET_TOKEN_MAX_BYTES  16384   // upper bound for the OAuth2 token response

// ══════════════════════════════════════════════════════════════
//  netFetchToken — Request a new OAuth2 access token
//  POST OPENSKY_AUTH_PATH, form body grant_type=client_credentials.
//  One HTTPS request with network timeouts, no sleeping.
//  noinline: its TLS objects stay off netFetchAircraft()'s stack frame.
//  Return: true = s_token holds a fresh token
// ══════════════════════════════════════════════════════════════
static bool __attribute__((noinline)) netFetchToken() {
    s_tokenValid = false;
    if (s_tokenRetryWait) {
        if ((int32_t)(s_tokenRetryAt - millis()) > 0) {
            Serial.print("[NET] OAuth2 token request paused, ");
            Serial.print((uint32_t)(s_tokenRetryAt - millis()) / 1000);
            Serial.println(" s left");
            return false;
        }
        s_tokenRetryWait = false;
    }

    char body[768];
    size_t len = 0;
    body[0] = '\0';
    if (!netFormAppendRaw(body, sizeof(body), len, "grant_type=client_credentials&client_id=") ||
        !netFormAppendEncoded(body, sizeof(body), len, OPENSKY_CLIENT_ID) ||
        !netFormAppendRaw(body, sizeof(body), len, "&client_secret=") ||
        !netFormAppendEncoded(body, sizeof(body), len, OPENSKY_CLIENT_SECRET)) {
        Serial.println("[NET] OAuth2: OPENSKY_CLIENT_ID/SECRET too long");
        return false;
    }

    Serial.println("[NET] OAuth2: requesting access token...");

    WiFiClientSecure client;
    netSetupTls(client, 10000);   // same TLS mode as the data request

    HTTPClient http;
    http.setTimeout(10000);
    http.setConnectTimeout(10000);

    if (!http.begin(client, OPENSKY_AUTH_HOST, 443, OPENSKY_AUTH_PATH, true)) {
        Serial.println("[NET] OAuth2: http.begin FAILED");
        return false;
    }
    http.useHTTP10(true);   // no chunked encoding
    http.addHeader("Content-Type", "application/x-www-form-urlencoded");

    int code = http.POST((uint8_t*)body, len);
    // Do not leave the secret on the stack (volatile: store is not optimized away)
    volatile char *wipe = body;
    for (size_t i = 0; i < len; i++) wipe[i] = 0;
    Serial.print("[NET] OAuth2 token HTTP code: ");
    Serial.println(code);

    if (code != HTTP_CODE_OK) {
        if (code > 0) {
            // Server answered with an error (400/401 = wrong client_id/secret):
            // do not ask again on every poll
            s_tokenRetryWait = true;
            s_tokenRetryAt = millis() + OPENSKY_TOKEN_RETRY_MS;
            Serial.print("[NET] OAuth2 token request rejected — check "
                         "OPENSKY_CLIENT_ID / OPENSKY_CLIENT_SECRET. Next try in ");
            Serial.print(OPENSKY_TOKEN_RETRY_MS / 1000);
            Serial.println(" s");
        } else {
            // Network error → try again at the next poll
            Serial.print("[NET] OAuth2 token request failed: ");
            Serial.println(http.errorToString(code));
            netLogTlsError(client);
        }
        http.end();
        return false;
    }

    int size = http.getSize();
    if (size > NET_TOKEN_MAX_BYTES) {
        Serial.println("[NET] OAuth2: token response too large");
        http.end();
        return false;
    }
    // Bounded read (~2 KB, once per ~30 min) into the PSRAM buffer: at most
    // NET_TOKEN_MAX_BYTES, total / idle timeouts like the data requests.
    // s_netBuf is free here: every caller asks for a token BEFORE it reads
    // its own response into the buffer.
    WiFiClient *stream = http.getStreamPtr();
    if (!stream || !ensureBuffers()) {
        Serial.println("[NET] OAuth2: no stream or buffer");
        http.end();
        return false;
    }
    const size_t maxLen = NET_TOKEN_MAX_BYTES;
    size_t total = 0;
    uint32_t startMs = millis(), lastDataMs = startMs;
    while (total < maxLen && millis() - startMs < NET_READ_TOTAL_TIMEOUT_MS) {
        if (size >= 0 && total >= (size_t)size) break;
        int avail = stream->available();
        if (avail < 0) break;
        if (avail == 0) {
            if (!stream->connected()) {
                delay(5);
                if (stream->available() <= 0) break;
                continue;
            }
            if (size < 0 && total > 0 && millis() - lastDataMs > NET_READ_IDLE_TIMEOUT_MS) break;
            delay(1);
            continue;
        }
        lastDataMs = millis();
        size_t toRead = (size_t)avail;
        if (toRead > maxLen - total) toRead = maxLen - total;
        if (size >= 0 && total + toRead > (size_t)size) toRead = (size_t)size - total;
        size_t n = stream->readBytes((uint8_t *)(s_netBuf + total), toRead);
        total += n;
        if (n == 0) break;
    }
    s_netBuf[total] = '\0';
    http.end();
    bool ok = netParseToken(s_netBuf);
    // Do not leave the access token in the shared buffer
    volatile char *wipeResp = s_netBuf;
    for (size_t i = 0; i <= total; i++) wipeResp[i] = 0;
    if (!ok) {
        s_tokenRetryWait = true;
        s_tokenRetryAt = millis() + OPENSKY_TOKEN_RETRY_MS;
    }
    return ok;
}

// WiFi event callback — MUST BE AS SHORT AS POSSIBLE! Just set flag, return immediately.
// If triggered during SD SPI read, long processing could corrupt SPI FIFO.
static void wifiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
    switch (event) {
        case ARDUINO_EVENT_WIFI_STA_DISCONNECTED:
            s_wifiDiscReason = info.wifi_sta_disconnected.reason;
            s_wifiEventDisc = true;
            break;
        case ARDUINO_EVENT_WIFI_STA_GOT_IP:
            s_wifiEventConnected = true;
            break;
        default:
            break;
    }
}

// Start NTP non-blocking — configTime syncs in background
void netBeginNTP() {
    if (s_ntpRequested) return;
    configTime(NTP_TZ_OFFSET * 3600, NTP_TZ_DST * 3600, NTP_SERVER1, NTP_SERVER2);
    s_ntpRequested = true;
    Serial.println("[NET] NTP sync started (background)");
}

// Process event flags — called in loop or during wait
static void netProcessWifiFlags() {
    // Handle disconnect before connect so a rapid disconnect-then-reconnect
    // cannot leave s_wifiConnected stuck at false.
    if (s_wifiEventDisc) {
        s_wifiEventDisc = false;
        if (WiFi.status() != WL_CONNECTED) {
            s_wifiConnected = false;
        }
        // Log why (wrong password, AP not found, ...) — rate limited, because
        // auto-reconnect produces a disconnect event every few seconds.
        static uint8_t  lastReason = 0;
        static uint32_t lastLogMs = 0;
        uint8_t reason = s_wifiDiscReason;
        if (reason != lastReason || millis() - lastLogMs > 30000) {
            lastReason = reason;
            lastLogMs = millis();
            Serial.printf("[NET] WiFi disconnected, reason %u (%s)\n", reason,
                          WiFi.disconnectReasonName((wifi_err_reason_t)reason));
        }
    }
    if (s_wifiEventConnected) {
        s_wifiEventConnected = false;
        s_wifiConnected = true;
        if (!s_wifiEverConnected) {
            s_wifiEverConnected = true;
            Serial.printf("[NET] WiFi connected. IP: %s | Ch: %d | RSSI: %d dBm | "
                          "%.2f s after WiFi start\n",
                          WiFi.localIP().toString().c_str(), (int)WiFi.channel(),
                          (int)WiFi.RSSI(), (millis() - s_wifiBeginMs) / 1000.0);
        } else {
            Serial.printf("[NET] WiFi reconnected. IP: %s | RSSI: %d dBm\n",
                          WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
        }
        netBeginNTP();   // idempotent
    }
}

// ══════════════════════════════════════════════════════════════
//  netDiagnoseWiFi — After a connect timeout: is the SSID visible?
//  ESP32-S3 is 2.4 GHz only; a 5 GHz-only SSID never shows up here.
// ══════════════════════════════════════════════════════════════
static void netDiagnoseWiFi() {
    WiFi.disconnect(false, false);   // stop the pending attempt so a scan is allowed
    delay(100);
    int n = WiFi.scanNetworks(false, false);
    if (n < 0) {
        Serial.println("[NET] Diagnose: scan failed");
    } else {
        bool found = false;
        for (int i = 0; i < n; i++) {
            if (WiFi.SSID(i) == WIFI_SSID) {
                found = true;
                Serial.printf("[NET] Diagnose: '%s' visible, RSSI %d dBm, channel %d, %s\n",
                              WIFI_SSID, (int)WiFi.RSSI(i), (int)WiFi.channel(i),
                              WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "open" : "encrypted");
            }
        }
        if (!found) {
            Serial.printf("[NET] Diagnose: '%s' NOT found among %d networks — "
                          "5 GHz-only network, wrong SSID (case-sensitive) or out of range. "
                          "ESP32-S3 supports 2.4 GHz only. Visible 2.4 GHz networks:\n",
                          WIFI_SSID, n);
            for (int i = 0; i < n && i < 20; i++) {
                Serial.printf("[NET]   %-32s %4d dBm  ch %d\n", WiFi.SSID(i).c_str(),
                              (int)WiFi.RSSI(i), (int)WiFi.channel(i));
            }
        } else {
            Serial.println("[NET] Diagnose: network is visible → check WIFI_PASSWORD "
                           "(see the disconnect reason above)");
        }
        WiFi.scanDelete();
    }
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);   // keep trying in the background
    s_lastReconnectAttempt = millis();
}

// ══════════════════════════════════════════════════════════════
//  netBeginWiFi — Start WiFi (non-blocking, returns immediately)
//  Connects in background during SD card loading
// ══════════════════════════════════════════════════════════════
void netBeginWiFi() {
    if (s_wifiConnected && WiFi.status() == WL_CONNECTED) return;

    WiFi.persistent(false);
    WiFi.disconnect(true, true);
    delay(50);
    // FAST_SCAN joins the first AP found with this SSID. Measured on real
    // hardware it connects 3-4 s sooner than WIFI_ALL_CHANNEL_SCAN (which
    // scans all 13 channels before every attempt, including the automatic
    // retry). Mesh networks with several APs may get a weaker AP first;
    // switch to WIFI_ALL_CHANNEL_SCAN if that matters to you.
    WiFi.setScanMethod(WIFI_FAST_SCAN);
    WiFi.setHostname("flight-tracker");   // must be set before mode()
    WiFi.mode(WIFI_STA);
    // Sleep / TX power need a started STA interface → after WiFi.mode()
    WiFi.setSleep(WIFI_PS_NONE);
    WiFi.setTxPower(WIFI_POWER_19_5dBm);
    WiFi.setAutoReconnect(true);
    // Register event handler only once — repeated calls would add duplicates
    if (!s_wifiEventRegistered) {
        WiFi.onEvent(wifiEvent);
        s_wifiEventRegistered = true;
    }
#ifdef FLIGHT_SECRETS_FILE_USED
    Serial.println("[NET] Credentials: flight_secrets.h found (overrides flight_config.h)");
#endif
    if (strcmp(WIFI_SSID, "YOUR_WIFI_SSID") == 0) {
        Serial.println("[NET] WARNING: WIFI_SSID is still the placeholder — set your "
                       "2.4 GHz network in flight_config.h or flight_secrets.h");
    }
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    // Count this as a connect attempt so netMaintain() does not interrupt it
    s_lastReconnectAttempt = millis();
    if (s_wifiBeginMs == 0) s_wifiBeginMs = millis();
    Serial.println("[NET] WiFi.begin() (background)");
}

// ══════════════════════════════════════════════════════════════
//  netWaitWiFi — Wait until WiFi connects (blocking, with timeout)
//  Polls event flags — callback is thread-safe
// ══════════════════════════════════════════════════════════════
bool netWaitWiFi() {
    if (s_wifiConnected && WiFi.status() == WL_CONNECTED) return true;

    uint32_t t0 = millis();
    uint32_t startMs = millis();
    while (WiFi.status() != WL_CONNECTED) {
        // Check event flags (from callback)
        netProcessWifiFlags();
        if (s_wifiConnected) {
            Serial.print("[NET] WiFi connected. IP: ");
            Serial.print(WiFi.localIP());
            Serial.print(" | Ch: ");
            Serial.print(WiFi.channel());
            Serial.print(" | RSSI: ");
            Serial.print(WiFi.RSSI());
            Serial.print(" dBm | Wait: ");
            Serial.print((millis() - t0) / 1000.0, 2);
            Serial.println(" s");
            // Start NTP non-blocking — configTime ~200ms won't block much
            netBeginNTP();
            return true;
        }
        if (millis() - startMs > WIFI_TIMEOUT_MS) {
            s_wifiConnected = false;
            Serial.print("[NET] TIMEOUT! ");
            Serial.print((millis() - startMs) / 1000.0, 2);
            Serial.println(" s");
            netProcessWifiFlags();   // print the last disconnect reason
            netDiagnoseWiFi();
            return false;
        }
        delay(50);
    }
    s_wifiConnected = true;
    Serial.print("[NET] WiFi connected. IP: ");
    Serial.print(WiFi.localIP());
    Serial.print(" | RSSI: ");
    Serial.print(WiFi.RSSI());
    Serial.print(" dBm | Wait: ");
    Serial.print((millis() - t0) / 1000.0, 2);
    Serial.println(" s");
    netBeginNTP();
    return true;
}

// ══════════════════════════════════════════════════════════════
//  netConnectWiFi — Connect to WiFi (blocking, legacy wrapper)
//  = netBeginWiFi() + netWaitWiFi()
// ══════════════════════════════════════════════════════════════
bool netConnectWiFi() {
    netBeginWiFi();
    return netWaitWiFi();
}

// ══════════════════════════════════════════════════════════════
//  netGetTime — Return real time in "HH:MM:SS" format
//  Returns "--:--:--" if NTP is not synced
// ══════════════════════════════════════════════════════════════
void netGetTime(char *buf, int len) {
    time_t now = time(nullptr);
    if (now < 1700000000) {  // Before 2023 = not synced
        s_ntpSynced = false;
        snprintf(buf, len, "--:--:--");
        return;
    }
    struct tm tmBuf;
    if (!localtime_r(&now, &tmBuf)) {
        snprintf(buf, len, "--:--:--");
        return;
    }
    s_ntpSynced = true;
    snprintf(buf, len, "%02d:%02d:%02d", tmBuf.tm_hour, tmBuf.tm_min, tmBuf.tm_sec);
}

bool netIsNTPSynced() {
    if (!s_ntpSynced && time(nullptr) >= 1700000000) {
        s_ntpSynced = true;
    }
    return s_ntpSynced;
}

bool netIsConnected() {
    return s_wifiConnected && WiFi.status() == WL_CONNECTED;
}

// ══════════════════════════════════════════════════════════════
//  netMaintain — Called in loop, retry if connection dropped
//  Also processes event flags
// ══════════════════════════════════════════════════════════════
void netMaintain() {
    // Process event flags (from callback)
    netProcessWifiFlags();

    if (WiFi.status() == WL_CONNECTED) {
        if (!s_wifiConnected) s_wifiConnected = true;
        // Start NTP if WiFi came up late (netWaitWiFi timed out at boot).
        // Idempotent — only the first call does anything.
        netBeginNTP();
        return;
    }
    s_wifiConnected = false;

    uint32_t now = millis();

    // Never connected since boot and WIFI_TIMEOUT_MS passed → explain why
    // once (wrong/5 GHz SSID, password): lists the visible 2.4 GHz networks.
    // Takes ~2-3 s once; boot itself no longer waits for WiFi.
    if (!s_wifiEverConnected && !s_wifiDiagnosed && s_wifiBeginMs != 0 &&
        now - s_wifiBeginMs > WIFI_TIMEOUT_MS) {
        s_wifiDiagnosed = true;
        Serial.printf("[NET] WiFi not connected after %.0f s\n", WIFI_TIMEOUT_MS / 1000.0);
        netDiagnoseWiFi();
        return;
    }

    // Gentle reconnect: autoReconnect usually handles it; this is a fallback.
    // Retry interval >= 20 s so a running association/DHCP is not cut off.
    if (now - s_lastReconnectAttempt < WIFI_RETRY_MS) return;
    s_lastReconnectAttempt = now;

    Serial.println("[NET] WiFi down, reconnecting...");
    // reconnect() keeps the radio on (no disconnect(true) → no WiFi off/on cycle).
    // It returns false while auto-reconnect is already connecting; calling
    // begin() then fails with "sta is connecting, cannot set config", so
    // begin() is only used when the STA interface is not running at all.
    if (!WiFi.reconnect() && !(WiFi.getMode() & WIFI_MODE_STA)) {
        WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    }
}

// ─── Small JSON helpers for the states parser ───
static inline bool netIsJsonSpace(char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

// p points just after an opening '['. Returns the matching ']' — strings
// (with escapes) and nested arrays are skipped — or nullptr if the text ends.
static const char *netFindArrayEnd(const char *p) {
    bool inStr = false;
    int depth = 0;
    for (; *p; p++) {
        char c = *p;
        if (inStr) {
            if (c == '\\') { if (p[1]) p++; }
            else if (c == '"') inStr = false;
        } else if (c == '"') {
            inStr = true;
        } else if (c == '[') {
            depth++;
        } else if (c == ']') {
            if (depth == 0) return p;
            depth--;
        }
    }
    return nullptr;
}

// p points just after an opening '"'. Returns the closing quote (escaped
// quotes skipped) or nullptr.
static char *netFindStringEnd(char *p) {
    for (; *p; p++) {
        if (*p == '\\') {
            if (p[1]) p++;
            continue;
        }
        if (*p == '"') return p;
    }
    return nullptr;
}

// JSON number → float. false = no number or not finite (NaN/Inf/overflow).
static bool netParseNumber(const char *s, float &out) {
    char *end;
    float v = strtof(s, &end);
    if (end == s || !isfinite(v)) return false;
    out = v;
    return true;
}

// ══════════════════════════════════════════════════════════════
//  netFetchAircraft — Fetch + parse aircraft from OpenSky
//
//  Flow:
//    1. Bbox = fixed data area DATA_BBOX_* (flight_config.h)
//    2. Send HTTPS GET request: /api/states/all?lamin=..&lomin=..&lamax=..&lomax=..
//    3. Parse JSON — convert each aircraft in states array to Aircraft struct
//    4. Populate g_aircraft[] array, update g_aircraftCount
//
//  Return: true = success, false = error or skipped (back-off / throttle)
//  Never blocks for long: skipped calls return immediately.
// ══════════════════════════════════════════════════════════════
bool netFetchAircraft() {
    if (!netIsConnected()) {
        Serial.println("[NET] No WiFi, fetch skipped");
        return false;
    }

    // ─── 0. Rate limiting — return quickly instead of sleeping ───
    if (netInBackoff()) {
        Serial.print("[NET] Back-off active, ");
        Serial.print((uint32_t)(s_backoffUntil - millis()) / 1000);
        Serial.println(" s left — fetch skipped");
        return false;
    }
    const NetAuthMode mode = netAuthMode();
    static bool s_modeLogged = false;
    if (!s_modeLogged) {
        s_modeLogged = true;
        Serial.print("[NET] OpenSky auth mode: ");
        Serial.println(netAuthModeName(mode));
        netWarnCredentials();
        Serial.println(OPENSKY_TLS_VERIFY
                           ? "[NET] TLS: certificates verified (built-in CA bundle)"
                           : "[NET] TLS: certificate verification OFF (OPENSKY_TLS_VERIFY 0)");
    }
    if (mode == AUTH_ANON && s_anonRequested &&
        millis() - s_lastAnonRequestMs < OPENSKY_ANON_POLL_MS) {
        Serial.print("[NET] Anonymous throttle, next request in ");
        Serial.print((OPENSKY_ANON_POLL_MS - (millis() - s_lastAnonRequestMs)) / 1000);
        Serial.println(" s — fetch skipped");
        return false;
    }

    // Certificate check needs the real time → wait for NTP (no request sent)
    if (!netTlsReady()) return false;

    // Response buffer BEFORE any HTTPS request: without it the answer would
    // be thrown away after the credits were already spent
    if (!ensureBuffers()) {
        Serial.println("[NET] No response buffer — fetch skipped (no request sent)");
        return false;
    }

    // OAuth2: get a token first if there is none or it is about to expire
    if (mode == AUTH_OAUTH2 && !netTokenUsable()) {
        if (!netFetchToken()) {
            Serial.println("[NET] No OAuth2 token — fetch skipped");
            return false;
        }
    }

    // ─── 1. Bbox — FIXED data area from flight_config.h (DATA_BBOX_*) ───
    // Independent of the viewport: zooming/panning fetches the same data
    float latMin = DATA_BBOX_LAT_MIN;
    float latMax = DATA_BBOX_LAT_MAX;
    float lonMin = DATA_BBOX_LON_MIN;
    float lonMax = DATA_BBOX_LON_MAX;

    // Build URL — bbox parameters
    char path[256];
    snprintf(path, sizeof(path),
             "%s?lamin=%.4f&lomin=%.4f&lamax=%.4f&lomax=%.4f",
             OPENSKY_PATH, latMin, lonMin, latMax, lonMax);

    Serial.print("[NET] OpenSky request: ");
    Serial.println(path);

    // ─── 2. HTTPS GET — WiFiClientSecure ───
    WiFiClientSecure client;
    netSetupTls(client, 15000);

    HTTPClient http;
    http.setTimeout(15000);
    http.setConnectTimeout(10000);

    // Keep the retry hints sent with HTTP 429 / 503: OpenSky's own header
    // and the standard Retry-After as a fallback
    // (collected keys survive http.end()/begin(), only values are reset)
    static const char *s_hdrKeys[] = { "X-Rate-Limit-Retry-After-Seconds", "Retry-After" };
    http.collectHeaders(s_hdrKeys, 2);

    int code = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (!http.begin(client, OPENSKY_HOST, OPENSKY_PORT, path, true)) {
            Serial.println("[NET] http.begin FAILED");
            return false;
        }

        // HTTP/1.0 — no chunked encoding. OpenSky then sends no
        // Content-Length either: the body ends when the server closes.
        http.useHTTP10(true);

        // Authorization header by mode (anonymous: none)
        if (mode == AUTH_OAUTH2) {
            http.setAuthorizationType("Bearer");   // → "Authorization: Bearer <token>"
            http.setAuthorization(s_token);        // sent as-is, not base64-encoded
        } else if (mode == AUTH_BASIC) {
            http.setAuthorization(OPENSKY_USER, OPENSKY_PASS);
        }

        code = http.GET();
        Serial.print("[NET] HTTP code: ");
        Serial.println(code);

        // 401 with a bearer token → token expired/revoked: renew once, retry
        if (code == 401 && mode == AUTH_OAUTH2 && attempt == 0) {
            http.end();
            client.stop();
            Serial.println("[NET] 401 — OAuth2 token rejected, requesting a new one");
            if (!netFetchToken()) {
                Serial.println("[NET] No OAuth2 token — fetch skipped");
                return false;
            }
            continue;
        }
        break;
    }

    // Server answered → this counts as a request against the anonymous quota.
    // (Connection errors, code < 0, do not consume the slot.)
    if (code > 0 && mode == AUTH_ANON) {
        s_anonRequested = true;
        s_lastAnonRequestMs = millis();
    }

    if (code == 429) {
        // Non-blocking back-off: later calls return false until it expires
        netStartBackoff(netRetryAfterSec(http), "HTTP 429 rate limit");
        http.end();
        return false;
    }

    if (code != HTTP_CODE_OK) {
        Serial.print("[NET] HTTP error: ");
        if (code > 0) Serial.println(code);
        else Serial.println(http.errorToString(code));
        if (code < 0) netLogTlsError(client);
        if (code >= 500 && code <= 599) {
            // Server trouble (500/502/503/...) → do not hammer it
            netStartBackoff(netRetryAfterSec(http), "OpenSky server error");
        }
        if (code == 401 || code == 403) {
            if (mode == AUTH_OAUTH2) {
                // 401 even after renewal, or 403 → stop asking for a while
                s_tokenValid = false;
                s_tokenRetryWait = true;
                s_tokenRetryAt = millis() + OPENSKY_TOKEN_RETRY_MS;
                Serial.print("[NET] OAuth2 token refused by the API — check the API "
                             "client on your OpenSky account. Next token request in ");
                Serial.print(OPENSKY_TOKEN_RETRY_MS / 1000);
                Serial.println(" s");
            } else {
                if (mode == AUTH_BASIC) {
                    Serial.println("[NET] Auth rejected — OpenSky no longer accepts Basic "
                                   "Auth for most accounts: use OPENSKY_CLIENT_ID/SECRET "
                                   "(OAuth2) or leave all credentials empty");
                }
                // Same credentials would be rejected again on every poll
                netStartBackoff(0, "Request rejected (401/403)");
            }
        }
        http.end();
        return false;
    }

    // ─── 3. Fetch response into PSRAM buffer (allocated above) ───
    // -1 = no Content-Length (OpenSky's normal case with HTTP/1.0)
    int contentLen = http.getSize();
    Serial.print("[NET] Content-Length: ");
    Serial.print(contentLen);
    Serial.println(" bytes");

    const size_t bufSize = NET_BUF_SIZE;
    char *buf = s_netBuf;

    if (contentLen > 0 && (size_t)contentLen > bufSize - 1) {
        Serial.println("[NET] Response larger than buffer, poll skipped");
        http.end();
        return false;
    }

    // Stream reading:
    //   - Peer closed and buffer drained → done at once (normal end without
    //     Content-Length: the server closes after the body)
    //   - Content-Length known  → read until contentLen (or total timeout)
    //   - Content-Length unknown, connection still open → give up only after
    //     NET_READ_IDLE_TIMEOUT_MS without data, so a short stall (WiFi
    //     retransmission, slow server) does not cut the answer and waste
    //     the credits already spent
    WiFiClient *stream = http.getStreamPtr();
    if (!stream) {
        Serial.println("[NET] getStreamPtr() returned NULL");
        http.end();
        return false;
    }
    size_t totalRead = 0;
    uint32_t readStartMs = millis();
    uint32_t lastDataMs = readStartMs;
    bool idleStop = false;
    while (totalRead < bufSize - 1 && millis() - readStartMs < NET_READ_TOTAL_TIMEOUT_MS) {
        // If Content-Length is known, exit upon full read (0 → at once)
        if (contentLen >= 0 && totalRead >= (size_t)contentLen) break;

        int avail = stream->available();
        if (avail < 0) break;
        if (avail == 0) {
            // Peer closed and nothing buffered → no more data will arrive
            if (!stream->connected()) {
                delay(5);  // short grace for already-received TLS records
                if (stream->available() <= 0) break;
                continue;
            }
            // Idle timeout only when length is unknown and the body has
            // started (before the first byte only the total timeout applies)
            if (contentLen <= 0 && totalRead > 0 &&
                millis() - lastDataMs > NET_READ_IDLE_TIMEOUT_MS) {
                idleStop = true;
                break;
            }
            delay(1);
            continue;
        }
        lastDataMs = millis();
        size_t toRead = (size_t)avail;
        if (toRead > bufSize - 1 - totalRead) toRead = bufSize - 1 - totalRead;
        if (contentLen > 0 && totalRead + toRead > (size_t)contentLen) {
            toRead = (size_t)contentLen - totalRead;
        }
        size_t bytesRead = stream->readBytes((uint8_t*)(buf + totalRead), toRead);
        totalRead += bytesRead;
        if (bytesRead == 0) break;
    }
    buf[totalRead] = '\0';
    http.end();
    if (idleStop) {
        Serial.printf("[NET] No data for %u ms with the connection still open — "
                      "read stopped after %u bytes\n",
                      (unsigned)NET_READ_IDLE_TIMEOUT_MS, (unsigned)totalRead);
    }

    // Truncated response → failure, keep the old aircraft list
    if (contentLen > 0 && totalRead < (size_t)contentLen) {
        Serial.print("[NET] Truncated response: ");
        Serial.print(totalRead);
        Serial.print(" / ");
        Serial.print(contentLen);
        Serial.println(" bytes — keeping old data");
        return false;
    }
    if (totalRead == 0) {
        Serial.println("[NET] Empty response — keeping old data");
        return false;
    }
    if (totalRead >= bufSize - 1) {
        Serial.println("[NET] Response exceeded 500 KB buffer — shrink DATA_BBOX in flight_config.h");
        return false;
    }
    // Length unknown → at least require a complete JSON object (ends with '}')
    if (contentLen <= 0) {
        size_t end = totalRead;
        while (end > 0 && (buf[end - 1] == ' ' || buf[end - 1] == '\r' ||
                           buf[end - 1] == '\n' || buf[end - 1] == '\t')) end--;
        if (end == 0 || buf[end - 1] != '}') {
            Serial.println("[NET] Incomplete JSON (no Content-Length) — keeping old data");
            return false;
        }
    }

    Serial.print("[NET] Total read: ");
    Serial.print(totalRead);
    Serial.print(" bytes, buf[0..40]: ");
    if (totalRead > 40) {
        char dbg[41];
        memcpy(dbg, buf, 40);
        dbg[40] = '\0';
        Serial.println(dbg);
    } else {
        Serial.println(buf);
    }

    // ─── Chunked cleaner CODE REMOVED! ───
    // With HTTP/1.0 there is no chunked encoding, JSON arrives directly.

    // ─── 4. Manual JSON parser — No ArduinoJson, much less RAM ───
    // OpenSky format: {"time":...,"states":[["icao","callsign","country",...,lon,lat,...],...]}
    // We manually split and parse each states[i] array for each aircraft.
    // Bypasses JsonDocument's internal RAM usage entirely.
    Serial.println("[NET] Manual parser starting...");

    static Aircraft s_tempAircraft[MAX_AIRCRAFT];
    int count = 0;

    // Find the value of "states" (whitespace around ':' allowed):
    //   [ ... ] → aircraft list
    //   null    → no aircraft in the bbox. That is a valid answer: commit an
    //             EMPTY list (count = 0) below, so stale aircraft do not stay
    //             on screen forever.
    const char *statesVal = netJsonValue(buf, "\"states\"");
    const char *p = nullptr;
    if (statesVal && *statesVal == '[') {
        p = statesVal + 1;
    } else if (statesVal && strncmp(statesVal, "null", 4) == 0) {
        Serial.println("[NET] 'states' is null — no aircraft in region");
    } else {
        Serial.println("[NET] 'states' array not found");
        // buf is static — do not free
        return false;
    }

    // Process each inner [...] array sequentially (skipped when states is null)
    while (p && count < MAX_AIRCRAFT) {
        // Between elements: whitespace and commas. Anything but '[' here is
        // the ']' closing "states" (or the end of the text) → done.
        while (netIsJsonSpace(*p) || *p == ',') p++;
        if (*p != '[') break;
        p++;  // After [

        // End of this aircraft's array: the matching ']' outside strings
        const char *arrayEnd = netFindArrayEnd(p);
        if (!arrayEnd) break;
        int arrayLen = arrayEnd - p;
        if (arrayLen > 511) arrayLen = 511;  // safety cap (fields 0..10 fit easily)

        char arrBuf[512];
        memcpy(arrBuf, p, arrayLen);
        arrBuf[arrayLen] = '\0';
        
        p = arrayEnd + 1; // Move to next aircraft

        // Parse array — comma separated values
        // [0] icao24, [1] callsign, [2] country, [5] lon, [6] lat,
        // [7] baro_altitude, [8] on_ground, [9] velocity, [10] true_track
        // Every number is checked with isfinite() and a plausible range;
        // an invalid value counts as missing (null).
        char *tokStart = arrBuf;
        int fieldIdx = 0;
        Aircraft &a = s_tempAircraft[count];

        // Init all string values empty
        a.icao24[0] = '\0';
        a.callsign[0] = '\0';
        a.country[0] = '\0';
        a.lat = 0; a.lon = 0;
        a.altitude = NAN;         // unknown unless a valid baro_altitude is read
        a.velocity = NAN;         // unknown unless a valid velocity is read
        a.heading = NAN;          // unknown unless a valid true_track is read
        a.on_ground = false;
        bool hasLat = false;      // set only by a present AND valid value
        bool hasLon = false;

        while (*tokStart && fieldIdx <= 10) {
            // Next token start — " or number or null or true/false
            while (netIsJsonSpace(*tokStart) || *tokStart == ',') tokStart++;
            if (*tokStart == '\0') break;

            char *tokEnd;
            if (*tokStart == '"') {
                // String value
                tokStart++;
                tokEnd = netFindStringEnd(tokStart);
                if (!tokEnd) break;
                int slen = tokEnd - tokStart;
                if (slen < 0) slen = 0;
                switch (fieldIdx) {
                    case 0: { // icao24 — exactly 6 hex digits, lower case;
                              // anything else → left empty (aircraft kept,
                              // but no path request is made for it)
                        bool valid = (slen == 6);
                        for (int k = 0; valid && k < 6; k++) {
                            if (!isxdigit((unsigned char)tokStart[k])) valid = false;
                        }
                        if (valid) {
                            for (int k = 0; k < 6; k++) {
                                a.icao24[k] = (char)tolower((unsigned char)tokStart[k]);
                            }
                            a.icao24[6] = '\0';
                        } else {
                            a.icao24[0] = '\0';
                        }
                        break;
                    }
                    case 1: { // callsign — trim spaces
                        int j = 0;
                        for (int k = 0; k < slen && j < 9; k++) {
                            if (tokStart[k] != ' ') a.callsign[j++] = tokStart[k];
                        }
                        a.callsign[j] = '\0';
                        if (j == 0) strcpy(a.callsign, "----");
                        break;
                    }
                    case 2: { // country
                        if (slen > 15) slen = 15;
                        strncpy(a.country, tokStart, slen);
                        a.country[slen] = '\0';
                        break;
                    }
                }
                tokStart = tokEnd + 1;
            } else {
                // Number, null, true, false
                tokEnd = strchr(tokStart, ',');
                if (!tokEnd) tokEnd = tokStart + strlen(tokStart);
                int slen = tokEnd - tokStart;
                char valBuf[32];
                if (slen > 30) slen = 30;
                memcpy(valBuf, tokStart, slen);
                valBuf[slen] = '\0';

                float val;
                if (strncmp(valBuf, "null", 4) == 0) {
                    // null — field stays missing
                } else if (strncmp(valBuf, "true", 4) == 0) {
                    if (fieldIdx == 8) a.on_ground = true;
                } else if (strncmp(valBuf, "false", 5) == 0) {
                    if (fieldIdx == 8) a.on_ground = false;
                } else if (netParseNumber(valBuf, val)) {
                    switch (fieldIdx) {
                        case 5:   // longitude
                            if (val >= -180.0f && val <= 180.0f) { a.lon = val; hasLon = true; }
                            break;
                        case 6:   // latitude
                            if (val >= -90.0f && val <= 90.0f) { a.lat = val; hasLat = true; }
                            break;
                        case 7:   // baro altitude, meters (below sea level .. stratosphere)
                            if (val >= -1000.0f && val <= 50000.0f) a.altitude = val;
                            break;
                        case 9:   // ground speed, m/s
                            if (val >= 0.0f && val <= 1500.0f) a.velocity = val;
                            break;
                        case 10:  // true track, degrees clockwise from north
                            if (val >= 0.0f && val <= 360.0f) a.heading = (val >= 360.0f) ? 0.0f : val;
                            break;
                    }
                }
                tokStart = tokEnd;
            }
            fieldIdx++;
        }

        // Keep it only with a real position: lon AND lat both present and
        // valid (a missing one must not become 0.0 → equator / Greenwich)
        if (hasLat && hasLon) {
            if (a.callsign[0] == '\0') strcpy(a.callsign, "----");   // callsign null
            a.on_screen = false;
            a.last_update_ms = millis();  // Timestamp for interpolation
            count++;
        }
    }

    // buf is static — do not free, reuse on next poll

    if (g_aircraftMutex != NULL) {
        if (xSemaphoreTake(g_aircraftMutex, portMAX_DELAY) == pdTRUE) {
            // Save selected aircraft ICAO code
            char selectedIcao[20] = {0};
            if (g_selectedIdx >= 0 && g_selectedIdx < g_aircraftCount) {
                strncpy(selectedIcao, g_aircraft[g_selectedIdx].icao24, 19);
            }

            // Copy new list
            memcpy(g_aircraft, s_tempAircraft, count * sizeof(Aircraft));
            g_aircraftCount = count;
            g_dataValid = true;
            g_lastUpdate_ms = millis();

            // Find old aircraft in new list and update selection
            int newSelectedIdx = -1;
            if (selectedIcao[0] != '\0') {
                for (int i = 0; i < count; i++) {
                    if (strcmp(g_aircraft[i].icao24, selectedIcao) == 0) {
                        newSelectedIdx = i;
                        break;
                    }
                }
            }
            g_selectedIdx = newSelectedIdx;

            xSemaphoreGive(g_aircraftMutex);
        }
    } else {
        // Fallback (if no Mutex)
        char selectedIcao[20] = {0};
        if (g_selectedIdx >= 0 && g_selectedIdx < g_aircraftCount) {
            strncpy(selectedIcao, g_aircraft[g_selectedIdx].icao24, 19);
        }
        memcpy(g_aircraft, s_tempAircraft, count * sizeof(Aircraft));
        g_aircraftCount = count;
        g_dataValid = true;
        g_lastUpdate_ms = millis();
        int newSelectedIdx = -1;
        if (selectedIcao[0] != '\0') {
            for (int i = 0; i < count; i++) {
                if (strcmp(g_aircraft[i].icao24, selectedIcao) == 0) {
                    newSelectedIdx = i;
                    break;
                }
            }
        }
        g_selectedIdx = newSelectedIdx;
    }

    Serial.print("[NET] Manual parser: ");
    Serial.print(count);
    Serial.println(" aircraft received");
    return true;
}

// ══════════════════════════════════════════════════════════════
//  SELECTED AIRCRAFT — flight path (OpenSky /tracks) + route (adsbdb)
// ══════════════════════════════════════════════════════════════

FlightDetail g_flightDetail = {
    "",                 // icao24
    DETAIL_NONE, 0, {}, // trackState, trackCount, track
    DETAIL_NONE, "", "",// routeState, origin, dest
    NAN, NAN, NAN, NAN, // originLat/Lon, destLat/Lon
    0, 0                // requestMs, trackReadyMs
};

// ─── Scheduling state (only touched by the fetch task) ───
static char     s_dtIcao[8] = "";       // aircraft being served (mirror of g_flightDetail.icao24)
static char     s_dtCallsign[10] = "";  // its callsign at selection time ("" = none)
static uint32_t s_dtLastSeenMs = 0;     // last call that saw this aircraft selected
static bool     s_dtTrackPending = false;
static uint32_t s_dtTrackDueMs = 0;
static bool     s_dtTrackRetried = false;
static bool     s_dtRoutePending = false;
static uint32_t s_dtRouteDueMs = 0;
static bool     s_dtRouteRetried = false;
static bool     s_dtRouteNoCallsign = false; // route answered NOT_FOUND only for lack of a callsign
static bool     s_dtTrackBackoff = false;   // 429 on /tracks — path requests only
static uint32_t s_dtTrackBackoffUntil = 0;
static bool     s_dtRouteBackoff = false;   // 429 on route lookup — route requests only
static uint32_t s_dtRouteBackoffUntil = 0;
static bool     s_dtHeapLogged = false;

// Parsed path before it is copied under the mutex (3 KB, static: off the stack)
static TrackPoint s_dtTrack[FLIGHT_PATH_MAX_POINTS];

// Result of one detail request
enum NetDetailResult { NDR_OK, NDR_NOT_FOUND, NDR_ERROR, NDR_RATE_LIMITED, NDR_SKIPPED };

// Copy src (max n chars) into dst[dstSize], always terminated
static void netCopyStr(char *dst, size_t dstSize, const char *src, size_t n) {
    if (n > dstSize - 1) n = dstSize - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

// ══════════════════════════════════════════════════════════════
//  netDetailGet — One HTTPS GET into s_netBuf (sequential, closed after)
//  useOpenSkyAuth: same Authorization as the map request, 401 with OAuth2
//  → new token + one retry. Fills code (HTTP or < 0), body length and the
//  retry hint of a 429. Return: false = no usable body (see code).
//  noinline: TLS objects stay off the caller's stack frame.
// ══════════════════════════════════════════════════════════════
static bool __attribute__((noinline))
netDetailGet(const char *host, const char *path, bool useOpenSkyAuth,
             int &code, size_t &bodyLen, long &retryAfterSec) {
    code = 0;
    bodyLen = 0;
    retryAfterSec = 0;
    const NetAuthMode mode = useOpenSkyAuth ? netAuthMode() : AUTH_ANON;
    if (mode == AUTH_OAUTH2 && !netTokenUsable() && !netFetchToken()) {
        Serial.println("[NET] No OAuth2 token — detail request skipped");
        return false;
    }

    if (!s_dtHeapLogged) {
        Serial.printf("[PATH] Free heap before TLS: %u bytes (internal %u)\n",
                      (unsigned)ESP.getFreeHeap(),
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    }

    WiFiClientSecure client;
    netSetupTls(client, 10000);
    HTTPClient http;
    http.setTimeout(10000);
    http.setConnectTimeout(10000);
    static const char *s_hdrKeys[] = { "X-Rate-Limit-Retry-After-Seconds", "Retry-After" };
    http.collectHeaders(s_hdrKeys, 2);

    for (int attempt = 0; attempt < 2; attempt++) {
        if (!http.begin(client, host, 443, path, true)) {
            Serial.println("[NET] Detail: http.begin FAILED");
            code = -1;
            return false;
        }
        http.useHTTP10(true);   // no chunked encoding (OpenSky then sends no length)
        if (mode == AUTH_OAUTH2) {
            http.setAuthorizationType("Bearer");
            http.setAuthorization(s_token);
        } else if (mode == AUTH_BASIC) {
            http.setAuthorization(OPENSKY_USER, OPENSKY_PASS);
        }
        code = http.GET();
        if (code == 401 && mode == AUTH_OAUTH2 && attempt == 0) {
            http.end();
            client.stop();
            Serial.println("[NET] Detail: 401 — OAuth2 token rejected, requesting a new one");
            if (!netFetchToken()) return false;
            continue;
        }
        break;
    }

    bool ok = false;
    if (code == 429) {
        retryAfterSec = netRetryAfterSec(http);
    } else if (code < 0) {
        Serial.print("[NET] Detail request failed: ");
        Serial.println(http.errorToString(code));
        netLogTlsError(client);
    } else if ((code == 401 || code == 403) && useOpenSkyAuth && mode == AUTH_OAUTH2) {
        // 401 even after renewal, or 403 → invalidate token and pause token requests
        s_tokenValid = false;
        s_tokenRetryWait = true;
        s_tokenRetryAt = millis() + OPENSKY_TOKEN_RETRY_MS;
        Serial.print("[NET] Detail: OAuth2 token refused by the API. Next token request in ");
        Serial.print(OPENSKY_TOKEN_RETRY_MS / 1000);
        Serial.println(" s");
    } else if (code == HTTP_CODE_OK || code == 404) {
        // Read the body (also for 404: adsbdb explains it, size is tiny)
        int contentLen = http.getSize();   // -1 = unknown (OpenSky)
        WiFiClient *stream = http.getStreamPtr();
        const size_t bufSize = NET_BUF_SIZE;
        if (stream && !(contentLen > 0 && (size_t)contentLen > bufSize - 1)) {
            size_t total = 0;
            uint32_t startMs = millis(), lastDataMs = startMs;
            bool timedOut = false;
            while (total < bufSize - 1) {
                if (millis() - startMs >= NET_READ_TOTAL_TIMEOUT_MS) { timedOut = true; break; }
                if (contentLen >= 0 && total >= (size_t)contentLen) break;   // 0 → at once
                int avail = stream->available();
                if (avail < 0) break;
                if (avail == 0) {
                    if (!stream->connected()) {
                        delay(5);
                        if (stream->available() <= 0) break;
                        continue;
                    }
                    if (contentLen <= 0 && total > 0 &&
                        millis() - lastDataMs > NET_READ_IDLE_TIMEOUT_MS) break;
                    delay(1);
                    continue;
                }
                lastDataMs = millis();
                size_t toRead = (size_t)avail;
                if (toRead > bufSize - 1 - total) toRead = bufSize - 1 - total;
                if (contentLen > 0 && total + toRead > (size_t)contentLen) toRead = (size_t)contentLen - total;
                size_t n = stream->readBytes((uint8_t *)(s_netBuf + total), toRead);
                total += n;
                if (n == 0) break;
            }
            s_netBuf[total] = '\0';
            bodyLen = total;
            if (contentLen > 0 && total < (size_t)contentLen) {
                Serial.printf("[NET] Detail: truncated response %u / %d bytes\n",
                              (unsigned)total, contentLen);
            } else {
                ok = true;
                // Length unknown or 0 (OpenSky /tracks) → require a complete JSON
                // object: something read, not stopped by the total timeout or
                // a full buffer, last non-space character '}'. A cut path
                // then counts as NDR_ERROR (retried). 404 bodies are not
                // checked: a 404 is NOT_FOUND whatever its body says.
                if (contentLen <= 0 && code == HTTP_CODE_OK) {
                    size_t end = total;
                    while (end > 0 && netIsJsonSpace(s_netBuf[end - 1])) end--;
                    if (total == 0 || timedOut || total >= bufSize - 1 ||
                        end == 0 || s_netBuf[end - 1] != '}') {
                        Serial.println("[NET] Detail: incomplete response");
                        ok = false;
                    }
                }
            }
        } else {
            Serial.println("[NET] Detail: no stream or response too large");
        }
    }
    http.end();
    client.stop();

    if (!s_dtHeapLogged) {
        s_dtHeapLogged = true;
        Serial.printf("[PATH] Free heap after TLS: %u bytes (internal %u)\n",
                      (unsigned)ESP.getFreeHeap(),
                      (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    }
    return ok;
}

// ─── Path parser ───
// p points inside the "path" array. Reads the next [..] entry:
//   1 = entry with valid lat/lon (out filled), 0 = entry skipped (null
//   position), -1 = no more entries. p is moved past the entry.
static int netNextPathEntry(const char *&p, TrackPoint &out) {
    while (netIsJsonSpace(*p) || *p == ',') p++;
    if (*p != '[') return -1;
    p++;
    const char *end = netFindArrayEnd(p);
    if (!end) return -1;
    float v[4] = { NAN, NAN, NAN, NAN };   // time, lat, lon, baro_alt
    bool has[4] = { false, false, false, false };
    const char *f = p;
    for (int idx = 0; idx < 4 && f < end; idx++) {
        while (f < end && netIsJsonSpace(*f)) f++;
        if (f < end && *f != ',' && strncmp(f, "null", 4) != 0) {
            char *ne;
            float x = strtof(f, &ne);
            if (ne != f && ne <= end && isfinite(x)) { v[idx] = x; has[idx] = true; }
        }
        while (f < end && *f != ',') f++;   // to the next field
        if (f < end) f++;
    }
    p = end + 1;
    if (!has[1] || !has[2] || v[1] < -90.0f || v[1] > 90.0f ||
        v[2] < -180.0f || v[2] > 180.0f) return 0;
    out.lat = v[1];
    out.lon = v[2];
    out.alt_m = (has[3] && v[3] >= -1000.0f && v[3] <= 50000.0f) ? v[3] : NAN;
    return 1;
}

// Parse the /tracks body into s_dtTrack. Paths longer than
// FLIGHT_PATH_MAX_POINTS are thinned at even steps, keeping the first and
// the last point. Return: number of points (0 = no path).
static int netParseTrack(const char *json, int &totalPoints) {
    totalPoints = 0;
    const char *val = netJsonValue(json, "\"path\"");
    if (!val || *val != '[') return 0;
    const char *start = val + 1;

    // Pass 1: count the valid points
    TrackPoint tp;
    const char *p = start;
    int r;
    while ((r = netNextPathEntry(p, tp)) >= 0) {
        if (r == 1) totalPoints++;
    }
    if (totalPoints == 0) return 0;

    // Pass 2: keep point i when it is the next one on the even grid
    const int maxPts = FLIGHT_PATH_MAX_POINTS;
    const int keep = totalPoints < maxPts ? totalPoints : maxPts;
    int out = 0, i = 0;
    p = start;
    while (out < keep && (r = netNextPathEntry(p, tp)) >= 0) {
        if (r != 1) continue;
        // Index of output point `out` in the full list (rounded)
        int want = (keep == 1) ? 0
                 : (int)(((int64_t)out * (totalPoints - 1) + (keep - 1) / 2) / (keep - 1));
        if (i == want) s_dtTrack[out++] = tp;
        i++;
    }
    return out;
}

// ─── Route parser ───
// One airport object: {"iata_code":"SAW","icao_code":"LTFJ","latitude":..,..}
static bool netParseAirport(char *json, const char *quotedKey, char *code, size_t codeSize,
                            float &lat, float &lon) {
    code[0] = '\0';
    lat = NAN;
    lon = NAN;
    const char *v = netJsonValue(json, quotedKey);
    if (!v || *v != '{') return false;
    // Matching '}' (strings skipped; airport objects have no nested objects)
    char *obj = (char *)v;
    char *end = obj + 1;
    bool inStr = false;
    for (; *end; end++) {
        if (inStr) {
            if (*end == '\\') { if (end[1]) end++; }
            else if (*end == '"') inStr = false;
        } else if (*end == '"') inStr = true;
        else if (*end == '}') break;
    }
    if (*end != '}') return false;
    char saved = *end;
    *end = '\0';   // limit the key search to this object
    const char *keys[2] = { "\"iata_code\"", "\"icao_code\"" };
    for (int k = 0; k < 2 && code[0] == '\0'; k++) {
        const char *c = netJsonValue(obj, keys[k]);
        if (c && *c == '"') {
            const char *ce = strchr(c + 1, '"');
            if (ce && ce > c + 1) netCopyStr(code, codeSize, c + 1, (size_t)(ce - c - 1));
        }
    }
    float x;
    const char *la = netJsonValue(obj, "\"latitude\"");
    if (la && netParseNumber(la, x) && x >= -90.0f && x <= 90.0f) lat = x;
    const char *lo = netJsonValue(obj, "\"longitude\"");
    if (lo && netParseNumber(lo, x) && x >= -180.0f && x <= 180.0f) lon = x;
    *end = saved;
    return code[0] != '\0';
}

// Is `icao` still the selected aircraft with the setting on? Call with the
// mutex held.
static bool netDetailStillSelected(const char *icao) {
    return g_settings.flightPath && g_selectedIdx >= 0 && g_selectedIdx < g_aircraftCount &&
           strcmp(g_aircraft[g_selectedIdx].icao24, icao) == 0;
}

// ─── Flight path request ───
static NetDetailResult __attribute__((noinline)) netDetailFetchTrack(const char *icao, int &count) {
    count = 0;
    // Only a valid 6-hex-digit icao24 goes into the URL
    bool icaoOk = strlen(icao) == 6;
    for (int k = 0; icaoOk && k < 6; k++) {
        if (!isxdigit((unsigned char)icao[k])) icaoOk = false;
    }
    if (!icaoOk) {
        Serial.printf("[PATH] Invalid icao24 \"%s\" — no request\n", icao);
        return NDR_NOT_FOUND;
    }
    char path[96];
    snprintf(path, sizeof(path), "%s?icao24=%s&time=0", OPENSKY_TRACKS_PATH, icao);
    int code;
    size_t len;
    long retrySec;
    uint32_t t0 = millis();
    bool body = netDetailGet(OPENSKY_HOST, path, true, code, len, retrySec);
    int total = 0;
    NetDetailResult res;
    if (code == 429) {
        uint32_t ms = FLIGHT_PATH_RETRY_MS;
        if (retrySec > 0) {
            ms = ((unsigned long)retrySec > OPENSKY_BACKOFF_MAX_MS / 1000UL)
                     ? (uint32_t)OPENSKY_BACKOFF_MAX_MS
                     : (uint32_t)retrySec * 1000UL;
        }
        if (ms > OPENSKY_BACKOFF_MAX_MS) ms = OPENSKY_BACKOFF_MAX_MS;
        s_dtTrackBackoffUntil = millis() + ms;
        s_dtTrackBackoff = true;
        Serial.printf("[PATH] HTTP 429 — path requests paused for %lu s (map unaffected)\n",
                      (unsigned long)(ms / 1000UL));
        res = NDR_RATE_LIMITED;
    } else if (code == 404) {
        res = NDR_NOT_FOUND;
    } else if (code == HTTP_CODE_OK && body) {
        count = netParseTrack(s_netBuf, total);
        res = count > 0 ? NDR_OK : NDR_NOT_FOUND;
    } else {
        res = NDR_ERROR;
    }
    Serial.printf("[PATH] %s %d %u bytes %d points %lu ms", icao, code, (unsigned)len,
                  count, (unsigned long)(millis() - t0));
    if (total > count) Serial.printf(" (thinned from %d)", total);
    Serial.println();
    return res;
}

// ─── Route request ───
static NetDetailResult __attribute__((noinline))
netDetailFetchRoute(const char *callsign, char *orig, char *dest,
                    float &oLat, float &oLon, float &dLat, float &dLon) {
    orig[0] = dest[0] = '\0';
    oLat = oLon = dLat = dLon = NAN;
    if (s_dtRouteBackoff) {
        if ((int32_t)(s_dtRouteBackoffUntil - millis()) > 0) {
            return NDR_RATE_LIMITED;
        }
        s_dtRouteBackoff = false;
    }
    char path[64];
    size_t plen = 0;
    path[0] = '\0';
    if (!netFormAppendRaw(path, sizeof(path), plen, ROUTE_LOOKUP_PATH) ||
        !netFormAppendEncoded(path, sizeof(path), plen, callsign)) {
        return NDR_NOT_FOUND;
    }
    int code;
    size_t len;
    long retrySec;
    uint32_t t0 = millis();
    bool body = netDetailGet(ROUTE_LOOKUP_HOST, path, false, code, len, retrySec);
    NetDetailResult res;
    if (code == 429) {
        uint32_t ms = FLIGHT_PATH_RETRY_MS;
        if (retrySec > 0) {
            ms = ((unsigned long)retrySec > OPENSKY_BACKOFF_MAX_MS / 1000UL)
                     ? (uint32_t)OPENSKY_BACKOFF_MAX_MS
                     : (uint32_t)retrySec * 1000UL;
        }
        if (ms > OPENSKY_BACKOFF_MAX_MS) ms = OPENSKY_BACKOFF_MAX_MS;
        s_dtRouteBackoffUntil = millis() + ms;
        s_dtRouteBackoff = true;
        Serial.printf("[ROUTE] HTTP 429 — route requests paused for %lu s\n",
                      (unsigned long)(ms / 1000UL));
        res = NDR_RATE_LIMITED;
    } else if (code == 404) {
        res = NDR_NOT_FOUND;
    } else if (code == HTTP_CODE_OK && body) {
        // Search only inside "flightroute"
        char *fr = strstr(s_netBuf, "\"flightroute\"");
        bool o = fr && netParseAirport(fr, "\"origin\"", orig, 5, oLat, oLon);
        bool d = fr && netParseAirport(fr, "\"destination\"", dest, 5, dLat, dLon);
        res = (o || d) ? NDR_OK : NDR_NOT_FOUND;
    } else {
        res = NDR_ERROR;
    }
    Serial.printf("[ROUTE] %s %d %s>%s %lu ms\n", callsign, code,
                  orig[0] ? orig : "?", dest[0] ? dest : "?",
                  (unsigned long)(millis() - t0));
    return res;
}

// Great-circle distance (km), haversine
static float netDistKm(float lat1, float lon1, float lat2, float lon2) {
    const float k = 0.017453292f;
    float dLat = (lat2 - lat1) * k, dLon = (lon2 - lon1) * k;
    float s1 = sinf(dLat * 0.5f), s2 = sinf(dLon * 0.5f);
    float h = s1 * s1 + cosf(lat1 * k) * cosf(lat2 * k) * s2 * s2;
    if (h > 1.0f) h = 1.0f;
    return 2.0f * 6371.0f * asinf(sqrtf(h));
}

// Is an aircraft at (lat, lon) plausibly on the origin → dest route?
// (ROUTE_MAX_DETOUR / ROUTE_DETOUR_SLACK_KM in flight_config.h.) Unknown
// coordinates → nothing to check → plausible.
static bool netRoutePlausible(float lat, float lon, float oLat, float oLon,
                              float dLat, float dLon, float &ratio) {
    ratio = 0.0f;
    if (!isfinite(lat) || !isfinite(lon) || !isfinite(oLat) || !isfinite(oLon) ||
        !isfinite(dLat) || !isfinite(dLon)) {
        return true;
    }
    float od = netDistKm(oLat, oLon, dLat, dLon);
    float via = netDistKm(lat, lon, oLat, oLon) + netDistKm(lat, lon, dLat, dLon);
    ratio = (od > 1.0f) ? via / od : 0.0f;
    return via <= ROUTE_MAX_DETOUR * od + ROUTE_DETOUR_SLACK_KM;
}

static uint8_t netDetailState(NetDetailResult r) {
    switch (r) {
        case NDR_OK:        return DETAIL_OK;
        case NDR_NOT_FOUND: return DETAIL_NOT_FOUND;
        default:            return DETAIL_ERROR;
    }
}

// ══════════════════════════════════════════════════════════════
//  netServiceFlightDetail — Path + route of the selected aircraft
//  Called by the fetch task every loop turn (after the map request).
//  Sends at most ONE request per call: path first, then route on a later
//  call. Results are written under g_aircraftMutex only if the same
//  aircraft is still selected.
// ══════════════════════════════════════════════════════════════
void netServiceFlightDetail() {
    if (g_aircraftMutex == NULL) return;

    // ─── 1. Read the selection ───
    char icao[8] = "";
    char callsign[10] = "";
    if (xSemaphoreTake(g_aircraftMutex, portMAX_DELAY) != pdTRUE) return;
    if (g_settings.flightPath && g_selectedIdx >= 0 && g_selectedIdx < g_aircraftCount) {
        const Aircraft &a = g_aircraft[g_selectedIdx];
        netCopyStr(icao, sizeof(icao), a.icao24, strlen(a.icao24));
        if (strcmp(a.callsign, "----") != 0) {
            netCopyStr(callsign, sizeof(callsign), a.callsign, strlen(a.callsign));
        }
    }
    xSemaphoreGive(g_aircraftMutex);

    // Path / route back-off expiry is checked even with nothing selected, so a
    // stale flag never outlives its deadline (millis() wrap-around)
    if (s_dtTrackBackoff && (int32_t)(s_dtTrackBackoffUntil - millis()) <= 0) {
        s_dtTrackBackoff = false;
    }
    if (s_dtRouteBackoff && (int32_t)(s_dtRouteBackoffUntil - millis()) <= 0) {
        s_dtRouteBackoff = false;
    }
    if (icao[0] == '\0') return;

    uint32_t now = millis();

    // ─── 2. New aircraft, or the same one again after a long pause ───
    // Re-selected within FLIGHT_PATH_REUSE_MS → keep the data and schedule.
    bool fresh = strcmp(icao, s_dtIcao) != 0 ||
                 (uint32_t)(now - s_dtLastSeenMs) > FLIGHT_PATH_REUSE_MS;
    s_dtLastSeenMs = now;
    if (fresh) {
        netCopyStr(s_dtIcao, sizeof(s_dtIcao), icao, strlen(icao));
        netCopyStr(s_dtCallsign, sizeof(s_dtCallsign), callsign, strlen(callsign));
        const bool routeOn = ROUTE_LOOKUP_HOST[0] != '\0';
        if (xSemaphoreTake(g_aircraftMutex, portMAX_DELAY) == pdTRUE) {
            FlightDetail &fd = g_flightDetail;
            netCopyStr(fd.icao24, sizeof(fd.icao24), icao, strlen(icao));
            // Path/route back-off (429) running → show an error instead of an
            // endless "loading"; the request stays pending and its result
            // replaces this state once the back-off is over
            fd.trackState = s_dtTrackBackoff ? DETAIL_ERROR : DETAIL_LOADING;
            fd.trackCount = 0;
            fd.routeState = routeOn ? (s_dtRouteBackoff ? DETAIL_ERROR : DETAIL_LOADING) : DETAIL_NONE;
            fd.origin[0] = fd.dest[0] = '\0';
            fd.originLat = fd.originLon = fd.destLat = fd.destLon = NAN;
            fd.requestMs = now;
            fd.trackReadyMs = 0;
            xSemaphoreGive(g_aircraftMutex);
        }
        s_dtTrackPending = true;
        s_dtTrackDueMs = now;
        s_dtTrackRetried = false;
        s_dtRoutePending = routeOn;
        s_dtRouteDueMs = now;
        s_dtRouteRetried = false;
        s_dtRouteNoCallsign = false;
    } else if (s_dtCallsign[0] == '\0' && callsign[0] != '\0') {
        // Callsign was missing at selection time but has arrived now: take
        // it, and ask for the route if it was not asked yet or was answered
        // "not found" only for lack of a callsign (once: s_dtCallsign is set)
        netCopyStr(s_dtCallsign, sizeof(s_dtCallsign), callsign, strlen(callsign));
        const bool routeOn = ROUTE_LOOKUP_HOST[0] != '\0';
        if (routeOn && (s_dtRoutePending || s_dtRouteNoCallsign)) {
            Serial.printf("[ROUTE] %s: callsign %s arrived — route requested\n",
                          icao, s_dtCallsign);
            s_dtRouteNoCallsign = false;
            s_dtRoutePending = true;
            s_dtRouteDueMs = now;
            s_dtRouteRetried = false;
            if (xSemaphoreTake(g_aircraftMutex, portMAX_DELAY) == pdTRUE) {
                if (strcmp(g_flightDetail.icao24, icao) == 0) {
                    g_flightDetail.routeState = s_dtRouteBackoff ? DETAIL_ERROR : DETAIL_LOADING;
                }
                xSemaphoreGive(g_aircraftMutex);
            }
        }
    }

    // ─── 3. Flight path (first, and on its refresh / retry schedule) ───
    if (s_dtTrackPending && !s_dtTrackBackoff && (int32_t)(now - s_dtTrackDueMs) >= 0) {
        if (!netTlsReady() || !ensureBuffers()) return;   // no request sent, try again later
        int count = 0;
        NetDetailResult r = netDetailFetchTrack(icao, count);
        bool stored = false, refreshKept = false;
        if (xSemaphoreTake(g_aircraftMutex, portMAX_DELAY) == pdTRUE) {
            FlightDetail &fd = g_flightDetail;
            if (netDetailStillSelected(icao) && strcmp(fd.icao24, icao) == 0) {
                stored = true;
                if (r == NDR_OK) {
                    memcpy(fd.track, s_dtTrack, (size_t)count * sizeof(TrackPoint));
                    fd.trackCount = (uint16_t)count;
                    if (fd.trackState != DETAIL_OK || fd.trackReadyMs == 0) {
                        fd.trackReadyMs = millis();   // first path only (pathms)
                    }
                    fd.trackState = DETAIL_OK;
                } else if (fd.trackState == DETAIL_OK) {
                    refreshKept = true;   // refresh failed: keep showing the old path
                } else {
                    fd.trackState = netDetailState(r);
                }
            }
            xSemaphoreGive(g_aircraftMutex);
        }
        s_dtLastSeenMs = millis();   // the request may have taken a while
        if (!stored) {
            Serial.println("[PATH] Selection changed — result discarded");
            return;   // next call sees the new selection
        }
        if (refreshKept) Serial.println("[PATH] Refresh failed — keeping the previous path");
        if (r == NDR_OK || r == NDR_NOT_FOUND) {
            s_dtTrackRetried = false;
            s_dtTrackDueMs = millis() + FLIGHT_PATH_REFRESH_MS;
        } else if (!s_dtTrackRetried) {
            s_dtTrackRetried = true;
            s_dtTrackDueMs = millis() + FLIGHT_PATH_RETRY_MS;   // 429: also waits for the back-off
        } else {
            s_dtTrackPending = false;   // second failure → stop until reselected
        }
        return;   // route on a later call
    }

    // ─── 4. Route (once per selection, one retry after an error) ───
    if (s_dtRoutePending && (s_dtCallsign[0] == '\0' || !s_dtRouteBackoff) &&
        (int32_t)(now - s_dtRouteDueMs) >= 0) {
        NetDetailResult r;
        char orig[5], dest[5];
        float oLat, oLon, dLat, dLon;
        const bool noCallsign = s_dtCallsign[0] == '\0';
        if (noCallsign) {
            r = NDR_NOT_FOUND;   // no callsign → nothing to ask
            orig[0] = dest[0] = '\0';
            oLat = oLon = dLat = dLon = NAN;
        } else {
            if (!netTlsReady() || !ensureBuffers()) return;
            r = netDetailFetchRoute(s_dtCallsign, orig, dest, oLat, oLon, dLat, dLon);
        }
        bool stored = false, implausible = false;
        float ratio = 0.0f;
        if (xSemaphoreTake(g_aircraftMutex, portMAX_DELAY) == pdTRUE) {
            FlightDetail &fd = g_flightDetail;
            if (netDetailStillSelected(icao) && strcmp(fd.icao24, icao) == 0) {
                stored = true;
                // Stale database entry? Check against the reported position.
                const Aircraft &a = g_aircraft[g_selectedIdx];
                if (r == NDR_OK &&
                    !netRoutePlausible(a.lat, a.lon, oLat, oLon, dLat, dLon, ratio)) {
                    implausible = true;
                    r = NDR_NOT_FOUND;   // shown as "no route": the country stays
                    orig[0] = dest[0] = '\0';
                    oLat = oLon = dLat = dLon = NAN;
                }
                fd.routeState = netDetailState(r);
                memcpy(fd.origin, orig, sizeof(fd.origin));
                memcpy(fd.dest, dest, sizeof(fd.dest));
                fd.originLat = oLat;
                fd.originLon = oLon;
                fd.destLat = dLat;
                fd.destLon = dLon;
            }
            xSemaphoreGive(g_aircraftMutex);
        }
        if (!stored) {
            Serial.println("[ROUTE] Selection changed — result discarded");
            return;
        }
        s_dtRouteNoCallsign = noCallsign;
        if (implausible) {
            Serial.printf("[ROUTE] %s: aircraft is far off this route (detour x%.1f) — "
                          "hidden\n", s_dtCallsign, ratio);
        }
        if ((r == NDR_ERROR || r == NDR_RATE_LIMITED) && !s_dtRouteRetried) {
            s_dtRouteRetried = true;
            s_dtRouteDueMs = millis() + FLIGHT_PATH_RETRY_MS;   // 429: also waits for the back-off
        } else {
            s_dtRoutePending = false;
        }
    }
    s_dtLastSeenMs = millis();   // requests above may have taken a while
}
