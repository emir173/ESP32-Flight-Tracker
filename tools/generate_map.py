#!/usr/bin/env python3
"""
generate_map.py - build regional.bin + world.bin for the ESP32 Flight Tracker

The two files are the satellite background maps that the firmware loads from
the SD card into PSRAM:

  regional.bin  high resolution, one lat/lon rectangle (default: lat 25..55,
                lon 10..60 = Europe / Middle East, 2560 x 1280 px)
  world.bin     low resolution, the whole world (512 x 256 px)

Source image: any equirectangular (plate carree) image of the whole world,
lon -180..180 left to right, lat 90..-90 top to bottom. The default maps are
made from NASA Blue Marble Next Generation (public domain), e.g.

  world.topo.bathy.200407.3x21600x10800.jpg   (July 2004, 60 px/degree)
  https://visibleearth.nasa.gov/images/73751/july-blue-marble-next-generation-w-topography-and-bathymetry

File format (must match flight_map.cpp): raw 16-bit pixels, no header, row by
row from the north-west corner, little-endian uint16, RGB565 with red and blue
swapped for the BGR panel:  value = (B5 << 11) | (G6 << 5) | R5.
Pixel (i, j) covers the area whose centre is
  lon = LON_MIN + (i + 0.5) * (LON_MAX - LON_MIN) / W
  lat = LAT_MAX - (j + 0.5) * (LAT_MAX - LAT_MIN) / H

Usage (all values below are the defaults except --source / --out):

  python tools/generate_map.py --source world.topo.bathy.200407.3x21600x10800.jpg \
      --out maps --lat-min 25 --lat-max 55 --lon-min 10 --lon-max 60 \
      --width 2560 --height 1280

Then copy maps/regional.bin + maps/world.bin to the root of the SD card and
paste the printed REGION_MAP_* lines into flight_config.h.

Requires: Python 3.8+, numpy, Pillow  (pip install -r tools/requirements.txt)
"""

import argparse
import os
import sys

try:
    import numpy as np
    from PIL import Image, ImageDraw
except ImportError:
    sys.exit("Missing packages. Install them with:  pip install numpy Pillow")

# Blue Marble 21600 x 10800 has 233 Mpx, above Pillow's "decompression bomb"
# guard (179 Mpx). Allow up to the 86400 x 43200 product (3.7 Gpx).
Image.MAX_IMAGE_PIXELS = 86400 * 43200

# Firmware limit (flight_map.cpp static_assert): regional.bin <= 7 MB, because
# 8 MB PSRAM also holds world.bin (256 KB), the network buffer (512 KB) and the
# map cache (40 KB).
PSRAM_REGION_LIMIT = 7 * 1024 * 1024

RESAMPLE = {
    "lanczos": Image.LANCZOS,
    "box": Image.BOX,          # area average
    "bicubic": Image.BICUBIC,
}


# ─────────────────────────── pixel format ───────────────────────────

def rgb_to_bgr565(rgb):
    """HxWx3 uint8 RGB → HxW uint16 in the firmware's BGR565 layout."""
    rgb = rgb.astype(np.uint32)
    r5 = (rgb[..., 0] * 31 + 127) // 255
    g6 = (rgb[..., 1] * 63 + 127) // 255
    b5 = (rgb[..., 2] * 31 + 127) // 255
    return ((b5 << 11) | (g6 << 5) | r5).astype("<u2")


def bgr565_to_rgb(v):
    """HxW uint16 (firmware layout) → HxWx3 uint8 RGB (for previews)."""
    v = v.astype(np.uint32)
    b = ((v >> 11) & 0x1F) * 255 // 31
    g = ((v >> 5) & 0x3F) * 255 // 63
    r = (v & 0x1F) * 255 // 31
    return np.dstack([r, g, b]).astype(np.uint8)


def read_bin(path, w, h):
    expected = w * h * 2
    size = os.path.getsize(path)
    if size != expected:
        raise ValueError(f"{path}: {size} bytes, expected {w} x {h} x 2 = {expected}")
    return bgr565_to_rgb(np.fromfile(path, dtype="<u2").reshape(h, w))


def write_bin(path, rgb):
    data = rgb_to_bgr565(rgb)
    data.tofile(path)
    return os.path.getsize(path)


# ─────────────────────────── image processing ───────────────────────────

def open_source(path, min_size=None):
    """Open the source image. min_size=(w, h): let the JPEG decoder skip
    detail that is not needed (faster, less memory) as long as the decoded
    image stays at least this big."""
    im = Image.open(path)
    if min_size and im.format == "JPEG":
        im.draft("RGB", min_size)
    if im.mode != "RGB":
        try:
            return im.convert("RGB")
        finally:
            im.close()
    return im


def tone(img, gamma):
    """Brighten (gamma < 1) or darken (gamma > 1) with a lookup table."""
    if abs(gamma - 1.0) < 1e-6:
        return img
    lut = [min(255, round(255.0 * (i / 255.0) ** gamma)) for i in range(256)]
    return img.point(lut * 3)


def make_regional(src_path, a):
    probe = Image.open(src_path)
    sw, sh = probe.size
    probe.close()
    src_ppd_x = sw / 360.0
    src_ppd_y = sh / 180.0
    out_ppd_x = a.width / (a.lon_max - a.lon_min)
    out_ppd_y = a.height / (a.lat_max - a.lat_min)
    if out_ppd_x > src_ppd_x * 1.01 or out_ppd_y > src_ppd_y * 1.01:
        print(f"WARNING: the regional map asks for {max(out_ppd_x, out_ppd_y):.1f} px/degree "
              f"but the source has only {src_ppd_x:.1f} px/degree - it will be upscaled "
              f"(blurry). Use a larger source image or a smaller --width/--height.")

    # Decode at reduced size if the source has far more detail than needed
    # (keep at least 2x the output density for good filtering).
    need = min(1.0, 2.0 * max(out_ppd_x / src_ppd_x, out_ppd_y / src_ppd_y))
    im = open_source(src_path, (max(1, int(sw * need)), max(1, int(sh * need))))
    ppd_x = im.width / 360.0
    ppd_y = im.height / 180.0
    box = ((a.lon_min + 180.0) * ppd_x, (90.0 - a.lat_max) * ppd_y,
           (a.lon_max + 180.0) * ppd_x, (90.0 - a.lat_min) * ppd_y)
    out = im.resize((a.width, a.height), RESAMPLE[a.resample], box=box)
    im.close()
    return np.asarray(tone(out, a.gamma))


def make_world(src_path, a):
    im = open_source(src_path, (a.world_width * 4, a.world_height * 4))
    out = im.resize((a.world_width, a.world_height), RESAMPLE[a.resample])
    im.close()
    return np.asarray(tone(out, a.gamma))


# ─────────────────────────── comparison images ───────────────────────────

def label(img, text):
    d = ImageDraw.Draw(img)
    d.rectangle((0, 0, 8 + 6 * len(text), 16), fill=(0, 0, 0))
    d.text((4, 3), text, fill=(255, 255, 255))
    return img


def checker(a, b, tile):
    """Alternate square tiles of a and b: coastlines run straight across the
    tile edges only if both maps are aligned."""
    h, w = a.shape[:2]
    yy, xx = np.mgrid[0:h, 0:w]
    mask = ((yy // tile + xx // tile) % 2).astype(bool)
    out = a.copy()
    out[mask] = b[mask]
    return out


def compare_image(old, new, title_old, title_new, crop=None):
    """2x2 sheet: old | new (top), checkerboard of both (bottom left),
    and either a full-resolution checkerboard crop or a difference image
    (bottom right). Each panel is at most 1280 px wide."""
    h, w = old.shape[:2]
    scale = min(1.0, 1280.0 / w)
    pw, ph = max(1, round(w * scale)), max(1, round(h * scale))
    sm = lambda arr: Image.fromarray(arr).resize((pw, ph), Image.BOX)
    o, n = sm(old), sm(new)
    chk = checker(np.asarray(o), np.asarray(n), max(8, pw // 20))
    panels = [label(o, title_old), label(n, title_new),
              label(Image.fromarray(chk), "checkerboard old/new (coasts must line up)")]
    if crop:
        x0, y0, x1, y1, txt = crop
        oc, nc = old[y0:y1, x0:x1], new[y0:y1, x0:x1]
        c = Image.fromarray(checker(oc, nc, 64)).resize((pw, ph), Image.NEAREST)
        panels.append(label(c, txt))
    else:
        diff = np.abs(np.asarray(o, np.int16) - np.asarray(n, np.int16)).sum(2)
        diff = np.clip(diff, 0, 255).astype(np.uint8)
        panels.append(label(Image.fromarray(diff).convert("RGB"), "|old - new| (brighter = more different)"))
    sheet = Image.new("RGB", (pw * 2 + 4, ph * 2 + 4), (40, 40, 40))
    for i, p in enumerate(panels):
        sheet.paste(p, ((i % 2) * (pw + 4), (i // 2) * (ph + 4)))
    return sheet


def best_shift(old, new, max_shift=1.5, step=0.25):
    """Sub-pixel shift (dx, dy) that best moves the new map onto the old one:
    old(x, y) ~ new(x + dx, y + dy). Edges (gradients) are compared, so a
    different brightness or season doesn't matter. (0, 0) = aligned;
    +dy means features in the new map sit dy px lower than in the old one."""
    def edges(g):
        return np.abs(np.diff(g, axis=0))[:, :-1] + np.abs(np.diff(g, axis=1))[:-1, :]

    go = np.asarray(old, np.float32).mean(2)
    gn = Image.fromarray(np.asarray(new, np.float32).mean(2), "F")
    m = int(np.ceil(max_shift)) + 2
    eo = edges(go)[m:-m, m:-m].ravel()
    best = None
    for dy in np.arange(-max_shift, max_shift + 1e-9, step):
        for dx in np.arange(-max_shift, max_shift + 1e-9, step):
            sh = np.asarray(gn.transform(gn.size, Image.AFFINE, (1, 0, dx, 0, 1, dy), Image.BILINEAR))
            c = np.corrcoef(eo, edges(sh)[m:-m, m:-m].ravel())[0, 1]
            if best is None or c > best[0]:
                best = (c, float(dx), float(dy))
    return best[1], best[2], best[0]


def crop_box(a, lat, lon, w, h):
    """Pixel box (w x h) of the regional map centred on lat/lon, clamped."""
    cx = (lon - a.lon_min) / (a.lon_max - a.lon_min) * a.width
    cy = (a.lat_max - lat) / (a.lat_max - a.lat_min) * a.height
    w, h = min(w, a.width), min(h, a.height)
    x0 = int(min(max(cx - w / 2, 0), a.width - w))
    y0 = int(min(max(cy - h / 2, 0), a.height - h))
    return x0, y0, x0 + w, y0 + h


def do_compare(a, regional, world):
    cmp_dir = a.compare
    for name, new, w, h in (("regional", regional, a.width, a.height),
                            ("world", world, a.world_width, a.world_height)):
        if new is None:
            continue
        path = os.path.join(cmp_dir, name + ".bin")
        if not os.path.isfile(path):
            print(f"compare: {path} not found - skipped")
            continue
        try:
            old = read_bin(path, w, h)
        except ValueError as e:
            print(f"compare: {e} - skipped (different size than the new map)")
            continue
        # world map: skip the polar rows (the poles are badly distorted)
        rows = slice(h // 8, h - h // 8) if name == "world" else slice(None)
        dx, dy, corr = best_shift(old[rows], new[rows])
        deg_x = dx * 360.0 / w if name == "world" else dx * (a.lon_max - a.lon_min) / w
        deg_y = dy * 180.0 / h if name == "world" else dy * (a.lat_max - a.lat_min) / h
        print(f"compare {name}: old ~ new shifted by dx={dx:+.2f} dy={dy:+.2f} px "
              f"({deg_x:+.3f} deg lon, {deg_y:+.3f} deg lat; edge correlation {corr:.2f}; "
              f"0/0 = perfectly aligned)")
        crop = None
        if name == "regional":
            # full-resolution detail around the map centre (default: Marmara)
            clat = (a.lat_min + a.lat_max) / 2.0
            clon = (a.lon_min + a.lon_max) / 2.0
            if a.lat_min <= 40.8 <= a.lat_max and a.lon_min <= 28.5 <= a.lon_max:
                clat, clon = 40.8, 28.5
            pw = min(1280, a.width)
            ph = max(1, round(pw * a.height / a.width))
            crop = crop_box(a, clat, clon, pw, ph) + (
                f"full-resolution checkerboard around {clat:.1f}N {clon:.1f}E",)
        sheet = compare_image(old, new, f"old {name}.bin", f"new {name}.bin", crop)
        out = os.path.join(a.out, f"compare_{name}.png")
        sheet.save(out, optimize=True)
        print(f"compare: wrote {out}")


# ─────────────────────────── main ───────────────────────────

def parse_args(argv=None):
    p = argparse.ArgumentParser(
        description="Build regional.bin + world.bin (ESP32 Flight Tracker SD card maps) "
                    "from an equirectangular world image such as NASA Blue Marble.")
    p.add_argument("--source", required=True,
                   help="whole-world equirectangular image (e.g. world.topo.bathy.200407.3x21600x10800.jpg)")
    p.add_argument("--out", default=".", help="output folder (default: current folder)")
    p.add_argument("--lat-min", type=float, default=25.0, help="south edge of regional.bin (default 25)")
    p.add_argument("--lat-max", type=float, default=55.0, help="north edge of regional.bin (default 55)")
    p.add_argument("--lon-min", type=float, default=10.0, help="west edge of regional.bin (default 10)")
    p.add_argument("--lon-max", type=float, default=60.0, help="east edge of regional.bin (default 60)")
    p.add_argument("--width", type=int, default=2560, help="regional.bin width in px (default 2560)")
    p.add_argument("--height", type=int, default=1280, help="regional.bin height in px (default 1280)")
    p.add_argument("--world-width", type=int, default=512, help="world.bin width in px (default 512)")
    p.add_argument("--world-height", type=int, default=256, help="world.bin height in px (default 256)")
    p.add_argument("--gamma", type=float, default=0.7,
                   help="tone curve, <1 brightens (default 0.7: Blue Marble is dark on the small TFT; "
                        "1.0 = original colours)")
    p.add_argument("--resample", choices=sorted(RESAMPLE), default="lanczos",
                   help="resampling filter (default lanczos)")
    p.add_argument("--no-world", action="store_true", help="only build regional.bin")
    p.add_argument("--preview", action="store_true", help="also save regional.png / world.png")
    p.add_argument("--compare", metavar="FOLDER",
                   help="folder with existing regional.bin/world.bin: write compare_regional.png "
                        "and compare_world.png next to the output")
    a = p.parse_args(argv)

    errors = []
    if not (-90 <= a.lat_min < a.lat_max <= 90):
        errors.append("need -90 <= --lat-min < --lat-max <= 90")
    if not (-180 <= a.lon_min < a.lon_max <= 180):
        errors.append("need -180 <= --lon-min < --lon-max <= 180 "
                      "(an area crossing the 180 degree meridian is not supported by the firmware)")
    if a.width <= 0 or a.height <= 0 or a.world_width <= 0 or a.world_height <= 0:
        errors.append("sizes must be greater than 0")
    if a.gamma <= 0:
        errors.append("--gamma must be greater than 0")
    if not os.path.isfile(a.source):
        errors.append(f"source image not found: {a.source}")
    if errors:
        p.error("; ".join(errors))
    return a


def num(v):
    s = f"{v:.4f}".rstrip("0")
    if s == "-0.":
        s = "0."
    return (s + "0f") if s.endswith(".") else (s + "f")


def main(argv=None):
    a = parse_args(argv)
    os.makedirs(a.out, exist_ok=True)

    reg_bytes = a.width * a.height * 2
    if reg_bytes > PSRAM_REGION_LIMIT:
        print(f"WARNING: regional.bin will be {reg_bytes} bytes ({reg_bytes / 1048576:.2f} MB), "
              f"more than the 7 MB the firmware allows (8 MB PSRAM - world map 0.25 MB - "
              f"network buffer 0.5 MB - map cache). The firmware will not compile with these "
              f"REGION_MAP_W/H values. Make --width/--height smaller.")
    # The firmware scales x and y separately, so px/degree may differ between
    # the axes (the default 2560 x 1280 over 50 x 30 degrees does: 51.2 / 42.7).
    ppd_x = a.width / (a.lon_max - a.lon_min)
    ppd_y = a.height / (a.lat_max - a.lat_min)

    probe = Image.open(a.source)
    sw, sh = probe.size
    probe.close()
    if abs(sw - 2 * sh) > 2:
        print(f"WARNING: source is {sw} x {sh}, not 2:1 - is it really a whole-world "
              f"equirectangular image? (lon -180..180, lat 90..-90)")

    print(f"source  : {a.source} ({sw} x {sh}, {sw / 360:.1f} px/degree)")
    print(f"regional: lat {a.lat_min:g}..{a.lat_max:g}, lon {a.lon_min:g}..{a.lon_max:g}, "
          f"{a.width} x {a.height} px ({ppd_x:.1f} x {ppd_y:.1f} px/degree), "
          f"gamma {a.gamma:g}, {a.resample}")

    regional = make_regional(a.source, a)
    reg_path = os.path.join(a.out, "regional.bin")
    size = write_bin(reg_path, regional)
    print(f"wrote {reg_path}: {size} bytes")
    assert size == reg_bytes, "regional.bin has the wrong size"

    world = None
    if not a.no_world:
        world = make_world(a.source, a)
        wld_path = os.path.join(a.out, "world.bin")
        size = write_bin(wld_path, world)
        print(f"wrote {wld_path}: {size} bytes")
        assert size == a.world_width * a.world_height * 2, "world.bin has the wrong size"

    if a.preview:
        # previews show exactly what is in the .bin (after RGB565 rounding)
        Image.fromarray(bgr565_to_rgb(rgb_to_bgr565(regional))).save(os.path.join(a.out, "regional.png"))
        if world is not None:
            Image.fromarray(bgr565_to_rgb(rgb_to_bgr565(world))).save(os.path.join(a.out, "world.png"))
        print("wrote preview PNGs")

    if a.compare:
        # compare what the firmware will actually show (after RGB565 rounding)
        new_reg = bgr565_to_rgb(rgb_to_bgr565(regional))
        new_wld = bgr565_to_rgb(rgb_to_bgr565(world)) if world is not None else None
        do_compare(a, new_reg, new_wld)

    print()
    print("Paste these lines into flight_config.h (section \"Detailed map\"):")
    print()
    print(f"#define REGION_MAP_LAT_MIN  {num(a.lat_min):<7} // South edge (degrees, -90..90)")
    print(f"#define REGION_MAP_LAT_MAX  {num(a.lat_max):<7} // North edge (degrees, -90..90)")
    print(f"#define REGION_MAP_LON_MIN  {num(a.lon_min):<7} // West edge  (degrees, -180..180)")
    print(f"#define REGION_MAP_LON_MAX  {num(a.lon_max):<7} // East edge  (degrees, -180..180)")
    print(f"#define REGION_MAP_W        {a.width:<7} // Width of regional.bin in pixels")
    print(f"#define REGION_MAP_H        {a.height:<7} // Height of regional.bin in pixels")
    if not a.no_world and (a.world_width, a.world_height) != (512, 256):
        print(f"#define WORLD_MAP_W {a.world_width}")
        print(f"#define WORLD_MAP_H {a.world_height}")
    print()
    print("Then copy regional.bin and world.bin to the root of the SD card.")


if __name__ == "__main__":
    main()
