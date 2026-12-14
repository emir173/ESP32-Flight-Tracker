// ============================================================
//  ESP32 FLIGHT TRACKER V1.2 — Map Rendering & Projection
//
//  Equirectangular projection (simple):
//    screen_x = (lon - center_lon) * pixelsPerDegree + SCR_W/2
//    screen_y = SCR_H/2 - (lat - center_lat) * pixelsPerDegree
//
//  pixelsPerDegree is calculated based on zoom level
//  (ppd = 0.44 * 2^(zoom-1), each zoom step doubles it):
//    zoom 1  = world   (~364° across 160px) → 0.44 px/deg
//    zoom 5  = region  (~23° across 160px)  → 7.04 px/deg
//    zoom 6  = default (~11° across 160px)  → 14.08 px/deg
//    zoom 10 = city    (~0.7° across 160px) → 225 px/deg
//
//  Map: HYBRID — Regional (HIGH RES) + World (WORLD_MAP_W x WORLD_MAP_H, LOW RES).
//  The regional map's edges and size come from flight_config.h
//  ("3. Your region"; default: Turkey and surroundings, 2560x1280).
//  Both are loaded from SD to PSRAM on boot. We use equirectangular
//  cropping + bilinear scaling based on viewport: sharp inside the regional
//  area, low res outside.
// ============================================================

#include "flight_internal.h"
// Generated overlay data (static arrays): include ONLY here, so the data
// exists once in flash.
#include "flight_overlay.h"

// ─── Color Palette Variables (Global) ───
uint16_t COL_BG;
uint16_t COL_OCEAN;
uint16_t COL_LAND;
uint16_t COL_BORDER;
uint16_t COL_ACCENT;
uint16_t COL_WHITE;
uint16_t COL_GRAY;
uint16_t COL_DARK_GRAY;
uint16_t COL_BLACK;
uint16_t COL_JET;
uint16_t COL_PROP;
uint16_t COL_GROUND;
uint16_t COL_SELECTED;
uint16_t COL_DANGER;

// ══════════════════════════════════════════════════════════════
//  mapSetupColors — Initialize color palette (after tft.init())
// ══════════════════════════════════════════════════════════════
void mapSetupColors() {
    COL_BG         = RGB_FIX(8, 8, 20);
    COL_OCEAN      = RGB_FIX(15, 25, 60);    // Dark Navy
    COL_LAND       = RGB_FIX(40, 60, 35);    // Dark Olive Green
    COL_BORDER     = RGB_FIX(60, 80, 50);    // Light Olive Green
    COL_ACCENT     = RGB_FIX(80, 180, 255);  // Cyan
    COL_WHITE      = RGB_FIX(255, 255, 255);
    COL_GRAY       = RGB_FIX(120, 120, 120);
    COL_DARK_GRAY  = RGB_FIX(50, 50, 50);
    COL_BLACK      = RGB_FIX(0, 0, 0);
    COL_JET        = RGB_FIX(255, 200, 50);  // Yellow — jet aircraft
    COL_PROP       = RGB_FIX(50, 255, 80);   // Green — prop aircraft
    COL_GROUND     = RGB_FIX(120, 120, 120); // Gray — grounded
    COL_SELECTED   = RGB_FIX(255, 50, 50);   // Red — selected
    COL_DANGER     = RGB_FIX(255, 50, 50);
}

// ══════════════════════════════════════════════════════════════
//  pixelsPerDegree — px/degree based on zoom level
//  zoom 1: world, zoom 10: city
// ══════════════════════════════════════════════════════════════
static float pixelsPerDegree() {
    // zoom 1 = 0.44 px/deg (360° → 160px)
    // each zoom +1 → 2x zoom
    // zoom N = 0.44 * 2^(N-1)
    return 0.44f * powf(2.0f, g_view.zoom - 1);
}

float mapPixelsPerDegree() {
    return pixelsPerDegree();
}

// ══════════════════════════════════════════════════════════════
//  latLonToScreen — lat/lon → screen pixel
//  Equirectangular projection
// ══════════════════════════════════════════════════════════════
// Far outside the screen (and outside every drawing margin), but small
// enough that later int arithmetic on it can't overflow.
static const int OFFSCREEN_PX = -10000;

// float pixel → int. Non-finite or huge values would make the (int) cast
// undefined behaviour, so they are mapped/clamped well outside the screen.
static int pixelFromFloat(float v) {
    if (!isfinite(v)) return OFFSCREEN_PX;
    if (v < -10000.0f) return -10000;
    if (v >  10000.0f) return  10000;
    // floorf instead of (int): truncation rounds toward zero and would
    // fold -0.x onto pixel 0, making off-screen points look on-screen.
    return (int)floorf(v);
}

void latLonToScreen(float lat, float lon, int &sx, int &sy) {
    // Unknown / corrupt position → off-screen (never drawn, never selectable)
    if (!isfinite(lat) || !isfinite(lon)) {
        sx = OFFSCREEN_PX;
        sy = OFFSCREEN_PX;
        return;
    }
    float ppd = pixelsPerDegree();
    // Shortest longitude difference, normalised into [-180, 180)
    // so points across the ±180° antimeridian land next to the center.
    // fmodf instead of while-loops: bounded time for any input.
    float dLon = fmodf(lon - g_view.center_lon + 180.0f, 360.0f);
    if (dLon < 0.0f) dLon += 360.0f;
    dLon -= 180.0f;
    // Longitude → X (left→right, west→east)
    sx = pixelFromFloat(dLon * ppd + SCR_W / 2.0f);
    // Latitude → Y (up=negative, down=positive) — TFT Y grows downwards
    sy = pixelFromFloat(SCR_H / 2.0f - (lat - g_view.center_lat) * ppd);
}

// ══════════════════════════════════════════════════════════════
//  screenToLatLon — screen pixel → lat/lon (inverse projection)
// ══════════════════════════════════════════════════════════════
bool screenToLatLon(int sx, int sy, float &lat, float &lon) {
    float ppd = pixelsPerDegree();
    lon = g_view.center_lon + (sx - SCR_W / 2.0f) / ppd;
    lat = g_view.center_lat - (sy - SCR_H / 2.0f) / ppd;
    // Validity check
    if (lat < -90 || lat > 90 || lon < -180 || lon > 180) return false;
    return true;
}

// ══════════════════════════════════════════════════════════════
//  mapGetViewBounds — lat/lon boundaries of current viewport
// ══════════════════════════════════════════════════════════════
void mapGetViewBounds(float &latMin, float &latMax, float &lonMin, float &lonMax) {
    float ppd = pixelsPerDegree();
    float halfLatRange = (SCR_H / 2.0f) / ppd;
    float halfLonRange = (SCR_W / 2.0f) / ppd;
    latMin = g_view.center_lat - halfLatRange;
    latMax = g_view.center_lat + halfLatRange;
    lonMin = g_view.center_lon - halfLonRange;
    lonMax = g_view.center_lon + halfLonRange;
}

// ══════════════════════════════════════════════════════════════
//  Map geometry — regional values come from flight_config.h
// ══════════════════════════════════════════════════════════════
// Compile-time checks: a wrong value in "3. Your region" stops the build
// with a message instead of drawing a broken map.
static_assert((REGION_MAP_LAT_MIN) >= -90.0f && (REGION_MAP_LAT_MAX) <= 90.0f,
    "flight_config.h: REGION_MAP_LAT_MIN / REGION_MAP_LAT_MAX must be between -90 and 90 degrees");
static_assert((REGION_MAP_LON_MIN) >= -180.0f && (REGION_MAP_LON_MAX) <= 180.0f,
    "flight_config.h: REGION_MAP_LON_MIN / REGION_MAP_LON_MAX must be between -180 and 180 degrees "
    "(an area crossing the 180 degree meridian is not supported)");
static_assert((REGION_MAP_LAT_MIN) < (REGION_MAP_LAT_MAX),
    "flight_config.h: REGION_MAP_LAT_MIN (south edge) must be smaller than REGION_MAP_LAT_MAX (north edge)");
static_assert((REGION_MAP_LON_MIN) < (REGION_MAP_LON_MAX),
    "flight_config.h: REGION_MAP_LON_MIN (west edge) must be smaller than REGION_MAP_LON_MAX (east edge)");
static_assert((REGION_MAP_W) > 0 && (REGION_MAP_H) > 0,
    "flight_config.h: REGION_MAP_W and REGION_MAP_H (size of regional.bin in pixels) must be greater than 0");
// 8 MB PSRAM minus world map (256 KB), network buffer (512 KB), map cache
// (40 KB) and headroom → at most 7 MB for regional.bin.
static_assert((unsigned long long)(REGION_MAP_W) * (unsigned long long)(REGION_MAP_H) * 2ULL
                  <= 7ULL * 1024ULL * 1024ULL,
    "flight_config.h: regional.bin too big for PSRAM - REGION_MAP_W x REGION_MAP_H x 2 bytes "
    "must be at most 7 MB (e.g. 2560 x 1280 = 6.25 MB)");
static_assert(WORLD_MAP_W > 0 && WORLD_MAP_H > 0,
    "flight_config.h: WORLD_MAP_W and WORLD_MAP_H must be greater than 0");

// Cast once to float/int so a value typed without the 'f' suffix does not
// turn the per-pixel math into slow double arithmetic.
static constexpr float kRegLatMin = (float)(REGION_MAP_LAT_MIN);
static constexpr float kRegLatMax = (float)(REGION_MAP_LAT_MAX);
static constexpr float kRegLonMin = (float)(REGION_MAP_LON_MIN);
static constexpr float kRegLonMax = (float)(REGION_MAP_LON_MAX);
static constexpr int   kRegW      = (int)(REGION_MAP_W);
static constexpr int   kRegH      = (int)(REGION_MAP_H);
// Regional map native density (default: 2560 px / 50° = 51.2 px/deg).
// Below 1/5 of it on screen (default 10.24 px/deg: zoom 5 = 7.04 → world map,
// zoom 6 = 14.08 → regional map) it is undersampled >5x → use world map instead.
static constexpr float kRegMinPpd = (float)kRegW / (kRegLonMax - kRegLonMin) / 5.0f;

// ══════════════════════════════════════════════════════════════
//  Night shading — where is the sun?
//  Low-precision solar position (Astronomical Almanac, ~0.01° in
//  declination over decades): accurate to well under a pixel here.
// ══════════════════════════════════════════════════════════════

static const time_t kTimeValidMin = 1700000000;   // clock set by NTP (after 2023-11)

// Twilight edge: full brightness at sun elevation >= +1°, full night
// shading at <= -8° (between civil and nautical twilight), linear between.
static const float kTwilightTop    =  0.0175f;    // sin(+1°)
static const float kTwilightBottom = -0.1392f;    // sin(-8°)

// Subsolar point (where the sun is overhead) for a UTC time.
static void sunSubsolarPoint(time_t t, float &declDeg, float &lonDeg) {
    const double DEG = 3.14159265358979323846 / 180.0;
    double d = ((double)t - 946728000.0) / 86400.0;          // days since J2000.0 (2000-01-01 12:00 UTC)
    double g = fmod(357.529 + 0.98560028 * d, 360.0);         // mean anomaly
    double q = fmod(280.459 + 0.98564736 * d, 360.0);         // mean longitude
    double L = q + 1.915 * sin(g * DEG) + 0.020 * sin(2 * g * DEG);   // ecliptic longitude
    double e = 23.439 - 0.00000036 * d;                       // obliquity
    double ra = atan2(cos(e * DEG) * sin(L * DEG), cos(L * DEG)) / DEG;
    double decl = asin(sin(e * DEG) * sin(L * DEG)) / DEG;
    // Equation of time (degrees): mean minus apparent right ascension
    double eot = fmod(q - ra + 540.0, 360.0) - 180.0;
    double utcHours = fmod((double)t, 86400.0) / 3600.0;
    // Local apparent noon where lon = -15*(UTC-12) - EoT
    double lon = fmod(-15.0 * (utcHours - 12.0) - eot + 540.0, 360.0) - 180.0;
    declDeg = (float)decl;
    lonDeg  = (float)lon;
}

// Minute the shading is computed for, or -1 = no shading (off / no clock).
// Part of the background cache key, so the map is redrawn once a minute.
// (Changing the level in the settings page invalidates the cache.)
static int32_t nightShadeMinute() {
    if (settingsNightFactor() == 0) return -1;   // turned off in the settings
    time_t t = time(nullptr);
    if (t < kTimeValidMin) return -1;
    return (int32_t)(t / 60);
}

// Darkens an RGB565 pixel to f/256 brightness (same factor for every
// channel, so the red/blue order does not matter)
static inline uint16_t shadePixel(uint16_t c, uint32_t f) {
    uint32_t r = ((c >> 11) & 0x1F) * f >> 8;
    uint32_t g = ((c >> 5) & 0x3F) * f >> 8;
    uint32_t b = (c & 0x1F) * f >> 8;
    return (uint16_t)((r << 11) | (g << 5) | b);
}

static int32_t s_shadeMinute = -1;   // minute of the image being drawn (-1 = none)
static const float kDegToRad = 0.017453292f;
static uint32_t s_nightF = 115;      // night-side brightness (x/256) of that image

// ══════════════════════════════════════════════════════════════
//  mapDrawBackground — HYBRID PSRAM Map System
//
//  Regional: REGION_MAP_W x REGION_MAP_H, REGION_MAP_LAT/LON_MIN..MAX
//            (flight_config.h; default 2560x1280, lat 25..55, lon 10..60)
//  World:    WORLD_MAP_W x WORLD_MAP_H, lat -90..90, lon -180..180 (LOW RES)
//
//  If screen pixel falls in regional bounds, read from regional map,
//  otherwise read from world map with bilinear interpolation. Both in PSRAM.
//  At low zoom (ppd < kRegMinPpd) the regional map would be heavily
//  undersampled (aliasing), so the world map is used everywhere —
//  unless world.bin is missing, then the regional map is still used.
//  Rows beyond the poles (|lat| > 90°) are filled with COL_BG.
//  SD Card is UNTOUCHED during rendering (loaded at setup, SD.end()).
// ══════════════════════════════════════════════════════════════
void mapDrawBackground() {
    float ppd = pixelsPerDegree();
    // Without world.bin, an aliased regional map beats a plain blue screen.
    bool useRegional = (g_psramMap != nullptr) &&
                       (ppd >= kRegMinPpd || g_psramMapWorld == nullptr);
    uint16_t rowBuf[SCR_W];

    // Night shading: sun elevation per pixel from
    //   sin(elev) = sin(lat)·sin(decl) + cos(lat)·cos(decl)·cos(lon − sunLon)
    // The column term is precomputed once per image, the row term per row.
    const bool shade = (s_shadeMinute >= 0);
    float sinDec = 0.0f, cosDec = 0.0f;
    float cosH[SCR_W];
    if (shade) {
        float declDeg, sunLon;
        sunSubsolarPoint((time_t)s_shadeMinute * 60 + 30, declDeg, sunLon);
        sinDec = sinf(declDeg * kDegToRad);
        cosDec = cosf(declDeg * kDegToRad);
        for (int sx = 0; sx < SCR_W; sx++) {
            float lon = g_view.center_lon + (sx - SCR_W / 2.0f) / ppd;
            cosH[sx] = cosf((lon - sunLon) * kDegToRad);
        }
    }

    // Bilinear sample. fX/fY are clamped into the map so dx/dy stay in [0,1]
    // (otherwise extrapolated channels overflow into their neighbours).
    // wrapX: world map wraps horizontally so ±180° has no seam.
    auto interpolate = [](const unsigned short* mapData, int mapW, int mapH,
                          float fX, float fY, bool wrapX) -> uint16_t {
        if (wrapX) {
            fX = fmodf(fX, (float)mapW);
            if (fX < 0.0f) fX += mapW;
            if (fX >= (float)mapW) fX -= mapW;  // float rounding guard
        } else {
            if (fX < 0.0f) fX = 0.0f;
            if (fX > (float)(mapW - 1)) fX = (float)(mapW - 1);
        }
        if (fY < 0.0f) fY = 0.0f;
        if (fY > (float)(mapH - 1)) fY = (float)(mapH - 1);

        int x1 = (int)fX;  // fX, fY >= 0 here, so truncation == floor
        int y1 = (int)fY;
        if (x1 > mapW - 1) x1 = mapW - 1;
        if (y1 > mapH - 1) y1 = mapH - 1;

        int x2;
        if (wrapX) {
            x2 = (x1 + 1) % mapW;
        } else {
            x2 = (x1 + 1 < mapW) ? x1 + 1 : x1;
        }
        int y2 = (y1 + 1 < mapH) ? y1 + 1 : y1;

        uint16_t c00 = mapData[y1 * mapW + x1];
        uint16_t c10 = mapData[y1 * mapW + x2];
        uint16_t c01 = mapData[y2 * mapW + x1];
        uint16_t c11 = mapData[y2 * mapW + x2];

        float dx = fX - x1;
        float dy = fY - y1;

        int r00 = (c00 >> 11) & 0x1F, g00 = (c00 >> 5) & 0x3F, b00 = c00 & 0x1F;
        int r10 = (c10 >> 11) & 0x1F, g10 = (c10 >> 5) & 0x3F, b10 = c10 & 0x1F;
        int r01 = (c01 >> 11) & 0x1F, g01 = (c01 >> 5) & 0x3F, b01 = c01 & 0x1F;
        int r11 = (c11 >> 11) & 0x1F, g11 = (c11 >> 5) & 0x3F, b11 = c11 & 0x1F;

        float r_top = r00 + dx * (r10 - r00);
        float g_top = g00 + dx * (g10 - g00);
        float b_top = b00 + dx * (b10 - b00);

        float r_bot = r01 + dx * (r11 - r01);
        float g_bot = g01 + dx * (g11 - g01);
        float b_bot = b01 + dx * (b11 - b01);

        int r = (int)(r_top + dy * (r_bot - r_top) + 0.5f);
        int g = (int)(g_top + dy * (g_bot - g_top) + 0.5f);
        int b = (int)(b_top + dy * (b_bot - b_top) + 0.5f);

        // Keep every channel in range so it can't spill into its neighbour
        if (r < 0) r = 0;
        if (r > 31) r = 31;
        if (g < 0) g = 0;
        if (g > 63) g = 63;
        if (b < 0) b = 0;
        if (b > 31) b = 31;

        return (uint16_t)((r << 11) | (g << 5) | b);
    };

    for (int sy = 0; sy < SCR_H; sy++) {
        if ((sy & 31) == 0) yield();

        float lat = g_view.center_lat - (sy - SCR_H / 2.0f) / ppd;
        // Beyond the poles there is no map: fill with background instead of
        // stretching the pole row down the screen. (Negated test so a NaN
        // latitude also lands here.)
        if (!(lat >= -90.0f && lat <= 90.0f)) {
            spr.drawFastHLine(0, sy, SCR_W, COL_BG);
            continue;
        }

        for (int sx = 0; sx < SCR_W; sx++) {
            float lon = g_view.center_lon + (sx - SCR_W / 2.0f) / ppd;
            if (lon < -180) lon += 360;
            if (lon > 180) lon -= 360;

            if (useRegional &&
                lat >= kRegLatMin && lat <= kRegLatMax &&
                lon >= kRegLonMin && lon <= kRegLonMax) {
                float fX = ((lon - kRegLonMin) / (kRegLonMax - kRegLonMin) * kRegW) - 0.5f;
                float fY = ((kRegLatMax - lat) / (kRegLatMax - kRegLatMin) * kRegH) - 0.5f;
                rowBuf[sx] = interpolate(g_psramMap, kRegW, kRegH, fX, fY, false);
            } else if (g_psramMapWorld) {
                float fX = ((lon + 180.0f) / 360.0f * WORLD_MAP_W) - 0.5f;
                float fY = ((90.0f - lat) / 180.0f * WORLD_MAP_H) - 0.5f;
                rowBuf[sx] = interpolate(g_psramMapWorld, WORLD_MAP_W, WORLD_MAP_H, fX, fY, true);
            } else {
                rowBuf[sx] = COL_OCEAN;
            }
        }

        if (shade) {
            float a = sinf(lat * kDegToRad) * sinDec;
            float b = cosf(lat * kDegToRad) * cosDec;
            for (int sx = 0; sx < SCR_W; sx++) {
                float s = a + b * cosH[sx];          // sin(sun elevation)
                if (s >= kTwilightTop) continue;     // daylight: unchanged
                uint32_t f = s_nightF;
                if (s > kTwilightBottom) {
                    f += (uint32_t)((256u - s_nightF) * (s - kTwilightBottom) /
                                    (kTwilightTop - kTwilightBottom));
                }
                rowBuf[sx] = shadePixel(rowBuf[sx], f);
            }
        }

        spr.pushImage(0, sy, SCR_W, 1, rowBuf);
    }
}

// ══════════════════════════════════════════════════════════════
//  Map overlay — country borders, airports and cities
//  Data: flight_overlay.h (generated by tools/generate_overlay.py),
//  coordinates in 0.01° units (int16). Drawn only when the background
//  cache is rebuilt (mapDrawBase), never per frame.
//
//  Speed: the projection is set up once per redraw (OvlView: px per
//  0.01°, centre and visible range in 0.01° units), every border chunk
//  is rejected by its bounding box first, and the points of the
//  remaining chunks are projected with one multiply-add per axis (same
//  formula and floor rounding as latLonToScreen, kept in float and
//  clipped to the screen instead of clamped to ±10000 px).
// ══════════════════════════════════════════════════════════════
uint32_t g_mapFullUs    = 0;   // last full map redraw (background + overlay), µs ([STATE] mapus)
uint32_t g_mapFullMaxUs = 0;   // longest full map redraw since boot, µs ([STATE] mapmaxus)

static const float    OVL_CLIP_MARGIN  = 2.0f;  // border lines are clipped this many px outside the screen
static const int      OVL_LABEL_MAX    = 26;    // longer labels can't fit the 160 px screen anyway (LABEL_MAX in the generator)
static const uint32_t OVL_POINT_PAIRS  = sizeof(OVL_POINTS) / sizeof(OVL_POINTS[0]) / 2;

struct OvlView {
    float k;                    // screen px per 0.01°
    float cLat, cLon;           // view centre, 0.01° (cLon normalised into [-18000, 18000))
    float latLo, latHi;         // visible latitude range + margin, 0.01°
    float lonLo, lonHi;         // visible longitude range + margin, 0.01° (not wrapped)
};

// ══════════════════════════════════════════════════════════════
//  ovlMakeView — projection constants for this redraw
// ══════════════════════════════════════════════════════════════
static void ovlMakeView(OvlView &v) {
    v.k    = pixelsPerDegree() * 0.01f;
    v.cLat = g_view.center_lat * 100.0f;
    float lon = fmodf(g_view.center_lon + 180.0f, 360.0f);   // same wrap as latLonToScreen
    if (lon < 0.0f) lon += 360.0f;
    v.cLon = (lon - 180.0f) * 100.0f;
    const float halfW = (SCR_W / 2.0f + OVL_CLIP_MARGIN + 2.0f) / v.k;
    const float halfH = (SCR_H / 2.0f + OVL_CLIP_MARGIN + 2.0f) / v.k;
    v.latLo = v.cLat - halfH;
    v.latHi = v.cLat + halfH;
    v.lonLo = v.cLon - halfW;
    v.lonHi = v.cLon + halfW;
}

#if MAP_SHOW_BORDERS
// ══════════════════════════════════════════════════════════════
//  ovlClipCode / ovlClipSegment — Cohen-Sutherland clipping of a
//  border segment to the screen (+ OVL_CLIP_MARGIN), so drawLine never
//  walks thousands of off-screen pixels at high zoom. False if the
//  segment lies completely outside. (Small copy of the flight path
//  clipper in flight_render.cpp.)
// ══════════════════════════════════════════════════════════════
static const float OVL_XMIN = -OVL_CLIP_MARGIN, OVL_YMIN = -OVL_CLIP_MARGIN;
static const float OVL_XMAX = SCR_W - 1 + OVL_CLIP_MARGIN, OVL_YMAX = SCR_H - 1 + OVL_CLIP_MARGIN;

static inline int ovlClipCode(float x, float y) {
    int c = 0;
    if (x < OVL_XMIN) c |= 1; else if (x > OVL_XMAX) c |= 2;
    if (y < OVL_YMIN) c |= 4; else if (y > OVL_YMAX) c |= 8;
    return c;
}

static bool ovlClipSegment(float &x0, float &y0, float &x1, float &y1, int c0, int c1) {
    for (int iter = 0; iter < 8; iter++) {
        if (!(c0 | c1)) return true;      // both inside
        if (c0 & c1) return false;        // both on the same outside side
        const int c = c0 ? c0 : c1;
        float x, y;
        if (c & 8)      { x = x0 + (x1 - x0) * (OVL_YMAX - y0) / (y1 - y0); y = OVL_YMAX; }
        else if (c & 4) { x = x0 + (x1 - x0) * (OVL_YMIN - y0) / (y1 - y0); y = OVL_YMIN; }
        else if (c & 2) { y = y0 + (y1 - y0) * (OVL_XMAX - x0) / (x1 - x0); x = OVL_XMAX; }
        else            { y = y0 + (y1 - y0) * (OVL_XMIN - x0) / (x1 - x0); x = OVL_XMIN; }
        if (c == c0) { x0 = x; y0 = y; c0 = ovlClipCode(x0, y0); }
        else         { x1 = x; y1 = y; c1 = ovlClipCode(x1, y1); }
    }
    return false;   // float edge case — skip rather than loop
}

// ══════════════════════════════════════════════════════════════
//  ovlDrawBorderLine — one border chunk (polyline of <= 64 points)
//  offLon: longitude shift (0 or ±36000) minus the view centre, so
//  x = floor((lon + offLon) · k + SCR_W/2) — the latLonToScreen formula.
//  Points on the same pixel as the previous one are skipped.
// ══════════════════════════════════════════════════════════════
static void ovlDrawBorderLine(const OvlLine &ln, float offLon, const OvlView &v, uint16_t col) {
    if (ln.count < 2 || ln.first >= OVL_POINT_PAIRS || ln.count > OVL_POINT_PAIRS - ln.first) return;
    const int16_t *p = &OVL_POINTS[(size_t)ln.first * 2];
    const float hx = SCR_W / 2.0f, hy = SCR_H / 2.0f;
    float px = floorf(((float)p[1] + offLon) * v.k + hx);
    float py = floorf(hy - ((float)p[0] - v.cLat) * v.k);
    int   pc = ovlClipCode(px, py);
    for (uint16_t i = 1; i < ln.count; i++) {
        p += 2;
        const float x = floorf(((float)p[1] + offLon) * v.k + hx);
        const float y = floorf(hy - ((float)p[0] - v.cLat) * v.k);
        if (x == px && y == py) continue;
        const int c = ovlClipCode(x, y);
        if (!(c | pc)) {
            spr.drawLine((int)px, (int)py, (int)x, (int)y, col);   // common case: fully on screen
        } else if (!(c & pc)) {
            float x0 = px, y0 = py, x1 = x, y1 = y;
            if (ovlClipSegment(x0, y0, x1, y1, pc, c))
                spr.drawLine((int)lroundf(x0), (int)lroundf(y0), (int)lroundf(x1), (int)lroundf(y1), col);
        }
        px = x; py = y; pc = c;
    }
}

// ══════════════════════════════════════════════════════════════
//  ovlDrawBorders — level-0 chunks below OVL_DETAIL_ZOOM, level-1
//  from it on. Chunks outside the view are rejected by their bounding
//  box; the box is also tested shifted by ±360° so lines across the
//  antimeridian appear next to a view centred near ±180°.
// ══════════════════════════════════════════════════════════════
static void ovlDrawBorders(const OvlView &v) {
    const uint8_t  level = (g_view.zoom < OVL_DETAIL_ZOOM) ? 0 : 1;
    const uint16_t col   = RGB_FIX(150, 150, 150);   // soft gray (doesn't hurt the eyes)
    static const float SHIFTS[3] = { 0.0f, -36000.0f, 36000.0f };
    for (uint32_t i = 0; i < OVL_LINE_COUNT; i++) {
        const OvlLine &ln = OVL_LINES[i];
        if (ln.level != level) continue;
        if ((float)ln.latMax < v.latLo || (float)ln.latMin > v.latHi) continue;
        for (float s : SHIFTS) {
            if ((float)ln.lonMax + s < v.lonLo || (float)ln.lonMin + s > v.lonHi) continue;
            ovlDrawBorderLine(ln, s - v.cLon, v, col);
        }
    }
}
#endif  // MAP_SHOW_BORDERS

#if MAP_SHOW_CITIES || MAP_SHOW_AIRPORTS
#if !defined(OVL_VERSION) || OVL_VERSION < 2
#error "flight_overlay.h is too old (needs OvlPlace showMask/labelMask): run tools/generate_overlay.py"
#endif

// ══════════════════════════════════════════════════════════════
//  ovlPrintOutlined — white text with a 1 px black outline. Only the four
//  side neighbours are drawn (5 prints instead of 9): looks the same at
//  this font size and keeps the full map redraw short with many labels.
// ══════════════════════════════════════════════════════════════
static void ovlPrintOutlined(int x, int y, const char *s) {
    static const int8_t OFF[4][2] = { { -1, 0 }, { 1, 0 }, { 0, -1 }, { 0, 1 } };
    spr.setTextColor(COL_BLACK);          // no background → transparent
    for (int i = 0; i < 4; i++) {
        spr.setCursor(x + OFF[i][0], y + OFF[i][1]);
        spr.print(s);
    }
    spr.setTextColor(COL_WHITE);
    spr.setCursor(x, y);
    spr.print(s);
}

// ══════════════════════════════════════════════════════════════
//  ovlDrawPlace — symbol + label of one airport or city
//  The generator has already decided (per zoom level, no overlaps) whether
//  this place shows its symbol and its label: here it is only drawn when
//  its box touches the screen. The label is always right of the symbol
//  (font 1: 6 px per char, ink at x+4, top y-3, 1 px outline), so it keeps
//  its place while panning; at the screen edge the sprite cuts it, and
//  the status bar (drawn later) covers what falls under it.
//  Airport: light blue "+" (5x5) with a black shadow at (+1,+1).
//  City: small dot (black, white ring).
// ══════════════════════════════════════════════════════════════
static void ovlDrawPlace(const OvlPlace &pl, const OvlView &v, uint8_t bit, bool airport) {
    if (pl.label == nullptr) return;
    const bool labeled = (pl.labelMask & bit) && pl.label[0] != '\0';
    const int  len = labeled ? (int)strnlen(pl.label, OVL_LABEL_MAX + 1) : 0;
    if (len > OVL_LABEL_MAX) return;

    // Same projection as latLonToScreen (shortest longitude difference, floor)
    float d = (float)pl.lon - v.cLon;
    if (d < -18000.0f) d += 36000.0f;
    else if (d >= 18000.0f) d -= 36000.0f;
    const float fx = floorf(d * v.k + SCR_W / 2.0f);
    const float fy = floorf(SCR_H / 2.0f - ((float)pl.lat - v.cLat) * v.k);

    // Box of symbol + label (same as place_box in the generator) against
    // the screen; tested in float first so far-away places never reach
    // the int conversion
    const int right = labeled ? 3 + 6 * len : 3;
    if (!(fx + right >= 0.0f && fx - 2.0f < (float)SCR_W &&
          fy + 5.0f >= 0.0f && fy - 4.0f < (float)SCR_H)) return;
    const int x = (int)fx, y = (int)fy;

    if (airport) {
        spr.drawFastHLine(x - 1, y + 1, 5, COL_BLACK);    // shadow
        spr.drawFastVLine(x + 1, y - 1, 5, COL_BLACK);
        const uint16_t blue = RGB_FIX(120, 200, 255);    // light blue
        spr.drawFastHLine(x - 2, y, 5, blue);
        spr.drawFastVLine(x, y - 2, 5, blue);
    } else {
        spr.fillCircle(x, y, 2, COL_BLACK);
        spr.drawCircle(x, y, 2, COL_WHITE);
    }
    if (labeled) ovlPrintOutlined(x + 4, y - 3, pl.label);
}

// ══════════════════════════════════════════════════════════════
//  ovlDrawPlaces — places list[start..] with minZoom <= maxZoom, in list
//  order, those whose showMask has the bit of the current zoom level.
//  Lists are sorted by minZoom (then importance), so the loop stops at the
//  first entry above maxZoom. Returns the index where it stopped (to
//  continue from there).
// ══════════════════════════════════════════════════════════════
static uint32_t ovlDrawPlaces(const OvlView &v, const OvlPlace *list, uint32_t count,
                              uint32_t start, int maxZoom, bool airport) {
    const int zoom = g_view.zoom;
    const uint8_t bit = (zoom >= OVL_MASK_ZOOM && zoom < OVL_MASK_ZOOM + 8)
                        ? (uint8_t)(1u << (zoom - OVL_MASK_ZOOM)) : 0;
    uint32_t i = start;
    for (; i < count; i++) {
        if (list[i].minZoom > maxZoom) break;
        if (list[i].showMask & bit) ovlDrawPlace(list[i], v, bit, airport);
    }
    return i;
}
#endif  // MAP_SHOW_CITIES || MAP_SHOW_AIRPORTS

// ══════════════════════════════════════════════════════════════
//  mapDrawGrid — borders (zoom >= 3), then airport and city labels
//  over the freshly drawn background (see "Map overlay" above).
//  Which places have a symbol / label at this zoom level is fixed in
//  flight_overlay.h (showMask / labelMask, placed by the generator without
//  overlaps), so nothing moves or blinks while panning and no collision
//  test runs here. Drawn in the generator's placement order:
//    1. cities that are candidates one zoom level further out
//    2. airports
//    3. the cities that appear at this zoom level
//  Switched with MAP_SHOW_BORDERS / _CITIES / _AIRPORTS (flight_config.h).
// ══════════════════════════════════════════════════════════════
void mapDrawGrid() {
    OvlView v;
    ovlMakeView(v);

#if MAP_SHOW_BORDERS
    if (g_view.zoom >= 3) ovlDrawBorders(v);
#endif

#if MAP_SHOW_CITIES || MAP_SHOW_AIRPORTS
    spr.setTextSize(1);
    spr.setTextWrap(false, false);   // text near the right edge must not wrap to the left
#endif
#if MAP_SHOW_CITIES
    const uint32_t nextCity = ovlDrawPlaces(v, OVL_CITIES, OVL_CITY_COUNT, 0,
                                            g_view.zoom - 1, false);
#endif
#if MAP_SHOW_AIRPORTS
    ovlDrawPlaces(v, OVL_AIRPORTS, OVL_AIRPORT_COUNT, 0, g_view.zoom, true);
#endif
#if MAP_SHOW_CITIES
    ovlDrawPlaces(v, OVL_CITIES, OVL_CITY_COUNT, nextCity, g_view.zoom, false);
#endif
    (void)v;
}

// ══════════════════════════════════════════════════════════════
//  Background cache
//  The map (bilinear-filtered PSRAM map + borders + cities) only depends
//  on the viewport. It is rendered once per viewport change and kept as a
//  copy of the sprite (160x128x2 = 40 KB, PSRAM); every other frame just
//  copies it back and draws aircraft + UI on top.
// ══════════════════════════════════════════════════════════════
static uint16_t* s_bgCache = nullptr;
static bool      s_bgCacheFailed = false;  // allocation failed → draw every frame
static bool      s_bgValid = false;
static float     s_bgLat = 0.0f, s_bgLon = 0.0f;
static int       s_bgZoom = -1;
static int32_t   s_bgShadeMinute = -1;

void mapInvalidateCache() {
    s_bgValid = false;
}

void mapDrawBase() {
    const size_t bytes = (size_t)SCR_W * SCR_H * sizeof(uint16_t);
    uint16_t* fb = (uint16_t*)spr.getPointer();   // sprite frame buffer (16-bit)

    if (!s_bgCache && !s_bgCacheFailed && fb) {
        s_bgCache = (uint16_t*)heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_bgCache) {
            s_bgCacheFailed = true;
            Serial.println("[MAP] Background cache: no memory — map is redrawn every frame");
        }
    }

    // Night shading changes once a minute → part of the cache key
    const int32_t shadeMinute = nightShadeMinute();

    // Same viewport (and shading minute) as the cached image → reuse it
    if (s_bgCache && fb && s_bgValid &&
        g_view.zoom == s_bgZoom &&
        g_view.center_lat == s_bgLat && g_view.center_lon == s_bgLon &&
        shadeMinute == s_bgShadeMinute) {
        memcpy(fb, s_bgCache, bytes);
        return;
    }

    static bool s_shadeAnnounced = false;
    if (shadeMinute >= 0 && !s_shadeAnnounced) {
        s_shadeAnnounced = true;
        float decl, sunLon;
        sunSubsolarPoint((time_t)shadeMinute * 60 + 30, decl, sunLon);
        Serial.printf("[MAP] Night shading on (sun overhead at lat %.2f, lon %.2f)\n", decl, sunLon);
    }

    s_shadeMinute = shadeMinute;
    s_nightF = settingsNightFactor();
    const uint32_t tStart = micros();
    mapDrawBackground();
    mapDrawGrid();
    g_mapFullUs = micros() - tStart;
    if (g_mapFullUs > g_mapFullMaxUs) g_mapFullMaxUs = g_mapFullUs;

    if (s_bgCache && fb) {
        memcpy(s_bgCache, fb, bytes);
        s_bgValid = true;
        s_bgZoom = g_view.zoom;
        s_bgLat  = g_view.center_lat;
        s_bgLon  = g_view.center_lon;
        s_bgShadeMinute = shadeMinute;
    }
}
