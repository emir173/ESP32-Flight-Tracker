// ============================================================
//  ESP32 FLIGHT TRACKER V1.2 — Test hooks (TEST_HOOKS = 1)
//
//  Serial commands for automatic on-device tests (tools/device_test.py).
//  One command per line:
//    P <A|B|C|D|S> <ms>   virtual press of a button (S = joystick switch)
//                         for <ms> ms — goes through the same 5 ms sampler
//                         and debounce as a real press
//    J <dx> <dy> <ms>     virtual joystick deflection, dx/dy in -1..1
//                         (dx +1 = east, dy +1 = north) for <ms> ms
//    V <lat> <lon> <zoom> set the view directly (and save it)
//    Q                    print the state:  [STATE] key=value ...
//    R                    reset the counters
//    G                    screenshot of the next frame:
//                         [SHOT] <w> <h> <bytes>, [D] <base64> lines,
//                         [SHOTEND] <crc32 hex>  (raw sprite buffer)
//  Reports printed by the firmware:
//    [LAT] <btn> press: applied +<ms> ms, on screen +<ms> ms | zoom ...
//      — time from the start of a virtual press to the moment loop()
//        acted on it, and to the end of the next frame pushed to the TFT.
//
//  With TEST_HOOKS = 0 this file compiles to nothing.
// ============================================================

#include "flight_internal.h"

#if TEST_HOOKS

// Inputs: index 0..4 = buttons A, B, C, D, joystick switch; 5 = joystick
static const char    kNames[6] = { 'A', 'B', 'C', 'D', 'S', 'J' };
static const uint8_t kPins[5]  = { BTN_A, BTN_B, BTN_C, BTN_D, JOY_SW };

// Virtual press windows (written by loop(), read by the button sampler task)
static volatile uint32_t s_holdStart[5];
static volatile uint32_t s_holdLen[5];      // 0 = not pressed

// Virtual joystick
static volatile uint32_t s_joyStart = 0, s_joyLen = 0;
static volatile int      s_joyDx = 0, s_joyDy = 0;

// Latency measurement, one slot per input
struct LatSlot {
    bool     active;
    uint32_t t0;        // virtual input started
    uint32_t applied;   // loop() acted on it (0 = not yet)
    uint32_t pressMs;
};
static LatSlot s_lat[6];

// Counters (since boot or last R)
static uint32_t s_events[6];
static uint32_t s_frames = 0, s_maxRenderUs = 0;
static uint64_t s_sumRenderUs = 0;
static uint32_t s_loopPrev = 0, s_maxLoopGap = 0;

static bool s_shotPending = false;

static int inputIndex(char c) {
    for (int i = 0; i < 6; i++) if (kNames[i] == c) return i;
    return -1;
}

// ─── Hooks called from the firmware ───

bool testButtonHeld(uint8_t pin, uint32_t now) {
    for (int i = 0; i < 5; i++) {
        if (kPins[i] == pin) {
            uint32_t len = s_holdLen[i];
            return len != 0 && (uint32_t)(now - s_holdStart[i]) < len;
        }
    }
    return false;
}

void testJoyOverride(int &rawX, int &rawY) {
    uint32_t len = s_joyLen;
    if (len == 0 || (uint32_t)(millis() - s_joyStart) >= len) return;
    // Well past the dead zone (500), well inside the ADC range
    const int cx = (g_joyCenterX >= 0) ? g_joyCenterX : 2048;
    const int cy = (g_joyCenterY >= 0) ? g_joyCenterY : 2048;
    rawX = cx + s_joyDx * 1500;
    rawY = cy - s_joyDy * 1500;   // up (north) reads lower
}

void testOnInput(char what) {
    int i = inputIndex(what);
    if (i < 0) return;
    s_events[i]++;
    if (s_lat[i].active && s_lat[i].applied == 0) {
        s_lat[i].applied = millis();
        if (s_lat[i].applied == 0) s_lat[i].applied = 1;
    }
}

// ─── Screenshot: raw sprite buffer as base64 lines + CRC32 ───

static uint32_t crc32Update(uint32_t crc, const uint8_t *p, size_t n) {
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static void base64Line(const uint8_t *p, size_t n, char *out) {
    static const char T[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t)p[i] << 16;
        if (i + 1 < n) v |= (uint32_t)p[i + 1] << 8;
        if (i + 2 < n) v |= p[i + 2];
        out[o++] = T[(v >> 18) & 63];
        out[o++] = T[(v >> 12) & 63];
        out[o++] = (i + 1 < n) ? T[(v >> 6) & 63] : '=';
        out[o++] = (i + 2 < n) ? T[v & 63] : '=';
    }
    out[o] = '\0';
}

static void dumpScreenshot() {
    const uint8_t *fb = (const uint8_t *)spr.getPointer();
    const size_t bytes = (size_t)SCR_W * SCR_H * 2;
    if (!fb) {
        Serial.println("[SHOT] ERROR no sprite buffer");
        return;
    }
    Serial.printf("[SHOT] %d %d %u\n", SCR_W, SCR_H, (unsigned)bytes);
    const size_t CHUNK = 96;              // → 128 base64 chars per line
    char line[4 + 128 + 2];
    uint32_t crc = 0;
    for (size_t off = 0; off < bytes; off += CHUNK) {
        size_t n = (bytes - off < CHUNK) ? bytes - off : CHUNK;
        memcpy(line, "[D] ", 4);
        base64Line(fb + off, n, line + 4);
        Serial.println(line);
        crc = crc32Update(crc, fb + off, n);
    }
    Serial.printf("[SHOTEND] %08lx\n", (unsigned long)crc);
}

void testOnFrameDone(uint32_t renderUs) {
    s_frames++;
    s_sumRenderUs += renderUs;
    if (renderUs > s_maxRenderUs) s_maxRenderUs = renderUs;

    uint32_t now = millis();
    for (int i = 0; i < 6; i++) {
        LatSlot &L = s_lat[i];
        if (!L.active || L.applied == 0) continue;
        Serial.printf("[LAT] %c %lu ms press: applied +%lu ms, on screen +%lu ms | zoom %d lat %.3f lon %.3f sel %d\n",
                      kNames[i], (unsigned long)L.pressMs,
                      (unsigned long)(L.applied - L.t0), (unsigned long)(now - L.t0),
                      g_view.zoom, g_view.center_lat, g_view.center_lon, g_selectedIdx);
        L.active = false;
    }

    if (s_shotPending) {
        s_shotPending = false;
        dumpScreenshot();
        s_loopPrev = millis();   // the dump itself is not a loop stall
    }
}

// ─── Commands ───

static void startLat(int i, uint32_t now, uint32_t ms) {
    s_lat[i].active = true;
    s_lat[i].t0 = now;
    s_lat[i].applied = 0;
    s_lat[i].pressMs = ms;
}

static void printState() {
    int onScreen = 0, count = 0;
    if (g_aircraftMutex) xSemaphoreTake(g_aircraftMutex, portMAX_DELAY);
    count = g_aircraftCount;
    for (int i = 0; i < g_aircraftCount; i++) if (g_aircraft[i].on_screen) onScreen++;
    int sel = g_selectedIdx;
    // Flight path / route of the selection (only if the details belong to it)
    int pathOn = g_settings.flightPath ? 1 : 0;
    int trkPts = 0, trkSt = 0, routeSt = 0;
    unsigned long pathMs = 0;
    if (sel >= 0 && sel < g_aircraftCount && g_aircraft[sel].icao24[0] != '\0' &&
        strncmp(g_flightDetail.icao24, g_aircraft[sel].icao24, sizeof(g_aircraft[sel].icao24)) == 0) {
        trkPts  = g_flightDetail.trackCount;
        trkSt   = g_flightDetail.trackState;
        routeSt = g_flightDetail.routeState;
        if (g_flightDetail.trackState == DETAIL_OK)
            pathMs = (unsigned long)(g_flightDetail.trackReadyMs - g_flightDetail.requestMs);
    }
    int pathSeg = g_flightPathSegs;
    if (g_aircraftMutex) xSemaphoreGive(g_aircraftMutex);

    Serial.printf("[STATE] ms=%lu lat=%.4f lon=%.4f zoom=%d sel=%d aircraft=%d onscreen=%d "
                  "evA=%lu evB=%lu evC=%lu evD=%lu evS=%lu evJ=%lu frames=%lu avgRenderUs=%lu "
                  "maxRenderUs=%lu maxLoopGapMs=%lu sound=%d menu=%d night=%u scale=%u ground=%d "
                  "heap=%u psram=%u"
                  " path=%d trkpts=%d trkst=%d route=%d pathms=%lu pathseg=%d"
                  " mapus=%lu mapmaxus=%lu\n",
                  (unsigned long)millis(), g_view.center_lat, g_view.center_lon, g_view.zoom,
                  sel, count, onScreen,
                  (unsigned long)s_events[0], (unsigned long)s_events[1], (unsigned long)s_events[2],
                  (unsigned long)s_events[3], (unsigned long)s_events[4], (unsigned long)s_events[5],
                  (unsigned long)s_frames,
                  (unsigned long)(s_frames ? s_sumRenderUs / s_frames : 0),
                  (unsigned long)s_maxRenderUs, (unsigned long)s_maxLoopGap,
                  g_soundEnabled ? 1 : 0, settingsIsOpen() ? 1 : 0,
                  (unsigned)g_settings.nightShade, (unsigned)g_settings.scaleBar,
                  g_settings.hideGround ? 1 : 0,
                  (unsigned)ESP.getFreeHeap(), (unsigned)ESP.getFreePsram(),
                  pathOn, trkPts, trkSt, routeSt, pathMs, pathSeg,
                  (unsigned long)g_mapFullUs, (unsigned long)g_mapFullMaxUs);
}

static void handleCommand(char *cmd) {
    uint32_t now = millis();
    char *save = nullptr;
    char *op = strtok_r(cmd, " ", &save);
    if (!op) return;

    if (op[0] == 'P' && op[1] == '\0') {
        char *b = strtok_r(nullptr, " ", &save);
        char *m = strtok_r(nullptr, " ", &save);
        int i = (b && b[1] == '\0') ? inputIndex(b[0]) : -1;
        long ms = m ? strtol(m, nullptr, 10) : 0;
        if (i < 0 || i > 4 || ms <= 0 || ms > 10000) {
            Serial.println("[TEST] ERROR usage: P <A|B|C|D|S> <ms>");
            return;
        }
        startLat(i, now, (uint32_t)ms);
        s_holdLen[i] = 0;                 // window is written start-first
        s_holdStart[i] = now;
        s_holdLen[i] = (uint32_t)ms;
        Serial.printf("[TEST] ok P %c %ld\n", kNames[i], ms);
    } else if (op[0] == 'J' && op[1] == '\0') {
        char *x = strtok_r(nullptr, " ", &save);
        char *y = strtok_r(nullptr, " ", &save);
        char *m = strtok_r(nullptr, " ", &save);
        long dx = x ? strtol(x, nullptr, 10) : 0, dy = y ? strtol(y, nullptr, 10) : 0;
        long ms = m ? strtol(m, nullptr, 10) : 0;
        if (dx < -1 || dx > 1 || dy < -1 || dy > 1 || ms <= 0 || ms > 30000) {
            Serial.println("[TEST] ERROR usage: J <-1..1> <-1..1> <ms>");
            return;
        }
        startLat(5, now, (uint32_t)ms);
        s_joyLen = 0;
        s_joyDx = (int)dx;
        s_joyDy = (int)dy;
        s_joyStart = now;
        s_joyLen = (uint32_t)ms;
        Serial.printf("[TEST] ok J %ld %ld %ld\n", dx, dy, ms);
    } else if (op[0] == 'V' && op[1] == '\0') {
        char *a = strtok_r(nullptr, " ", &save);
        char *o = strtok_r(nullptr, " ", &save);
        char *z = strtok_r(nullptr, " ", &save);
        if (!a || !o || !z) {
            Serial.println("[TEST] ERROR usage: V <lat> <lon> <zoom>");
            return;
        }
        float lat = strtof(a, nullptr), lon = strtof(o, nullptr);
        long zoom = strtol(z, nullptr, 10);
        if (!(lat >= -85.0f && lat <= 85.0f) || !(lon >= -180.0f && lon <= 180.0f) ||
            zoom < 1 || zoom > 10) {
            Serial.println("[TEST] ERROR V out of range (lat -85..85, lon -180..180, zoom 1..10)");
            return;
        }
        g_view.center_lat = lat;
        g_view.center_lon = lon;
        g_view.zoom = (int)zoom;
        ctrlSaveView();
        Serial.printf("[TEST] ok V %.4f %.4f %ld\n", lat, lon, zoom);
    } else if (op[0] == 'Q' && op[1] == '\0') {
        printState();
    } else if (op[0] == 'R' && op[1] == '\0') {
        memset(s_events, 0, sizeof(s_events));
        s_frames = 0; s_sumRenderUs = 0; s_maxRenderUs = 0;
        s_maxLoopGap = 0; s_loopPrev = millis();
        Serial.println("[TEST] ok R");
    } else if (op[0] == 'G' && op[1] == '\0') {
        s_shotPending = true;
        Serial.println("[TEST] ok G");
    } else {
        Serial.printf("[TEST] ERROR unknown command '%s'\n", op);
    }
}

void testPoll() {
    // Loop-to-loop gap (time loop() could not react to anything)
    uint32_t now = millis();
    if (s_loopPrev != 0) {
        uint32_t gap = now - s_loopPrev;
        if (gap > s_maxLoopGap) s_maxLoopGap = gap;
    }
    s_loopPrev = now;

    static char buf[64];
    static size_t len = 0;
    while (Serial.available() > 0) {
        int c = Serial.read();
        if (c < 0) break;
        if (c == '\r') continue;
        if (c == '\n') {
            buf[len] = '\0';
            if (len > 0) handleCommand(buf);
            len = 0;
        } else if (len < sizeof(buf) - 1) {
            buf[len++] = (char)c;
        }
    }
}

#endif  // TEST_HOOKS
