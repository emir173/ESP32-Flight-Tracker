#!/usr/bin/env python3
"""
generate_overlay.py - build flight_overlay.h (borders, cities, airports) for
the ESP32 Flight Tracker

The firmware draws three vector layers on top of the satellite map:

  borders    land borders between countries (no coastlines: the Blue Marble
             map already shows them)
  cities     city names, more of them as you zoom in
  airports   IATA codes of airports with scheduled service

All three are compiled into the firmware from flight_overlay.h (flash, no SD
card needed). This script downloads public domain data and writes that file:

  Natural Earth 1:50m admin-0 boundary lines (land)   -> borders
  Natural Earth 1:10m populated places (simple)       -> cities
  OurAirports airports.csv                            -> airports

Natural Earth (naturalearthdata.com) and OurAirports (ourairports.com) are both
in the public domain.

File format (must match flight_map.cpp, see the structs in the output):
  - points are int16 pairs (lat, lon) in 0.01 degree units
  - border lines are cut into chunks of at most 64 points; consecutive chunks
    of one line share their end point (no gaps), lines are split at the 180
    degree meridian
  - every border is written twice: level 0 = simplified with Douglas-Peucker
    (--simplify, default 0.1 degree) for zoom < OVL_DETAIL_ZOOM, level 1 = full
    1:50m detail for zoom >= OVL_DETAIL_ZOOM
  - cities and airports are sorted by minZoom (ascending), then importance
    (descending); labels are plain ASCII (the TFT font has no accents)
  - every place carries showMask / labelMask (bit zoom-3, zoom 3..10): the
    zoom levels where its symbol / its label is drawn. They come from a greedy
    placement per zoom level in map pixels (place_labels), so labels never
    overlap and never move or blink while panning; the firmware does no
    collision test. Places that get no room at any zoom level are left out.

City zoom levels (zoom 3 = a whole continent on screen, 9 = a city area):
  3  national capitals and cities of 5 million or more
  5  1 million or more, and capitals of fewer than 250 000 people
  7  250 000 or more
  9  --min-city-pop (default 50 000) or more
Airports: large airports with their "+" symbol from zoom 7 and their IATA code
from zoom 9 (AIRPORT_LABEL_ZOOM), medium airports with symbol + code from zoom 9.

Usage (all values below are the defaults):

  python tools/generate_overlay.py --out . --cache tools/.cache \
      --simplify 0.1 --min-city-pop 50000

Downloads (~14 MB, mostly airports.csv) are kept in --cache and reused; delete the folder (or use
--refresh) to download them again.

Requires: Python 3.8+, pyshp; Pillow only for --preview
          (pip install -r tools/requirements.txt)
"""

import argparse
import csv
import io
import os
import sys
import unicodedata
import urllib.error
import urllib.request
import zipfile

try:
    import shapefile  # pyshp
except ImportError:
    sys.exit("Missing package. Install it with:  pip install pyshp")

HERE = os.path.dirname(os.path.abspath(__file__))
PROJECT = os.path.dirname(HERE)

URL_BORDERS = "https://naciscdn.org/naturalearth/50m/cultural/ne_50m_admin_0_boundary_lines_land.zip"
URL_CITIES = "https://naciscdn.org/naturalearth/10m/cultural/ne_10m_populated_places_simple.zip"
URL_AIRPORTS = "https://davidmegginson.github.io/ourairports-data/airports.csv"

CHUNK_MAX = 64          # points per OvlLine (firmware limit)
DETAIL_ZOOM = 6         # OVL_DETAIL_ZOOM: level-1 borders from this zoom on
FLASH_LIMIT = 400 * 1024

# sizeof() of the firmware structs on the ESP32 (32-bit pointers)
SIZEOF_LINE = 16        # 4 x int16 + uint32 + uint16 + uint8 + 1 padding
SIZEOF_PLACE = 12       # 2 x int16 + 3 x uint8 + 1 padding + pointer

# City zoom levels: (minZoom, minimum population). Capitals are zoom 3, or
# zoom 5 when they have fewer than SMALL_CAPITAL people.
CITY_LEVELS = ((3, 5_000_000), (5, 1_000_000), (7, 250_000), (9, 0))
SMALL_CAPITAL = 250_000
# Airports: large ones get their "+" symbol from zoom 7 (one level after the
# default zoom 6, so the city names there are not pushed out), their IATA
# code from AIRPORT_LABEL_ZOOM; medium ones appear with symbol + code at 9.
AIRPORT_ZOOM = {"large_airport": 7, "medium_airport": 9}
AIRPORT_LABEL_ZOOM = 9

# Label placement (see place_labels). The firmware draws exactly what is
# decided here, so the labels never move or blink while the map is panned.
PLACE_ZOOM_MIN, PLACE_ZOOM_MAX = 3, 10   # showMask / labelMask bit (zoom - 3)
LABEL_GAP = 2           # px of free space between two placed boxes
ROUND_MARGIN = 1        # extra px: floor() rounding / float differences on the ESP32
LABEL_MAX = 26          # OVL_LABEL_MAX in flight_map.cpp (longer labels are never drawn)
GRID_CELL = 64          # px, cell size of the spatial grid used for placement


# ─────────────────────────── download ───────────────────────────

def fetch(url, cache, refresh):
    """Return the local path of url, downloading it into cache if needed."""
    os.makedirs(cache, exist_ok=True)
    path = os.path.join(cache, url.rsplit("/", 1)[1])
    if refresh or not os.path.isfile(path) or os.path.getsize(path) == 0:
        print(f"download: {url}")
        req = urllib.request.Request(url, headers={"User-Agent": "generate_overlay.py"})
        tmp = path + ".part"
        try:
            with urllib.request.urlopen(req, timeout=120) as r:
                data = r.read()
            with open(tmp, "wb") as f:
                f.write(data)
            os.replace(tmp, path)
        except (urllib.error.URLError, OSError) as e:
            try:
                if os.path.exists(tmp):
                    os.remove(tmp)
            except OSError:
                pass
            sys.exit(f"Download failed for {url}: {e}")
    else:
        print(f"cached  : {path}")
    return path


def open_shapefile(zip_path):
    """pyshp Reader for the single shapefile inside a Natural Earth zip."""
    try:
        with zipfile.ZipFile(zip_path) as z:
            names = z.namelist()
            shp_name = next((n for n in names if n.lower().endswith(".shp")), None)
            if shp_name is None:
                sys.exit(f"Archive has no .shp file: {zip_path}")
            base = shp_name[:-4]

            def part(ext):
                for n in names:
                    if n.lower() == (base + ext).lower():
                        return io.BytesIO(z.read(n))
                return None

            shp, shx, dbf = part(".shp"), part(".shx"), part(".dbf")
    except (zipfile.BadZipFile, OSError) as e:
        sys.exit(f"Failed to read shapefile archive {zip_path}: {e}")
    return shapefile.Reader(shp=shp, shx=shx, dbf=dbf,
                            encoding="utf-8", encodingErrors="replace")


# ─────────────────────────── text ───────────────────────────

# letters that Unicode does not decompose into "base letter + accent"
ASCII_EXTRA = {
    "ı": "i", "İ": "I", "ß": "ss", "ø": "o", "Ø": "O", "æ": "ae", "Æ": "AE",
    "œ": "oe", "Œ": "OE", "ł": "l", "Ł": "L", "đ": "d", "Đ": "D", "ð": "d",
    "Ð": "D", "þ": "th", "Þ": "Th", "ħ": "h", "Ħ": "H", "‘": "'", "’": "'",
    "ʻ": "'", "ʼ": "'", "–": "-", "—": "-",
}


def to_ascii(text):
    """Closest plain-ASCII spelling: accents removed, unknown letters dropped."""
    text = "".join(ASCII_EXTRA.get(ch, ch) for ch in text)
    text = unicodedata.normalize("NFKD", text)
    out = "".join(ch for ch in text if 32 <= ord(ch) < 127)
    return " ".join(out.split())


def c_string(text):
    """C string literal (escapes \\ and ", breaks up ?? trigraphs)."""
    s = text.replace("\\", "\\\\").replace('"', '\\"').replace("??", "?\\?")
    return f'"{s}"'


# ─────────────────────────── geometry ───────────────────────────

def in_bbox(lat, lon, bbox):
    return bbox is None or (bbox[0] <= lat <= bbox[1] and bbox[2] <= lon <= bbox[3])


def split_antimeridian(pts):
    """Split a polyline [(lat, lon), ...] where it jumps across lon = +-180,
    adding the crossing point at both edges."""
    out, cur = [], [pts[0]]
    for (la0, lo0), (la1, lo1) in zip(pts, pts[1:]):
        if abs(lo1 - lo0) > 180.0:
            # unwrap the second point next to the first one, find lat at the edge
            edge = 180.0 if lo0 > 0 else -180.0
            lo1u = lo1 + (360.0 if lo0 > 0 else -360.0)
            t = (edge - lo0) / (lo1u - lo0) if lo1u != lo0 else 0.0
            la = la0 + t * (la1 - la0)
            cur.append((la, edge))
            out.append(cur)
            cur = [(la, -edge)]
        cur.append((la1, lo1))
    out.append(cur)
    return out


def clip_bbox(pts, bbox):
    """Keep the parts of a polyline that touch bbox: a segment is kept when one
    of its ends is inside, so the line reaches just past the bbox edge."""
    if bbox is None:
        return [pts]
    inside = [in_bbox(la, lo, bbox) for la, lo in pts]
    out, cur = [], []
    for i in range(len(pts) - 1):
        if inside[i] or inside[i + 1]:
            if not cur:
                cur = [pts[i]]
            cur.append(pts[i + 1])
        elif cur:
            out.append(cur)
            cur = []
    if cur:
        out.append(cur)
    return out


def douglas_peucker(pts, tol):
    """Simplify a polyline (planar, in degrees); the end points are kept."""
    n = len(pts)
    if n <= 2 or tol <= 0:
        return list(pts)
    keep = [False] * n
    keep[0] = keep[-1] = True
    stack = [(0, n - 1)]
    tol2 = tol * tol
    while stack:
        a, b = stack.pop()
        ay, ax = pts[a]
        by, bx = pts[b]
        dx, dy = bx - ax, by - ay
        seg2 = dx * dx + dy * dy
        best, best_d = -1, tol2
        for i in range(a + 1, b):
            py, px = pts[i]
            if seg2 == 0.0:
                d = (px - ax) ** 2 + (py - ay) ** 2
            else:
                t = ((px - ax) * dx + (py - ay) * dy) / seg2
                t = 0.0 if t < 0.0 else 1.0 if t > 1.0 else t
                d = (px - ax - t * dx) ** 2 + (py - ay - t * dy) ** 2
            if d > best_d:
                best, best_d = i, d
        if best >= 0:
            keep[best] = True
            stack.append((a, best))
            stack.append((best, b))
    return [p for p, k in zip(pts, keep) if k]


def quantize(pts):
    """Degrees -> int16 0.01 degree units, consecutive duplicates removed."""
    out = []
    for la, lo in pts:
        q = (max(-9000, min(9000, round(la * 100))), max(-18000, min(18000, round(lo * 100))))
        if not out or out[-1] != q:
            out.append(q)
    return out


# ─────────────────────────── layers ───────────────────────────

def load_borders(zip_path, bbox):
    """List of polylines [(lat, lon), ...] in degrees."""
    lines = []
    for shp in open_shapefile(zip_path).shapes():
        parts = list(shp.parts) + [len(shp.points)]
        for a, b in zip(parts, parts[1:]):
            pts = [(y, x) for x, y in shp.points[a:b]]
            if len(pts) < 2:
                continue
            for piece in split_antimeridian(pts):
                for clipped in clip_bbox(piece, bbox):
                    if len(clipped) >= 2:
                        lines.append(clipped)
    return lines


def build_lines(lines, tol):
    """-> (points, chunks). points = [(lat, lon) int], chunks = OvlLine tuples
    (latMin, lonMin, latMax, lonMax, first, count, level)."""
    points, chunks = [], []
    for level in (0, 1):
        for line in lines:
            q = quantize(douglas_peucker(line, tol) if level == 0 else line)
            if len(q) < 2:
                continue
            base = len(points)
            points.extend(q)
            # chunks overlap by one point in OVL_POINTS: no copy, no gap
            start = 0
            while start < len(q) - 1:
                end = min(start + CHUNK_MAX, len(q))
                seg = q[start:end]
                lats = [p[0] for p in seg]
                lons = [p[1] for p in seg]
                chunks.append((min(lats), min(lons), max(lats), max(lons),
                               base + start, end - start, level))
                start = end - 1
    return points, chunks


def city_zoom(pop, capital, min_pop):
    if capital:
        # tiny capitals (Vatican City, Monaco, Caribbean islands ...) would
        # crowd the zoom-3 view next to big neighbours: show them from zoom 5
        return 3 if pop >= SMALL_CAPITAL else 5
    if pop < min_pop:
        return None
    for zoom, need in CITY_LEVELS:
        if pop >= need:
            return zoom
    return None


def load_cities(zip_path, bbox, min_pop):
    """-> [(minZoom, importance, lat, lon, label)] sorted for OVL_CITIES."""
    r = open_shapefile(zip_path)
    fields = [f[0].lower() for f in r.fields[1:]]
    seen, out = set(), []
    for rec in r.iterRecords():
        d = dict(zip(fields, rec))
        lat, lon = float(d["latitude"]), float(d["longitude"])
        if not in_bbox(lat, lon, bbox):
            continue
        pop = int(d.get("pop_max") or 0)
        capital = int(d.get("adm0cap") or 0) == 1 and d.get("featurecla", "").startswith("Admin-0 capital")
        zoom = city_zoom(pop, capital, min_pop)
        if zoom is None:
            continue
        label = to_ascii(d.get("nameascii") or d.get("name") or "")
        if not label:
            continue
        q = (round(lat * 100), round(lon * 100))
        key = (label, round(lat), round(lon))
        if key in seen:
            continue
        seen.add(key)
        out.append((zoom, pop + (10 ** 9 if capital else 0), q[0], q[1], label))
    out.sort(key=lambda c: (c[0], -c[1], c[4]))
    return out


def load_airports(csv_path, bbox):
    """-> [(minZoom, importance, lat, lon, label)] sorted for OVL_AIRPORTS."""
    best = {}
    with open(csv_path, encoding="utf-8", newline="") as f:
        for row in csv.DictReader(f):
            zoom = AIRPORT_ZOOM.get(row.get("type", ""))
            iata = (row.get("iata_code") or "").strip().upper()
            sched = (row.get("scheduled_service") or "").strip().lower() in ("yes", "1", "true")
            if zoom is None or not sched or len(iata) != 3 or not iata.isalnum():
                continue
            try:
                lat, lon = float(row["latitude_deg"]), float(row["longitude_deg"])
            except (KeyError, ValueError):
                continue
            if not in_bbox(lat, lon, bbox):
                continue
            item = (zoom, 1 if zoom == AIRPORT_ZOOM["large_airport"] else 0,
                    round(lat * 100), round(lon * 100), iata)
            if iata not in best or item[0] < best[iata][0]:
                best[iata] = item
    out = list(best.values())
    out.sort(key=lambda a: (a[0], -a[1], a[4]))
    return out


# ─────────────────────────── label placement ───────────────────────────
#
# The projection is linear at every zoom (x = lon * ppd, y = -lat * ppd plus a
# shift that depends only on the view centre), so the distance between two
# places on the screen does not change while panning. Which places get a
# symbol and which a label is therefore decided here once per zoom level,
# greedily in map pixel coordinates, and the firmware just draws it: a label
# is either always there at a zoom level or never, and always right of its
# symbol.

def zoom_ppd(zoom):
    """pixelsPerDegree() in flight_map.cpp."""
    return 0.44 * 2.0 ** (zoom - 1)


def place_box(airport, label_len):
    """Box (dx0, dy0, dx1, dy1, inclusive px) around the symbol at (0, 0) as
    ovlDrawPlace draws it. label_len 0 = symbol only (airports before their
    label zoom). Text: font 1 (6 px per char incl. 1 blank column, 8 rows incl.
    descenders) at x+4, top y-3, 1 px outline all round."""
    if label_len == 0:
        return (-2, -2, 3, 3)                 # "+" 5x5 + shadow at (+1,+1)
    return (-2, -4, 3 + 6 * label_len, 5)     # city dot / "+" .. label outline


class PlacementGrid:
    """Accepted boxes of one zoom level, bucketed into GRID_CELL cells. The map
    wraps around in x (width = 360 degrees), the grid columns wrap with it."""

    SEP = 1 + LABEL_GAP + ROUND_MARGIN   # min distance between box edges

    def __init__(self, width):
        self.w = width
        self.ncols = max(1, int(width // GRID_CELL))
        self.cw = width / self.ncols
        self.cells = {}

    def _keys(self, x0, y0, x1, y1):
        c0, c1 = int(x0 // self.cw), int(x1 // self.cw)
        cols = {c % self.ncols for c in range(c0, c1 + 1)} if c1 - c0 < self.ncols else range(self.ncols)
        for r in range(int(y0 // GRID_CELL), int(y1 // GRID_CELL) + 1):
            for c in cols:
                yield (c, r)

    def free(self, b):
        s = self.SEP
        seen = set()
        for key in self._keys(b[0] - s, b[1] - s, b[2] + s, b[3] + s):
            for o in self.cells.get(key, ()):
                if id(o) in seen:
                    continue
                seen.add(id(o))
                if not (b[1] < o[3] + s and o[1] < b[3] + s):
                    continue
                for shift in (0.0, -self.w, self.w):
                    if b[0] < o[2] + shift + s and o[0] + shift < b[2] + s:
                        return False
        return True

    def add(self, b):
        for key in self._keys(*b):
            self.cells.setdefault(key, []).append(b)


def place_labels(cities, airports):
    """Greedy placement per zoom level PLACE_ZOOM_MIN..PLACE_ZOOM_MAX.
    Returns (city_masks, airport_masks, stats): masks are [showMask, labelMask]
    per list entry (bit zoom-3); stats[zoom] = (symbols, labels).

    Priority at zoom z (the firmware draws in the same order):
      1. cities with minZoom <= z-1, in list order (minZoom, importance)
      2. airports with minZoom <= z, in list order (large first)
      3. cities with minZoom == z
    except that everything shown at z-1 is placed first (in that order): at
    z the distances double and the boxes stay the same size, so nothing that
    was on screen vanishes when zooming in. Airports from their label zoom on
    need room for symbol + code; if that is taken they keep just the symbol."""
    cmask = [[0, 0] for _ in cities]
    amask = [[0, 0] for _ in airports]
    stats = {}
    for z in range(PLACE_ZOOM_MIN, PLACE_ZOOM_MAX + 1):
        k = zoom_ppd(z) * 0.01                      # px per 0.01 degree
        grid = PlacementGrid(36000 * k)
        bit = 1 << (z - PLACE_ZOOM_MIN)
        prev = bit >> 1                             # 0 at PLACE_ZOOM_MIN

        def put(lat, lon, box, masks, i, label):
            x, y = lon * k, -lat * k
            b = (x + box[0], y + box[1], x + box[2], y + box[3])
            if not grid.free(b):
                return False
            grid.add(b)
            masks[i][0] |= bit
            if label:
                masks[i][1] |= bit
            return True

        def put_city(i):
            _z, _imp, lat, lon, label = cities[i]
            if len(label) <= LABEL_MAX:
                put(lat, lon, place_box(False, len(label)), cmask, i, True)

        def put_airport(i):
            _z, _imp, lat, lon, label = airports[i]
            if z >= AIRPORT_LABEL_ZOOM and len(label) <= LABEL_MAX and \
                    put(lat, lon, place_box(True, len(label)), amask, i, True):
                return
            put(lat, lon, place_box(True, 0), amask, i, False)

        order = ([(False, i) for i, c in enumerate(cities) if c[0] <= z - 1] +
                 [(True, i) for i, a in enumerate(airports) if a[0] <= z] +
                 [(False, i) for i, c in enumerate(cities) if c[0] == z])
        shown_before = lambda o: (amask if o[0] else cmask)[o[1]][0] & prev
        for airport, i in [o for o in order if shown_before(o)] + [o for o in order if not shown_before(o)]:
            (put_airport if airport else put_city)(i)

        stats[z] = tuple(sum(1 for m in ms if m[0] & bit) for ms in (cmask, amask)) + \
            tuple(sum(1 for m in ms if m[1] & bit) for ms in (cmask, amask))
    return cmask, amask, stats


def apply_masks(items, masks):
    """Append (showMask, labelMask) to every entry and drop the places that
    are never shown (same order, so still sorted by minZoom)."""
    return [it + tuple(m) for it, m in zip(items, masks) if m[0]]


# ─────────────────────────── output ───────────────────────────

def flash_bytes(points, chunks, cities, airports):
    strings = sum(len(p[4]) + 1 for p in cities + airports)
    return (len(points) * 4 + len(chunks) * SIZEOF_LINE
            + (len(cities) + len(airports)) * SIZEOF_PLACE + strings)


def write_header(path, a, points, chunks, cities, airports, size):
    n0 = sum(1 for c in chunks if c[6] == 0)
    p0 = sum(c[5] for c in chunks if c[6] == 0)
    bbox = "whole world" if a.bbox is None else "lat %g..%g, lon %g..%g" % tuple(a.bbox)
    L = []
    L.append("#pragma once")
    L.append("// Generated by tools/generate_overlay.py — do not edit by hand.")
    L.append("// Sources: Natural Earth (public domain), OurAirports (public domain).")
    L.append(f"// Area: {bbox}; level-0 simplify {a.simplify:g} deg; "
             f"cities >= {a.min_city_pop} people (+ capitals); "
             f"airports: {'none' if a.no_airports else 'large (symbol zoom 7, code zoom %d) + medium (zoom 9), scheduled service' % AIRPORT_LABEL_ZOOM}")
    L.append(f"// {len(points)} points, {len(chunks)} border chunks "
             f"(level 0: {n0} chunks / {p0} point refs), {len(cities)} cities, "
             f"{len(airports)} airports, ~{size} bytes of flash")
    L.append("#include <stdint.h>")
    L.append("")
    L.append("#define OVL_VERSION       2")
    L.append(f"#define OVL_DETAIL_ZOOM   {DETAIL_ZOOM}     // level-1 border lines from this zoom on, level-0 below")
    L.append(f"#define OVL_MASK_ZOOM     {PLACE_ZOOM_MIN}     // OvlPlace masks: bit 0 = this zoom ... bit 7 = zoom {PLACE_ZOOM_MAX}")
    L.append("")
    L.append("// Border polyline chunk. Coordinates in 0.01 degree units (int16).")
    L.append("// Bounding box of the chunk for fast off-screen rejection.")
    L.append("struct OvlLine {")
    L.append("    int16_t  latMin, lonMin, latMax, lonMax;")
    L.append("    uint32_t first;     // index of the first point (pair) in OVL_POINTS")
    L.append("    uint16_t count;     // number of points (>= 2, <= 64)")
    L.append("    uint8_t  level;     // 0 = simplified (zoom < OVL_DETAIL_ZOOM), 1 = full (zoom >= OVL_DETAIL_ZOOM)")
    L.append("};")
    L.append("// City or airport. Which zoom levels show its symbol and its label is")
    L.append("// decided by the generator (no overlaps, fixed while panning); bit")
    L.append("// (zoom - OVL_MASK_ZOOM) of the masks = that zoom level.")
    L.append("struct OvlPlace {")
    L.append("    int16_t     lat, lon;   // 0.01 degree units")
    L.append("    uint8_t     minZoom;    // candidate from this zoom level on (list is sorted by it)")
    L.append("    uint8_t     showMask;   // symbol drawn at these zoom levels")
    L.append("    uint8_t     labelMask;  // label drawn too (right of the symbol); subset of showMask")
    L.append("    const char *label;      // ASCII only (the TFT font has no accented/non-ASCII letters)")
    L.append("};")
    L.append("")
    flat = [v for p in points for v in p]
    if flat:
        L.append("static const int16_t  OVL_POINTS[]   = {  // lat, lon, lat, lon, ...")
        for i in range(0, len(flat), 16):
            L.append("    " + ",".join(str(v) for v in flat[i:i + 16]) + ",")
        L.append("};")
    else:
        L.append("static const int16_t  OVL_POINTS[2]  = { 0, 0 };  // empty list placeholder")
    if chunks:
        L.append("static const OvlLine  OVL_LINES[]    = {")
        for c in chunks:
            L.append("    {%d,%d,%d,%d,%d,%d,%d}," % c)
        L.append("};")
    else:
        L.append("static const OvlLine  OVL_LINES[1]   = { {0,0,0,0,0,0,255} };  // empty list placeholder (level 255 = never drawn)")
    for name, items, note in (("OVL_CITIES", cities, "sorted: minZoom ascending, then importance descending"),
                              ("OVL_AIRPORTS", airports, "same order; label = IATA code")):
        L.append(f"static const OvlPlace {name}[{'' if items else '1'}] = {{  // {note}")
        for z, _imp, la, lo, label, show, lab in items:
            L.append(f"    {{{la},{lo},{z},0x{show:02X},0x{lab:02X},{c_string(label)}}},")
        if not items:
            L.append('    {0,0,255,0,0,""},  // empty list placeholder (minZoom 255 = never shown)')
        L.append("};")
    L.append("static const uint32_t OVL_LINE_COUNT    = sizeof(OVL_LINES) / sizeof(OVL_LINES[0]);")
    L.append("static const uint32_t OVL_CITY_COUNT    = sizeof(OVL_CITIES) / sizeof(OVL_CITIES[0]);")
    L.append("static const uint32_t OVL_AIRPORT_COUNT = sizeof(OVL_AIRPORTS) / sizeof(OVL_AIRPORTS[0]);")
    L.append("")
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(L))


# ─────────────────────────── preview ───────────────────────────

def write_previews(folder, points, chunks, cities, airports):
    try:
        from PIL import Image, ImageDraw
    except ImportError:
        print("preview: Pillow is not installed - skipped (pip install Pillow)")
        return
    os.makedirs(folder, exist_ok=True)

    def draw(name, lat0, lat1, lon0, lon1, ppd, level, max_zoom, show_airports):
        w, h = int((lon1 - lon0) * ppd), int((lat1 - lat0) * ppd)
        im = Image.new("RGB", (w, h), (12, 24, 48))
        d = ImageDraw.Draw(im)
        xy = lambda la, lo: ((lo / 100 - lon0) * ppd, (lat1 - la / 100) * ppd)
        for c in chunks:
            if c[6] != level:
                continue
            seg = [xy(*points[i]) for i in range(c[4], c[4] + c[5])]
            d.line(seg, fill=(255, 200, 60) if level == 0 else (255, 120, 60), width=1)
        for z, _i, la, lo, label, *_masks in cities:
            if z > max_zoom:
                continue
            x, y = xy(la, lo)
            col = {3: (255, 255, 255), 5: (160, 230, 255), 7: (120, 200, 120), 9: (150, 150, 150)}[z]
            d.rectangle((x - 1, y - 1, x + 1, y + 1), fill=col)
            if z <= max_zoom - 2 or max_zoom <= 3:
                d.text((x + 3, y - 5), label, fill=col)
        if show_airports:
            for z, _i, la, lo, label, *_masks in airports:
                x, y = xy(la, lo)
                col = (255, 80, 255) if z == AIRPORT_ZOOM["large_airport"] else (200, 120, 200)
                d.rectangle((x - 2, y - 2, x + 2, y + 2), outline=col)
                d.text((x + 4, y + 1), label, fill=col)
        path = os.path.join(folder, name)
        im.save(path, optimize=True)
        print(f"preview : wrote {path}")

    draw("overlay_world.png", -60, 85, -180, 180, 5, 0, 3, False)
    draw("overlay_turkey.png", 34, 44, 24, 46, 60, 1, 9, True)


# ─────────────────────────── main ───────────────────────────

def parse_args(argv=None):
    p = argparse.ArgumentParser(
        description="Build flight_overlay.h (country borders, city names, airport codes for the "
                    "ESP32 Flight Tracker map) from Natural Earth and OurAirports data.")
    p.add_argument("--out", default=PROJECT,
                   help="output folder for flight_overlay.h (default: the project folder)")
    p.add_argument("--cache", default=os.path.join(HERE, ".cache"),
                   help="folder for the downloaded source files (default: tools/.cache)")
    p.add_argument("--refresh", action="store_true", help="download the source files again")
    p.add_argument("--bbox", type=float, nargs=4, metavar=("LAT_MIN", "LAT_MAX", "LON_MIN", "LON_MAX"),
                   help="only keep data inside this rectangle (default: the whole world)")
    p.add_argument("--simplify", type=float, default=0.1,
                   help="Douglas-Peucker tolerance of the level-0 (zoomed-out) borders in degrees "
                        "(default 0.1)")
    p.add_argument("--min-city-pop", type=int, default=50000,
                   help="smallest city population that is kept (zoom 9 and up; default 50000). "
                        "Capitals are always kept.")
    p.add_argument("--no-airports", action="store_true", help="leave the airport list empty")
    p.add_argument("--preview", metavar="FOLDER",
                   help="also write overlay_world.png (level 0, zoom-3 cities) and overlay_turkey.png "
                        "(level 1, all cities and airports) into FOLDER (needs Pillow)")
    a = p.parse_args(argv)

    errors = []
    if a.bbox is not None:
        la0, la1, lo0, lo1 = a.bbox
        if not (-90 <= la0 < la1 <= 90):
            errors.append("--bbox needs -90 <= LAT_MIN < LAT_MAX <= 90")
        if not (-180 <= lo0 < lo1 <= 180):
            errors.append("--bbox needs -180 <= LON_MIN < LON_MAX <= 180")
    if a.simplify < 0:
        errors.append("--simplify must be 0 or more")
    if a.min_city_pop < 0:
        errors.append("--min-city-pop must be 0 or more")
    if errors:
        p.error("; ".join(errors))
    return a


def main(argv=None):
    a = parse_args(argv)
    borders_zip = fetch(URL_BORDERS, a.cache, a.refresh)
    cities_zip = fetch(URL_CITIES, a.cache, a.refresh)
    airports_csv = None if a.no_airports else fetch(URL_AIRPORTS, a.cache, a.refresh)

    lines = load_borders(borders_zip, a.bbox)
    points, chunks = build_lines(lines, a.simplify)
    if len(points) > 0xFFFFFFFF:
        sys.exit("too many points")
    cities = load_cities(cities_zip, a.bbox, a.min_city_pop)
    airports = [] if a.no_airports else load_airports(airports_csv, a.bbox)
    cmask, amask, stats = place_labels(cities, airports)
    n_city_all, n_air_all = len(cities), len(airports)
    cities = apply_masks(cities, cmask)
    airports = apply_masks(airports, amask)
    size = flash_bytes(points, chunks, cities, airports)

    os.makedirs(a.out, exist_ok=True)
    out = os.path.join(a.out, "flight_overlay.h")
    write_header(out, a, points, chunks, cities, airports, size)

    print()
    print(f"wrote {out} ({os.path.getsize(out)} bytes of source)")
    for level in (0, 1):
        cs = [c for c in chunks if c[6] == level]
        print(f"borders level {level}: {len(cs)} chunks, {sum(c[5] for c in cs)} point refs")
    print(f"points  : {len(points)} (x 4 bytes)")
    zc = {}
    for c in cities:
        zc[c[0]] = zc.get(c[0], 0) + 1
    print(f"cities  : {len(cities)}  (" + ", ".join(f"zoom {z}: {n}" for z, n in sorted(zc.items())) + ")")
    za = {}
    for p_ in airports:
        za[p_[0]] = za.get(p_[0], 0) + 1
    print(f"airports: {len(airports)}  (" + ", ".join(f"zoom {z}: {n}" for z, n in sorted(za.items())) + ")")
    print(f"dropped : {n_city_all - len(cities)} cities, {n_air_all - len(airports)} airports "
          f"(no room at any zoom level)")
    print("placement (whole world):    city dots / names    airport symbols / codes")
    for z, (cs, ac, cl, al) in sorted(stats.items()):
        print(f"  zoom {z:2d}               {cs:7d} / {cl:<7d}       {ac:7d} / {al}")
    print(f"flash   : ~{size} bytes ({size / 1024:.0f} KB)")
    if size > FLASH_LIMIT:
        print(f"WARNING: more than {FLASH_LIMIT // 1024} KB. Use a larger --min-city-pop, "
              f"--bbox or --no-airports.")
    if a.preview:
        write_previews(a.preview, points, chunks, cities, airports)


if __name__ == "__main__":
    main()
