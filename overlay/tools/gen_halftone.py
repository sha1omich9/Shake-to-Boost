#!/usr/bin/env python3
"""Deterministic halftone PNG generator for the Shake-to-Boost overlay.

Only Python's standard library is used (zlib/struct). The two RGBA tiles are
white anti-aliased dots on a transparent background, with no blur:

* halftone_h.png (80x20) is used by the top/bottom strips. Three staggered
  rows span the 20 px strip width: large at y=0 (diameter 13 px, on the outer
  screen edge), medium at y=9 (diameter ~6 px), small at y=17 (diameter
  ~2.5 px, near the inner edge). Radius follows a smooth power falloff from
  y=0 to y=19. Dots are 40 px apart along x; the middle row is shifted by
  20 px (checkerboard), giving 6 dots per 80 px tile (7.5 dots per 100 px).
  The pattern is periodic along x (80 px tile, seamless repeat).
* halftone_v.png (24x80) is used by the 24 px wide left/right strips. Same
  layout transposed: three staggered columns at x=0 (diameter 13 px, on the
  outer screen edge), x=11 (diameter ~6 px) and x=21 (diameter ~2.4 px, near
  the inner edge). Radius follows the same smooth power falloff from x=0 to
  x=23. Dots are 40 px apart along y with a 20 px offset on the middle
  column, giving 6 dots per 80 px tile. Periodic along y (80 px tile).

The output is byte-identical for the same script and zlib build. Files are
rewritten only when their content actually changes.
"""

import argparse
import hashlib
import os
import struct
import sys
import zlib

SUPERSAMPLE = 4
PNG_LIMIT = 5 * 1024

# Sparse perimeter pattern: 3 staggered rows/columns across each strip,
# 40 px spacing along the strip length. Radius fades from a 13 px diameter dot
# at the outer edge (pos=0) to a small dot near the inner edge. Top/bottom
# strips are 20 px tall (rows at 0, 9, 17); left/right strips are 24 px wide
# (columns at 0, 11, 21).
TILE_LENGTH = 80
H_STRIP_WIDTH = 20
V_STRIP_WIDTH = 24
H_ROW_POSITIONS = (0, 9, 17)
V_COLUMN_POSITIONS = (0, 11, 21)
DOT_SPACING = 40
ROW_STAGGER = 20
R_MAX = 6.5
R_MIN = 1.1
R_GAMMA = 1.627


def _radius(pos, span):
    t = min(1.0, max(0.0, pos / span))
    return R_MIN + (R_MAX - R_MIN) * ((1.0 - t) ** R_GAMMA)


def _chunk(tag, data):
    crc = zlib.crc32(tag + data) & 0xFFFFFFFF
    return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)


def _encode_png(width, height, rows):
    raw = bytearray()
    for row in rows:
        raw.append(0)  # filter type 0 (None)
        raw.extend(row)
    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + _chunk(b"IHDR", ihdr)
        + _chunk(b"IDAT", zlib.compress(bytes(raw), 9))
        + _chunk(b"IEND", b"")
    )


def _horizontal_dots():
    width, height = TILE_LENGTH, H_STRIP_WIDTH
    dots = []
    # (y, x offset) rows; radius shrinks from the outer edge (y=0).
    for index, y in enumerate(H_ROW_POSITIONS):
        x_offset = ROW_STAGGER if index % 2 else 0
        radius = _radius(y, H_STRIP_WIDTH - 1)
        x = float(x_offset)
        while x < width:
            dots.append((x, float(y), radius))
            x += float(DOT_SPACING)
    return width, height, dots, True, False


def _vertical_dots():
    width, height = V_STRIP_WIDTH, TILE_LENGTH
    dots = []
    # (x, y offset) columns; radius shrinks from the outer edge (x=0).
    for index, x in enumerate(V_COLUMN_POSITIONS):
        y_offset = ROW_STAGGER if index % 2 else 0
        radius = _radius(x, V_STRIP_WIDTH - 1)
        y = float(y_offset)
        while y < height:
            dots.append((float(x), y, radius))
            y += float(DOT_SPACING)
    return width, height, dots, False, True


def _expanded_dots(width, height, dots, repeat_x, repeat_y):
    expanded = []
    for cx, cy, radius in dots:
        xs = [cx]
        ys = [cy]
        if repeat_x:
            xs.extend((cx - width, cx + width))
        if repeat_y:
            ys.extend((cy - height, cy + height))
        for x in xs:
            for y in ys:
                expanded.append((x, y, radius))
    return expanded


def _render(width, height, dots, repeat_x, repeat_y):
    expanded = _expanded_dots(width, height, dots, repeat_x, repeat_y)
    step = 1.0 / SUPERSAMPLE
    samples = SUPERSAMPLE * SUPERSAMPLE
    rows = []
    for py in range(height):
        row = bytearray()
        for px in range(width):
            hits = 0
            for sy in range(SUPERSAMPLE):
                y = py + (sy + 0.5) * step
                for sx in range(SUPERSAMPLE):
                    x = px + (sx + 0.5) * step
                    for cx, cy, radius in expanded:
                        dx = x - cx
                        dy = y - cy
                        if dx * dx + dy * dy <= radius * radius:
                            hits += 1
                            break
            alpha = int(round(255.0 * hits / samples))
            if alpha <= 0:
                row.extend((0, 0, 0, 0))
            else:
                row.extend((255, 255, 255, alpha))
        rows.append(bytes(row))
    return _encode_png(width, height, rows)


def _write_if_changed(path, data):
    try:
        with open(path, "rb") as handle:
            if handle.read() == data:
                return False
    except FileNotFoundError:
        pass
    with open(path, "wb") as handle:
        handle.write(data)
    return True


def _build(out_dir, name, spec):
    width, height, dots, repeat_x, repeat_y = spec
    data = _render(width, height, dots, repeat_x, repeat_y)
    if len(data) >= PNG_LIMIT:
        raise RuntimeError("%s is %d bytes, limit is %d" % (name, len(data), PNG_LIMIT))
    path = os.path.join(out_dir, name)
    changed = _write_if_changed(path, data)
    digest = hashlib.sha256(data).hexdigest()
    print(
        "%-16s %2dx%-2d %5d bytes sha256=%s%s"
        % (name, width, height, len(data), digest, " (updated)" if changed else "")
    )


def main(argv):
    script_dir = os.path.dirname(os.path.abspath(__file__))
    default_out = os.path.normpath(os.path.join(script_dir, "..", "assets"))
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--out-dir",
        default=default_out,
        help="directory for halftone_h.png and halftone_v.png (default: overlay/assets)",
    )
    args = parser.parse_args(argv)
    out_dir = os.path.abspath(args.out_dir)
    os.makedirs(out_dir, exist_ok=True)
    _build(out_dir, "halftone_h.png", _horizontal_dots())
    _build(out_dir, "halftone_v.png", _vertical_dots())
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
