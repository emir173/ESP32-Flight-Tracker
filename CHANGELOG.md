# Changelog

## v1.2 — 2026-12

A stability and setup release. Works without an OpenSky account out of the box, no longer freezes on errors, supports current OpenSky accounts (OAuth2), and is much easier to set up on other ESP32-S3 boards.

Tested on ESP32-S3 N16R8 with arduino-esp32 core 3.3.12, TFT_eSPI 2.5.43 and U8g2 2.36.19.

### ⚠️ Upgrade notes (read before updating)

- **Partition scheme changed.** The custom `partitions.csv` was removed. In Arduino IDE select **Tools → Partition Scheme → "Huge APP (3MB No OTA/1MB SPIFFS)"**. Works with 4, 8 and 16 MB flash. A board with **8 MB OPI PSRAM** is still required (the map is loaded into PSRAM).
- **`flight_config.h` was reorganised.** Copy your WiFi settings into the new file instead of keeping the old one. New settings: `OPENSKY_CLIENT_ID`, `OPENSKY_CLIENT_SECRET`, `OPENSKY_ANON_POLL_MS`, `OPENSKY_TLS_VERIFY`, back-off limits. `WIFI_RETRY_MS` is now 30 s.
- **OpenSky credentials default to empty**, so the tracker runs in anonymous mode. Newer OpenSky accounts need **OAuth2** (`OPENSKY_CLIENT_ID` / `OPENSKY_CLIENT_SECRET`). Username/password only works for legacy accounts.
- **Credentials can now live in `flight_secrets.h`** (git-ignored; copy `flight_secrets.h.example`). Editing `flight_config.h` directly still works.
- **The ESP32-S3 only supports 2.4 GHz WiFi.** If your router uses a separate 5 GHz name, use the 2.4 GHz one.

### Added

- **OpenSky OAuth2** (client credentials). The token is cached and renewed before it expires or after a 401. Priority: OAuth2 → Basic Auth → anonymous.
- **Anonymous mode that respects the daily limit**: about one request every 15 minutes when no credentials are set.
- **TLS certificate verification** using the CA bundle built into the ESP32 core (`OPENSKY_TLS_VERIFY`, on by default; requires NTP time).
- **Settings page on BTN_D**: sound, night shading (off / light / medium / dark), scale bar (off / km / miles), hiding aircraft on the ground and the flight path (on / off), changed with the joystick and saved across reboots. First-boot defaults: `DEFAULT_SOUND`, `DEFAULT_NIGHT_SHADE`, `DEFAULT_SCALE_BAR`, `DEFAULT_HIDE_GROUND`, `DEFAULT_FLIGHT_PATH` in `flight_config.h`.
- **Flight path and route of the selected aircraft**: the path it has flown on this flight (OpenSky `/tracks`) is drawn in the altitude colors of the aircraft icons and joined to its current position; departure and arrival airports are looked up live from adsbdb.com by callsign, marked on the map and shown in the info box instead of the country (e.g. `IST>ICN`). One path request (4 credits from OpenSky's separate track budget) and one route request per selection; the path is refreshed every 5 minutes and reused when the same aircraft is selected again within a minute. "Flight path" (line 5 of the settings page, `DEFAULT_FLIGHT_PATH`) turns both off; `ROUTE_LOOKUP_HOST ""` turns off the route lookup. Route data: David Taylor and Jim Mason, via adsbdb.com; shown only, never stored.
- **Optional `flight_secrets.h`** with `.gitignore` and an example file, so passwords never end up on GitHub.
- **Diagnostics in the serial log**:
  - WiFi disconnect reason.
  - On a WiFi timeout, the list of visible 2.4 GHz networks.
  - SD card speed used.
  - PSRAM size.
  - Joystick calibration result.
  - OLED detection.
  - Auth mode.
  - Back-off status.
- **Map background cache**: the map, borders and city labels are only redrawn when you pan or zoom; other frames reuse a 40 KB PSRAM copy. With the map files loaded, map drawing dropped from 44 ms to 1.6 ms per frame (whole frame: 70 ms to 28 ms with 200 aircraft). `DEBUG_RENDER_TIMING` prints frame timings to the serial monitor.
- **Map file validation**: wrong-sized or partially read `regional.bin` / `world.bin` files are rejected instead of showing garbage or crashing.
- **Map of your own region**: `tools/generate_map.py` builds `regional.bin` / `world.bin` for any area from NASA Blue Marble imagery (public domain) and prints the matching settings. The regional map's edges and size are now set in `flight_config.h` (`REGION_MAP_LAT/LON_MIN/MAX`, `REGION_MAP_W/H`); invalid values stop the build with a clear message.
- **Night shading**: the night side of the map is darkened according to the real position of the sun (NTP time), with a soft twilight edge, updated every minute. City labels, borders and aircraft stay bright. Darkness is set in the settings page.
- **Scale bar and north arrow**: the bottom-left corner shows a distance that fits the zoom level (km or miles, set in the settings page), measured at the latitude of the screen centre, on a translucent dark backing so it stays readable over labels and aircraft; it moves up when the aircraft info box is open. Turning the scale off keeps the north arrow.
- **Status warnings on the TFT**: `NO WIFI` (red) while WiFi is down and `STALE` (yellow) when the data is too old to show, in the top bar.
- **Country borders, cities and airports for the whole world**: border lines from Natural Earth in two levels of detail (simplified below zoom 6, full from zoom 6), cities shown by size as you zoom in (capitals and the largest cities first, full ASCII names), and airports with scheduled service from OurAirports, drawn as a light blue "+" (large airports from zoom 7, medium ones from zoom 9, so the default zoom 6 shows city names only) with the IATA code from zoom 9. Which places and labels are shown is worked out once per zoom level by the generator (no overlaps, 2 px apart; cities already shown one zoom level further out win over airports, airports over the cities that appear at the current zoom), so labels stay put while panning instead of jumping or flickering; at the screen edge a label is cut off rather than hidden. A full map redraw takes about 47-55 ms (was ~44 ms). Each layer can be turned off in `flight_config.h` (`MAP_SHOW_BORDERS`, `MAP_SHOW_CITIES`, `MAP_SHOW_AIRPORTS`). The data lives in the generated `flight_overlay.h`; `tools/generate_overlay.py` rebuilds it from the public-domain sources (optionally cut to a smaller area).
- **Smaller aircraft when zoomed out**: at zoom 6 and below (`PLANE_SMALL_MAX_ZOOM`) aircraft are drawn as 11x11 sprites (same shape and altitude colours, `flight_plane_frames_small.h`), so busy areas such as Istanbul are less cluttered; the selection ring scales with them. Average frame time with ~170 aircraft dropped from ~19 to ~17 ms.
- **On-device test for developers**: with `TEST_HOOKS 1`, `tools/device_test.py` presses buttons and moves the joystick virtually over USB, checks zoom, panning, selection, every line of the settings page, the flight path and route (loaded, drawn, time to load, off/on without a new request), the time of a full map redraw with borders, cities and airports at several zoom levels (under 60 ms, with screenshots of the labels) and view reset, measures input latency and saves screenshots. At most 10 aircraft are selected per run to save OpenSky credits. Checks that cannot run (older firmware, no suitable aircraft, no path from OpenSky or HTTP 429) are reported as skipped.
- **SD card speed fallback**: tries 40 → 20 → 10 → 4 MHz.
- README: "Credits & Data Sources" and "License" sections (libraries, OpenSky non-commercial use and citation, adsbdb, NASA Blue Marble, Natural Earth, OurAirports, PC tools; MIT license; not for navigation).
- README: board settings table, tested versions, the author's TFT_eSPI `User_Setup.h`, pin table, quick-start checklist, troubleshooting based on real log messages.

### Fixed

- **2-second freezes while the board is plugged into a PC with no serial monitor open** (USB Mode "Hardware CDC"): once the USB serial buffer was full, every log line waited 2 s. Log output now never waits; unread output is dropped.
- **Missed button presses** (mostly zoom out while panning): buttons are now sampled every 5 ms by a timer instead of once per frame, so a short press is no longer lost during slow frames.
- **Faster reaction to the controls**: panning, zooming, selecting and the view reset are drawn immediately instead of at the next 100 ms frame slot. Measured from the start of a press to the new frame on screen: zoom ~170 → ~125 ms, select 147 → 68 ms, pan 81 → 64 ms.
- **5-minute freeze on HTTP 429**: rate limiting is now non-blocking. The `Retry-After` headers are honoured, and 5xx and 401/403 responses also back off.
- **"OFFLINE" screen drawn over the map** when the first fetch failed. The map is now always usable.
- **No screen update when no map is loaded**, even after data arrived.
- **Truncated responses were accepted** as a partial aircraft list. OpenSky sends no Content-Length, and the reader used to stop after 300 ms of silence; it now waits for the connection to close (with a 2 s idle limit).
- **First fetch waited 2 minutes** after a transient failure; it now retries after 15 s until data arrives.
- **WiFi reconnect loop**: the radio is no longer switched off every 5 s, and the "sta is connecting, cannot set config" error is gone.
- **Clock never synced** if WiFi connected after the boot timeout.
- **Stale aircraft stayed on screen forever**: an empty region (`"states":null`) clears the list, and data older than 21 minutes is hidden.
- **Aircraft froze** for the last ~5 minutes of each anonymous polling cycle.
- **Aircraft with unknown heading** were moved north; they now stay at the reported position.
- **Aircraft with only one coordinate** were placed at latitude/longitude 0; invalid or out-of-range values are rejected.
- **Flight path and route robustness**: a cut-off or empty `/tracks` or adsbdb response is treated as an error and retried after 60 s, instead of drawing a partial path or keeping a half route such as `IST>?`. The OAuth2 token response is read with a size limit and timeouts (it could hang the fetch task on a half-open connection). The `/tracks` back-off can no longer get stuck, and an aircraft selected during it shows no endless "loading". Only valid 6-digit hex ICAO24 codes (lower case) go into the request URL. A `Content-Length: 0` response no longer waits 15 s. A route is looked up when the callsign arrives after the aircraft was selected.
- **"ALT:0 ft" / "SPD:0 kmh"** for aircraft whose altitude or speed OpenSky did not send; the info box now shows `ALT:---` / `SPD:---`.
- **Stutter while panning every 0.8 s**: the OLED update (~25 ms over I2C) no longer runs in the same pass as a TFT frame.
- Closing the settings page no longer redraws the whole map unless night shading changed, and zoom/select presses made on the settings page no longer reach the map after it closes.
- **Possible endless loops** on NaN/Inf values in projection and heading normalisation.
- **Map edge artefacts**: colour-channel overflow in bilinear filtering produced pink/white pixel bands at region borders and ±180°.
- **Plain blue screen at zoom ≤ 5** when `world.bin` was missing.
- **Pole smearing at zoom 1.**
- **Wrong city labels**: Gaziantep was drawn on Diyarbakır, Bursa near Bilecik, Eskişehir near Sakarya.
- **Selected aircraft** could switch to the wrong plane while the list was refreshed (cross-core race).
- **"Update: 4294967 s"** glitch on the OLED and the offline screen.
- **Buttons blocked the whole program while held.** They are now debounced without blocking; zoom auto-repeats while held, and a button held at boot is ignored.
- **Joystick**:
  - Averaged calibration.
  - An unplugged or noisy stick no longer pans the map forever.
  - Pan position is saved.
  - No beeping at the ±85° limit.
  - Fewer flash writes.
- **Heading sprite** rounds to the nearest 5° frame.
- **Aircraft near the screen edge** are drawn partially instead of popping in and out.
- **First HTTPS request ran on the small loop stack**; all requests now run in the 16 KB fetch task.
- **The OLED I2C address** from `hardware_config.h` is now actually used.

### Changed

- **Faster boot**: the main screen no longer waits for WiFi (≈2 s to the map instead of 7–12 s); WiFi connects in the background and aircraft appear as soon as it is up. WiFi uses fast scan, which joined the network 3–4 s sooner in tests.
- After WiFi connects, the first fetch waits briefly for the NTP clock instead of being skipped (needed for certificate checks).
- The device hostname is now `flight-tracker`.
- The `TFT_CS` redefinition warning is gone. Mismatched SPI pins between `hardware_config.h` and `User_Setup.h` produce a compile warning, not an error.
- Removed leftovers of the E-OS console: the partition table, launcher sound setting and hostname.
- Removed `flight_borders.h` (country outlines of Turkey and its neighbours only); it is replaced by the generated `flight_overlay.h`. When updating an existing copy, delete the old file.
- Removed the unused ArduinoJson requirement; the response is parsed by the built-in parser.
- Documentation corrected: the regional map is 2560×1280, rendering is capped at 10 FPS, and the "chunked JSON" description is gone.

### Known limitations

- The OpenSky query box (`DATA_BBOX_*`) and time zone default to Turkey. Change them in the "Your region" section of `flight_config.h`. Larger boxes cost more OpenSky credits.
- At most 200 aircraft are kept (`MAX_AIRCRAFT`).
- OpenSky's `/tracks` endpoint is experimental: some aircraft have no path. Routes are matched by callsign only and can be wrong; a route the aircraft is clearly not on (detour over `ROUTE_MAX_DETOUR` × the airport distance + `ROUTE_DETOUR_SLACK_KM`) is hidden, smaller mistakes can still get through.
