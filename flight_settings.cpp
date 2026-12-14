// ============================================================
//  ESP32 FLIGHT TRACKER V1.2 — Settings page
//
//  BTN_D opens / closes the page (closing saves what changed).
//  In the page: joystick up/down selects a line, left/right changes
//  its value; the joystick button also closes it. Zoom and select
//  buttons do nothing while it is open; data keeps updating.
//
//  Settings are kept in NVS (namespace NVS_NAMESPACE) and survive a
//  reboot. The DEFAULT_* values in flight_config.h are used until a
//  setting has been changed on the device.
// ============================================================

#include "flight_internal.h"

static_assert(DEFAULT_NIGHT_SHADE >= 0 && DEFAULT_NIGHT_SHADE <= 3,
              "flight_config.h: DEFAULT_NIGHT_SHADE must be 0..3");
static_assert(DEFAULT_SCALE_BAR >= 0 && DEFAULT_SCALE_BAR <= 2,
              "flight_config.h: DEFAULT_SCALE_BAR must be 0..2");

UserSettings g_settings = { DEFAULT_NIGHT_SHADE, DEFAULT_SCALE_BAR, DEFAULT_HIDE_GROUND != 0,
                            DEFAULT_FLIGHT_PATH != 0 };

// Night-side brightness per level (x/256): light 65 %, medium 45 %, dark 25 %
static const uint16_t kNightFactor[4] = { 0, 166, 115, 64 };

static const uint32_t NAV_REPEAT_MS = 300;   // held joystick repeats this often

enum Item { IT_SOUND, IT_NIGHT, IT_SCALE, IT_GROUND, IT_PATH, IT_COUNT };

static bool     s_open = false;
static int      s_item = 0;
static int      s_lastDirX = 0, s_lastDirY = 0;
static uint32_t s_lastNav = 0;

// Values when the page was opened (only changed keys are written)
static bool         s_openSound;
static UserSettings s_openSettings;

void settingsLoad() {
    Preferences prefs;
    if (prefs.begin(NVS_NAMESPACE, true)) {
        uint8_t n = prefs.getUChar(NVS_KEY_NIGHT, DEFAULT_NIGHT_SHADE);
        uint8_t s = prefs.getUChar(NVS_KEY_SCALE, DEFAULT_SCALE_BAR);
        bool    g = prefs.getBool(NVS_KEY_GROUND, DEFAULT_HIDE_GROUND != 0);
        bool    p = prefs.getBool(NVS_KEY_PATH, DEFAULT_FLIGHT_PATH != 0);
        prefs.end();
        g_settings.nightShade = (n <= 3) ? n : DEFAULT_NIGHT_SHADE;
        g_settings.scaleBar   = (s <= 2) ? s : DEFAULT_SCALE_BAR;
        g_settings.hideGround = g;
        g_settings.flightPath = p;
    }
}

static void settingsSave() {
    if (g_soundEnabled == s_openSound &&
        g_settings.nightShade == s_openSettings.nightShade &&
        g_settings.scaleBar == s_openSettings.scaleBar &&
        g_settings.hideGround == s_openSettings.hideGround &&
        g_settings.flightPath == s_openSettings.flightPath) {
        return;   // nothing changed → no flash write
    }
    Preferences prefs;
    if (!prefs.begin(NVS_NAMESPACE, false)) {
        Serial.println("[SET] ERROR: cannot open NVS — settings not saved");
        return;
    }
    bool ok = true;
    if (g_soundEnabled != s_openSound)
        ok = prefs.putBool(NVS_KEY_SOUND, g_soundEnabled) > 0 && ok;
    if (g_settings.nightShade != s_openSettings.nightShade)
        ok = prefs.putUChar(NVS_KEY_NIGHT, g_settings.nightShade) > 0 && ok;
    if (g_settings.scaleBar != s_openSettings.scaleBar)
        ok = prefs.putUChar(NVS_KEY_SCALE, g_settings.scaleBar) > 0 && ok;
    if (g_settings.hideGround != s_openSettings.hideGround)
        ok = prefs.putBool(NVS_KEY_GROUND, g_settings.hideGround) > 0 && ok;
    if (g_settings.flightPath != s_openSettings.flightPath)
        ok = prefs.putBool(NVS_KEY_PATH, g_settings.flightPath) > 0 && ok;
    prefs.end();
    Serial.printf("[SET] Saved: sound %s, night shade %u, scale bar %u, hide ground %s, "
                  "flight path %s%s\n",
                  g_soundEnabled ? "on" : "off", g_settings.nightShade, g_settings.scaleBar,
                  g_settings.hideGround ? "yes" : "no", g_settings.flightPath ? "on" : "off",
                  ok ? "" : " — WRITE FAILED");
}

bool settingsIsOpen() {
    return s_open;
}

void settingsToggle() {
    if (!s_open) {
        s_open = true;
        s_item = 0;
        s_openSound = g_soundEnabled;
        s_openSettings = g_settings;
        s_lastDirX = s_lastDirY = 0;
    } else {
        s_open = false;
        settingsSave();
        // The cached map only depends on the night shading; rebuilding it
        // costs a full frame, so only when that setting actually changed.
        if (g_settings.nightShade != s_openSettings.nightShade) {
            mapInvalidateCache();
        }
    }
}

uint32_t settingsNightFactor() {
    return kNightFactor[g_settings.nightShade & 3];
}

static void changeValue(int item, int dir) {
    switch (item) {
        case IT_SOUND:
            g_soundEnabled = !g_soundEnabled;
            break;
        case IT_NIGHT:
            g_settings.nightShade = (uint8_t)((g_settings.nightShade + 4 + dir) % 4);
            break;
        case IT_SCALE:
            g_settings.scaleBar = (uint8_t)((g_settings.scaleBar + 3 + dir) % 3);
            break;
        case IT_GROUND:
            g_settings.hideGround = !g_settings.hideGround;
            break;
        case IT_PATH:
            if (g_aircraftMutex != NULL) xSemaphoreTake(g_aircraftMutex, portMAX_DELAY);
            g_settings.flightPath = !g_settings.flightPath;
            if (g_aircraftMutex != NULL) xSemaphoreGive(g_aircraftMutex);
            break;
    }
}

bool settingsNavigate(int dirX, int dirY, uint32_t now) {
    if (!s_open) return false;
    // Act on a new deflection at once, then repeat while it is held
    bool fresh = (dirX != s_lastDirX) || (dirY != s_lastDirY);
    s_lastDirX = dirX;
    s_lastDirY = dirY;
    if (dirX == 0 && dirY == 0) return false;
    if (!fresh && now - s_lastNav < NAV_REPEAT_MS) return false;
    s_lastNav = now;

    if (dirY != 0) {                       // up = previous line
        s_item = (s_item + IT_COUNT - dirY) % IT_COUNT;
    } else {
        changeValue(s_item, dirX);
        if (g_soundEnabled) tone(BUZZER, dirX > 0 ? 784 : 659, 25);
    }
    return true;
}

// ─── Drawing ───

static const char *valueText(int item) {
    static const char *const NIGHT[4] = { "Off", "Light", "Medium", "Dark" };
    static const char *const SCALE[3] = { "Off", "km", "miles" };
    switch (item) {
        case IT_SOUND:  return g_soundEnabled ? "On" : "Off";
        case IT_NIGHT:  return NIGHT[g_settings.nightShade & 3];
        case IT_SCALE:  return SCALE[g_settings.scaleBar % 3];
        case IT_GROUND: return g_settings.hideGround ? "Hide" : "Show";
        case IT_PATH:   return g_settings.flightPath ? "On" : "Off";
    }
    return "";
}

void settingsDraw() {
    static const char *const LABELS[IT_COUNT] = { "Sound", "Night shade", "Scale bar",
                                                  "Ground planes", "Flight path" };
    const uint16_t bg = RGB_FIX(10, 10, 24), rowBg = RGB_FIX(25, 45, 70);
    spr.fillSprite(bg);
    spr.setTextSize(1);
    spr.setTextWrap(false, false);

    // Title bar (same style as the status bar)
    spr.fillRect(0, 0, SCR_W, 12, RGB_FIX(12, 12, 28));
    spr.setTextColor(COL_WHITE, RGB_FIX(12, 12, 28));
    spr.setCursor((SCR_W - 8 * 6) / 2, 2);
    spr.print("SETTINGS");
    spr.drawFastHLine(0, 12, SCR_W, RGB_FIX(30, 70, 100));
    spr.drawFastHLine(40, 12, 80, COL_ACCENT);

    // Rows every ROW_H px: text y..y+8, selection box y-3..y+11 (15 px) —
    // boxes of neighbouring rows never overlap, and the last box (row 4 at
    // y=87: 84..98) stays above the help line at y=106.
    constexpr int ROW_Y0 = 19, ROW_H = 17;
    static_assert(ROW_Y0 + (IT_COUNT - 1) * ROW_H + 11 < 106,
                  "settings rows must stay above the help line");
    for (int i = 0; i < IT_COUNT; i++) {
        const int y = ROW_Y0 + i * ROW_H;
        const bool sel = (i == s_item);
        const uint16_t rb = sel ? rowBg : bg;
        if (sel) {
            spr.fillRoundRect(2, y - 3, SCR_W - 4, 15, 3, rowBg);
            spr.drawRoundRect(2, y - 3, SCR_W - 4, 15, 3, COL_ACCENT);
        }
        spr.setTextColor(sel ? COL_WHITE : COL_GRAY, rb);
        spr.setCursor(7, y + 1);
        spr.print(LABELS[i]);

        const char *v = valueText(i);
        const int vw = (int)strlen(v) * 6;
        const int vx = SCR_W - 14 - vw;
        spr.setTextColor(sel ? COL_ACCENT : COL_WHITE, rb);
        spr.setCursor(vx, y + 1);
        spr.print(v);
        if (sel) {   // < value > arrows: left/right changes it
            spr.fillTriangle(vx - 9, y + 4, vx - 5, y + 1, vx - 5, y + 7, COL_ACCENT);
            spr.fillTriangle(SCR_W - 6, y + 4, SCR_W - 10, y + 1, SCR_W - 10, y + 7, COL_ACCENT);
        }
    }

    // Help line
    spr.drawFastHLine(0, 106, SCR_W, RGB_FIX(30, 70, 100));
    spr.setTextColor(COL_GRAY, bg);
    spr.setCursor(4, 110);
    spr.print("Stick: select/change");
    spr.setCursor(4, 119);
    spr.print("D: save and close");
}
