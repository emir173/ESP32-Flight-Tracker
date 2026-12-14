# ESP32 Flight Tracker

<div align="center">
  <img src="images/selected_flight_zoom8.png" alt="Selected aircraft at Zoom 8 with route and flight path" width="420" style="border-radius: 8px;">
</div>

A near real-time, live Flight Tracker built for the ESP32-S3. It uses the OpenSky Network API to fetch live aircraft data (every 120 seconds with a registered OpenSky account, about every 15 minutes in anonymous mode) and renders it on a dual-screen setup (TFT + OLED), with networking and rendering split across the two CPU cores.

It was originally built as a module for a custom handheld game console, but has been extracted here as a standalone project for anyone to build and enjoy!

> ### ⚠️ Rename the folder after "Download ZIP"
> GitHub's **Code → Download ZIP** unpacks to a folder called `ESP32-Flight-Tracker-main`. The Arduino IDE requires the sketch folder to have **exactly the same name as the `.ino` file**, otherwise it refuses to open it or moves the files into a new folder and the build breaks. **Rename the folder to `ESP32-Flight-Tracker`** before opening `ESP32-Flight-Tracker.ino`. (`git clone` already gives you the right name.)

## Quick Start

1. **Install the libraries** (Library Manager): `TFT_eSPI` and `U8g2`, plus the **esp32 by Espressif** board package (Boards Manager). See [Tested versions](#arduino-ide-settings).
2. **Configure TFT_eSPI** - paste the [`User_Setup.h`](#tft_espi-setup) below into the library folder. Without it the screen stays blank.
3. **Set the board options** in the Arduino IDE [exactly as in the table](#arduino-ide-settings) (especially *Partition Scheme* and *PSRAM*).
4. **WiFi + OpenSky** - enter your SSID/password (**2.4 GHz networks only**) and, optionally, OpenSky credentials. See [Configuration](#configuration).
5. **"Your region" settings** - map center, data bounding box and timezone in `flight_config.h`. **The defaults are Turkey**, and a larger box costs more OpenSky credits. See [Your region](#your-region).
6. **SD card** - format it as **FAT32** and copy `regional.bin` and `world.bin` from `SD_Card_Files/` into its **root** (not a sub-folder).
7. **Upload** the sketch.
8. Open the **Serial Monitor at 115200 baud** (set *USB CDC On Boot: Enabled*). The boot log tells you what works and what does not; see [Troubleshooting](#troubleshooting).

## Features

- **Dual-core architecture (FreeRTOS):**
  - **Core 0:** a dedicated fetch task downloads the OpenSky response and parses it with a small hand-written parser (no ArduinoJson) without blocking the UI.
  - **Core 1:** the Arduino `loop()` handles WiFi maintenance, joystick/buttons, map and aircraft rendering (capped at 10 FPS) and the OLED, so panning stays smooth.
- **Offline PSRAM maps & hardware limits:**
  - Because the ESP32-S3 has at most 8 MB of PSRAM, a high-resolution map of the whole world cannot be held in memory. The tracker uses a **hybrid map system**: a high-resolution regional map (2560x1280, 6.25 MB of PSRAM) for Turkey and its surroundings, and a low-resolution global fallback map (512x256) for the rest of the world.
  - Both maps live on the SD card and are loaded into PSRAM at boot, so moving the map with the joystick has no read latency.
  - **Night shading:** once the clock is set over NTP, the part of the map where it is night is drawn darker, with a soft twilight edge (updated every minute; off / light / medium / dark in the settings page).
  - **Scale bar and north arrow:** a scale bar in the bottom-left corner adapts to the zoom level ("10 km" … "5000 km", or miles), and a small arrow marks north. The scale sits on a translucent dark backing so it stays readable over city names and aircraft. Off / km / miles in the settings page (the north arrow stays when the scale is off).
  - **Status warnings:** the top bar shows `NO WIFI` (red) while WiFi is down and `STALE` (yellow) when the aircraft data is too old to show, so a problem is visible without the OLED.
- **Settings page (button D):** sound, night shading, scale bar, hiding aircraft on the ground and the flight path can be changed on the device; they are saved and survive a reboot. The first-boot defaults are the `DEFAULT_SOUND` … `DEFAULT_FLIGHT_PATH` values in `flight_config.h`.
- **Altitude heatmap & anti-aliasing:**
  - Planes are drawn from 72 pre-rendered, anti-aliased rotation frames per color.
  - Aircraft colors change with altitude:
    - **Yellow:** low altitude (< 15,000 ft)
    - **Green:** medium altitude (15,000 - 25,000 ft)
    - **Blue:** cruising altitude (25,000 - 35,000 ft)
    - **Purple:** high cruising altitude (> 35,000 ft)
- **Z-index rendering:** the selected aircraft is always drawn on top, so you never lose a tracked flight in crowded airspace.
- **Flight path and route:** when you select an aircraft, the tracker downloads the path it has really flown on this flight (OpenSky `/tracks`) and draws it as a thin line in the same altitude colors as the aircraft icons, joined to the aircraft's current position. It also looks up the departure and arrival airports from the callsign: the airports are marked on the map when they are on screen, and the info box shows the route (e.g. `IST>ICN`) instead of the country (`...` while loading, the country again if the route is unknown). On by default (`DEFAULT_FLIGHT_PATH`); "Flight path" in the settings page turns both off. See [Flight path and route data](#flight-path-and-route-data).
- **Persistent tracking:** when new data arrives, the tracker remembers your selected aircraft by its ICAO24 transponder code and re-selects it.
- **Stale-data protection:** if no fresh data has arrived for 21 minutes (`STALE_DATA_MS`: the anonymous polling interval plus a margin), aircraft are hidden rather than shown at outdated positions.

## Screenshots

<div align="center">
  <img src="images/turkey_overview.png" alt="Live air traffic over Turkey (Zoom 6)" width="350" style="border-radius: 8px; margin-right: 10px;">
  <img src="images/regional_zoom3.png" alt="Wide regional view centered on Turkey with night shading (Zoom 3)" width="350" style="border-radius: 8px;">
  <br>
  <i>Top left: Live traffic centered on Turkey (Zoom 6) | Top right: Wide view centered on Turkey with borders and real-time night shading (Zoom 3)</i>
  <br><br>
  <img src="images/flight_approach.png" alt="Altitude-colored descent flight path and route (Zoom 7)" width="350" style="border-radius: 8px; margin-right: 10px;">
  <img src="images/settings_menu.png" alt="On-device Settings page" width="350" style="border-radius: 8px;">
  <br>
  <i>Bottom left: Selected flight with altitude-colored descent path and route (CPH&gt;AYT) | Bottom right: On-device Settings page</i>
</div>
<br>

## Project Structure

- `ESP32-Flight-Tracker.ino` - Application entry point (setup, main loop, fetch task on core 0).
- `flight_config.h` - WiFi, OpenSky, region and polling settings (see [Configuration](#configuration)).
- `flight_secrets.h.example` - Template for the optional, git-ignored `flight_secrets.h` that keeps your passwords out of the repository.
- `hardware_config.h` - SPI/I2C pins, buttons and joystick connections.
- `flight_control.cpp` - Joystick panning, button handling, zoom, selection and opening the settings page; saves the view in NVS.
- `flight_internal.h` - Shared global state and data structures (e.g. the `Aircraft` struct).
- `flight_map.cpp` - Map rendering, coordinate projection, night shading, background cache, and vector overlay (country borders, cities, airports).
- `flight_net.cpp` - WiFi connection, OpenSky authentication, HTTPS download and parsing, flight path and route lookup of the selected aircraft.
- `flight_render.cpp` - Rendering engine (double-buffered sprite, TFT and OLED drawing).
- `flight_plane_frames.h` - Pre-rendered 15x15 aircraft sprites for the altitude heatmap (~142 KB of flash), used from zoom 7 on.
- `flight_plane_frames_small.h` - The same aircraft at 11x11 (~77 KB of flash), used at zoom `PLANE_SMALL_MAX_ZOOM` (6) and below so busy areas stay readable.
- `generate_airplane.py` - Optional Python script (needs Pillow) to regenerate the aircraft sprites.
- `flight_settings.cpp` - Settings page on button D (sound, night shading, scale bar, ground aircraft, flight path), saved in NVS.
- `flight_test.cpp` - Optional serial test commands (only compiled with `TEST_HOOKS 1`), used by `tools/device_test.py`.
- `tools/device_test.py` - Optional on-device test (needs pyserial, numpy, Pillow): drives virtual button presses and joystick moves over USB serial, checks controls, settings, flight path/route, and map redraw timing, measures input latency, and saves screenshots (see [Testing on the device](#testing-on-the-device)).
- `tools/generate_map.py` - Optional Python script (needs numpy + Pillow) that builds `regional.bin` and `world.bin` for any region from NASA Blue Marble imagery (see [Making a map of your own region](#making-a-map-of-your-own-region)).
- `flight_overlay.h` - Country borders, city names and airport codes for the whole world, drawn over the map as vectors so they stay sharp at every zoom level (~223 KB of flash). Generated by `tools/generate_overlay.py`; do not edit by hand.
- `tools/generate_overlay.py` - Optional Python script (needs pyshp; Pillow for `--preview`) that rebuilds `flight_overlay.h` from Natural Earth and OurAirports data (see [Map labels and borders](#map-labels-and-borders)).
- `tools/requirements.txt` - Python dependencies for the optional PC tools (`numpy`, `Pillow`, `pyshp`, `pyserial`).
- `SD_Card_Files/` - `regional.bin` (2560x1280, 6.25 MB) and `world.bin` (512x256, 256 KB). These **must** be copied to the root of your microSD card.
- `CHANGELOG.md` - Release history and upgrade notes.
- `LICENSE` - MIT License for this repository's source code.
- `.gitignore` - Keeps `flight_secrets.h` and build folders out of git.

## Hardware Requirements

- **Microcontroller:** ESP32-S3 with **at least 8 MB PSRAM** (e.g. N8R8 or N16R8). Developed on an **ESP32-S3 N16R8** (16 MB flash, 8 MB **OPI** PSRAM). Flash size does not matter: 4, 8 and 16 MB boards all work.
- **Displays:**
  - 1.8" SPI TFT (160x128, ST7735) - main radar screen
  - 0.96" I2C OLED (128x64) - stats screen. The code is written for an **SH1106** controller (see [OLED controller](#oled-controller-sh1106-vs-ssd1306) if yours is an SSD1306)
- **Input:** analog joystick (X/Y + click) and 4 push buttons (BTN_A/B/C/D)
- **Storage:** microSD card module, card formatted as **FAT32** (holds the map `.bin` files)
- **Audio (optional):** passive buzzer for UI feedback

*You can change the pin definitions in `hardware_config.h` to match your own wiring, but the TFT pins must also be changed in TFT_eSPI's `User_Setup.h` (see below). If they disagree, the compiler prints a `#warning`.*

### Pin Map

These are the pins defined in `hardware_config.h`. The SD card and the TFT share one SPI bus.

| Function | Macro | GPIO |
|---|---|---|
| SPI clock (TFT + SD) | `SPI_SCK` / `TFT_SCLK` | 12 |
| SPI MOSI (TFT + SD) | `SPI_MOSI` / `TFT_MOSI` | 11 |
| SPI MISO (needed by the SD card; most TFT modules have no MISO pin) | `SPI_MISO` / `TFT_MISO` | 42 |
| TFT chip select | `TFT_CS` | 15 |
| TFT data/command | `TFT_DC` | 41 (set in `User_Setup.h`) |
| TFT reset | `TFT_RST` | -1 = tied to EN/3V3 (set in `User_Setup.h`) |
| SD chip select | `SD_CS` | 10 |
| OLED I2C SDA | `I2C_SDA` | 8 |
| OLED I2C SCL | `I2C_SCL` | 9 |
| OLED I2C address | `OLED_I2C_ADDR` | `0x3C` |
| Joystick X (analog) | `JOY_X` | 1 |
| Joystick Y (analog) | `JOY_Y` | 2 |
| Joystick click | `JOY_SW` | 18 |
| Button A (zoom in) | `BTN_A` | 3 |
| Button B (zoom out) | `BTN_B` | 21 |
| Button C (select / deselect) | `BTN_C` | 4 |
| Button D (settings page) | `BTN_D` | 6 |
| Passive buzzer | `BUZZER` | 5 |

All buttons and the joystick click are wired to GND (internal pull-ups are used). GPIO3 (`BTN_A`) is an ESP32-S3 strapping pin: do not hold that button while resetting or powering up.

## TFT_eSPI Setup

TFT_eSPI is configured **only** through its own `User_Setup.h` (inside the library folder, e.g. `Documents/Arduino/libraries/TFT_eSPI/User_Setup.h`), not through this project's files. Without this step the screen stays blank. Replace the contents of that file (or select your own setup in `User_Setup_Select.h`) with the following:

```cpp
// ===== User_Setup.h for ESP32 Flight Tracker (ESP32-S3, 160x128 SPI TFT) =====

// This is the setup used on the author's hardware (1.8" ST7735 "black tab" panel).

// --- Display driver ------------------------------------------------------
#define ST7735_DRIVER
#define TFT_WIDTH  128           // native portrait size; the sketch uses setRotation(1) -> 160x128
#define TFT_HEIGHT 160
#define ST7735_BLACKTAB          // the TAB type sets the panel offsets; pick the one that matches your panel
#define TFT_RGB_ORDER TFT_BGR

// --- Pins (SCLK / MOSI / MISO / CS must match hardware_config.h) ---------
#define TFT_MOSI 11
#define TFT_SCLK 12
#define TFT_MISO 42
#define TFT_CS   15
#define TFT_DC   41
#define TFT_RST  -1              // reset tied to EN/3V3

// --- SPI -----------------------------------------------------------------
#define USE_HSPI_PORT
#define SPI_FREQUENCY  80000000  // try 27000000 or 40000000 on breadboard / jumper wires

// --- Fonts ---------------------------------------------------------------
#define LOAD_GLCD
#define LOAD_FONT2
#define LOAD_GFXFF
```

Notes:

- `TFT_CS` and the SCLK/MOSI/MISO pins are shared with the sketch: `hardware_config.h` only defines `TFT_CS` if TFT_eSPI has not already done so. If you rewire the TFT, change `User_Setup.h` **and** keep `SPI_SCK`, `SPI_MOSI`, `SPI_MISO` in `hardware_config.h` in sync, because the sketch calls `SPI.begin(SPI_SCK, SPI_MISO, SPI_MOSI, -1)` for the SD card on the same bus. The build prints a `#warning` if they differ.
- Other 1.8" panels: if the picture is shifted, has a colored border or a garbage line at the edge, the fix is the matching `ST7735_*TAB` define (BLACKTAB / GREENTAB / GREENTAB2 / GREENTAB3 / GREENTAB128 / REDTAB): TFT_eSPI derives the panel's row/column offsets from it, and there is no separate offset setting for these panels. Wrong colors (red and blue swapped) are fixed by toggling `TFT_RGB_ORDER`. If your panel is not an ST7735 (e.g. ST7789, ILI9163), use the matching `*_DRIVER` define from the TFT_eSPI documentation.
- The sketch calls `tft.setRotation(1)` and `tft.setSwapBytes(true)`, which is why the setup above uses the native 128x160 size.

## Arduino IDE Settings

Set these in the **Tools** menu before compiling:

| Setting | Value | Why |
|---|---|---|
| **Board** | `ESP32S3 Dev Module` | |
| **Flash Size** | your board's flash (4 / 8 / 16 MB all work) | |
| **Partition Scheme** | **`Huge APP (3MB No OTA/1MB SPIFFS)`** | The firmware is ~1.7 MB; the default scheme only allows ~1.25 MB and the IDE rejects it as "too big". |
| **PSRAM** | **`OPI PSRAM`** | **Required.** The 6.25 MB map is loaded into PSRAM, so you need a board with 8 MB PSRAM (N8R8, N16R8, ...). With "QSPI PSRAM" or "Disabled" the maps cannot be loaded. |
| **USB CDC On Boot** | `Enabled` | Needed to see the Serial Monitor log over the native USB port. |

**Tested versions:**

| Component | Version |
|---|---|
| esp32 Arduino core (Espressif) | 3.3.12 |
| TFT_eSPI | 2.5.43 |
| U8g2 | 2.36.19 |

**esp32 Arduino core 3.3.12+** is required with default `OPENSKY_TLS_VERIFY 1` (earlier 3.x cores require setting `OPENSKY_TLS_VERIFY 0` in `flight_config.h`; 2.x is not supported). Other library versions may work but have not been tested. (ArduinoJson is **not** needed.)

### OLED Controller (SH1106 vs SSD1306)

The sketch drives the OLED with the **SH1106** controller. In `ESP32-Flight-Tracker.ino`:

```cpp
U8G2_SH1106_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);
```

Many 0.96" modules actually use an **SSD1306**. If your picture is shifted by two columns or has noise on the edge, change that line (and the matching `extern` declaration in `flight_internal.h`) to:

```cpp
U8G2_SSD1306_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);
```

## Configuration

There are two ways to provide your WiFi and OpenSky credentials. Both end up in the same macros, so pick one:

**A) Simple: edit `flight_config.h`.**
Replace `YOUR_WIFI_SSID` / `YOUR_WIFI_PASSWORD` (and, optionally, the OpenSky values) directly in `flight_config.h`. Fine if you never publish your copy of the project.

**B) Recommended if you use git / fork the repo: a secrets file.**
Copy `flight_secrets.h.example` to `flight_secrets.h` (same folder), uncomment the lines you need and fill them in. `flight_secrets.h` is listed in `.gitignore`, so it is never committed. It can define `WIFI_SSID`, `WIFI_PASSWORD`, `OPENSKY_CLIENT_ID`, `OPENSKY_CLIENT_SECRET`, `OPENSKY_USER` and `OPENSKY_PASS`; whatever it defines is used instead of the placeholders in `flight_config.h`.

> **Never commit real passwords or API secrets.** If you edit `flight_config.h` directly, do not push it to GitHub with your WiFi password or OpenSky client secret in it.

### WiFi

- The ESP32-S3 supports **2.4 GHz only**. A 5 GHz-only network (or a router "band steering" SSID that hides the 2.4 GHz band) will never connect. Use a 2.4 GHz SSID or enable the 2.4 GHz band on your router.
- SSID and password are case-sensitive.

### OpenSky credentials (optional)

The tracker picks the authentication mode from your values, in this order: **OAuth2 > Basic Auth > anonymous**. A mode is used only when both of its values are filled in.

- **OAuth2 (recommended for registered accounts):** log in at [opensky-network.org](https://opensky-network.org), open your account page (`/my-opensky/account`), create an **API client** and copy its `client_id` / `client_secret` into `OPENSKY_CLIENT_ID` / `OPENSKY_CLIENT_SECRET`. The tracker requests an access token from `auth.opensky-network.org`, keeps it for its lifetime (about 30 minutes), renews it shortly before it expires or after an HTTP 401, and sends it as `Authorization: Bearer <token>`. It polls every `POLL_INTERVAL_MS` (120 s by default).
- **Basic Auth (legacy):** `OPENSKY_USER` / `OPENSKY_PASS`. OpenSky's documentation says username/password authentication is **no longer accepted**, so this only helps if your old account still allows it.
- **Anonymous (no account):** leave all four values empty. Anonymous access has a small daily credit budget (400 credits; the default region costs 3 credits per request), so the tracker sends only **one request about every 15-16 minutes** (`OPENSKY_ANON_POLL_MS`), regardless of `POLL_INTERVAL_MS`. The first request after boot is not delayed.

On HTTP 429 (credits exhausted) requests pause for `OPENSKY_BACKOFF_MS`, or for the time OpenSky reports in its `X-Rate-Limit-Retry-After-Seconds` header, without freezing the device. The serial log shows the active mode (`[NET] OpenSky auth mode: ...`).

### Flight path and route data

- **Flight path (OpenSky `/tracks`):** one request per selected aircraft, refreshed every 5 minutes while it stays selected (`FLIGHT_PATH_REFRESH_MS`); selecting the same aircraft again within a minute reuses the path it already has. Each request costs 4 credits from a **separate** OpenSky credit budget (anonymous: 400 credits a day, i.e. about 100 selections), so it does not take credits away from the aircraft positions. OpenSky describes this endpoint as **experimental**: it can be slow, and some aircraft have no path ("not found"); the rest of the tracker is not affected.
- **Route (departure / arrival):** looked up live from [adsbdb.com](https://www.adsbdb.com) by the aircraft's callsign. The route data comes from David Taylor and Jim Mason's database; the tracker only shows it on screen and does not store or copy it (see [Credits & Data Sources](#credits--data-sources)). Routes are matched by callsign alone, so they are sometimes wrong (for example when an airline reuses a flight number for a different route). A route that the aircraft is clearly not on (its position is far off the line between the two airports, see `ROUTE_MAX_DETOUR` in `flight_config.h`) is hidden and the country is shown instead; smaller mistakes can still get through.
- To turn the route lookup off completely, set `ROUTE_LOOKUP_HOST ""` in `flight_config.h`. To turn off both the path and the route on the device, switch "Flight path" off in the settings page.

> **Security note:** HTTPS certificate checking is controlled by `OPENSKY_TLS_VERIFY` in `flight_config.h` (see the comment there for the default and for what it needs). When certificates are **not** verified, someone who controls your network could read your client secret. Use a dedicated API client and delete it on the OpenSky account page if in doubt.

### Your region

The defaults in `flight_config.h` cover **Turkey and its surroundings**. Change them if you live elsewhere:

| Setting | Meaning |
|---|---|
| `DEFAULT_CENTER_LAT` / `DEFAULT_CENTER_LON` / `DEFAULT_ZOOM` | Where the map starts (and where the joystick click returns to). |
| `DATA_BBOX_LAT_MIN/MAX`, `DATA_BBOX_LON_MIN/MAX` | The rectangle of airspace requested from OpenSky. The default box is 11° x 24°. |
| `NTP_TZ_OFFSET` / `NTP_TZ_DST` | Timezone (hours from UTC) and daylight saving for the clock. Default is UTC+3. |
| `REGION_MAP_LAT_MIN/MAX`, `REGION_MAP_LON_MIN/MAX`, `REGION_MAP_W/H` | Edges (degrees) and size (pixels) of the `regional.bin` on your SD card. Only change these together with a new `regional.bin`; `tools/generate_map.py` prints the right values. Default: lat 25..55, lon 10..60, 2560 x 1280. |

Things to know:

- **A bigger bounding box costs more OpenSky credits per request.** The default box costs 3 credits; a much larger box costs more, so your daily budget (400 anonymous / 4000 registered) runs out sooner, and more aircraft than `MAX_AIRCRAFT` (200) are dropped. Keep the box as small as you need.
- The bundled `regional.bin` is a high-resolution map of **Turkey and surroundings only**. Outside that area you see the low-resolution world map (aircraft still work, the background is just coarser). To get a detailed map of your own area, see [Making a map of your own region](#making-a-map-of-your-own-region).

### SD card

Format the card as **FAT32** and copy `regional.bin` and `world.bin` from `SD_Card_Files/` into the **root** directory. The files must have exactly the sizes set in `flight_config.h` (default: regional 2560x1280, world 512x256, 16-bit pixels). On boot the tracker tries the card at 40, 20, 10 and 4 MHz in turn, so slower modules and longer wires still work.

### Making a map of your own region

`tools/generate_map.py` builds a new `regional.bin` (and `world.bin`) from NASA's Blue Marble satellite imagery for any rectangle of the world.

1. Install Python 3.8 or newer, then the packages (this script needs numpy and Pillow; the file also lists pyshp and pyserial for the other tools):
   ```
   pip install -r tools/requirements.txt
   ```
2. Download the source image (27 MB, 21600 x 10800 px): `world.topo.bathy.200407.3x21600x10800.jpg` from NASA's [Blue Marble page](https://visibleearth.nasa.gov/images/73751/july-blue-marble-next-generation-w-topography-and-bathymetry).
3. Run the script with the edges of your area (degrees; south/west are negative). Example for Central Europe:
   ```
   python tools/generate_map.py --source world.topo.bathy.200407.3x21600x10800.jpg --out my_map --lat-min 40 --lat-max 60 --lon-min -5 --lon-max 30 --width 2100 --height 1200
   ```
   Without `--lat-*` / `--lon-*` / `--width` / `--height` it builds the default Turkey map. The source has 60 px per degree, so more than ~60 px per degree only makes the file bigger, not sharper.
4. The script prints six `#define REGION_MAP_...` lines. Paste them over the ones under "3. Your region" in `flight_config.h`, and set `DEFAULT_CENTER_LAT/LON` and the `DATA_BBOX_...` box to your area too.
5. Copy `regional.bin` and `world.bin` from the output folder to the root of the SD card and upload the sketch again.

Limits: the area must not cross the 180° meridian, and width x height x 2 bytes must stay under 7 MB (2560 x 1280 = 6.25 MB). Wrong values stop the build with a message; a file that does not match the settings is rejected at boot (`ERROR: /regional.bin has wrong size ...`).

Map imagery: NASA Earth Observatory, Blue Marble Next Generation; see [Credits & Data Sources](#credits--data-sources).

### Map labels and borders

Country borders, city names and airport codes are drawn on top of the satellite map for the **whole world**. They are compiled into the firmware from `flight_overlay.h` (flash, not the SD card), so they need no setup. Coastlines are not drawn: the satellite map already shows them.

What you see depends on the zoom level (`DEFAULT_ZOOM` 6 is country level):

| Zoom | Shown |
|---|---|
| 3 and up | Country borders (simplified below zoom 6, full detail from zoom 6), national capitals and cities of 5 million or more |
| 5 and up | Cities of 1 million or more, capitals of small countries |
| 7 and up | Cities of 250 000 or more, large airports (light blue `+` symbol only at zoom 7–8) |
| 9 and up | Towns of 50 000 or more, IATA codes of the large airports (e.g. `IST`), medium airports with scheduled flights (symbol + code, e.g. `TEQ`, `GZP`) |

Labels never overlap and stay put while you pan: which places get a symbol and a name at each zoom level is worked out in advance by `tools/generate_overlay.py` and stored in `flight_overlay.h`, so a name never jumps, flips to the other side or blinks when the map moves; it only slides in and out at the screen edge. The name is always right of its symbol. Where two would collide, the more important one wins: what was already shown one zoom level further out first, then cities shown one level further out, airports, and the cities that appear at the current zoom level. Places with no room at any zoom level are left out.

Each layer can be switched off in `flight_config.h`:

| Setting | Default | Meaning |
|---|---|---|
| `MAP_SHOW_BORDERS` | `1` | Country borders |
| `MAP_SHOW_CITIES` | `1` | City names |
| `MAP_SHOW_AIRPORTS` | `1` | Airport codes |

Labels are plain ASCII (the TFT font has no accented letters), e.g. `Izmir`, `Sanliurfa`.

**Rebuilding `flight_overlay.h`** (only needed for fresher data or a different selection):

1. Install Python 3.8 or newer, then the packages:
   ```
   pip install -r tools/requirements.txt
   ```
2. Run the script from the project folder:
   ```
   python tools/generate_overlay.py
   ```
   It downloads about 14 MB of source data (most of it OurAirports' `airports.csv`) into `tools/.cache/` (reused on the next run; delete the folder or add `--refresh` to download again; it does not belong in git) and overwrites `flight_overlay.h` in the project folder. At the end it prints the number of border points, cities and airports and the estimated flash size.
3. Upload the sketch again.

Useful options:

| Option | Default | Meaning |
|---|---|---|
| `--min-city-pop N` | `50000` | Leave out towns smaller than N people (capitals are always kept). Raise it to save flash. |
| `--no-airports` | | No airport codes. |
| `--bbox LAT_MIN LAT_MAX LON_MIN LON_MAX` | whole world | Only keep data inside this rectangle, e.g. `--bbox 25 55 10 60`. |
| `--simplify DEG` | `0.1` | How much the zoomed-out borders are simplified, in degrees. |
| `--out FOLDER` | project folder | Where `flight_overlay.h` is written. |
| `--preview FOLDER` | | Also draw `overlay_world.png` and `overlay_turkey.png` to check the result (needs Pillow). |

The default file uses about 223 KB of flash. Keep it under ~400 KB; the script prints a warning above that.

Borders and cities come from Natural Earth (1:50m admin-0 boundary lines, 1:10m populated places), airports from OurAirports (`airports.csv`: large and medium airports with an IATA code and scheduled service); both are public domain, see [Credits & Data Sources](#credits--data-sources). Borders follow Natural Earth's de facto boundaries; disputed areas are shown as Natural Earth draws them.

## Controls

| Input | Action |
|---|---|
| **Joystick X/Y** | Pan the map (East/West, North/South) |
| **Joystick click** | Reset the viewport to the default center |
| **BTN A** | Zoom in |
| **BTN B** | Zoom out |
| **BTN C** | Select the aircraft nearest to the center (shows its flight path and route) / deselect |
| **BTN D** | Open / close the settings page (closing saves the changes) |

**Settings page** (BTN D): move the joystick up/down to pick a line and left/right to change it. BTN D or the joystick click closes the page; zoom and select do nothing while it is open.

| Setting | Values |
|---|---|
| Sound | On / Off |
| Night shade | Off / Light / Medium / Dark |
| Scale bar | Off / km / miles |
| Ground planes | Show / Hide (aircraft on the ground) |
| Flight path | On / Off: the path the selected aircraft has flown and its departure/arrival airports (see [Flight path and route data](#flight-path-and-route-data)). Default On (`DEFAULT_FLIGHT_PATH` in `flight_config.h`) |

## Testing on the device

For developers: `tools/device_test.py` checks the controls and the screen on a real board, without touching it.

1. Set `#define TEST_HOOKS 1` in `flight_config.h` and upload. (The board then also accepts test commands on the serial port; set it back to 0 afterwards.)
2. Close the Serial Monitor, then run (replacing the port with your board's serial port):
   ```
   pip install -r tools/requirements.txt
   python tools/device_test.py --port COM3
   ```
   `--port` is required: e.g. `COM3` on Windows, `/dev/ttyACM0` on Linux, or `/dev/cu.usbmodem...` on macOS.

The script presses the buttons and moves the joystick virtually (through the same 5 ms sampling and debounce as real presses), zooms through every level, pans in all directions, pans and zooms at the same time, selects an aircraft, goes through every line of the settings page, checks the flight path and route of a selected aircraft (path loaded and drawn, time to load, turning it off and on without a new request, route found), checks full map redraw timing with borders, cities and airports at several zoom levels, and resets the view. To save OpenSky credits it selects at most 10 aircraft per run; if OpenSky has no path for the aircraft or the request fails (for example with HTTP 429), the flight path checks are skipped and a warning is printed in the summary. It checks the result of every step, measures the time from a press to the screen and saves screenshots plus a serial log in `device_test_out/`. Your view and settings are restored at the end; the exit code is 0 when every check passes. Checks that cannot run (for example when no aircraft is flying in the test area) are reported as skipped and do not fail the run.

## Troubleshooting

Open the Serial Monitor at **115200 baud** (*USB CDC On Boot: Enabled*). These are the log lines you are most likely to see, and what to do about them.

**`[SETUP] SD Card FAILED at 40/20/10/4 MHz — card missing, not FAT32, or wiring problem (no maps)`**
The card could not be opened at any speed. Check that the card is inserted, formatted as **FAT32** (not exFAT; cards over 32 GB often need a third-party formatter), and that SD_CS, SCK, MOSI and MISO are wired as in the [pin map](#pin-map). Also check that `regional.bin` and `world.bin` are in the **root** and have the right size (`ERROR: ... has wrong size`). Other lines to know: `ERROR: Insufficient PSRAM for ...` means the PSRAM option is not **OPI PSRAM** (or the board has less than 8 MB).

**`[SETUP] Joystick X reads 4095 (expected ~2048 at rest) — axis disabled until it reads a rest value ...`**
At boot the joystick must read about the middle of the ADC range (2048 +/- 400, `JOY_ADC_TOLERANCE`). A value near 0 or 4095 means the stick was held, not connected, or not powered. That axis is ignored (so a loose wire cannot make the map drift) until it reads a plausible rest value again. Check the 3.3 V / GND / signal wiring and keep your hands off the stick while the board boots.

**`[NET] WiFi not connected after 15 s` followed by `[NET] Diagnose: '<ssid>' NOT found among N networks — 5 GHz-only network ...`**
The board could not join your WiFi within `WIFI_TIMEOUT_MS` (the map and controls keep working meanwhile; booting does not wait for WiFi), and a scan did not see your SSID. Most often the network is **5 GHz only**: the ESP32-S3 only does 2.4 GHz. The log then lists the 2.4 GHz networks it can see. Also check the spelling (case-sensitive) and the signal strength. If instead you see `network is visible → check WIFI_PASSWORD`, the password is wrong.

**`[NET] HTTP error: 401` / `403` / `OAuth2 token request rejected` / `OAuth2 token refused by the API` / `Auth rejected`**
OpenSky refused your credentials. Check `OPENSKY_CLIENT_ID` and `OPENSKY_CLIENT_SECRET` (no extra spaces or quotes). Basic Auth (`OPENSKY_USER` / `OPENSKY_PASS`) is no longer accepted by OpenSky, so use an OAuth2 API client instead, or leave everything empty for anonymous mode. After a rejected token request the tracker waits 5 minutes before trying again.

**`[NET] HTTP 429 rate limit — backing off for N s (non-blocking)`**
Your OpenSky credits for the day are used up (or you are polling too often / using a large bounding box). The tracker pauses requests by itself and resumes later; the last data stays on screen until it becomes stale. Use a smaller [bounding box](#your-region), a registered account, or wait.

**Aircraft appear only every ~15 minutes / `[NET] Anonymous throttle, next request in ...`**
That is normal in **anonymous mode**: OpenSky only allows 400 credits per day, so the tracker sends one request about every 15-16 minutes. Add OAuth2 credentials to get an update every 2 minutes.

**Blank screen, but the serial log looks fine** - the TFT_eSPI `User_Setup.h` is missing or wrong, see [TFT_eSPI Setup](#tft_espi-setup).

**"Sketch too big" when compiling** - choose the **Huge APP (3MB No OTA/1MB SPIFFS)** partition scheme, see [Arduino IDE Settings](#arduino-ide-settings).

**Arduino IDE complains that the sketch folder must match the `.ino` name** - rename the folder to `ESP32-Flight-Tracker`, see the note at the top.

## Credits & Data Sources

### Libraries & Platform

- [espressif/arduino-esp32](https://github.com/espressif/arduino-esp32) — ESP32-S3 Arduino core (`WiFi`, `NetworkClientSecure` + built-in CA bundle, `HTTPClient`, `Preferences`, `SD`, `SPI`, `Wire`, FreeRTOS).
- [Bodmer/TFT_eSPI](https://github.com/Bodmer/TFT_eSPI) — ST7735 TFT driver and sprite rendering.
- [olikraus/u8g2](https://github.com/olikraus/u8g2) — SH1106 / SSD1306 I2C OLED display driver.

### Data Sources

- [The OpenSky Network](https://opensky-network.org) — live aircraft positions and flight paths. OpenSky's free API is meant for **research and non-commercial use**; for anything commercial, contact OpenSky first. As OpenSky asks, its data is credited here: "The OpenSky Network, https://opensky-network.org", and the original paper: Matthias Schäfer, Martin Strohmeier, Vincent Lenders, Ivan Martinovic and Matthias Wilhelm, "Bringing up OpenSky: A large-scale ADS-B sensor network for research", in *Proceedings of the 13th IEEE/ACM International Symposium on Information Processing in Sensor Networks (IPSN)*, pp. 83-94, April 2014.
- [adsbdb](https://www.adsbdb.com) — callsign-to-route origin/destination lookup (route data by David Taylor and Jim Mason; displayed only, not stored or copied).
- [NASA Earth Observatory — Blue Marble Next Generation](https://visibleearth.nasa.gov/collection/1484/blue-marble) — July 2004 satellite basemap imagery with topography and bathymetry (`regional.bin`, `world.bin`; Reto Stöckli et al.; NASA imagery is not subject to copyright in the United States — credit "NASA").
- [Natural Earth](https://www.naturalearthdata.com) — public domain country borders and populated places.
- [OurAirports](https://ourairports.com/data/) — public domain airport IATA codes and coordinates.

### Optional PC Tools

- [NumPy](https://numpy.org), [Pillow](https://python-pillow.org), [pyshp](https://github.com/GeospatialPython/pyshp), [pySerial](https://github.com/pyserial/pyserial).

**Not for navigation or any safety-related use.** Positions can be delayed, incomplete or wrong, and routes are matched by callsign only.

## License

This repository's source code is licensed under the MIT License — see [LICENSE](LICENSE) for details.

Third-party libraries, APIs, and datasets (including The OpenSky Network's non-commercial terms of use, adsbdb route data, NASA Blue Marble imagery, Natural Earth, and OurAirports) remain subject to their respective licenses and terms.
