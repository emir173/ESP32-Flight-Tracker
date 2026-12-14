#!/usr/bin/env python3
"""
On-device test for ESP32 Flight Tracker (needs firmware built with TEST_HOOKS 1).

Drives the tracker over the USB serial port with virtual button presses and
joystick moves (they go through the same 5 ms sampler and debounce as real
presses), checks the resulting state, measures input latency and saves
screenshots of the TFT.

    pip install -r tools/requirements.txt
    python tools/device_test.py --port COM3            (Windows)
    python tools/device_test.py --port /dev/ttyACM0    (Linux; macOS: /dev/cu.usbmodem...)

The board is not reset. The view and the settings are restored at the end.
Exit code 0 = all checks passed. A check that cannot run (older firmware
without the flight path or map redraw time, no aircraft on screen, or no
flight path data from OpenSky) is reported as skipped and does not fail
the run.

Section 10 checks how long a full redraw of the map background (map,
country borders, cities, airports) takes at several zoom levels
(MAX_MAP_US) and saves screenshots 09-13 of the labels.

OpenSky credits: with "Flight path" on, every newly selected aircraft makes
one OpenSky /tracks request (4 credits; anonymous access has 400 credits a
day, separate from the state vector budget) and one adsbdb.com route
request. The script therefore selects at most MAX_NEW_SELECTIONS (10)
aircraft per run (section 7 and the flight path test together), i.e. at
most ~40 track credits. Don't run it many times in
a row in anonymous mode, or the flight path checks get skipped with
"network error / 429".
"""
import argparse
import base64
import os
import queue
import re
import statistics
import sys
import threading
import time
import zlib

try:
    import serial
    import numpy as np
    from PIL import Image
except ImportError as e:
    sys.exit("Missing Python package (%s). Install the requirements:\n"
             "    pip install -r tools/requirements.txt\n"
             "(device_test.py needs pyserial, numpy and Pillow)" % e.name)

DEFAULT_LAT, DEFAULT_LON, DEFAULT_ZOOM = 39.5, 32.0, 6   # flight_config.h DEFAULT_*
PRESS_MS = 80           # a normal, short button press
MAX_APPLIED_MS = 150    # press start -> firmware acted on it
MAX_SCREEN_MS = 250     # press start -> frame on the TFT
MAX_LOOP_GAP_MS = 150   # longest time loop() could not react
MAX_MAP_US = 60000      # full map redraw (mapDrawBase: map, borders, cities, airports)
# Longest redraw since boot: includes single outliers while panning (flash
# cache misses, the network task on the other core); steady values are 47-55 ms.
MAX_MAP_PEAK_US = 70000
# Busy views where the flight path test looks for aircraft (lat, lon, zoom).
# The first ones are around Istanbul; the airport views at zoom 9 often
# have aircraft on the ground (OpenSky then may have no path: trkst 3).
SEARCH_VIEWS = (
    (41.05, 28.95, 7),   # Istanbul
    (41.26, 28.74, 9),   # Istanbul Airport (IST)
    (40.90, 29.31, 9),   # Sabiha Gokcen (SAW)
    (41.00, 29.00, 6),   # Istanbul, wider
    (40.00, 32.90, 7),   # Ankara
    (38.40, 27.10, 7),   # Izmir
    (36.90, 30.80, 7),   # Antalya
    (DEFAULT_LAT, DEFAULT_LON, 6),
)


# Flight path (OpenSky /tracks) and route (adsbdb.com) of the selected aircraft
PATH_KEYS = ("path", "trkpts", "trkst", "route", "pathms", "pathseg")
NO_PATH_FW = "firmware has no flight path"
DETAIL_NAMES = {0: "none", 1: "loading", 2: "OK", 3: "not found", 4: "error"}  # trkst / route
PATH_WAIT_S = 10.0       # selection -> trkst leaves "loading"
ROUTE_EXTRA_WAIT_S = 3.0 # extra time for the route once the track is in
MAX_PATH_MS = 8000       # pathms: selection -> track ready
MAX_NEW_SELECTIONS = 10  # aircraft selected per run (OpenSky /tracks credits)

# Map overlay (borders, cities, airports): full redraw time of the map
MAP_KEYS = ("mapus", "mapmaxus")
NO_MAP_FW = "firmware does not report the map redraw time"
MAP_WAIT_S = 0.3         # extra wait after V so the redraw is surely done
# (lat, lon, zoom, label, screenshot). Every view differs from the previous
# one, so each V causes a full redraw of the map background.
OVERLAY_VIEWS = (
    (41.0, 29.0, 3, "zoom 3", "09_overlay_z3.png"),
    (41.0, 29.0, 5, "zoom 5", "10_overlay_z5.png"),
    (41.0, 29.0, 7, "zoom 7", "11_overlay_z7.png"),                 # Istanbul: IST, SAW
    (41.1, 28.9, 9, "zoom 9", "12_overlay_z9.png"),
    (48.5, 10.0, 6, "zoom 6 (Europe)", "13_overlay_europe_z6.png"), # world map, detailed borders
)


def has_path(s):
    """True if the firmware reports the flight path and route."""
    return all(k in s for k in PATH_KEYS)


def settings_keys(s):
    """[STATE] keys of the settings page lines, in page order."""
    return (("sound", "night", "scale", "ground")
            + (("path",) if has_path(s) else ()))


def set_setting(dev, joy, key, on):
    """Settings page -> the line of an on/off setting -> set it -> close
    (saves). Returns the state after a map frame was drawn."""
    line = settings_keys(dev.state()).index(key)
    dev.press("D")
    time.sleep(0.2)
    for _ in range(line):                       # cursor starts on line 1
        joy(0, -1)
    if dev.state()[key] != on:
        joy(1, 0)
    dev.press("D")
    time.sleep(0.3)                             # let a map frame be drawn
    return dev.state()


class Device:
    def __init__(self, port, log_path):
        self.ser = serial.Serial()
        self.ser.port = port
        self.ser.baudrate = 115200
        self.ser.timeout = 0.05
        self.ser.dtr = False        # don't reset the board when opening
        self.ser.rts = False
        self.ser.open()
        try:
            log_dir = os.path.dirname(log_path)
            if log_dir:
                os.makedirs(log_dir, exist_ok=True)
            self.log = open(log_path, "w", encoding="utf-8")
        except Exception:
            self.ser.close()
            raise
        self._log_lock = threading.Lock()
        self.lines = queue.Queue()
        self._stop = False
        self._t = threading.Thread(target=self._reader, daemon=True)
        self._t.start()

    def _write_log(self, text):
        with self._log_lock:
            if not self.log.closed:
                self.log.write(text)
                self.log.flush()

    def _reader(self):
        buf = b""
        while not self._stop:
            try:
                chunk = self.ser.read(4096)
            except serial.SerialException:
                break
            if not chunk:
                continue
            buf += chunk
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                line = raw.decode("utf-8", "replace").rstrip("\r")
                self._write_log(f"{time.monotonic():10.3f} {line}\n")
                self.lines.put((time.monotonic(), line))

    def close(self):
        self._stop = True
        self._t.join(timeout=1)
        self.ser.close()
        with self._log_lock:
            self.log.close()

    def send(self, cmd):
        self._write_log(f"{time.monotonic():10.3f} >>> {cmd}\n")
        self.ser.write((cmd + "\n").encode())

    def drain(self):
        while not self.lines.empty():
            self.lines.get_nowait()

    def wait_for(self, prefix, timeout):
        """Next line starting with prefix (other lines are skipped)."""
        end = time.monotonic() + timeout
        while True:
            left = end - time.monotonic()
            if left <= 0:
                return None
            try:
                _, line = self.lines.get(timeout=left)
            except queue.Empty:
                return None
            if line.startswith(prefix):
                return line

    def state(self):
        self.drain()
        self.send("Q")
        line = self.wait_for("[STATE]", 2.0)
        if not line:
            raise RuntimeError("no [STATE] reply - is the firmware built with TEST_HOOKS 1?")
        return {k: float(v) if "." in v else int(v)
                for k, v in re.findall(r"(\w+)=(-?[\d.]+)", line)}

    def press(self, btn, ms=PRESS_MS, timeout=1.5):
        """Virtual press; returns (applied_ms, screen_ms) or None if missed."""
        self.drain()
        self.send(f"P {btn} {ms}")
        line = self.wait_for(f"[LAT] {btn} ", timeout + ms / 1000)
        if not line:
            return None
        m = re.search(r"applied \+(\d+) ms, on screen \+(\d+) ms", line)
        return (int(m.group(1)), int(m.group(2))) if m else None

    def view(self, lat, lon, zoom):
        self.drain()
        self.send(f"V {lat} {lon} {zoom}")
        if not self.wait_for("[TEST] ok V", 2.0):
            raise RuntimeError("V command failed")
        time.sleep(0.3)   # let a frame with the new view be drawn

    def screenshot(self, path, timeout=10.0):
        self.drain()
        self.send("G")
        head = self.wait_for("[SHOT] ", timeout)
        if not head or "ERROR" in head:
            raise RuntimeError(f"screenshot failed: {head}")
        w, h, n = map(int, head.split()[1:4])
        data = bytearray()
        end = time.monotonic() + timeout
        while True:
            left = end - time.monotonic()
            if left <= 0:
                raise RuntimeError("screenshot timed out")
            line = self.wait_for("[", left)
            if line is None:
                raise RuntimeError("screenshot timed out")
            if line.startswith("[D] "):
                data += base64.b64decode(line[4:])
            elif line.startswith("[SHOTEND] "):
                crc = int(line.split()[1], 16)
                break
        if len(data) != n or (zlib.crc32(bytes(data)) & 0xFFFFFFFF) != crc:
            raise RuntimeError(f"screenshot corrupt ({len(data)}/{n} bytes)")
        save_png(bytes(data), w, h, path)


def save_png(data, w, h, path, scale=4):
    """TFT_eSprite keeps 16-bit pixels byte-swapped; the colour values are
    the panel's BGR565 order (see RGB_FIX), so swap back to RGB for the PNG."""
    v = np.frombuffer(data, dtype=">u2").reshape(h, w).astype(np.uint32)
    b = ((v >> 11) & 0x1F) * 255 // 31
    g = ((v >> 5) & 0x3F) * 255 // 63
    r = (v & 0x1F) * 255 // 31
    img = Image.fromarray(np.dstack([r, g, b]).astype(np.uint8), "RGB")
    img.resize((w * scale, h * scale), Image.NEAREST).save(path)


class Report:
    def __init__(self):
        self.checks = []
        self.skipped = []
        self.warnings = []      # repeated in the summary
        self.lat = {}
        self.selections = 0     # aircraft selected so far (credit budget)

    def warn(self, text):
        self.warnings.append(text)
        print(f"  [WARN] {text}")

    def budget_left(self):
        return MAX_NEW_SELECTIONS - self.selections

    def check(self, name, ok, detail=""):
        self.checks.append((name, ok, detail))
        print(f"  [{'PASS' if ok else 'FAIL'}] {name}" + (f" - {detail}" if detail else ""))
        return ok

    def skip(self, name, reason):
        """A check that could not run (old firmware, no suitable aircraft).
        It is not counted as passed or failed."""
        self.skipped.append((name, reason))
        print(f"  [SKIP] {name} - skipped ({reason})")

    def add_lat(self, key, r):
        if r:
            self.lat.setdefault(key, []).append(r)


def select(dev, rep):
    """BTN_C with nothing selected; counts the selection against
    MAX_NEW_SELECTIONS. Returns (latency, state after a frame)."""
    r = dev.press("C")
    time.sleep(0.3)
    s = dev.state()
    if s["sel"] >= 0:
        rep.selections += 1
    return r, s


PATH_LOAD_CHECK = "flight path track loads (trkst 2, points > 0)"
PATH_CHECKS = (
    "flight path is drawn (pathseg > 0)",
    f"flight path ready within {MAX_PATH_MS} ms",
    "flight path off in settings hides it",
    "flight path on again draws it without a new request",
    "deselecting removes the flight path",
)
ROUTE_CHECK = "route lookup answers (found or not in database)"


def path_test(dev, out, rep, joy):
    """Flight path (OpenSky /tracks) and route (adsbdb.com) of a selected
    aircraft, searched through SEARCH_VIEWS. Leaves no aircraft selected and
    the flight path setting as it found it."""
    s = dev.state()
    if not has_path(s):
        for name in (PATH_LOAD_CHECK,) + PATH_CHECKS + (ROUTE_CHECK,):
            rep.skip(name, NO_PATH_FW)
        return
    start_path = s["path"]

    def deselect():
        if dev.state()["sel"] >= 0:
            dev.press("C")
            time.sleep(0.3)

    def skip_all(reason, route_too=True):
        for name in (PATH_LOAD_CHECK,) + PATH_CHECKS + ((ROUTE_CHECK,) if route_too else ()):
            rep.skip(name, reason)

    views = SEARCH_VIEWS
    try:
        if start_path != 1:
            s = set_setting(dev, joy, "path", 1)
            print(f"  (flight path setting was off - on for this test: path {s['path']})")

        # 1. Select an aircraft in the first view that has one on screen
        found = None
        for v in views:
            if rep.budget_left() <= 0:
                print(f"  selection budget used up ({rep.selections}/{MAX_NEW_SELECTIONS})")
                break
            dev.view(*v)
            deselect()
            if dev.state()["onscreen"] == 0:
                print(f"  view {v}: no aircraft on screen")
                continue
            t0 = time.monotonic()
            _, s = select(dev, rep)
            if s["sel"] < 0:
                print(f"  view {v}: nothing selected")
                continue
            found = (v, t0)
            break
        if not found:
            skip_all("no suitable aircraft" if rep.budget_left() > 0 else
                     f"selection budget of {MAX_NEW_SELECTIONS} used up")
            return
        v, t0 = found

        # 2. Wait for the track request to finish (and give the route a bit more)
        end = t0 + PATH_WAIT_S
        s = dev.state()
        while s["sel"] >= 0 and s["trkst"] in (0, 1) and time.monotonic() < end:
            time.sleep(0.25)
            s = dev.state()
        end = time.monotonic() + ROUTE_EXTRA_WAIT_S
        while s["sel"] >= 0 and s["route"] == 1 and time.monotonic() < end:
            time.sleep(0.25)
            s = dev.state()
        time.sleep(0.3)                          # a map frame with the path
        s = dev.state()
        waited = time.monotonic() - t0
        trk, route = s["trkst"], s["route"]
        print(f"  view {v}: sel {s['sel']}, trkst {trk} ({DETAIL_NAMES.get(trk, '?')}), "
              f"trkpts {s['trkpts']}, route {route} ({DETAIL_NAMES.get(route, '?')}), "
              f"pathms {s['pathms']}, pathseg {s['pathseg']} (waited {waited:.1f} s)")
        if s["sel"] < 0:
            skip_all("selected aircraft was lost while waiting")
            return
        dev.screenshot(os.path.join(out, "08_flight_path.png"))

        # 3. Route: 2 = found, 3 = callsign not in the database (passes, noted)
        if route == 4:
            rep.skip(ROUTE_CHECK, "route lookup failed (network error)")
            rep.warn("route lookup (adsbdb.com) returned an error (route=4)")
        else:
            rep.check(ROUTE_CHECK, route in (2, 3),
                      f"route {route} ({DETAIL_NAMES.get(route, '?')})")
            if route == 3:
                rep.warn("route: callsign not in the adsbdb database (route=3) - check passed, "
                         "but the IST>ICN label could not be tested")

        # 4. Track
        if trk == 3:
            skip_all("OpenSky has no track for this aircraft (trkst=3)", route_too=False)
            return
        if trk == 4:
            skip_all("network error / 429 on the OpenSky track request (trkst=4)", route_too=False)
            rep.warn("OpenSky /tracks request FAILED (trkst=4: network error or 429, credits used up?) "
                     "- flight path checks were skipped")
            return
        if not rep.check(PATH_LOAD_CHECK, trk == 2 and s["trkpts"] > 0,
                         f"trkst {trk} ({DETAIL_NAMES.get(trk, '?')}), trkpts {s['trkpts']}"
                         + (f", still loading after {PATH_WAIT_S:.0f} s" if trk == 1 else "")):
            for name in PATH_CHECKS:
                rep.skip(name, "track did not load")
            return
        rep.check(PATH_CHECKS[0], s["pathseg"] > 0, f"pathseg {s['pathseg']}, trkpts {s['trkpts']}")
        print(f"  flight path latency: selection -> track ready {s['pathms']} ms")
        rep.check(PATH_CHECKS[1], 0 < s["pathms"] < MAX_PATH_MS, f"pathms {s['pathms']}")
        pathms = s["pathms"]

        # 5. Setting off / on again (well inside FLIGHT_PATH_REUSE_MS = 60 s)
        off = set_setting(dev, joy, "path", 0)
        rep.check(PATH_CHECKS[2], off["path"] == 0 and off["pathseg"] == 0 and off["sel"] >= 0,
                  f"path {off['path']}, pathseg {off['pathseg']}, sel {off['sel']}")
        on = set_setting(dev, joy, "path", 1)
        rep.check(PATH_CHECKS[3],
                  on["path"] == 1 and on["sel"] >= 0 and on["pathseg"] > 0
                  and on["trkst"] == 2 and on["pathms"] == pathms,
                  f"path {on['path']}, trkst {on['trkst']}, pathseg {on['pathseg']}, "
                  f"pathms {pathms} -> {on['pathms']} (changed = new request)")

        # 6. Deselect
        dev.press("C")
        time.sleep(0.3)
        d = dev.state()
        rep.check(PATH_CHECKS[4], d["sel"] == -1 and d["pathseg"] == 0,
                  f"sel {d['sel']}, pathseg {d['pathseg']}")
    finally:
        deselect()
        if dev.state()["path"] != start_path:
            s = set_setting(dev, joy, "path", start_path)
            print(f"  (flight path setting put back: path {s['path']})")


def map_check_name(label):
    return f"full map redraw under {MAX_MAP_US // 1000} ms at {label}"


MAP_MAX_CHECK = f"longest full map redraw under {MAX_MAP_PEAK_US // 1000} ms"


def has_map_time(s):
    """True if the firmware reports the full map redraw time."""
    return all(k in s for k in MAP_KEYS)


def overlay_test(dev, out, rep):
    """Borders, cities and airports: goes to OVERLAY_VIEWS, saves a
    screenshot of each and checks the time of the full map redraw that the
    view change caused. No aircraft is selected."""
    if not has_map_time(dev.state()):
        for v in OVERLAY_VIEWS:
            rep.skip(map_check_name(v[3]), NO_MAP_FW)
        rep.skip(MAP_MAX_CHECK, NO_MAP_FW)
        return
    rows = []
    for lat, lon, zoom, label, shot in OVERLAY_VIEWS:
        dev.view(lat, lon, zoom)
        time.sleep(MAP_WAIT_S)
        s = dev.state()
        rows.append((label, lat, lon, s["mapus"]))
        rep.check(map_check_name(label), s["mapus"] < MAX_MAP_US,
                  f"mapus {s['mapus']} ({s['mapus'] / 1000:.1f} ms)")
        dev.screenshot(os.path.join(out, shot))
    s = dev.state()
    print(f"  {'view':<16} {'lat':>6} {'lon':>6} {'redraw':>9}")
    for label, lat, lon, us in rows:
        print(f"  {label:<16} {lat:>6.2f} {lon:>6.2f} {us / 1000:>6.1f} ms")
    print(f"  {'longest since boot':<30} {s['mapmaxus'] / 1000:>6.1f} ms")
    rep.check(MAP_MAX_CHECK, s["mapmaxus"] < MAX_MAP_PEAK_US,
              f"mapmaxus {s['mapmaxus']} ({s['mapmaxus'] / 1000:.1f} ms, since boot, "
              f"includes the redraws while panning)")


def run(dev, out, rep):
    s0 = dev.state()
    print(f"Start: lat {s0['lat']} lon {s0['lon']} zoom {s0['zoom']}, "
          f"{s0['aircraft']} aircraft, sound {s0['sound']}, "
          + (f"flight path {s0['path']}" if has_path(s0) else "no flight path in this firmware"))
    dev.send("R")
    dev.wait_for("[TEST] ok R", 2)

    print("\n1. Zoom out 6 -> 1, one press at a time")
    dev.view(DEFAULT_LAT, DEFAULT_LON, 6)
    dev.screenshot(os.path.join(out, "01_zoom6.png"))
    missed = 0
    for z in range(5, 0, -1):
        r = dev.press("B")
        rep.add_lat("B", r)
        missed += r is None
        time.sleep(0.2)
    s = dev.state()
    rep.check("5 x zoom out reach zoom 1", s["zoom"] == 1 and missed == 0,
              f"zoom {s['zoom']}, missed {missed}")
    dev.screenshot(os.path.join(out, "02_zoom1.png"))

    print("\n2. Zoom in 1 -> 10")
    missed = 0
    for z in range(2, 11):
        r = dev.press("A")
        rep.add_lat("A", r)
        missed += r is None
        time.sleep(0.2)
    s = dev.state()
    rep.check("9 x zoom in reach zoom 10", s["zoom"] == 10 and missed == 0,
              f"zoom {s['zoom']}, missed {missed}")
    dev.screenshot(os.path.join(out, "03_zoom10.png"))
    dev.press("A")
    rep.check("zoom in at 10 stays 10", dev.state()["zoom"] == 10)

    print("\n3. Quick presses (60 ms press, 60 ms pause)")
    dev.view(DEFAULT_LAT, DEFAULT_LON, 6)
    for _ in range(3):
        dev.send(f"P B 60")
        time.sleep(0.12)
    time.sleep(0.6)
    s = dev.state()
    rep.check("3 quick zoom-out presses -> zoom 3", s["zoom"] == 3, f"zoom {s['zoom']}")

    print("\n4. Debounce limits")
    dev.view(DEFAULT_LAT, DEFAULT_LON, 6)
    dev.send("P B 15")
    time.sleep(0.5)
    rep.check("15 ms blip is ignored", dev.state()["zoom"] == 6)
    r = dev.press("B", 45)
    rep.check("45 ms press is accepted", r is not None and dev.state()["zoom"] == 5,
              f"latency {r}")

    print("\n5. Panning")
    dev.view(DEFAULT_LAT, DEFAULT_LON, 6)
    step = 30.0 / 2 ** (6 - 1)
    for name, dx, dy in (("east", 1, 0), ("west", -1, 0), ("north", 0, 1), ("south", 0, -1)):
        a = dev.state()
        dev.drain()
        dev.send(f"J {dx} {dy} 1000")
        line = dev.wait_for("[LAT] J ", 1.5)
        if line:
            m = re.search(r"applied \+(\d+) ms, on screen \+(\d+) ms", line)
            if m:
                rep.add_lat("J", (int(m.group(1)), int(m.group(2))))
        time.sleep(1.2)
        b = dev.state()
        steps = (b["lon"] - a["lon"]) / step * dx if dx else (b["lat"] - a["lat"]) / step * dy
        other = abs(b["lat"] - a["lat"]) if dx else abs(b["lon"] - a["lon"])
        rep.check(f"pan {name} 1 s", 8 <= round(steps) <= 11 and other < 1e-3,
                  f"{steps:.1f} steps of {step:.4f} deg")

    print("\n6. Pan and zoom at the same time")
    dev.view(DEFAULT_LAT, DEFAULT_LON, 6)
    dev.send("R")
    dev.wait_for("[TEST] ok R", 2)
    dev.send("J 1 0 2500")
    time.sleep(0.5)
    rb = dev.press("B")
    time.sleep(0.5)
    ra = dev.press("A")
    rep.add_lat("B", rb)
    rep.add_lat("A", ra)
    time.sleep(1.5)
    s = dev.state()
    rep.check("zoom presses while panning are not lost",
              rb is not None and ra is not None and s["zoom"] == 6,
              f"zoom {s['zoom']}, B {rb}, A {ra}")
    rep.check(f"no loop stall over {MAX_LOOP_GAP_MS} ms while panning",
              s["maxLoopGapMs"] <= MAX_LOOP_GAP_MS,
              f"max loop gap {s['maxLoopGapMs']} ms, max frame {s['maxRenderUs'] / 1000:.1f} ms")

    print("\n7. Select / deselect aircraft")
    dev.view(DEFAULT_LAT, DEFAULT_LON, 6)
    s = dev.state()
    if s["onscreen"] > 0:
        r, s = select(dev, rep)
        rep.add_lat("C", r)
        sel = s["sel"]
        rep.check("BTN_C selects an aircraft", sel >= 0, f"sel {sel}")
        dev.screenshot(os.path.join(out, "04_selected.png"))
        dev.press("C")
        time.sleep(0.3)
        rep.check("BTN_C again deselects", dev.state()["sel"] == -1)
    else:
        for name in ("BTN_C selects an aircraft", "BTN_C again deselects"):
            rep.skip(name, "no aircraft on screen - no data yet?")

    def joy(dx, dy):              # one short stick move = one menu step
        dev.send(f"J {dx} {dy} 150")   # dy -1 = next line down, +1 = line up
        time.sleep(0.45)

    print("\n8. Settings page (BTN_D)")
    dev.view(DEFAULT_LAT, DEFAULT_LON, 6)
    s = dev.state()
    path_fw = has_path(s)
    # The page has 5 lines (... Ground planes, Flight path); 4 on older firmware
    keys = settings_keys(s)
    start = {k: s[k] for k in keys}

    try:
        dev.press("D")
        time.sleep(0.2)
        rep.check("BTN_D opens the settings page", dev.state()["menu"] == 1)
        dev.screenshot(os.path.join(out, "05_settings.png"))
        joy(1, 0)                                   # line 1: Sound
        s = dev.state()
        rep.check("stick right toggles sound", s["sound"] != start["sound"])
        joy(0, -1); joy(1, 0)                       # line 2: Night shade
        s = dev.state()
        rep.check("night shade goes to the next level", s["night"] == (start["night"] + 1) % 4,
                  f"{start['night']} -> {s['night']}")
        joy(0, -1); joy(1, 0)                       # line 3: Scale bar
        s = dev.state()
        rep.check("scale bar goes to the next mode", s["scale"] == (start["scale"] + 1) % 3,
                  f"{start['scale']} -> {s['scale']}")
        joy(0, -1); joy(1, 0)                       # line 4: Ground planes
        s = dev.state()
        rep.check("ground planes toggle", s["ground"] != start["ground"])
        if path_fw:
            joy(0, -1); joy(1, 0)                   # line 5: Flight path
            s = dev.state()
            rep.check("stick right toggles flight path", s["path"] != start["path"],
                      f"{start['path']} -> {s['path']}")
        else:
            rep.skip("stick right toggles flight path", NO_PATH_FW)
        dev.screenshot(os.path.join(out, "06_settings_changed.png"))
        z = s["zoom"]
        dev.send("P A 80")
        time.sleep(0.4)
        rep.check("zoom button does nothing in the page", dev.state()["zoom"] == z)
        dev.press("D")
        time.sleep(0.3)
        s = dev.state()
        rep.check("BTN_D closes the page and keeps the changes",
                  s["menu"] == 0 and all(s[k] != start[k] for k in keys),
                  ", ".join(f"{k} {start[k]}->{s[k]}" for k in keys))
        dev.screenshot(os.path.join(out, "07_map_changed_settings.png"))

        dev.press("D")                              # reopen (cursor on line 1) and put everything back
        time.sleep(0.2)
        joy(-1, 0)
        for _ in range(len(keys) - 1):              # lines 2..5 (fewer on older firmware)
            joy(0, -1); joy(-1, 0)
        before = dev.state()
        dev.press("S")                              # joystick button closes the page
        time.sleep(0.3)
        s = dev.state()
        rep.check("stick left restores every setting", all(s[k] == start[k] for k in keys),
                  ", ".join(f"{k} {s[k]}" for k in keys))
        rep.check("joystick button closes the page without moving the map",
                  s["menu"] == 0 and s["lat"] == before["lat"] and s["zoom"] == before["zoom"])
    finally:
        try:
            cur = dev.state()
            needs_restore = any(cur[k] != start[k] for k in keys)
            if cur["menu"] == 1:
                dev.press("D")                      # close first so cursor resets to line 1
                time.sleep(0.3)
            if needs_restore:
                dev.press("D")
                time.sleep(0.2)
                for idx, k in enumerate(keys):
                    if idx > 0:
                        joy(0, -1)
                    for _ in range(4):
                        if dev.state()[k] == start[k]:
                            break
                        joy(-1, 0)
                dev.press("D")                      # close and save restored settings to NVS
                time.sleep(0.3)
        except Exception as e:
            print(f"  [WARN] failed to restore settings: {e}", file=sys.stderr)

    print("\n9. Flight path and route")
    path_test(dev, out, rep, joy)
    print(f"  aircraft selected in this run: {rep.selections} (limit {MAX_NEW_SELECTIONS})")

    print("\n10. Map borders, cities and airports")
    overlay_test(dev, out, rep)

    print("\n11. View reset")
    dev.view(30.0, 20.0, 3)
    r = dev.press("S")
    rep.add_lat("S", r)
    s = dev.state()
    rep.check("joystick switch resets the view",
              abs(s["lat"] - DEFAULT_LAT) < 1e-3 and abs(s["lon"] - DEFAULT_LON) < 1e-3
              and s["zoom"] == DEFAULT_ZOOM, f"{s['lat']}, {s['lon']}, zoom {s['zoom']}")

    print("\n12. Latency (press start -> applied / -> on screen)")
    for key in sorted(rep.lat):
        app = [a for a, _ in rep.lat[key]]
        scr = [b for _, b in rep.lat[key]]
        print(f"  {key}: n={len(app)}  applied avg {statistics.mean(app):.0f} max {max(app)} ms | "
              f"on screen avg {statistics.mean(scr):.0f} max {max(scr)} ms")
        rep.check(f"{key} latency within limits",
                  max(app) <= MAX_APPLIED_MS and max(scr) <= MAX_SCREEN_MS)

    s = dev.state()
    print(f"\nFrames {s['frames']}, avg {s['avgRenderUs'] / 1000:.1f} ms, max {s['maxRenderUs'] / 1000:.1f} ms; "
          f"max loop gap {s['maxLoopGapMs']} ms; free heap {s['heap']}, PSRAM {s['psram']}")
    return s0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--port", required=True,
                    help="serial port of the board (e.g. COM3 on Windows, /dev/ttyACM0 on Linux, "
                         "/dev/cu.usbmodem... on macOS)")
    ap.add_argument("--out", default="device_test_out", help="folder for screenshots and the log")
    a = ap.parse_args()
    try:
        dev = Device(a.port, os.path.join(a.out, "serial.log"))
    except serial.SerialException as e:
        sys.exit(f"Could not open serial port {a.port}: {e}")
    rep = Report()
    s0 = None
    try:
        time.sleep(0.3)
        s0 = run(dev, a.out, rep)
    finally:
        try:
            if s0:
                dev.view(s0["lat"], s0["lon"], s0["zoom"])   # put the user's view back
        except Exception as e:
            print(f"Warning: could not restore view: {e}", file=sys.stderr)
        finally:
            dev.close()
    failed = [c for c in rep.checks if not c[1]]
    if rep.warnings:
        print("\nWarnings:")
        for w in rep.warnings:
            print(f"  !! {w}")
    skipped = f", {len(rep.skipped)} skipped" if rep.skipped else ""
    print(f"\n{len(rep.checks) - len(failed)}/{len(rep.checks)} checks passed{skipped}. "
          f"Screenshots and serial log: {os.path.abspath(a.out)}")
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
