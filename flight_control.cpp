// ============================================================
//  ESP32 FLIGHT TRACKER V1.2 — Control (Joystick + Buttons)
//
//  Controls:
//    Joystick ^v<> : Map panning
//    BTN_A : Zoom in (+)   — auto-repeats while held
//    BTN_B : Zoom out (-)  — auto-repeats while held
//    BTN_C : Select nearest aircraft / Deselect
//    BTN_D : Settings page open / close (flight_settings.cpp)
//    Joystick SW : Reset viewport (Default Center)
//
//  All inputs are non-blocking: millis-based, edge-detected
//  debouncing — loop() is never stalled by a held button.
//  Buttons are sampled every BTN_SAMPLE_US by an esp_timer, not by
//  loop(): a frame can take 70+ ms while panning, and a short press
//  between two loop() passes used to be missed. Events are queued and
//  taken by loop() one per pass.
//  A button held at boot does nothing until it is released once.
//
//  Viewport and sound setting are saved in NVS (namespace
//  NVS_NAMESPACE) — restored on next boot. Pan/zoom changes are
//  saved VIEW_SAVE_DELAY_MS after the last change, and only if the
//  values differ from the last saved ones (no needless flash writes).
// ============================================================

#include "flight_internal.h"
#include "esp_timer.h"

static const uint32_t PAN_INTERVAL_MS     = 100;   // Joystick pan rate
static const uint32_t BTN_SAMPLE_US       = 5000;  // Button sampling period (esp_timer)
static const uint32_t BTN_DEBOUNCE_MS     = 30;    // Stable time for a state change
static const uint32_t BTN_REPEAT_DELAY_MS = 400;   // Hold time before auto-repeat
static const uint32_t BTN_REPEAT_MS       = 400;   // Auto-repeat interval
static const uint32_t VIEW_SAVE_DELAY_MS  = 2000;  // Deferred NVS save

// ─── Joystick ───
// Deflection from the rest value needed to pan (ADC counts).
static const int JOY_DEADZONE = 500;
// A rest value is accepted only within NOMINAL ± this. It must be smaller
// than the dead zone: a stick that is slightly deflected while its rest
// value is taken then still reads inside the dead zone once released,
// instead of panning forever. (Overrides the larger JOY_ADC_TOLERANCE
// from flight_config.h if that one is wider.)
static const int JOY_REST_TOLERANCE =
    (JOY_ADC_TOLERANCE < 400) ? JOY_ADC_TOLERANCE : 400;
static_assert(JOY_REST_TOLERANCE < JOY_DEADZONE,
              "joystick rest tolerance must be smaller than the dead zone");
static_assert((DEFAULT_ZOOM) >= 1 && (DEFAULT_ZOOM) <= 10,
              "flight_config.h: DEFAULT_ZOOM must be between 1 and 10");
static_assert((DEFAULT_CENTER_LAT) >= -85.0f && (DEFAULT_CENTER_LAT) <= 85.0f,
              "flight_config.h: DEFAULT_CENTER_LAT must be between -85 and 85 degrees");
static_assert((DEFAULT_CENTER_LON) >= -180.0f && (DEFAULT_CENTER_LON) <= 180.0f,
              "flight_config.h: DEFAULT_CENTER_LON must be between -180 and 180 degrees");

static uint32_t s_lastPanMove = 0;
static bool     s_closedSettingsThisPass = false;

// ─── Deferred viewport save ───
static bool     s_viewDirty = false;
static uint32_t s_viewDirtySince = 0;

// ─── Last values known to be in NVS (skip identical writes) ───
static bool  s_savedValid = false;
static float s_savedLat = 0.0f;
static float s_savedLon = 0.0f;
static int   s_savedZoom = 0;

// ══════════════════════════════════════════════════════════════
//  Debounced button (active LOW, INPUT_PULLUP)
// ══════════════════════════════════════════════════════════════
enum BtnEvent { BTN_EV_NONE, BTN_EV_PRESS, BTN_EV_REPEAT };

struct DebouncedButton {
    uint8_t  pin;
    bool     autoRepeat;
    bool     initialized = false;
    bool     stable = false;       // Debounced state (true = pressed)
    bool     lastRaw = false;      // Last raw reading
    bool     waitRelease = false;  // Held at boot → ignore until released once
    uint32_t lastChange = 0;       // millis() of last raw change
    uint32_t pressedAt = 0;        // millis() when the stable press began
    uint32_t lastRepeat = 0;       // millis() of last auto-repeat event
};

static DebouncedButton s_btnA  = { BTN_A,  true  };
static DebouncedButton s_btnB  = { BTN_B,  true  };
static DebouncedButton s_btnC  = { BTN_C,  false };
static DebouncedButton s_btnD  = { BTN_D,  false };
static DebouncedButton s_joySw = { JOY_SW, false };

// Returns BTN_EV_PRESS on a debounced press edge, BTN_EV_REPEAT
// periodically while held (if autoRepeat), otherwise BTN_EV_NONE.
static BtnEvent btnPoll(DebouncedButton &b, uint32_t now) {
    bool raw = (digitalRead(b.pin) == LOW) || testButtonHeld(b.pin, now);

    // First call: adopt the current state, so a button held at boot
    // fires neither a press nor auto-repeats until it is released.
    if (!b.initialized) {
        b.initialized = true;
        b.stable = b.lastRaw = raw;
        b.waitRelease = raw;
        b.lastChange = b.pressedAt = b.lastRepeat = now;
        return BTN_EV_NONE;
    }

    if (raw != b.lastRaw) {
        b.lastRaw = raw;
        b.lastChange = now;
    }

    if (raw != b.stable && now - b.lastChange >= BTN_DEBOUNCE_MS) {
        b.stable = raw;
        if (raw) {
            b.pressedAt = b.lastRepeat = now;
            return BTN_EV_PRESS;
        }
        b.waitRelease = false;
        return BTN_EV_NONE;  // Release
    }

    if (b.stable && b.autoRepeat && !b.waitRelease &&
        now - b.pressedAt >= BTN_REPEAT_DELAY_MS &&
        now - b.lastRepeat >= BTN_REPEAT_MS) {
        b.lastRepeat = now;
        return BTN_EV_REPEAT;
    }
    return BTN_EV_NONE;
}

// ══════════════════════════════════════════════════════════════
//  Button sampler — runs btnPoll() every BTN_SAMPLE_US in the
//  esp_timer task and queues the events for loop().
//  The DebouncedButton states are only touched by the sampler.
// ══════════════════════════════════════════════════════════════
enum BtnId { BI_A, BI_B, BI_C, BI_D, BI_SW, BI_COUNT };
static DebouncedButton* const s_buttons[BI_COUNT] = {
    &s_btnA, &s_btnB, &s_btnC, &s_btnD, &s_joySw };

static portMUX_TYPE s_btnMux = portMUX_INITIALIZER_UNLOCKED;
static uint8_t s_pendingPress[BI_COUNT];    // guarded by s_btnMux
static uint8_t s_pendingRepeat[BI_COUNT];   // guarded by s_btnMux
static esp_timer_handle_t s_btnTimer = nullptr;
static bool s_btnTimerTried = false;

static void btnSampleAll(uint32_t now) {
    for (int i = 0; i < BI_COUNT; i++) {
        BtnEvent ev = btnPoll(*s_buttons[i], now);
        if (ev == BTN_EV_NONE) continue;
        portENTER_CRITICAL(&s_btnMux);
        if (ev == BTN_EV_PRESS) {
            if (s_pendingPress[i] < 3) s_pendingPress[i]++;   // a few quick presses are kept
        } else {
            s_pendingRepeat[i] = 1;   // auto-repeats don't pile up while loop() is busy
        }
        portEXIT_CRITICAL(&s_btnMux);
    }
}

static void btnTimerCb(void *) {
    btnSampleAll(millis());
}

// Starts the sampler on first use. If the timer can't be created, the
// buttons are polled from loop() as before (presses may then be missed
// during slow frames, but everything still works).
static void btnEnsureSampler(uint32_t now) {
    if (!s_btnTimerTried) {
        s_btnTimerTried = true;
        esp_timer_create_args_t args = {};
        args.callback = btnTimerCb;
        args.name = "buttons";
        if (esp_timer_create(&args, &s_btnTimer) != ESP_OK) {
            s_btnTimer = nullptr;
        } else if (esp_timer_start_periodic(s_btnTimer, BTN_SAMPLE_US) != ESP_OK) {
            esp_timer_delete(s_btnTimer);
            s_btnTimer = nullptr;
        }
        if (!s_btnTimer) {
            Serial.println("[CTRL] WARNING: button timer unavailable — buttons polled from loop()");
        }
    }
    if (!s_btnTimer) btnSampleAll(now);
}

// Takes one queued event of a button (presses first)
static BtnEvent btnTake(BtnId i) {
    BtnEvent ev = BTN_EV_NONE;
    portENTER_CRITICAL(&s_btnMux);
    if (s_pendingPress[i]) {
        s_pendingPress[i]--;
        ev = BTN_EV_PRESS;
    } else if (s_pendingRepeat[i]) {
        s_pendingRepeat[i] = 0;
        ev = BTN_EV_REPEAT;
    }
    portEXIT_CRITICAL(&s_btnMux);
    return ev;
}

// ─── Aircraft mutex helpers (shared with fetch task on Core 0) ───
static inline void aircraftLock() {
    if (g_aircraftMutex != NULL) xSemaphoreTake(g_aircraftMutex, portMAX_DELAY);
}
static inline void aircraftUnlock() {
    if (g_aircraftMutex != NULL) xSemaphoreGive(g_aircraftMutex);
}

// ─── Redraw request: an input changed what is on screen ───
// loop() then draws right away instead of waiting for the next
// RENDER_INTERVAL_MS slot (saves up to 100 ms of input latency).
static bool s_redrawRequest = false;

bool ctrlTakeRedrawRequest() {
    bool r = s_redrawRequest;
    s_redrawRequest = false;
    return r;
}

// ─── Deferred save helpers ───
static void markViewDirty(uint32_t now) {
    s_viewDirty = true;
    s_viewDirtySince = now;  // Restart the delay on every change
    s_redrawRequest = true;  // pan / zoom: show it now
}

static void flushViewIfDue(uint32_t now) {
    if (s_viewDirty && now - s_viewDirtySince >= VIEW_SAVE_DELAY_MS) {
        s_viewDirty = false;
        ctrlSaveView();
    }
}

// Returns def if v is NaN/Inf (corrupt NVS entry)
static float finiteOr(float v, float def) {
    return (isnan(v) || isinf(v)) ? def : v;
}

// ══════════════════════════════════════════════════════════════
//  ctrlJoyRestPlausible — Is this ADC value a plausible rest position?
//  Used by the boot calibration (.ino) and by ctrlHandleJoystick to
//  enable an axis that was disabled at boot.
// ══════════════════════════════════════════════════════════════
bool ctrlJoyRestPlausible(int raw) {
    return raw >= JOY_ADC_NOMINAL - JOY_REST_TOLERANCE &&
           raw <= JOY_ADC_NOMINAL + JOY_REST_TOLERANCE;
}

// ══════════════════════════════════════════════════════════════
//  ctrlLoadView — Read viewport + sound setting from NVS
//  On the first boot the namespace does not exist yet, so the
//  read-only open fails → defaults are used.
// ══════════════════════════════════════════════════════════════
void ctrlLoadView() {
    g_view.center_lat = DEFAULT_CENTER_LAT;
    g_view.center_lon = DEFAULT_CENTER_LON;
    g_view.zoom       = DEFAULT_ZOOM;
    g_soundEnabled    = (DEFAULT_SOUND != 0);

    Preferences prefs;
    if (prefs.begin(NVS_NAMESPACE, true)) {
        float lat = prefs.getFloat(NVS_KEY_LAT, DEFAULT_CENTER_LAT);
        float lon = prefs.getFloat(NVS_KEY_LON, DEFAULT_CENTER_LON);
        int zoom  = prefs.getInt(NVS_KEY_ZOOM, DEFAULT_ZOOM);
        g_soundEnabled = prefs.getBool(NVS_KEY_SOUND, DEFAULT_SOUND != 0);
        prefs.end();

        // What is stored now (a missing key reads as its default,
        // which is also what the next boot would read)
        s_savedLat = lat;
        s_savedLon = lon;
        s_savedZoom = zoom;
        s_savedValid = true;

        g_view.center_lat = finiteOr(lat, DEFAULT_CENTER_LAT);
        g_view.center_lon = finiteOr(lon, DEFAULT_CENTER_LON);
        g_view.zoom       = zoom;
    } else {
        Serial.println("[CTRL] No saved settings yet — using defaults");
    }

    // Boundary checks
    if (g_view.zoom < 1) g_view.zoom = 1;
    if (g_view.zoom > 10) g_view.zoom = 10;
    if (g_view.center_lat < -85) g_view.center_lat = -85;
    if (g_view.center_lat > 85) g_view.center_lat = 85;
    if (g_view.center_lon < -180) g_view.center_lon = -180;
    if (g_view.center_lon > 180) g_view.center_lon = 180;
}

// ══════════════════════════════════════════════════════════════
//  ctrlSaveView — Save viewport to NVS (skipped if unchanged)
// ══════════════════════════════════════════════════════════════
void ctrlSaveView() {
    if (s_savedValid &&
        g_view.center_lat == s_savedLat &&
        g_view.center_lon == s_savedLon &&
        g_view.zoom == s_savedZoom) {
        return;  // Same as in flash — no write
    }

    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) {
        Serial.println("[CTRL] ERROR: cannot open NVS — viewport not saved");
        return;
    }
    bool ok = prefs.putFloat(NVS_KEY_LAT, g_view.center_lat) > 0;
    ok = (prefs.putFloat(NVS_KEY_LON, g_view.center_lon) > 0) && ok;
    ok = (prefs.putInt(NVS_KEY_ZOOM, g_view.zoom) > 0) && ok;
    prefs.end();

    if (ok) {
        s_savedLat = g_view.center_lat;
        s_savedLon = g_view.center_lon;
        s_savedZoom = g_view.zoom;
        s_savedValid = true;
    } else {
        s_savedValid = false;  // Unknown state → write again next time
        Serial.println("[CTRL] ERROR: NVS write failed — viewport not saved");
    }
}

// ══════════════════════════════════════════════════════════════
//  ctrlHandleJoystick — Map Panning
//  Joystick X/Y → shift lat/lon center
//  Rate limit: PAN_INTERVAL_MS (smooth but not too fast)
//
//  Pan speed is scaled with zoom — smaller steps at higher zoom
// ══════════════════════════════════════════════════════════════
void ctrlHandleJoystick() {
    uint32_t now = millis();

    btnEnsureSampler(now);   // loop() calls this first each pass

    // Joystick SW (press, debounced) — reset viewport
    // (in the settings page: close it instead)
    if (btnTake(BI_SW) == BTN_EV_PRESS) {
        testOnInput('S');
        if (settingsIsOpen()) {
            settingsToggle();
            s_closedSettingsThisPass = true;
            if (g_soundEnabled) tone(BUZZER, 523, 40);
            s_redrawRequest = true;
            return;
        }
        g_view.center_lat = DEFAULT_CENTER_LAT;
        g_view.center_lon = DEFAULT_CENTER_LON;
        g_view.zoom = DEFAULT_ZOOM;
        aircraftLock();
        g_selectedIdx = -1;
        aircraftUnlock();
        if (g_soundEnabled) tone(BUZZER, 587, 40);
        s_viewDirty = false;   // Explicit reset → save now
        ctrlSaveView();
        s_redrawRequest = true;
        // Pressing the stick often deflects it slightly: no pan step
        // in the same call, and the pan rate limit starts over.
        s_lastPanMove = now;
        return;
    }

    // Settings page: the stick moves through the menu (own repeat rate)
    if (settingsIsOpen()) {
        int rawX = analogRead(JOY_X);
        int rawY = analogRead(JOY_Y);
        testJoyOverride(rawX, rawY);
        int jx = (g_joyCenterX < 0) ? 0 : rawX - g_joyCenterX;
        int jy = (g_joyCenterY < 0) ? 0 : rawY - g_joyCenterY;
        int dirX = (jx > JOY_DEADZONE) ? 1 : (jx < -JOY_DEADZONE) ? -1 : 0;
        int dirY = (jy < -JOY_DEADZONE) ? 1 : (jy > JOY_DEADZONE) ? -1 : 0;   // up = +1
        if (dirX != 0 && dirY != 0) dirX = 0;   // diagonal → move between lines
        if (settingsNavigate(dirX, dirY, now)) {
            testOnInput('J');
            s_redrawRequest = true;
        }
        return;
    }

    if (now - s_lastPanMove < PAN_INTERVAL_MS) return;  // rate limit

    int rawX = analogRead(JOY_X);
    int rawY = analogRead(JOY_Y);
    testJoyOverride(rawX, rawY);

    // Axis disabled at boot (center = -1, implausible rest value):
    // adopt the first plausible rest reading as center, ignore until then.
    if (g_joyCenterX < 0 && ctrlJoyRestPlausible(rawX)) {
        g_joyCenterX = rawX;
        Serial.printf("[CTRL] Joystick X enabled, center %d\n", rawX);
    }
    if (g_joyCenterY < 0 && ctrlJoyRestPlausible(rawY)) {
        g_joyCenterY = rawY;
        Serial.printf("[CTRL] Joystick Y enabled, center %d\n", rawY);
    }
    int jx = (g_joyCenterX < 0) ? 0 : rawX - g_joyCenterX;
    int jy = (g_joyCenterY < 0) ? 0 : rawY - g_joyCenterY;

    const float oldLat = g_view.center_lat;
    const float oldLon = g_view.center_lon;

    // Pan step — based on zoom level
    // zoom 1: 30°/step, zoom 10: ~0.06°/step
    float panStep = 30.0f / powf(2.0f, g_view.zoom - 1);
    if (panStep < 0.01f) panStep = 0.01f;

    // X axis → longitude (right=east positive, left=west negative)
    if (abs(jx) > JOY_DEADZONE) {
        g_view.center_lon += (jx > 0 ? panStep : -panStep);
        // Wrap around -180..180
        if (g_view.center_lon > 180) g_view.center_lon -= 360;
        if (g_view.center_lon < -180) g_view.center_lon += 360;
    }

    // Y axis → latitude (up=north positive, down=south negative)
    // TFT Y grows downwards → analogRead up has lower value
    // But after subtracting center: up → jy negative
    if (abs(jy) > JOY_DEADZONE) {
        g_view.center_lat += (jy < 0 ? panStep : -panStep);
        if (g_view.center_lat > 85) g_view.center_lat = 85;
        if (g_view.center_lat < -85) g_view.center_lat = -85;
    }

    // Only a real change counts (pushing against the ±85° limit
    // neither beeps nor schedules a flash write)
    bool moved = (g_view.center_lat != oldLat) || (g_view.center_lon != oldLon);
    if (moved) {
        testOnInput('J');
        s_lastPanMove = now;
        markViewDirty(now);    // Saved ~2 s after the last pan step
        if (g_soundEnabled) tone(BUZZER, 392, 20);
    }
}

// ══════════════════════════════════════════════════════════════
//  selectNearestLocked — Select aircraft closest to screen center
//  Caller MUST hold the aircraft mutex. Returns the new index (-1 = none).
// ══════════════════════════════════════════════════════════════
static int selectNearestLocked() {
    int centerX = SCR_W / 2;
    int centerY = SCR_H / 2;
    int bestIdx = -1;
    int bestDist = 99999;

    for (int i = 0; i < g_aircraftCount; i++) {
        if (!g_aircraft[i].on_screen) continue;
        int dx = g_aircraft[i].screen_x - centerX;
        int dy = g_aircraft[i].screen_y - centerY;
        int dist = dx * dx + dy * dy;
        if (dist < bestDist) {
            bestDist = dist;
            bestIdx = i;
        }
    }

    // Assigned while the mutex is held — the fetch task may rebuild
    // the list (and remap the index) as soon as it is released
    g_selectedIdx = bestIdx;
    return bestIdx;
}

// ══════════════════════════════════════════════════════════════
//  ctrlHandleButtons — Button Inputs (non-blocking)
// ══════════════════════════════════════════════════════════════
void ctrlHandleButtons() {
    uint32_t now = millis();

    // BTN_D: Settings page open / close (closing saves the changes).
    // If JOY_SW just closed the page in ctrlHandleJoystick(), drain BI_D too
    // so a queued D press doesn't reopen it, then drain A/B/C below.
    bool closedNow = s_closedSettingsThisPass;
    s_closedSettingsThisPass = false;
    if (closedNow) {
        while (btnTake(BI_D) != BTN_EV_NONE) {}
    } else if (btnTake(BI_D) == BTN_EV_PRESS) {
        testOnInput('D');
        settingsToggle();
        closedNow = !settingsIsOpen();
        if (g_soundEnabled) tone(BUZZER, settingsIsOpen() ? 880 : 523, 40);
        s_redrawRequest = true;
    }

    // While the settings page is open — and in the pass that closes it —
    // zoom / select do nothing: every queued A/B/C event (presses and
    // auto-repeats) is drained, so nothing pressed on the settings page
    // leaks into the map after closing.
    if (settingsIsOpen() || closedNow) {
        while (btnTake(BI_A) != BTN_EV_NONE) {}
        while (btnTake(BI_B) != BTN_EV_NONE) {}
        while (btnTake(BI_C) != BTN_EV_NONE) {}
        flushViewIfDue(now);
        return;
    }

    // BTN_A: Zoom in (press + auto-repeat)
    if (btnTake(BI_A) != BTN_EV_NONE) {
        testOnInput('A');
        if (g_view.zoom < 10) {
            g_view.zoom++;
            if (g_soundEnabled) tone(BUZZER, 659, 30);
            markViewDirty(now);  // Only when zoom actually changed
        }
    }

    // BTN_B: Zoom out (press + auto-repeat)
    if (btnTake(BI_B) != BTN_EV_NONE) {
        testOnInput('B');
        if (g_view.zoom > 1) {
            g_view.zoom--;
            if (g_soundEnabled) tone(BUZZER, 392, 30);
            markViewDirty(now);
        }
    }

    // BTN_C: Select nearest aircraft / Deselect
    // Decision and assignment in ONE critical section; beep afterwards.
    if (btnTake(BI_C) == BTN_EV_PRESS) {
        testOnInput('C');
        bool deselected = false;
        int selected = -1;
        aircraftLock();
        if (g_selectedIdx >= 0) {
            g_selectedIdx = -1;      // Already selected → deselect
            deselected = true;
        } else {
            selected = selectNearestLocked();
        }
        aircraftUnlock();
        s_redrawRequest = true;   // selection ring / info box

        if (g_soundEnabled) {
            if (deselected)        tone(BUZZER, 400, 30);
            else if (selected >= 0) tone(BUZZER, 784, 40);
        }
    }

    // Deferred NVS save of pan/zoom changes
    flushViewIfDue(now);
}

// ══════════════════════════════════════════════════════════════
//  ctrlSelectNearest — Select aircraft closest to screen center
//  Mutex protected — prevents conflict with fetch (Core 0)
// ══════════════════════════════════════════════════════════════
void ctrlSelectNearest() {
    aircraftLock();
    selectNearestLocked();
    aircraftUnlock();
}
