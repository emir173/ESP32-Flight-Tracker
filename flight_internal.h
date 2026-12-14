#pragma once
// ============================================================
//  ESP32 FLIGHT TRACKER V1.2 — Shared State (Internal Header)
//
//  All .cpp files include this header.
//  Global variables are defined in the .ino file,
//  only extern declarations and data structures are here.
// ============================================================

#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <TFT_eSPI.h>
#include <U8g2lib.h>
#include <Preferences.h>
#include "flight_config.h"
#include "hardware_config.h"

// ─── RGB_FIX (BGR correction for the TFT) ───
extern TFT_eSPI tft;
extern TFT_eSprite spr;
extern uint16_t* g_psramMap;          // regional (REGION_MAP_W x REGION_MAP_H, High Res)
extern uint16_t* g_psramMapWorld;     // world (WORLD_MAP_W x WORLD_MAP_H, Low Res)
extern U8G2_SH1106_128X64_NONAME_F_HW_I2C oled;

inline uint16_t RGB_FIX(uint8_t r, uint8_t g, uint8_t b) {
    return tft.color565(b, g, r);  // BGR swap
}

// ══════════════════════════════════════════════════════════════
//  DATA STRUCTURES
// ══════════════════════════════════════════════════════════════

// Data for a single aircraft — Extracted from OpenSky states array
// OpenSky states[i] format:
//   [0] icao24, [1] callsign, [2] origin_country,
//   [5] longitude, [6] latitude, [7] baro_altitude,
//   [8] on_ground, [9] velocity, [10] true_track, [13] geo_altitude
struct Aircraft {
    char     callsign[10];   // e.g. "THY3BE" (trimmed)
    char     icao24[8];      // Transponder address
    char     country[16];    // Country of origin
    float    lon;            // Longitude (-180..180)
    float    lat;            // Latitude (-90..90)
    float    altitude;       // Altitude (meters)
    float    velocity;       // Velocity (m/s)
    float    heading;        // Heading (0-359°, north=0)
    bool     on_ground;      // Is it on the ground?
    int      screen_x;       // X pixel on screen (calculated during render)
    int      screen_y;       // Y pixel on screen
    bool     on_screen;      // Center inside the screen → selectable (drawing uses a wider margin)
    // ─── Interpolation Data ───
    float    interp_lat;     // Interpolated latitude
    float    interp_lon;     // Interpolated longitude
    uint32_t last_update_ms; // Last OpenSky data timestamp (millis)
};

// Map viewport state — navigated by user via joystick
struct Viewport {
    float center_lat;        // Center latitude
    float center_lon;        // Center longitude
    int   zoom;              // Zoom level (1-10)
};

// ─── Selected aircraft: flight path (OpenSky /tracks) + route (adsbdb) ───
// Filled by the fetch task (flight_net.cpp, netServiceFlightDetail), read by
// the renderer. Both sides hold g_aircraftMutex while touching it; the net
// side parses into its own buffer first and copies under the mutex.
// Keyed by icao24, not by index: g_aircraft[] is rebuilt on every poll.
enum DetailState : uint8_t {
    DETAIL_NONE      = 0,   // nothing requested (no selection / setting off / lookup off)
    DETAIL_LOADING   = 1,   // request pending or in progress
    DETAIL_OK        = 2,   // data valid
    DETAIL_NOT_FOUND = 3,   // server has nothing (404, empty path, no callsign)
    DETAIL_ERROR     = 4    // network / TLS / HTTP error, or rate limited
};
struct TrackPoint {
    float lat;
    float lon;
    float alt_m;            // barometric altitude (m); NaN if unknown
};
struct FlightDetail {
    char        icao24[8];              // aircraft these details belong to ("" = none)
    // Flight path
    uint8_t     trackState;             // DetailState
    uint16_t    trackCount;             // valid entries in track[]
    TrackPoint  track[FLIGHT_PATH_MAX_POINTS];   // oldest first
    // Route
    uint8_t     routeState;             // DetailState
    char        origin[5];              // IATA code, or ICAO if no IATA ("" = unknown)
    char        dest[5];
    float       originLat, originLon;   // NaN if unknown
    float       destLat, destLon;
    // Timing (millis): selection seen by the net task → path stored
    uint32_t    requestMs;
    uint32_t    trackReadyMs;           // 0 until trackState became DETAIL_OK
};
extern FlightDetail g_flightDetail;     // defined in flight_net.cpp

// ══════════════════════════════════════════════════════════════
//  GLOBAL STATE (Defined in .ino, extern here)
// ══════════════════════════════════════════════════════════════

extern SemaphoreHandle_t g_aircraftMutex; // Mutex for dual-core safe access
extern Aircraft  g_aircraft[];     // Aircraft array (MAX_AIRCRAFT)
extern int       g_aircraftCount;  // Number of active aircraft
extern Viewport  g_view;           // Current viewport
extern bool      g_soundEnabled;   // Is sound enabled (NVS_KEY_SOUND, settings page)
extern int       g_selectedIdx;    // Selected aircraft index (-1 = none)
extern int       g_joyCenterX;     // Joystick rest value X (-1 = axis disabled)
extern int       g_joyCenterY;     // Joystick rest value Y (-1 = axis disabled)
extern bool      g_dataValid;      // Has data been received from OpenSky?
extern uint32_t  g_lastUpdate_ms;  // Last successful poll time
extern volatile bool g_polling;    // Is currently polling? (UPDATING indicator; written on Core 0)

// ─── Color Palette (Assigned in flight_map.cpp mapSetupColors()) ───
extern uint16_t COL_BG;
extern uint16_t COL_OCEAN;
extern uint16_t COL_LAND;
extern uint16_t COL_BORDER;
extern uint16_t COL_ACCENT;
extern uint16_t COL_WHITE;
extern uint16_t COL_GRAY;
extern uint16_t COL_DARK_GRAY;
extern uint16_t COL_BLACK;
extern uint16_t COL_JET;
extern uint16_t COL_PROP;
extern uint16_t COL_GROUND;
extern uint16_t COL_SELECTED;
extern uint16_t COL_DANGER;

// ══════════════════════════════════════════════════════════════
//  MODULE APIs
// ══════════════════════════════════════════════════════════════

// flight_net.cpp
bool netConnectWiFi();
void netBeginWiFi();                   // Non-blocking WiFi start (parallel SD loading)
bool netWaitWiFi();                    // Wait for WiFi to connect (blocking)
void netBeginNTP();                    // Non-blocking NTP start
bool netIsConnected();
void netMaintain();
bool netFetchAircraft();              // Fetch and parse aircraft from OpenSky
void netGetTime(char *buf, int len);  // Real time "HH:MM:SS"
bool netIsNTPSynced();                // Is NTP synced?
void netServiceFlightDetail();        // Fetch task, every loop turn: path/route for the selection

// flight_map.cpp
void mapSetupColors();
void mapDrawBackground();             // Ocean + continents (simple)
void mapDrawGrid();                   // Borders + city labels
void mapDrawBase();                   // Map + borders + cities, cached per viewport
void mapInvalidateCache();            // Force a full map redraw on the next frame
void latLonToScreen(float lat, float lon, int &sx, int &sy);  // Projection
bool screenToLatLon(int sx, int sy, float &lat, float &lon);  // Inverse
void mapGetViewBounds(float &latMin, float &latMax, float &lonMin, float &lonMax);
float mapPixelsPerDegree();           // Screen pixels per degree at the current zoom
extern uint32_t g_mapFullUs;          // last full map redraw (background + overlay), µs
extern uint32_t g_mapFullMaxUs;       // longest full map redraw since boot, µs

// flight_render.cpp
void renderSetup();
void renderDrawAll();                 // TFT: map + aircraft + UI
void renderDrawAircraft(const Aircraft &a, bool selected);
void renderDrawSelectionBox();        // Highlight for selected aircraft
void renderDrawConnecting();
void renderDrawOffline();
void renderOLEDInfo();                // OLED: selected aircraft details
void renderOLEDSummary();             // OLED: total aircraft count
void renderOLEDOff();
void renderMarkOLEDReady();
extern int  g_flightPathSegs;         // flight path segments drawn in the last map frame (0 = none)

// flight_control.cpp
void ctrlLoadView();                  // Read viewport + sound from NVS
void ctrlSaveView();                  // Save viewport to NVS
void ctrlHandleJoystick();            // Handle map panning via joystick
void ctrlHandleButtons();             // Process BTN_A/B/C/D
void ctrlSelectNearest();             // Select nearest aircraft on screen
bool ctrlTakeRedrawRequest();         // An input changed the screen → draw now (clears the request)

// flight_settings.cpp — settings page (BTN_D), saved in NVS.
// Sound lives in g_soundEnabled; the rest here.
struct UserSettings {
    uint8_t nightShade;   // 0 off, 1 light, 2 medium, 3 dark
    uint8_t scaleBar;     // 0 off, 1 km, 2 miles
    bool    hideGround;   // hide aircraft that are on the ground
    bool    flightPath;   // flight path + route of the selected aircraft (network lookups)
};
extern UserSettings g_settings;
void settingsLoad();                       // setup(): read from NVS (defaults: flight_config.h)
bool settingsIsOpen();
void settingsToggle();                     // BTN_D: open / close (closing saves changes)
bool settingsNavigate(int dirX, int dirY, uint32_t now);  // joystick in the menu; true = changed
void settingsDraw();                       // draw the page into spr (caller pushes it)
uint32_t settingsNightFactor();            // night-side brightness 1..256, 0 = no shading

// flight_test.cpp — serial test commands (TEST_HOOKS=1). With TEST_HOOKS=0
// these are empty inline stubs and compile to nothing.
#if TEST_HOOKS
void testPoll();                                  // loop(): read test commands
bool testButtonHeld(uint8_t pin, uint32_t now);   // virtual press active on pin?
void testJoyOverride(int &rawX, int &rawY);       // virtual joystick deflection
void testOnInput(char what);                      // input applied: 'A'..'D', 'S', 'J'
void testOnFrameDone(uint32_t renderUs);          // renderDrawAll pushed a frame
#else
inline void testPoll() {}
inline bool testButtonHeld(uint8_t, uint32_t) { return false; }
inline void testJoyOverride(int &, int &) {}
inline void testOnInput(char) {}
inline void testOnFrameDone(uint32_t) {}
#endif

// ─── Helper: trim callsign (remove whitespaces) ───
inline void trimCallsign(char *dst, const char *src, int len) {
    int j = 0;
    for (int i = 0; src[i] && j < len - 1; i++) {
        if (src[i] != ' ') dst[j++] = src[i];
    }
    dst[j] = '\0';
}
