// ============================================================
//  ESP32 FLIGHT TRACKER V1.2 — UI Render (TFT + OLED)
//
//  TFT 160x128:
//    - Map background + grid + continents
//    - Aircraft dots (arrow shaped pointing to heading)
//    - Status bar (FLIGHT TRACKER + connection + aircraft count)
//    - Selected aircraft highlight + info box
//    - Selected aircraft's flight path + route airports (under all aircraft)
//
//  OLED 128x64 (general status, also while an aircraft is selected —
//  the TFT info box shows the selected aircraft's details):
//    - Time (NTP) + WiFi badge
//    - Aircraft count ("(stale)" when the data is too old)
//    - Zoom level, map center, seconds since last update
// ============================================================

#include "flight_internal.h"
#include "flight_plane_frames.h"
#include "flight_plane_frames_small.h"

// ─── Aircraft sprite system (Pre-rendered via Python) ───
// NO rotation artifacts — every direction is sharp pixel-art.
// Two sets from the same silhouette (generate_airplane.py):
//   large 15x15 (PLANE_FRAMES_* in flight_plane_frames.h)       zoom > PLANE_SMALL_MAX_ZOOM
//   small 11x11 (PLANE_SMALL_* in flight_plane_frames_small.h)  zoom <= PLANE_SMALL_MAX_ZOOM
static const int PLANE_BIG_SIZE = 15;
static_assert(sizeof(PLANE_FRAMES_ALPHA[0]) == PLANE_BIG_SIZE * PLANE_BIG_SIZE,
              "flight_plane_frames.h: unexpected sprite size");
static_assert(sizeof(PLANE_SMALL_ALPHA[0]) == PLANE_SMALL_SIZE * PLANE_SMALL_SIZE &&
              PLANE_SMALL_SIZE % 2 == 1 && PLANE_SMALL_SIZE < PLANE_BIG_SIZE,
              "flight_plane_frames_small.h: unexpected sprite size");

// True when the current zoom uses the small sprite set
static bool planeSmall() {
    return g_view.zoom <= PLANE_SMALL_MAX_ZOOM;
}

// Half sprite size (7 large, 5 small): an aircraft whose center is up to
// this many pixels outside the screen still has visible pixels, so it is
// drawn (clipped).
static int planeHalf() {
    return (planeSmall() ? PLANE_SMALL_SIZE : PLANE_BIG_SIZE) / 2;
}

// Selection ring radius: just outside the wingtips (9 large, 7 small)
static int selRingRadius() {
    return planeHalf() + 2;
}

// Data older than this is hidden (OpenSky unreachable / stale list).
// Must stay longer than the slowest normal refresh: in anonymous mode a new
// list arrives only every OPENSKY_ANON_POLL_MS (+ up to one POLL_INTERVAL_MS
// of task jitter), so allow that plus a margin before hiding aircraft.
static const uint32_t STALE_DATA_MS =
    (uint32_t)OPENSKY_ANON_POLL_MS + 3UL * (uint32_t)POLL_INTERVAL_MS;  // 21 min

// Status bar height: aircraft whose center is under it are hidden by the bar,
// so they are not marked selectable.
static const int STATUS_BAR_H = 13;

// ─── Render state ───
static bool s_oledReady = false;
static bool s_oledAsleep = false;  // set by renderOLEDOff(), cleared on next summary

// Snapshot of the shared data state, copied under g_aircraftMutex.
struct DataSnapshot {
    int      count;
    bool     valid;
    bool     stale;
    uint32_t ageSec;   // only meaningful when valid
};

// Copy count/valid/lastUpdate under the mutex, then take millis() AFTER the
// copy so the age can't underflow; the signed check also guards against a
// timestamp that is somehow newer than now.
static DataSnapshot takeDataSnapshot() {
    DataSnapshot s;
    if (g_aircraftMutex != NULL) xSemaphoreTake(g_aircraftMutex, portMAX_DELAY);
    s.count = g_aircraftCount;
    s.valid = g_dataValid;
    uint32_t lastUpd = g_lastUpdate_ms;
    if (g_aircraftMutex != NULL) xSemaphoreGive(g_aircraftMutex);

    uint32_t now = millis();
    uint32_t ageMs = ((int32_t)(now - lastUpd) >= 0) ? (now - lastUpd) : 0;
    s.ageSec = ageMs / 1000;
    s.stale  = s.valid && ageMs > STALE_DATA_MS;
    return s;
}

// Wrap any finite angle into [0, 360). Bounded time (no while-loops).
static float wrapDeg360(float deg) {
    float d = fmodf(deg, 360.0f);
    if (d < 0.0f) d += 360.0f;
    if (d >= 360.0f) d = 0.0f;   // float rounding guard (e.g. -1e-8 + 360)
    return d;
}

// Rounded heading in 0..359 (360 folds to 0). Caller checks isfinite().
static int roundedHeading(float heading) {
    int deg = (int)lroundf(wrapDeg360(heading));
    return (deg >= 360) ? 0 : deg;
}

// ══════════════════════════════════════════════════════════════
//  interpolateAircraft — Extrapolate aircraft's current position
//  from heading+speed. OpenSky data arrives every POLL_INTERVAL_MS
//  (account) or OPENSKY_ANON_POLL_MS (anonymous), but we calculate where
//  the aircraft is heading on every render frame and slide it on screen
//  to give a "live" movement feel.
//
//  Unknown track (heading NaN) or a corrupt position → no extrapolation,
//  the reported position is used as-is.
//
//  Logic:
//    delta_t = now - last_update (seconds, capped at STALE_DATA_MS —
//              after that the data is hidden anyway)
//    distance = velocity * delta_t (meters)
//    Earth radius 6371000m, 1 degree ~111km
//    lat_offset = distance * cos(heading) / 111000
//    lon_offset = distance * sin(heading) / (111000 * cos(lat))
//    interp_lat = lat + lat_offset
//    interp_lon = lon + lon_offset
// ══════════════════════════════════════════════════════════════
static void interpolateAircraft(Aircraft &a) {
    // On ground, very slow, unknown track or non-finite input — don't
    // interpolate. (!(v >= 1) also catches a NaN velocity.)
    if (a.on_ground || !(a.velocity >= 1.0f) || !isfinite(a.velocity) ||
        !isfinite(a.heading) || !isfinite(a.lat) || !isfinite(a.lon)) {
        a.interp_lat = a.lat;   // non-finite → latLonToScreen puts it off-screen
        a.interp_lon = a.lon;
        return;
    }

    uint32_t now = millis();
    int32_t ageMs = (int32_t)(now - a.last_update_ms);
    if (ageMs < 0) ageMs = 0;
    float deltaSec = ageMs / 1000.0f;
    // Keep moving until the data is hidden as stale (anonymous mode polls
    // only every ~15 min, a fixed 10 min cap would freeze the planes).
    const float maxDeltaSec = STALE_DATA_MS / 1000.0f;
    if (deltaSec > maxDeltaSec) deltaSec = maxDeltaSec;

    // Movement over earth — meters → degrees
    float distance = a.velocity * deltaSec;  // meters
    float headingRad = a.heading * PI / 180.0f;

    // North axis: heading 0 = north, 90 = east
    // lat delta: cos(heading) * distance
    // lon delta: sin(heading) * distance
    float latDegPerM = 1.0f / 111000.0f;  // 1 degree latitude ~111km
    // cos(lat) → 0 near the poles; clamp so lon offset stays finite
    float cosLat = cosf(a.lat * PI / 180.0f);
    if (cosLat < 0.01f) cosLat = 0.01f;
    float lonDegPerM = 1.0f / (111000.0f * cosLat);

    a.interp_lat = a.lat + cosf(headingRad) * distance * latDegPerM;
    a.interp_lon = a.lon + sinf(headingRad) * distance * lonDegPerM;

    // Boundary check (an absurd velocity could still overflow to Inf/NaN;
    // that ends up off-screen in latLonToScreen, never in a loop)
    if (a.interp_lat > 90) a.interp_lat = 90;
    if (a.interp_lat < -90) a.interp_lat = -90;
    // Wrap longitude into [-180, 180) with fmodf — bounded for any value
    float lonW = fmodf(a.interp_lon + 180.0f, 360.0f);
    if (lonW < 0.0f) lonW += 360.0f;
    a.interp_lon = lonW - 180.0f;
}

// ══════════════════════════════════════════════════════════════
//  renderSetup — Probe + init OLED (Wire.begin() already done in setup())
// ══════════════════════════════════════════════════════════════
void renderSetup() {
    // Text that runs past the right edge is clipped, never wrapped to the left
    spr.setTextWrap(false, false);

    // Probe the OLED first: without it, every OLED refresh would only
    // produce I2C errors.
    Wire.beginTransmission(OLED_I2C_ADDR);
    uint8_t err = Wire.endTransmission();
    if (err != 0) {
        Serial.printf("[SETUP] OLED not found at 0x%02X (I2C error %u) — OLED disabled\n",
                      (unsigned)OLED_I2C_ADDR, (unsigned)err);
        return;
    }

    oled.setI2CAddress(OLED_I2C_ADDR << 1);  // U8g2 expects the 8-bit address
    oled.begin();
    oled.setPowerSave(0);                    // once here, not on every refresh
    s_oledAsleep = false;
    renderMarkOLEDReady();
    Serial.printf("[SETUP] OLED found at 0x%02X\n", (unsigned)OLED_I2C_ADDR);
}

// ══════════════════════════════════════════════════════════════
//  renderDrawStatusBar — Top status bar
//  Center: ▶ FLIGHT TRACKER  Right: polling indicator (blinks while updating)
//  stale: computed by caller under g_aircraftMutex.
// ══════════════════════════════════════════════════════════════
static void renderDrawStatusBar(bool stale) {
    spr.fillRect(0, 0, 160, 12, RGB_FIX(12, 12, 28));

    // Warning badge (right side): NO WIFI (red) takes precedence over
    // STALE (yellow, data older than STALE_DATA_MS).
    const char *badge = nullptr;
    uint16_t badgeCol = COL_DANGER;
    if (!netIsConnected()) {
        badge = "NO WIFI";
    } else if (stale) {
        badge = "STALE";
        badgeCol = RGB_FIX(255, 200, 50);
    }

    // Total Width: Triangle (4px) + Space (4px) + "FLIGHT TRACKER" (84px) = 92px
    // Centered: 160 - 92 = 68 -> X start = 34. With a badge the group moves
    // to the left edge (x 2..94) so the badge fits at x <= 148.
    const int gx = badge ? 2 : 34;

    // Play triangle (Left of the title group)
    spr.fillTriangle(gx, 3, gx, 9, gx + 4, 6, COL_ACCENT);

    // FLIGHT TRACKER text
    spr.setTextSize(1);
    spr.setTextColor(COL_WHITE, RGB_FIX(12, 12, 28));
    spr.setCursor(gx + 8, 2);
    spr.print("FLIGHT TRACKER");

    if (badge) {
        const int bw = (int)strlen(badge) * 6;   // 6 px per character
        spr.setTextColor(badgeCol, RGB_FIX(12, 12, 28));
        spr.setCursor(147 - bw, 2);              // ends 3 px left of the indicator
        spr.print(badge);
    }

    // UPDATING indicator — far right
    static uint32_t lastBlink = 0;
    static bool blinkOn = false;
    
    if (g_polling) {
        // Blinking red/orange light while updating
        if (millis() - lastBlink > 300) {
            lastBlink = millis();
            blinkOn = !blinkOn;
        }
        if (blinkOn) {
            spr.fillRect(150, 3, 4, 6, COL_DANGER);
        } else {
            spr.fillRect(150, 3, 4, 6, RGB_FIX(50, 0, 0));
        }
    } else {
        // Sleep color (gray/navy) when not updating
        spr.fillRect(150, 3, 4, 6, RGB_FIX(30, 40, 50));
    }

    // Accent bottom line
    spr.drawFastHLine(0, 12, 160, RGB_FIX(30, 70, 100));
    spr.drawFastHLine(40, 12, 80, COL_ACCENT);
}

// ══════════════════════════════════════════════════════════════
//  planeColorIdx — Sprite color set based on altitude (OpenSky style)
//  0 Yellow (< 15k ft), 1 Green (15k-25k), 2 Blue (25k-35k), 3 Purple (>= 35k)
// ══════════════════════════════════════════════════════════════
// Altitude (m) → color set index with the thresholds above; -1 if the
// altitude is unknown (NaN / Inf). Shared by the sprites and the flight path.
static int altColorIdx(float altM) {
    if (!isfinite(altM)) return -1;
    float altFt = altM * 3.281f; // meters -> feet
    if (altFt >= 35000.0f) return 3;
    if (altFt >= 25000.0f) return 2;
    if (altFt >= 15000.0f) return 1;
    return 0;
}

static int planeColorIdx(const Aircraft &a) {
    int idx = altColorIdx(a.altitude);
    return (idx < 0) ? 0 : idx;   // unknown altitude → yellow sprite (as before)
}

// Solid (alpha 255) color of a sprite color set — for UI text that should
// match the aircraft on the map.
static uint16_t planeSolidColor(int colorIdx) {
    for (int i = 0; i < PLANE_BIG_SIZE * PLANE_BIG_SIZE; i++) {
        if (PLANE_FRAMES_ALPHA[0][i] == 255) return PLANE_FRAMES_RGB[colorIdx][0][i];
    }
    return COL_WHITE;
}

// Flight path segment color for an altitude: the sprite's solid color,
// gray when the altitude is unknown. The four colors are looked up once.
static uint16_t pathColorForAlt(float altM) {
    static uint16_t cache[4];
    static bool     cached = false;
    if (!cached) {
        for (int i = 0; i < 4; i++) cache[i] = planeSolidColor(i);
        cached = true;
    }
    int idx = altColorIdx(altM);
    return (idx < 0) ? COL_GRAY : cache[idx];
}

// True if any part of the sprite (current size) centered at (x, y) is on screen
static bool planeVisible(int x, int y) {
    const int m = planeHalf();
    return x >= -m && x < SCR_W + m &&
           y >= -m && y < SCR_H + m;
}

// ══════════════════════════════════════════════════════════════
//  renderDrawAircraft — Draw a single aircraft on screen
//  Passenger jet silhouette — pointed nose, swept wings, integrated tail
//  Color by altitude: yellow < 15k ft, green < 25k, blue < 35k, purple above
//  Selected → red ring. Drawn even if partially off-screen (per-pixel clip).
//  Sprite size by zoom: 11x11 at zoom <= PLANE_SMALL_MAX_ZOOM, else 15x15
//  (the selected aircraft too, so it matches its neighbours).
// ══════════════════════════════════════════════════════════════
void renderDrawAircraft(const Aircraft &a, bool selected) {
    int cx = a.screen_x;
    int cy = a.screen_y;
    if (!planeVisible(cx, cy)) return;

    // Pre-rendered plane sprite (72 headings, anti-aliased) from generate_airplane.py
    // Unknown track (NaN) → frame 0 (pointing north)
    int frameIdx = 0;
    if (isfinite(a.heading)) {
        int angle = roundedHeading(a.heading);  // 0..359
        frameIdx = ((angle + 2) / 5) % 72; // 72 frames in 5-degree steps, nearest frame
    }

    int colorIdx = planeColorIdx(a);

    // Sprite set for the current zoom (w x h pixels, row-major)
    const bool small = planeSmall();
    const int w = small ? PLANE_SMALL_SIZE : PLANE_BIG_SIZE;
    const int h = w;
    const uint8_t  *alphaPx = small ? PLANE_SMALL_ALPHA[frameIdx]
                                    : PLANE_FRAMES_ALPHA[frameIdx];
    const uint16_t *rgbPx   = small ? PLANE_SMALL_RGB[colorIdx][frameIdx]
                                    : PLANE_FRAMES_RGB[colorIdx][frameIdx];
    int startX = cx - w / 2;
    int startY = cy - h / 2;

    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            int sx = startX + x;
            int sy = startY + y;

            if (sx < 0 || sx >= SCR_W || sy < 0 || sy >= SCR_H) continue;

            uint8_t alpha = alphaPx[y * w + x];
            if (alpha > 0) {
                uint16_t fgColor = rgbPx[y * w + x];
                if (alpha == 255) {
                    spr.drawPixel(sx, sy, fgColor);
                } else {
                    // Real-time Alpha Blending for Anti-Aliasing
                    uint16_t bgColor = spr.readPixel(sx, sy);
                    
                    uint8_t r1 = (bgColor >> 11) & 0x1F;
                    uint8_t g1 = (bgColor >> 5) & 0x3F;
                    uint8_t b1 = bgColor & 0x1F;
                    
                    uint8_t r2 = (fgColor >> 11) & 0x1F;
                    uint8_t g2 = (fgColor >> 5) & 0x3F;
                    uint8_t b2 = fgColor & 0x1F;
                    
                    uint8_t r = (r1 * (255 - alpha) + r2 * alpha) / 255;
                    uint8_t g = (g1 * (255 - alpha) + g2 * alpha) / 255;
                    uint8_t b = (b1 * (255 - alpha) + b2 * alpha) / 255;
                    
                    spr.drawPixel(sx, sy, (r << 11) | (g << 5) | b);
                }
            }
        }
    }

    // Selection ring (outside wingtips)
    if (selected) {
        spr.drawCircle(cx, cy, selRingRadius(), COL_SELECTED);
    }
}

// ══════════════════════════════════════════════════════════════
//  Flight path (OpenSky /tracks) + route airports (adsbdb) of the
//  selected aircraft. g_flightDetail is filled by the fetch task; all
//  functions here run with g_aircraftMutex held (renderDrawAll).
//
//  The path is drawn under every aircraft: segments between the track
//  points (oldest first) plus one from the last point to the aircraft's
//  interpolated position, each colored by altitude like the sprites
//  (gray = unknown), with a 1 px black shadow (+1,+1) drawn first.
//  Points are projected in float (not latLonToScreen, which clamps each
//  axis to ±10000 px and would bend clipped lines) and every segment is
//  clipped to the screen (Cohen-Sutherland) before drawLine, so a high
//  zoom with points 20000 px away costs no more than a low one.
// ══════════════════════════════════════════════════════════════
int g_flightPathSegs = 0;          // read by the test hooks ([STATE] pathseg)

// Clip rectangle: the screen plus a small margin (the shadow is at +1,+1)
static const float PATH_CLIP_MARGIN = 3.0f;

struct PathSeg { int16_t x0, y0, x1, y1; uint16_t col; };
static PathSeg s_pathSegs[FLIGHT_PATH_MAX_POINTS + 1];   // +1: last point → aircraft

// g_flightDetail belongs to aircraft a and the setting is on
static bool flightDetailFor(const Aircraft &a) {
    return g_settings.flightPath && a.icao24[0] != '\0' &&
           strncmp(g_flightDetail.icao24, a.icao24, sizeof(a.icao24)) == 0;
}

// Same projection as latLonToScreen (floor of the float result) but kept
// in float and unclamped. False for a non-finite position.
static bool pathProject(float lat, float lon, float ppd, float &x, float &y) {
    if (!isfinite(lat) || !isfinite(lon)) return false;
    float dLon = fmodf(lon - g_view.center_lon + 180.0f, 360.0f);
    if (dLon < 0.0f) dLon += 360.0f;
    dLon -= 180.0f;
    x = floorf(dLon * ppd + SCR_W / 2.0f);
    y = floorf(SCR_H / 2.0f - (lat - g_view.center_lat) * ppd);
    return isfinite(x) && isfinite(y);
}

// Cohen-Sutherland outcode against [xmin,xmax] x [ymin,ymax]
static int clipCode(float x, float y, float xmin, float ymin, float xmax, float ymax) {
    int c = 0;
    if (x < xmin) c |= 1; else if (x > xmax) c |= 2;
    if (y < ymin) c |= 4; else if (y > ymax) c |= 8;
    return c;
}

// Clip the segment to the screen (+ PATH_CLIP_MARGIN). False if it lies
// completely outside. Bounded: each pass removes one outside side.
static bool clipSegment(float &x0, float &y0, float &x1, float &y1) {
    const float xmin = -PATH_CLIP_MARGIN, ymin = -PATH_CLIP_MARGIN;
    const float xmax = SCR_W - 1 + PATH_CLIP_MARGIN, ymax = SCR_H - 1 + PATH_CLIP_MARGIN;
    int c0 = clipCode(x0, y0, xmin, ymin, xmax, ymax);
    int c1 = clipCode(x1, y1, xmin, ymin, xmax, ymax);
    for (int iter = 0; iter < 8; iter++) {
        if (!(c0 | c1)) return true;      // both inside
        if (c0 & c1) return false;        // both on the same outside side
        const int c = c0 ? c0 : c1;
        float x, y;
        if (c & 8)      { x = x0 + (x1 - x0) * (ymax - y0) / (y1 - y0); y = ymax; }
        else if (c & 4) { x = x0 + (x1 - x0) * (ymin - y0) / (y1 - y0); y = ymin; }
        else if (c & 2) { y = y0 + (y1 - y0) * (xmax - x0) / (x1 - x0); x = xmax; }
        else            { y = y0 + (y1 - y0) * (xmin - x0) / (x1 - x0); x = xmin; }
        if (c == c0) { x0 = x; y0 = y; c0 = clipCode(x0, y0, xmin, ymin, xmax, ymax); }
        else         { x1 = x; y1 = y; c1 = clipCode(x1, y1, xmin, ymin, xmax, ymax); }
    }
    return false;   // float edge case — skip rather than loop
}

// ══════════════════════════════════════════════════════════════
//  renderDrawFlightPath — path of the selected aircraft (see above)
//  Returns the number of segments drawn (also in g_flightPathSegs).
//  Consecutive points on the same pixel are merged; a segment longer
//  than half the world (antimeridian wrap of the projection) is skipped.
// ══════════════════════════════════════════════════════════════
static int renderDrawFlightPath(const Aircraft &a) {
    g_flightPathSegs = 0;
    if (!flightDetailFor(a) || g_flightDetail.trackState != DETAIL_OK) return 0;
    int n = g_flightDetail.trackCount;
    if (n <= 0) return 0;
    if (n > FLIGHT_PATH_MAX_POINTS) n = FLIGHT_PATH_MAX_POINTS;

    const float ppd = mapPixelsPerDegree();
    const float halfWorld = 180.0f * ppd;
    int segs = 0;
    bool havePrev = false;
    float px = 0, py = 0;

    // Track points, then the aircraft's interpolated position (k == n)
    for (int k = 0; k <= n; k++) {
        float lat, lon, alt;
        if (k < n) {
            const TrackPoint &t = g_flightDetail.track[k];
            lat = t.lat; lon = t.lon; alt = t.alt_m;
        } else {
            lat = a.interp_lat; lon = a.interp_lon; alt = a.altitude;
        }
        float x, y;
        if (!pathProject(lat, lon, ppd, x, y)) continue;   // unknown point → skip it
        if (!havePrev) { px = x; py = y; havePrev = true; continue; }
        if (x == px && y == py) continue;                  // same pixel as the last point

        float x0 = px, y0 = py, x1 = x, y1 = y;
        px = x; py = y;
        if (fabsf(x1 - x0) > halfWorld) continue;          // wrapped across the antimeridian
        if (!clipSegment(x0, y0, x1, y1)) continue;
        PathSeg &s = s_pathSegs[segs++];
        s.x0 = (int16_t)lroundf(x0); s.y0 = (int16_t)lroundf(y0);
        s.x1 = (int16_t)lroundf(x1); s.y1 = (int16_t)lroundf(y1);
        s.col = pathColorForAlt(alt);                      // altitude at the newer end
    }

    // Shadow under all segments first, then the colored line on top
    for (int i = 0; i < segs; i++) {
        const PathSeg &s = s_pathSegs[i];
        spr.drawLine(s.x0 + 1, s.y0 + 1, s.x1 + 1, s.y1 + 1, COL_BLACK);
    }
    for (int i = 0; i < segs; i++) {
        const PathSeg &s = s_pathSegs[i];
        spr.drawLine(s.x0, s.y0, s.x1, s.y1, s.col);
    }
    g_flightPathSegs = segs;
    return segs;
}

// ══════════════════════════════════════════════════════════════
//  renderDrawRouteAirports — small white diamonds (5x5, black outline)
//  at the departure / arrival airports when the route is known and the
//  airport is on screen. No labels. Drawn even without a flight path.
// ══════════════════════════════════════════════════════════════
static void drawAirportMark(float lat, float lon) {
    float x, y;
    if (!pathProject(lat, lon, mapPixelsPerDegree(), x, y)) return;
    if (x < 0 || x >= SCR_W || y < 0 || y >= SCR_H) return;
    const int cx = (int)x, cy = (int)y;
    for (int dy = -3; dy <= 3; dy++) {          // black diamond, radius 3
        const int w = 3 - abs(dy);
        spr.drawFastHLine(cx - w, cy + dy, 2 * w + 1, COL_BLACK);
    }
    for (int dy = -2; dy <= 2; dy++) {          // white diamond, radius 2 (5x5)
        const int w = 2 - abs(dy);
        spr.drawFastHLine(cx - w, cy + dy, 2 * w + 1, COL_WHITE);
    }
}

static void renderDrawRouteAirports(const Aircraft &a) {
    if (!flightDetailFor(a) || g_flightDetail.routeState != DETAIL_OK) return;
    drawAirportMark(g_flightDetail.originLat, g_flightDetail.originLon);
    drawAirportMark(g_flightDetail.destLat, g_flightDetail.destLon);
}

// ══════════════════════════════════════════════════════════════
//  renderDrawSelectionBox — Info box for selected aircraft
//  3 lines at bottom of screen: callsign, alt, speed
//  Line 1 right: route "IST>ICN" when known ("..." while loading),
//  otherwise the country of origin.
// ══════════════════════════════════════════════════════════════
void renderDrawSelectionBox() {
    if (g_selectedIdx < 0 || g_selectedIdx >= g_aircraftCount) return;

    const Aircraft &a = g_aircraft[g_selectedIdx];

    // Bottom info box — starts at y=95
    int boxY = 95;
    int boxH = 33;  // 95-127

    // Background
    spr.fillRect(0, boxY, 160, boxH, RGB_FIX(15, 15, 35));
    // Top separator
    spr.drawFastHLine(0, boxY, 160, COL_ACCENT);

    spr.setTextSize(1);
    
    // Line 1 (Y=97): Callsign (Left) | Country (Right)
    spr.setTextColor(COL_ACCENT, RGB_FIX(15, 15, 35));
    spr.setCursor(4, boxY + 2);
    spr.print(a.callsign[0] ? a.callsign : "UNKNOWN");
    
    // Route (flight path setting on, details for this aircraft) or the
    // country name, cropped to 12 chars (what fits)
    char cBuf[13];
    const uint8_t routeSt = flightDetailFor(a) ? g_flightDetail.routeState : (uint8_t)DETAIL_NONE;
    if (routeSt == DETAIL_OK) {
        char o[5], d[5];
        strncpy(o, g_flightDetail.origin, 4); o[4] = '\0';
        strncpy(d, g_flightDetail.dest, 4);   d[4] = '\0';
        snprintf(cBuf, sizeof(cBuf), "%s>%s", o[0] ? o : "?", d[0] ? d : "?");
    } else if (routeSt == DETAIL_LOADING) {
        strcpy(cBuf, "...");
    } else {
        strncpy(cBuf, a.country, 12);
        cBuf[12] = '\0';
    }
    spr.setTextColor(planeSolidColor(planeColorIdx(a)), RGB_FIX(15, 15, 35)); // Same altitude color as the plane sprite
    spr.setCursor(80, boxY + 2);
    spr.print(cBuf);

    // Line 2 (Y=107): Altitude (Left) | Speed (Right)
    spr.setTextColor(COL_WHITE, RGB_FIX(15, 15, 35));
    // Altitude / speed are NaN when OpenSky sent null; range-check before
    // casting to int (avoids UB on NaN/Inf/overflow and prevents column overlap).
    char altBuf[20];
    spr.setCursor(4, boxY + 12);
    float altFt = a.altitude * 3.281f;
    if (isfinite(altFt) && altFt >= -9999.0f && altFt <= 99999.0f) {
        snprintf(altBuf, sizeof(altBuf), "ALT:%d", (int)altFt);
        spr.print(altBuf);
        spr.setCursor(spr.getCursorX() + 1, boxY + 12);
        spr.print("ft");
    } else {
        spr.print("ALT:---");
    }

    char spdBuf[20];
    spr.setCursor(80, boxY + 12);
    if (a.on_ground) {
        spr.print("GROUND");
    } else {
        float spdKmh = a.velocity * 3.6f;
        if (isfinite(spdKmh) && spdKmh >= 0.0f && spdKmh <= 9999.0f) {
            snprintf(spdBuf, sizeof(spdBuf), "SPD:%d", (int)spdKmh);
            spr.print(spdBuf);
            spr.setCursor(spr.getCursorX() + 2, boxY + 12);
            spr.print("kmh");
        } else {
            spr.print("SPD:---");
        }
    }

    // Line 3 (Y=117): Heading (Left) | ICAO Code (Right)
    spr.setTextColor(COL_GRAY, RGB_FIX(15, 15, 35));
    char hdgBuf[20];
    if (isfinite(a.heading)) {
        snprintf(hdgBuf, sizeof(hdgBuf), "HDG:%d", roundedHeading(a.heading));
    } else {
        snprintf(hdgBuf, sizeof(hdgBuf), "HDG:---");
    }
    spr.setCursor(4, boxY + 22);
    spr.print(hdgBuf);

    char icaoBuf[20];
    snprintf(icaoBuf, sizeof(icaoBuf), "ICAO:%s", a.icao24);
    spr.setCursor(80, boxY + 22);
    spr.print(icaoBuf);
}

// ══════════════════════════════════════════════════════════════
//  renderDrawScaleAndCompass — scale bar (bottom left) + north arrow
//  (top right). White with a black outline so they stay readable on
//  any map colour. bottomY: lowest free row (above the info box).
// ══════════════════════════════════════════════════════════════
static void printOutlined(int x, int y, const char *s) {
    spr.setTextSize(1);
    spr.setTextColor(COL_BLACK);          // no background → transparent
    for (int dy = -1; dy <= 1; dy++)
        for (int dx = -1; dx <= 1; dx++)
            if (dx || dy) { spr.setCursor(x + dx, y + dy); spr.print(s); }
    spr.setTextColor(COL_WHITE);
    spr.setCursor(x, y);
    spr.print(s);
}

// Darken a sprite rectangle: each pixel becomes 40 % itself + 60 % dark
// navy (a translucent backing so the overlay stays readable over city
// names and aircraft). Clipped to the screen. Channel-wise blending works
// on the BGR-swapped RGB565 too (R and B fields are both 5 bits).
static void shadeRect(int x0, int y0, int w, int h) {
    int x1 = x0 + w, y1 = y0 + h;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > SCR_W) x1 = SCR_W;
    if (y1 > SCR_H) y1 = SCR_H;
    const uint16_t tint = RGB_FIX(6, 8, 22);
    const uint32_t tr = (tint >> 11) & 0x1F, tg = (tint >> 5) & 0x3F, tb = tint & 0x1F;
    for (int y = y0; y < y1; y++) {
        for (int x = x0; x < x1; x++) {
            uint16_t c = spr.readPixel(x, y);
            uint32_t r = (((c >> 11) & 0x1F) * 2 + tr * 3) / 5;
            uint32_t g = (((c >> 5) & 0x3F) * 2 + tg * 3) / 5;
            uint32_t b = ((c & 0x1F) * 2 + tb * 3) / 5;
            spr.drawPixel(x, y, (uint16_t)((r << 11) | (g << 5) | b));
        }
    }
}

static void drawScaleBar(int bottomY) {
    if (g_settings.scaleBar == 0) return;   // off in the settings page

    // Plate carrée: 1° of longitude = 111.32 km · cos(latitude)
    float cosLat = cosf(g_view.center_lat * 0.017453292f);
    if (cosLat < 0.05f) cosLat = 0.05f;
    const bool miles = (g_settings.scaleBar == 2);
    const float unitKm = miles ? 1.609344f : 1.0f;
    const char *unit = miles ? "mi" : "km";
    const float pxPerUnit = mapPixelsPerDegree() / (111.32f * cosLat) * unitKm;
    static const uint16_t NICE[] = { 1, 2, 5, 10, 20, 50, 100, 200, 500,
                                     1000, 2000, 5000, 10000 };
    const int MAX_LEN = 48;   // px
    int value = 0;
    for (uint16_t n : NICE) {
        if (n * pxPerUnit <= MAX_LEN) value = n;
    }
    if (value > 0) {
        int len = (int)lroundf(value * pxPerUnit);
        if (len < 4) len = 4;
        const int x = 4, y = bottomY - 5;         // bar row
        char label[16];
        snprintf(label, sizeof(label), "%d %s", value, unit);
        // Translucent backing under bar + label: label outline spans
        // x+3 .. x+4+6n, rows y-13 .. y-4; bar outline x-1 .. x+len+1,
        // rows y-4 .. y+1. One pixel of margin around both.
        {
            int right = x + 4 + 6 * (int)strlen(label);
            if (x + len + 2 > right) right = x + len + 2;
            shadeRect(x - 2, y - 14, right - (x - 2) + 1, 17);
        }
        // Black outline, then white bar with end ticks
        spr.fillRect(x - 1, y - 1, len + 3, 3, COL_BLACK);
        spr.fillRect(x - 1, y - 4, 3, 6, COL_BLACK);
        spr.fillRect(x + len - 1, y - 4, 3, 6, COL_BLACK);
        spr.drawFastHLine(x, y, len + 1, COL_WHITE);
        spr.drawFastVLine(x, y - 3, 4, COL_WHITE);
        spr.drawFastVLine(x + len, y - 3, 4, COL_WHITE);
        printOutlined(x + 4, y - 12, label);
    }
}

static void renderDrawScaleAndCompass(int bottomY) {
    // ─── Scale bar (hidden when off; the north arrow always stays) ───
    drawScaleBar(bottomY);

    // ─── North arrow (north is always up in this projection) ───
    const int cx = SCR_W - 8, top = STATUS_BAR_H + 3;
    spr.fillTriangle(cx, top - 1, cx - 5, top + 9, cx + 5, top + 9, COL_BLACK);
    spr.fillTriangle(cx, top + 1, cx - 3, top + 8, cx + 3, top + 8, COL_WHITE);
    printOutlined(cx - 2, top + 11, "N");
}

// ══════════════════════════════════════════════════════════════
//  renderDrawAll — Main screen draw (map + aircraft per frame)
//  Aircraft are interpolated, giving a smooth movement feel
//  Data older than STALE_DATA_MS is hidden (no aircraft, no selection).
// ══════════════════════════════════════════════════════════════
#if DEBUG_RENDER_TIMING
// Accumulates frame timings and prints averages every 5 s
static void renderTimingReport(uint32_t tMap, uint32_t tOverlay, uint32_t tPush) {
    static uint32_t sumMap = 0, sumOverlay = 0, sumPush = 0, maxTotal = 0, frames = 0;
    static uint32_t lastReport = 0;
    sumMap += tMap; sumOverlay += tOverlay; sumPush += tPush; frames++;
    uint32_t total = tMap + tOverlay + tPush;
    if (total > maxTotal) maxTotal = total;
    if (millis() - lastReport >= 5000 && frames > 0) {
        Serial.printf("[RENDER] %u frames | avg map %u us, aircraft+UI %u us, push %u us, "
                      "total %u us (max %u us)\n",
                      (unsigned)frames, (unsigned)(sumMap / frames), (unsigned)(sumOverlay / frames),
                      (unsigned)(sumPush / frames),
                      (unsigned)((sumMap + sumOverlay + sumPush) / frames), (unsigned)maxTotal);
        sumMap = sumOverlay = sumPush = maxTotal = frames = 0;
        lastReport = millis();
    }
}
#endif

void renderDrawAll() {
#if TEST_HOOKS
    const uint32_t tFrameStart = micros();
#endif
    // Settings page (BTN_D) replaces the map screen while it is open
    if (settingsIsOpen()) {
        settingsDraw();
        spr.pushSprite(0, 0);
#if TEST_HOOKS
        testOnFrameDone(micros() - tFrameStart);
#endif
        return;
    }
#if DEBUG_RENDER_TIMING
    uint32_t t0 = micros();
#endif
    mapDrawBase();   // cached: only redrawn when the viewport changes
#if DEBUG_RENDER_TIMING
    uint32_t t1 = micros();
#endif

    if (g_aircraftMutex != NULL) {
        xSemaphoreTake(g_aircraftMutex, portMAX_DELAY);
    }

    // Read the timestamp before millis(): the net task may update it
    // concurrently, and the signed check keeps the unsigned age from wrapping.
    uint32_t lastUpd = g_lastUpdate_ms;
    uint32_t now = millis();
    bool stale = g_dataValid && ((int32_t)(now - lastUpd) >= 0) && (now - lastUpd > STALE_DATA_MS);
    if (stale) g_selectedIdx = -1;

    // Flight path + route airports of the selected aircraft go under all
    // aircraft, so its position is interpolated here, before the loop (the
    // loop interpolates it again; the difference is well under a pixel).
    g_flightPathSegs = 0;
    if (!stale && g_selectedIdx >= 0 && g_selectedIdx < g_aircraftCount) {
        Aircraft &s = g_aircraft[g_selectedIdx];
        if (!(g_settings.hideGround && s.on_ground)) {   // the loop deselects it
            interpolateAircraft(s);
            renderDrawFlightPath(s);
            renderDrawRouteAirports(s);
        }
    }

    for (int i = 0; i < g_aircraftCount; i++) {
        Aircraft &a = g_aircraft[i];
        if (stale) {
            a.on_screen = false;  // not selectable while hidden
            continue;
        }
        if (g_settings.hideGround && a.on_ground) {
            a.on_screen = false;  // hidden in the settings page → not selectable
            if (i == g_selectedIdx) g_selectedIdx = -1;
            continue;
        }
        interpolateAircraft(a);
        latLonToScreen(a.interp_lat, a.interp_lon, a.screen_x, a.screen_y);
        // on_screen = "selectable": center inside the visible map area,
        // i.e. not hidden under the status bar (used by ctrlSelectNearest).
        // Drawing uses a wider margin.
        a.on_screen = (a.screen_x >= 0 && a.screen_x < SCR_W &&
                       a.screen_y >= STATUS_BAR_H && a.screen_y < SCR_H);

        if (i != g_selectedIdx && planeVisible(a.screen_x, a.screen_y)) {
            renderDrawAircraft(a, false);
        }
    }

    if (!stale && g_selectedIdx >= 0 && g_selectedIdx < g_aircraftCount) {
        renderDrawAircraft(g_aircraft[g_selectedIdx], true);
    }

    renderDrawStatusBar(stale);
    {
        // The info box covers rows 95..127 while an aircraft is selected
        bool boxShown = !stale && g_selectedIdx >= 0 && g_selectedIdx < g_aircraftCount;
        renderDrawScaleAndCompass(boxShown ? 95 : SCR_H);
    }
    if (!stale) {
        renderDrawSelectionBox();
    }

    if (g_aircraftMutex != NULL) {
        xSemaphoreGive(g_aircraftMutex);
    }

#if DEBUG_RENDER_TIMING
    uint32_t t2 = micros();
#endif
    spr.pushSprite(0, 0);
#if DEBUG_RENDER_TIMING
    renderTimingReport(t1 - t0, t2 - t1, micros() - t2);
#endif
#if TEST_HOOKS
    testOnFrameDone(micros() - tFrameStart);
#endif
}

// ══════════════════════════════════════════════════════════════
//  renderDrawConnecting — "Connecting..." screen
// ══════════════════════════════════════════════════════════════
void renderDrawConnecting() {
    spr.fillSprite(COL_BG);
    spr.setTextSize(1);
    spr.setTextColor(COL_ACCENT, COL_BG);
    const char* msg = "Connecting WiFi...";
    int w = strlen(msg) * 6;
    spr.setCursor((160 - w) / 2, 50);
    spr.print(msg);

    spr.setTextColor(COL_GRAY, COL_BG);
    int ssidW = strlen(WIFI_SSID) * 6;
    int ssidX = (160 - ssidW) / 2;
    spr.setCursor(ssidX > 0 ? ssidX : 0, 66);
    spr.print(WIFI_SSID);

    // Animated dots
    static uint8_t dots = 0;
    dots = (dots + 1) % 4;
    spr.setTextColor(COL_WHITE, COL_BG);
    spr.setCursor(75, 82);
    for (int i = 0; i < 3; i++) {
        spr.print(i < dots ? "." : " ");
    }

    spr.pushSprite(0, 0);
}

// ══════════════════════════════════════════════════════════════
//  renderDrawOffline — Offline mode
// ══════════════════════════════════════════════════════════════
void renderDrawOffline() {
    DataSnapshot snap = takeDataSnapshot();

    spr.fillSprite(COL_BG);
    renderDrawStatusBar(snap.stale);

    spr.setTextSize(2);
    spr.setTextColor(COL_DANGER, COL_BG);
    const char* offTxt = "OFFLINE";
    int offW = strlen(offTxt) * 12;
    spr.setCursor((160 - offW) / 2, 25);
    spr.print(offTxt);

    spr.setTextSize(1);
    spr.setTextColor(COL_GRAY, COL_BG);
    const char* msg1 = "OpenSky unreachable";
    int msg1W = strlen(msg1) * 6;
    spr.setCursor((160 - msg1W) / 2, 50);
    spr.print(msg1);

    const char* msg2 = "Waiting for connection...";
    int msg2W = strlen(msg2) * 6;
    spr.setCursor((160 - msg2W) / 2, 62);
    spr.print(msg2);

    if (snap.valid) {
        char buf[32];
        snprintf(buf, sizeof(buf), "Last data: %lu s ago", (unsigned long)snap.ageSec);
        int bw = strlen(buf) * 6;
        spr.setTextColor(COL_DARK_GRAY, COL_BG);
        spr.setCursor((160 - bw) / 2, 78);
        spr.print(buf);
    } else {
        const char* nv = "No prior data";
        int nvW = strlen(nv) * 6;
        spr.setTextColor(COL_DARK_GRAY, COL_BG);
        spr.setCursor((160 - nvW) / 2, 78);
        spr.print(nv);
    }

    const char* retry = "Auto-retrying";
    int retryW = strlen(retry) * 6;
    spr.setTextColor(COL_DARK_GRAY, COL_BG);
    spr.setCursor((160 - retryW) / 2, 105);
    spr.print(retry);

    spr.pushSprite(0, 0);
}

// ══════════════════════════════════════════════════════════════
//  renderOLEDInfo — same as renderOLEDSummary now
//  OLED shows general state even if aircraft is selected (TFT has details)
// ══════════════════════════════════════════════════════════════
void renderOLEDInfo() {
    renderOLEDSummary();
}

// ══════════════════════════════════════════════════════════════
//  renderOLEDSummary — OLED general status (always on)
//  Line 1: Time (HH:MM:SS) + connection badge
//  Line 2: Total aircraft count ("0 (stale)" once data is hidden on the TFT)
//  Line 3: Zoom level
//  Line 4: Center coordinates
//  Line 5: Seconds since last update
// ══════════════════════════════════════════════════════════════
void renderOLEDSummary() {
    if (!s_oledReady) return;

    DataSnapshot snap = takeDataSnapshot();

    // Display is switched on once in renderSetup(); only wake it again if
    // renderOLEDOff() put it to sleep.
    if (s_oledAsleep) {
        oled.setPowerSave(0);
        s_oledAsleep = false;
    }
    oled.clearBuffer();
    oled.setFont(u8g2_font_6x10_tr);

    // Line 1 — Real time (NTP) + connection badge
    char timeBuf[24];
    netGetTime(timeBuf, sizeof(timeBuf));
    oled.drawStr(0, 9, timeBuf);

    // Connection badge — top right
    if (netIsConnected()) oled.drawBox(118, 2, 6, 6);
    else                  oled.drawFrame(118, 2, 6, 6);

    // Line 2 — Total aircraft
    char countBuf[24];
    if (snap.stale) {
        // Same rule as the TFT: data older than STALE_DATA_MS is not shown
        snprintf(countBuf, sizeof(countBuf), "Aircraft: 0 (stale)");
    } else {
        snprintf(countBuf, sizeof(countBuf), "Aircraft: %d", snap.count);
    }
    oled.drawStr(0, 22, countBuf);

    // Line 3 — Zoom
    char zoomBuf[24];
    snprintf(zoomBuf, sizeof(zoomBuf), "Zoom: %d", g_view.zoom);
    oled.drawStr(0, 35, zoomBuf);

    // Line 4 — Center coordinate
    char centerBuf[24];
    snprintf(centerBuf, sizeof(centerBuf), "%.2f,%.2f", g_view.center_lat, g_view.center_lon);
    oled.drawStr(0, 48, centerBuf);

    // Line 5 — Last update
    char updBuf[24];
    if (snap.valid) {
        snprintf(updBuf, sizeof(updBuf), "Update: %lu s", (unsigned long)snap.ageSec);
    } else {
        strcpy(updBuf, "Update: none");
    }
    oled.drawStr(0, 61, updBuf);

    oled.sendBuffer();
}

void renderOLEDOff() {
    if (s_oledReady && !s_oledAsleep) {
        oled.setPowerSave(1);
        s_oledAsleep = true;
    }
}

void renderMarkOLEDReady() {
    s_oledReady = true;
}
