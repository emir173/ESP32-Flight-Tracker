#pragma once
// ============================================================
//  ESP32 FLIGHT TRACKER — Configuration File
//
//  Live aircraft from the OpenSky Network API on a TFT map + OLED.
//  OpenSky works without an account (anonymous, slower updates).
//
//  QUICK START — only the first three sections need your attention:
//    1. WiFi                 → your network name and password
//    2. OpenSky credentials  → optional, faster updates
//    3. Your region          → where the map starts, which area is fetched,
//                              your time zone
//    Everything under "ADVANCED SETTINGS" can stay as it is.
//    Then copy regional.bin + world.bin to the SD card and upload.
//
//  WHERE TO PUT YOUR PASSWORDS — pick ONE way:
//    a) Simple: type them directly into this file (sections 1 and 2).
//    b) Safer when you use git: copy flight_secrets.h.example to
//       flight_secrets.h (same folder) and put them there. That file is
//       listed in .gitignore, so it is never committed. Every value
//       defined in flight_secrets.h overrides the one in this file.
//
//  LIBRARY REQUIREMENTS:
//    TFT_eSPI, U8g2
//    (ArduinoJson is NOT needed — flight_net.cpp has its own small parser)
// ============================================================

// Optional, git-ignored credentials file (see "WHERE TO PUT YOUR PASSWORDS")
#if defined(__has_include)
#  if __has_include("flight_secrets.h")
#    include "flight_secrets.h"
#    define FLIGHT_SECRETS_FILE_USED 1
#  endif
#endif


// ════════════════════════════════════════════════════════════
//  1. WiFi
// ════════════════════════════════════════════════════════════
// The ESP32-S3 supports 2.4 GHz WiFi ONLY. A 5 GHz-only network is never
// found — on dual-band routers use the 2.4 GHz network name.
// The SSID is case-sensitive.
#ifndef WIFI_SSID
#define WIFI_SSID       "YOUR_WIFI_SSID"
#endif
#ifndef WIFI_PASSWORD
#define WIFI_PASSWORD   "YOUR_WIFI_PASSWORD"
#endif


// ════════════════════════════════════════════════════════════
//  2. OpenSky credentials — ALL OPTIONAL
// ════════════════════════════════════════════════════════════
// Authentication mode, by priority:
//   1. OAuth2    — OPENSKY_CLIENT_ID and OPENSKY_CLIENT_SECRET both filled
//   2. Basic     — OPENSKY_USER and OPENSKY_PASS both filled (legacy accounts)
//   3. Anonymous — everything empty (""): one request per OPENSKY_ANON_POLL_MS
// A pair with only one value filled is ignored (a warning is printed on the
// serial monitor).
//
// OAuth2 (current OpenSky accounts): register at https://opensky-network.org,
// then on https://opensky-network.org/my-opensky/account create an
// "API client" and copy its client_id / client_secret here.
// The tracker requests an access token (client credentials grant), caches it
// (lifetime ~30 min), renews it shortly before it expires or after an HTTP 401,
// and sends it as "Authorization: Bearer <token>".
// NOTE: OpenSky's docs say Basic Auth is no longer accepted; it is kept only
// for old accounts that may still work. Wrong credentials → HTTP 401 / no data.
#ifndef OPENSKY_CLIENT_ID
#define OPENSKY_CLIENT_ID     ""
#endif
#ifndef OPENSKY_CLIENT_SECRET
#define OPENSKY_CLIENT_SECRET ""
#endif
#ifndef OPENSKY_USER
#define OPENSKY_USER          ""
#endif
#ifndef OPENSKY_PASS
#define OPENSKY_PASS          ""
#endif


// ════════════════════════════════════════════════════════════
//  3. Your region
// ════════════════════════════════════════════════════════════
// The defaults show Turkey and its surroundings. To use the tracker
// elsewhere, change the map start position, the data area and the time zone.

// ─── Map start position ───
// Used on the very first boot and after a view reset; afterwards the last
// position/zoom is restored from flash (NVS).
// Default: central Turkey.
#define DEFAULT_CENTER_LAT  39.5f   // Default center latitude
#define DEFAULT_CENTER_LON  32.0f   // Default center longitude
#define DEFAULT_ZOOM        6       // 1=world, 10=city (6 is good for country level)

// ─── Detailed map (regional.bin on the SD card) ───
// regional.bin is a high-resolution map of one rectangle of the world.
// Outside it only the low-resolution world map (world.bin) is drawn.
// These six values MUST describe the regional.bin on your SD card: its edges
// in degrees and its size in pixels. The default file covers Europe / the
// Middle East (lat 25..55, lon 10..60, 2560 x 1280 px).
// To get a detailed map of your own area, create a new regional.bin with
// tools/generate_map.py — it prints the six lines to paste here.
// Limits (checked when compiling): south < north, west < east, the area must
// not cross the 180° meridian, and width x height x 2 bytes must fit in
// 7 MB of PSRAM (e.g. 2560 x 1280 = 6.25 MB).
#define REGION_MAP_LAT_MIN  25.0f   // South edge (degrees, -90..90)
#define REGION_MAP_LAT_MAX  55.0f   // North edge (degrees, -90..90)
#define REGION_MAP_LON_MIN  10.0f   // West edge  (degrees, -180..180)
#define REGION_MAP_LON_MAX  60.0f   // East edge  (degrees, -180..180)
#define REGION_MAP_W        2560    // Width of regional.bin in pixels
#define REGION_MAP_H        1280    // Height of regional.bin in pixels

// ─── Data area (bounding box requested from OpenSky) ───
// FIXED area, independent of the view: zooming or panning does not change
// what is fetched, only what is drawn. Aircraft outside it are never shown.
// Credit cost per request depends on the area (degrees lat x degrees lon):
//      0 –  25 sq°  → 1 credit        100 – 400 sq° → 3 credits
//     25 – 100 sq°  → 2 credits       over 400 sq°  → 4 credits
// Daily budget: anonymous 400 credits (per IP), registered user 4000.
// Default: 11° x 24° = 264 sq° → 3 credits per request.
// A smaller box costs fewer credits; if you change it, check the
// "Polling" numbers under ADVANCED SETTINGS against your daily budget.
#define DATA_BBOX_LAT_MIN  33.0f   // South: Eastern Mediterranean
#define DATA_BBOX_LAT_MAX  44.0f   // North: Black Sea
#define DATA_BBOX_LON_MIN  23.0f   // West: Aegean
#define DATA_BBOX_LON_MAX  47.0f   // East: Caucasus

// ─── Time zone (clock on the status bar) ───
// The time comes from NTP after WiFi connects (the ESP32 has no RTC battery).
// Whole hours only. Examples: London 0, Berlin 1, Istanbul 3, New York -5.
#define NTP_TZ_OFFSET   3       // UTC offset in hours (Turkey: UTC+3)
#define NTP_TZ_DST      0       // Add 1 while daylight saving time is active


// ════════════════════════════════════════════════════════════
//  ADVANCED SETTINGS — normally no need to change anything below
// ════════════════════════════════════════════════════════════

// ─── WiFi timing ───
#define WIFI_TIMEOUT_MS 15000
// Reconnect retry interval. Keep it >= 20 s: a shorter interval interrupts
// an association/DHCP that is still in progress on slow access points.
#define WIFI_RETRY_MS   30000

// ─── OpenSky Network API endpoint ───
#define OPENSKY_HOST     "opensky-network.org"
#define OPENSKY_PORT     443               // HTTPS is required
#define OPENSKY_PATH     "/api/states/all"

// OAuth2 token endpoint (OpenSky Keycloak)
#define OPENSKY_AUTH_HOST "auth.opensky-network.org"
#define OPENSKY_AUTH_PATH "/auth/realms/opensky-network/protocol/openid-connect/token"
// Renew the token this many seconds before it expires
#define OPENSKY_TOKEN_MARGIN_S  60
// Token request rejected by the server (e.g. wrong client_id/secret):
// no new token request for this long (requests without a token are skipped)
#define OPENSKY_TOKEN_RETRY_MS  300000   // 5 minutes

// ─── TLS certificate verification ───
// 1 = verify the OpenSky servers' certificates against the CA certificate
//     bundle built into arduino-esp32 3.3.12+ (protects your client secret /
//     password from a man-in-the-middle). Needs the correct time, so
//     requests are skipped until NTP has synced (a few seconds after WiFi
//     connects).
// 0 = no verification (setInsecure). Use only if verification fails on your
//     network, e.g. behind a TLS-inspecting proxy.
#define OPENSKY_TLS_VERIFY 1

// ─── Polling ───
// How often to fetch data from OpenSky (ms) — used in OAuth2 / Basic mode.
// Registered (4000 credits/day): 120 sec = 720 requests x 3 credits
// = 2160 credits/day (safe). Going below ~70 s exhausts the daily credits.
#define POLL_INTERVAL_MS 120000    // 2 minutes — safe limit
// Anonymous (no credentials): real requests are sent at most this often,
// even though the fetch task still calls netFetchAircraft() every
// POLL_INTERVAL_MS. 15 min = 96 requests x 3 credits = 288 (< 400/day).
// The first request after boot is never throttled.
#define OPENSKY_ANON_POLL_MS 900000   // 15 minutes
// Back-off: after HTTP 429 (rate limited), HTTP 5xx (server trouble) or a
// rejected Basic/anonymous request (401/403), no requests are sent for this
// long. If the server sends X-Rate-Limit-Retry-After-Seconds or Retry-After,
// that value is used, clamped to [OPENSKY_BACKOFF_MS, OPENSKY_BACKOFF_MAX_MS].
// Never blocks: skipped fetches return immediately.
#define OPENSKY_BACKOFF_MS     300000   // 5 minutes
#define OPENSKY_BACKOFF_MAX_MS 3600000  // 1 hour

// ─── Display ───
// Map rendering interval (ms) — keeps joystick panning smooth.
// 100 ms (10 FPS) is enough since flight data changes slowly.
#define RENDER_INTERVAL_MS 100
#define MAX_AIRCRAFT       200     // aircraft kept per update (internal RAM is sufficient)

// Screen dimensions
#define SCR_W 160
#define SCR_H 128

// Aircraft size: at this zoom and below the aircraft are drawn smaller
// (11x11 instead of 15x15 px), so busy areas stay readable when zoomed out.
// 0 = always the large aircraft.
#define PLANE_SMALL_MAX_ZOOM 6

// World map (world.bin on the SD card): whole world, lat -90..90,
// lon -180..180. Only change this together with a new world.bin.
#define WORLD_MAP_W 512
#define WORLD_MAP_H 256

// Map overlay: country borders, city names and airports (+ IATA code),
// drawn over the map. The data (flight_overlay.h) is generated by
// tools/generate_overlay.py from Natural Earth and OurAirports.
// 1 = shown, 0 = hidden. Overlapping labels are left out automatically.
#define MAP_SHOW_BORDERS   1
#define MAP_SHOW_CITIES    1
#define MAP_SHOW_AIRPORTS  1

// ─── Settings page (BTN_D) — first-boot defaults ───
// These can be changed on the device (BTN_D opens the settings page) and
// are then saved in flash; the values here are only used until then.
//  Night shade: the night side of the map is drawn darker, with a soft
//               twilight edge (needs the NTP clock; updated once a minute).
//  Scale bar:   bottom-left distance bar (east-west, at the latitude of
//               the screen centre) and a north arrow top right.
#define DEFAULT_SOUND        1     // 1 = on, 0 = off
#define DEFAULT_NIGHT_SHADE  2     // 0 = off, 1 = light, 2 = medium, 3 = dark
#define DEFAULT_SCALE_BAR    1     // 0 = off, 1 = km, 2 = miles
#define DEFAULT_HIDE_GROUND  0     // 1 = hide aircraft that are on the ground
#define DEFAULT_FLIGHT_PATH  1     // 1 = on, 0 = off (flight path + route, see below)

// ─── Flight path + route (selected aircraft) ───
// When an aircraft is selected, the fetch task asks two servers once:
//  - OpenSky /tracks: the path flown so far on this flight, drawn as a line
//    coloured by altitude. Uses the same account as the map data but its
//    own credit bucket (4 credits per request: anonymous 400/day ≈ 100
//    selections, registered 4000/day), so the map polling is not affected.
//    OpenSky calls this endpoint experimental: if it fails, there is simply
//    no path.
//  - adsbdb.com: origin and destination airport for the callsign (e.g.
//    "IST>ICN" in the info box). Route data by David Taylor and Jim Mason
//    via adsbdb; it is only shown, never stored. Set ROUTE_LOOKUP_HOST to ""
//    to turn the route lookup off.
// Both can be switched off on the settings page ("Flight path").
#define OPENSKY_TRACKS_PATH     "/api/tracks/all"   // ?icao24=<hex>&time=0
#define ROUTE_LOOKUP_HOST       "api.adsbdb.com"    // "" = no route lookup
#define ROUTE_LOOKUP_PATH       "/v0/callsign/"     // + callsign
#define FLIGHT_PATH_REFRESH_MS  300000   // refetch the path while still selected (5 min)
#define FLIGHT_PATH_REUSE_MS    60000    // same aircraft selected again within this → no new request
#define FLIGHT_PATH_RETRY_MS    60000    // after an error, retry once this much later if still selected
#define FLIGHT_PATH_MAX_POINTS  256      // longer paths are thinned out to fit
// Plausibility check: the route database is keyed by callsign and is
// sometimes stale (e.g. "GRU>SCL" for an aircraft over Turkey). A route is
// hidden (the country is shown instead) when the aircraft is too far off it:
//   dist(aircraft, origin) + dist(aircraft, dest)
//     > ROUTE_MAX_DETOUR * dist(origin, dest) + ROUTE_DETOUR_SLACK_KM
// 1.3 still allows long detours around closed airspace.
#define ROUTE_MAX_DETOUR        1.3f
#define ROUTE_DETOUR_SLACK_KM   200.0f

// ─── Joystick ───
// 12-bit ADC: a centered stick reads ~2048. A rest reading outside
// NOMINAL ± TOLERANCE means the stick is held, unplugged or unpowered;
// that axis is then ignored until it reads a plausible rest value.
// The tolerance must stay below the pan dead zone (JOY_DEADZONE = 500 in
// flight_control.cpp): a stick that is slightly deflected while its rest
// value is taken must still read inside the dead zone once released, or
// the map would pan forever. flight_control.cpp therefore clamps this
// value to at most 400 (JOY_REST_TOLERANCE); a larger value has no effect.
#define JOY_ADC_NOMINAL    2048
#define JOY_ADC_TOLERANCE  400

// ─── Hardware Pins ───
// (Come from hardware_config.h)
// TFT_CS, SD_CS, JOY_X, JOY_Y, JOY_SW, BTN_A..D, BUZZER, I2C_SDA/SCL

// ─── NVS Keys ───
// Last map position/zoom is saved — so device starts where you left off
#define NVS_NAMESPACE     "flight"
#define NVS_KEY_LAT       "lat"
#define NVS_KEY_LON       "lon"
#define NVS_KEY_ZOOM      "zoom"
#define NVS_KEY_SOUND     "snd"
#define NVS_KEY_NIGHT     "night"
#define NVS_KEY_SCALE     "scale"
#define NVS_KEY_PATH      "path"
#define NVS_KEY_GROUND    "ground"

// ─── NTP servers ───
#define NTP_SERVER1     "pool.ntp.org"
#define NTP_SERVER2     "time.google.com"

// ─── Debug: render timing ───
// 1 = print the average TFT frame time (map / aircraft+UI / push) to the
// serial monitor every 5 s. Useful when tuning performance.
#ifndef DEBUG_RENDER_TIMING
#define DEBUG_RENDER_TIMING 0
#endif

// ─── Test hooks (for developers) ───
// 1 = accept test commands on the serial port: virtual button presses and
// joystick moves, setting the view, state queries and screenshots. Used by
// tools/device_test.py to check input latency and the screen automatically.
// Leave at 0 for normal use.
#ifndef TEST_HOOKS
#define TEST_HOOKS 0
#endif

// ─── Version ───
#define FLIGHT_VERSION "v1.2"
