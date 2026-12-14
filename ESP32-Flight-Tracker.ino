// ============================================================
//  ESP32 FLIGHT TRACKER V1.2 — OpenSky Network Aircraft Tracking
//  ESP32-S3 N16R8 · 160x128 TFT + 128x64 OLED
//
//  Fetches real aircraft data from the OpenSky API.
//
//  Controls:
//    Joystick <> : Pan map (East/West)
//    Joystick ^v : Pan map (North/South)
//    Joystick SW : Reset viewport to default center
//    BTN_A : Zoom in (+)
//    BTN_B : Zoom out (-)
//    BTN_C : Select nearest aircraft / Deselect
//    BTN_D : Settings page (sound, night shade, scale bar, ground
//            aircraft, flight path) — stick selects/changes, BTN_D saves and closes
//
//  Libraries: TFT_eSPI, U8g2 (ArduinoJson is NOT required —
//  the OpenSky response is parsed by a built-in manual parser)
// ============================================================

#include "flight_internal.h"
#include <SPI.h>
#include <SD.h>
#include <esp_heap_caps.h>

// Defined in flight_control.cpp — the same rest-position check is used
// there to enable an axis later, so both places stay consistent.
bool ctrlJoyRestPlausible(int raw);

// ══════════════════════════════════════════════════════════════
//  GLOBAL DEFINITIONS
// ══════════════════════════════════════════════════════════════
TFT_eSPI tft = TFT_eSPI();
TFT_eSprite spr = TFT_eSprite(&tft);
uint16_t* g_psramMap = NULL;
uint16_t* g_psramMapWorld = NULL;
U8G2_SH1106_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);

Aircraft  g_aircraft[MAX_AIRCRAFT];
int       g_aircraftCount = 0;
Viewport  g_view;
bool      g_soundEnabled = true;
int       g_selectedIdx = -1;
int       g_joyCenterX = 0;
int       g_joyCenterY = 0;
bool      g_dataValid = false;
uint32_t  g_lastUpdate_ms = 0;
// Written by the fetch task (Core 0), read by the renderer (Core 1) → volatile
volatile bool g_polling = false;   // UPDATING indicator during poll
SemaphoreHandle_t g_aircraftMutex = NULL;
TaskHandle_t g_fetchTaskHandle = NULL;

// ─── Poll timer ───
// Written by the fetch task (Core 0), read by loop() (Core 1) → volatile
static volatile uint32_t s_lastPoll = 0;
static volatile bool     s_firstPollDone = false;

// Until the first data has arrived, a failed fetch (e.g. a short WiFi
// drop right after connecting) is retried after this delay instead of a
// full POLL_INTERVAL_MS. Safe: HTTP 429 back-off and the anonymous-mode
// request limit are enforced inside flight_net.cpp.
static const uint32_t FIRST_POLL_RETRY_MS =
    ((uint32_t)POLL_INTERVAL_MS < 15000UL) ? (uint32_t)POLL_INTERVAL_MS : 15000UL;

// ─── Render timer ───
static uint32_t s_lastRender = 0;

// ─── Joystick calibration ───
// 16 samples at rest should be nearly identical; a larger spread means
// the stick was moving (or the input is floating) → axis disabled.
static const int JOY_CAL_SAMPLES    = 16;
static const int JOY_CAL_MAX_SPREAD = 150;   // ADC counts (max - min)

// ─── Expected map file sizes (RGB565, 2 bytes/pixel) ───
// Derived from flight_config.h — the renderer uses the same dimensions.
static const size_t REGIONAL_MAP_BYTES =
    (size_t)(REGION_MAP_W) * (size_t)(REGION_MAP_H) * 2;          // default 6553600
static const size_t WORLD_MAP_BYTES =
    (size_t)WORLD_MAP_W * (size_t)WORLD_MAP_H * 2;                // default 262144

// ══════════════════════════════════════════════════════════════
//  loadMapToPsram — Read a raw RGB565 map from SD into PSRAM
//  DIRECT to PSRAM in 64KB chunks (no intermediate buffer),
//  vTaskDelay gives time to the WiFi task.
//  Returns NULL if the file is missing, has the wrong size,
//  PSRAM is insufficient or the read is short.
//  w/h/sizeHint are only used in the wrong-size error message.
// ══════════════════════════════════════════════════════════════
static uint16_t* loadMapToPsram(const char* path, size_t expectedBytes,
                                int w, int h, const char* sizeHint) {
    if (!SD.exists(path)) {
        Serial.printf("[SETUP] %s not found!\n", path);
        return NULL;
    }
    File f = SD.open(path, FILE_READ);
    if (!f) {
        Serial.printf("[SETUP] ERROR: cannot open %s\n", path);
        return NULL;
    }
    size_t mapSize = f.size();
    Serial.printf("[SETUP] %s: %u bytes\n", path, (unsigned)mapSize);
    if (mapSize != expectedBytes) {
        Serial.printf("[SETUP] ERROR: %s has wrong size: %u bytes, expected %u "
                      "(%d x %d px x 2 bytes) — map ignored\n",
                      path, (unsigned)mapSize, (unsigned)expectedBytes, w, h);
        Serial.printf("[SETUP]        %s\n", sizeHint);
        f.close();
        return NULL;
    }

    // 32-bit aligned: memcpy uses word-aligned optimizations
    uint16_t* buf = (uint16_t*)heap_caps_malloc(mapSize,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_32BIT);
    if (!buf) {
        Serial.printf("[SETUP] ERROR: Insufficient PSRAM for %s!\n", path);
        f.close();
        return NULL;
    }

    uint32_t mapStart = millis();
    size_t offset = 0;
    uint8_t *dst = (uint8_t*)buf;
    while (offset < mapSize) {
        // 64KB chunk — larger chunk = less SPI command overhead
        size_t chunk = (mapSize - offset < 65536) ? (mapSize - offset) : 65536;
        size_t got = f.read(dst + offset, chunk);
        if (got == 0) break;
        offset += got;
        vTaskDelay(1);  // Feed WDT + advance WiFi task
    }
    f.close();

    if (offset != mapSize) {
        Serial.printf("[SETUP] ERROR: short read on %s (%u of %u bytes) — map ignored\n",
                      path, (unsigned)offset, (unsigned)mapSize);
        heap_caps_free(buf);
        return NULL;
    }
    Serial.printf("[SETUP] %s loaded to PSRAM (%.2f s)\n",
                  path, (millis() - mapStart) / 1000.0);
    return buf;
}

// ══════════════════════════════════════════════════════════════
//  calibrateJoyAxis — Averaged ADC rest value for one joystick axis
//  Returns -1 if the samples are not a plausible rest position: the
//  average is too far from JOY_ADC_NOMINAL (stick held, unplugged or
//  unpowered) or the samples spread too much (stick moving, floating
//  input). The axis is then ignored until it reads a plausible rest
//  value (see ctrlHandleJoystick) — using a fixed 2048 instead would
//  make a disconnected stick pan forever.
// ══════════════════════════════════════════════════════════════
static int calibrateJoyAxis(int pin, const char* name) {
    long sum = 0;
    int vmin = 4095, vmax = 0;
    for (int i = 0; i < JOY_CAL_SAMPLES; i++) {
        int v = analogRead(pin);
        sum += v;
        if (v < vmin) vmin = v;
        if (v > vmax) vmax = v;
        delay(2);
    }
    int center = (int)(sum / JOY_CAL_SAMPLES);
    int spread = vmax - vmin;
    if (spread > JOY_CAL_MAX_SPREAD) {
        Serial.printf("[SETUP] Joystick %s unstable at boot (avg %d, spread %d > %d) — "
                      "axis disabled until it reads a rest value. "
                      "Do not touch the stick while booting; check wiring.\n",
                      name, center, spread, JOY_CAL_MAX_SPREAD);
        return -1;
    }
    if (!ctrlJoyRestPlausible(center)) {
        Serial.printf("[SETUP] Joystick %s reads %d (expected ~%d at rest) — "
                      "axis disabled until it reads a rest value. "
                      "Check joystick wiring/power.\n",
                      name, center, JOY_ADC_NOMINAL);
        return -1;
    }
    Serial.printf("[SETUP] Joystick %s center: %d (spread %d)\n", name, center, spread);
    return center;
}

// ══════════════════════════════════════════════════════════════
//  beginSD — SD.begin with falling SPI clock
//  Some cards / modules / long wires fail at 40 MHz.
// ══════════════════════════════════════════════════════════════
static bool beginSD() {
    static const uint32_t freqs[] = { 40000000, 20000000, 10000000, 4000000 };
    for (size_t i = 0; i < sizeof(freqs) / sizeof(freqs[0]); i++) {
        if (SD.begin(SD_CS, SPI, freqs[i])) {
            if (SD.cardType() == CARD_NONE) {
                SD.end();
                continue;
            }
            Serial.printf("[SETUP] SD Card OK at %u MHz (%llu MB)\n",
                          (unsigned)(freqs[i] / 1000000),
                          (unsigned long long)(SD.cardSize() / (1024ULL * 1024ULL)));
            return true;
        }
        SD.end();
        delay(100);
    }
    Serial.println("[SETUP] SD Card FAILED at 40/20/10/4 MHz — card missing, "
                   "not FAT32, or wiring problem (no maps)");
    return false;
}

// ══════════════════════════════════════════════════════════════
//  netFetchTask — Background OpenSky polling (Core 0)
//  Also performs the FIRST poll (TLS needs the 16KB stack of
//  this task, the loopTask stack is too small).
// ══════════════════════════════════════════════════════════════
void netFetchTask(void *pvParameters) {
    (void)pvParameters;
    // s_lastPoll is backdated by POLL_INTERVAL_MS in setup()
    // → the first poll runs as soon as WiFi is up.
    uint32_t interval = POLL_INTERVAL_MS;
    while (1) {
        if (millis() - s_lastPoll >= interval && netIsConnected()) {
            g_polling = true;
            bool ok = netFetchAircraft();
            g_polling = false;
            s_lastPoll = millis();
            if (ok) {
                s_firstPollDone = true;
            }
            if (s_firstPollDone) {
                interval = POLL_INTERVAL_MS;
            } else {
                interval = FIRST_POLL_RETRY_MS;
                Serial.printf("[NET] No data yet — retrying in %u s\n",
                              (unsigned)(FIRST_POLL_RETRY_MS / 1000));
            }
        }
        // Path + route of the selected aircraft (at most one request per turn,
        // after the map request when both are due)
        if (netIsConnected()) {
            netServiceFlightDetail();
        }
        vTaskDelay(pdMS_TO_TICKS(100)); // Check every 100ms
    }
}

// ══════════════════════════════════════════════════════════════
//  setup — Hardware init + WiFi + initial data
// ══════════════════════════════════════════════════════════════
void setup() {
#if ARDUINO_USB_MODE && ARDUINO_USB_CDC_ON_BOOT
    // USB Serial/JTAG (USB Mode "Hardware CDC"): when the board is plugged
    // into a PC but no serial monitor is reading, the core waits up to
    // 20 x tx-timeout (default 100 ms → 2 s) in EVERY print once the TX
    // buffer is full — the screen freezes and button presses are lost.
    // Wait at most 1 ms per try instead (unread output is dropped), and use
    // a bigger buffer so bursts survive while a monitor is open.
    Serial.setTxBufferSize(4096);
    Serial.setTxTimeoutMs(1);
#endif
    Serial.begin(115200);
    delay(300);
    Serial.println();
    Serial.println("==================================");
    Serial.println("  ESP32 FLIGHT TRACKER starting...");
    Serial.println("==================================");

    // ─── PSRAM (maps and the OpenSky network buffer live here) ───
    if (psramFound()) {
        Serial.printf("[SETUP] PSRAM: %u KB (free %u KB)\n",
                      (unsigned)(ESP.getPsramSize() / 1024),
                      (unsigned)(ESP.getFreePsram() / 1024));
    } else {
        Serial.println("[SETUP] WARNING: no PSRAM found — maps and the OpenSky network "
                       "buffer require PSRAM. Check Tools > PSRAM (OPI PSRAM for N16R8 / N8R8).");
    }
    Serial.flush();

    g_aircraftMutex = xSemaphoreCreateMutex();
    if (g_aircraftMutex == NULL) {
        Serial.println("[SETUP] ERROR: xSemaphoreCreateMutex failed (out of RAM) — "
                       "aircraft data is not protected between cores!");
    }

    // ─── Pin modes ───
    pinMode(BTN_A, INPUT_PULLUP);
    pinMode(BTN_B, INPUT_PULLUP);
    pinMode(BTN_C, INPUT_PULLUP);
    pinMode(BTN_D, INPUT_PULLUP);
    pinMode(JOY_SW, INPUT_PULLUP);
    pinMode(BUZZER, OUTPUT);
    digitalWrite(BUZZER, LOW);
#if TFT_CS >= 0
    pinMode(TFT_CS, OUTPUT); digitalWrite(TFT_CS, HIGH);
#endif
    pinMode(SD_CS, OUTPUT); digitalWrite(SD_CS, HIGH);

    // ─── ADC (joystick): 12-bit, full 0..3.3 V range ───
    // Set explicitly — the calibration below and JOY_ADC_NOMINAL (2048)
    // assume a 12-bit reading.
    analogReadResolution(12);
    analogSetAttenuation(ADC_11db);

    // ─── I2C (OLED) ───
    Wire.begin(I2C_SDA, I2C_SCL);
    Wire.setClock(400000);

    SPI.begin(SPI_SCK, SPI_MISO, SPI_MOSI, -1);
    delay(20);

    // ─── Start WiFi NOW (non-blocking) — during SD card loading
    //    It will connect in the background. WiFi uses radio, SD uses SPI
    //    → No conflicts, they run in parallel!
    Serial.println("[SETUP] WiFi starting in background...");
    netBeginWiFi();

    // SD Card Init (40 → 4 MHz fallback) & Loading into PSRAM
    if (beginSD()) {
        // Regional map (size/area from flight_config.h, default 2560x1280,
        // 6.25 MB) and world map (WORLD_MAP_W x WORLD_MAP_H, 256 KB).
        // Size + read length are validated; on any error the pointer stays NULL
        g_psramMap = loadMapToPsram("/regional.bin", REGIONAL_MAP_BYTES,
            REGION_MAP_W, REGION_MAP_H,
            "REGION_MAP_W / REGION_MAP_H in flight_config.h must match regional.bin "
            "(tools/generate_map.py prints the right values).");
        g_psramMapWorld = loadMapToPsram("/world.bin", WORLD_MAP_BYTES,
            WORLD_MAP_W, WORLD_MAP_H,
            "Copy world.bin from the SD_Card_Files folder again.");
        SD.end();
    }
    pinMode(SD_CS, OUTPUT);
    digitalWrite(SD_CS, HIGH);
    SPI.end();

    Serial.println("[SETUP] TFT init...");
    tft.init();
    tft.setRotation(1);
    tft.setSwapBytes(true);
    tft.fillScreen(TFT_BLACK);

    // Create Sprite (160x128 = 40KB RAM)
    void* ptr = spr.createSprite(SCR_W, SCR_H);
    if (!ptr) {
        Serial.println("[SETUP] ERROR: Insufficient RAM for sprite!");
        tft.setTextWrap(false, false);
        tft.setTextSize(2);
        tft.setTextColor(RGB_FIX(255, 50, 50), TFT_BLACK);
        tft.setCursor(20, 46);
        tft.print("OUT OF RAM");
        tft.setTextSize(1);
        tft.setTextColor(TFT_WHITE, TFT_BLACK);
        tft.setCursor(23, 70);
        tft.print("Sprite alloc failed");
    } else {
        spr.setSwapBytes(true);
        spr.setTextWrap(false, false);
    }

    Serial.println("[SETUP] TFT OK");
    Serial.flush();

    // ─── Color palette ───
    mapSetupColors();

    // ─── Read viewport + settings from NVS ───
    ctrlLoadView();
    settingsLoad();
    Serial.printf("[SETUP] Viewport: lat=%.2f lon=%.2f zoom=%d | sound %s, night shade %u, "
                  "scale bar %u, hide ground %s, flight path %s\n",
                  g_view.center_lat, g_view.center_lon, g_view.zoom,
                  g_soundEnabled ? "on" : "off", g_settings.nightShade,
                  g_settings.scaleBar, g_settings.hideGround ? "yes" : "no",
                  g_settings.flightPath ? "on" : "off");

    // ─── Joystick calibration ───
    // Average several samples; an axis that is not at rest (or not
    // connected) is disabled (-1) until it reads a plausible rest value.
    delay(50);
    g_joyCenterX = calibrateJoyAxis(JOY_X, "X");
    g_joyCenterY = calibrateJoyAxis(JOY_Y, "Y");

    // ─── Show map IMMEDIATELY if available (no planes), else connecting screen ───
    if (g_psramMap || g_psramMapWorld) {
        renderDrawAll();  // Map + grid, no aircraft
        Serial.println("[SETUP] Map displayed (waiting for aircraft)");
    } else {
        renderDrawConnecting();
    }

    // ─── Init OLED ───
    renderSetup();
    renderOLEDSummary();

    // ─── WiFi: NOT awaited here ───
    // It keeps connecting in the background (started above). The map and
    // controls are usable right away; netMaintain() in loop() logs the
    // connection (or diagnoses a timeout) and the fetch task polls OpenSky
    // as soon as WiFi is up. The screen shown until then is chosen in loop().
    Serial.printf("[SETUP] COMPLETE (%.1f s) - loop starting, WiFi %s\n",
                  millis() / 1000.0, netIsConnected() ? "connected" : "still connecting");
    Serial.println("==================================");

    // ─── First poll: done by the fetch task (16KB stack for TLS) ───
    // Backdate the poll timer so the task polls as soon as WiFi is up.
    Serial.println("[SETUP] First OpenSky poll deferred to fetch task");
    s_lastPoll = millis() - POLL_INTERVAL_MS;
    s_lastRender = millis();

    // Start background fetch task on Core 0
    BaseType_t rc = xTaskCreatePinnedToCore(
        netFetchTask,
        "NetFetchTask",
        16384, // WiFiClientSecure requires large stack!
        NULL,
        1,    // Low priority
        &g_fetchTaskHandle,
        0     // Core 0 (Network operations)
    );
    if (rc != pdPASS) {
        g_fetchTaskHandle = NULL;
        Serial.println("[SETUP] ERROR: could not create NetFetchTask (out of RAM) — "
                       "no aircraft data will be fetched!");
    }
}

// ══════════════════════════════════════════════════════════════
//  loop — Main loop
//  1. WiFi maintain
//  2. Joystick + Button inputs
//  3. TFT render (every RENDER_INTERVAL_MS)
//  4. Update OLED (every 800 ms)
//  Fetching runs separately in netFetchTask (Core 0).
// ══════════════════════════════════════════════════════════════
void loop() {
    uint32_t now = millis();

    testPoll();   // serial test commands (TEST_HOOKS=1 only, otherwise empty)

    // ─── 1. WiFi maintain ───
    netMaintain();

    // ─── 2. Joystick + Button inputs ───
    ctrlHandleJoystick();
    ctrlHandleButtons();

    // ─── 3. TFT render ───
    //  Map loaded → always draw it (usable before the first poll;
    //               the status bar shows the data state).
    //  No map     → "Connecting" while WiFi is down, "Offline" until
    //               the first data arrives, then the normal screen.
    //  An input that changed the screen (pan, zoom, select…) is drawn in
    //  this same pass instead of waiting for the next interval slot.
    bool redrawNow = ctrlTakeRedrawRequest();
    bool drew = false;   // a TFT frame was pushed in this pass
    if (redrawNow || now - s_lastRender >= RENDER_INTERVAL_MS) {
        if (settingsIsOpen() || g_psramMap || g_psramMapWorld || s_firstPollDone) {
            renderDrawAll();
            drew = true;
        } else if (!netIsConnected()) {
            // Slower refresh so the animated dots stay readable
            static uint32_t lastConnecting = 0;
            if (now - lastConnecting >= 500) {
                lastConnecting = now;
                renderDrawConnecting();
                drew = true;
            }
        } else {
            renderDrawOffline();
            drew = true;
        }
        s_lastRender = now;
    }

    // ─── 4. OLED update (every 800ms) ───
    // Never in the same pass as a TFT frame: the I2C transfer (~25 ms)
    // would add to the frame time and delay input. A due update moves to
    // the next pass without a frame (normally one pass later — the render
    // interval is far longer than one loop pass). If input forces a frame
    // on every pass (continuous panning), the OLED is updated anyway once
    // it is 3x overdue, so it never freezes.
    static uint32_t lastOLED = 0;
    uint32_t oledAge = now - lastOLED;
    if ((!drew && oledAge > 800) || oledAge > 2400) {
        lastOLED = now;
        renderOLEDSummary();
    }

    // Frame limiting
    delay(10);
}
