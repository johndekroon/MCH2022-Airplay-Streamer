#!/usr/bin/env python3
"""Render the MCH2022 badge UI's fonts into the blobs its renderer reads.

Saira Condensed (OFL, components/display/mch2022/fonts/saira/) at the sizes
the design uses, anti-aliased to 4 bits per pixel. Only rerun after changing a
size or a character set; the .bin files are checked in, so a build needs
neither this script nor freetype.

    pip install freetype-py pillow
    scripts/gen_mch2022_fonts.py

Blob layout (little endian), read by components/display/mch2022/gfx.c:
    header  "MF01", u16 glyph count, u8 size px, i8 ascent, i8 descent,
            u8 line height, u16 reserved
    glyphs  per glyph, sorted by code point: u16 code point, u8 width,
            u8 height, i8 left bearing, i8 top (above the baseline),
            u16 advance in 1/16 px, u32 bitmap offset
    bitmaps 4 bits per pixel, high nibble first, each row padded to a byte
"""

import struct
from pathlib import Path

import freetype
from PIL import Image, ImageDraw

ROOT = Path(__file__).resolve().parents[1]
FONT_DIR = ROOT / "components/display/mch2022/fonts"
TTF = FONT_DIR / "saira"

LATIN1 = [*range(0x20, 0x7F), *range(0xA0, 0x100)]
# Typography the screens print: ellipsis, dashes, minus, angle quotes,
# curly quotes, bullet.
EXTRA = [0x2026, 0x2013, 0x2014, 0x2212, 0x2039, 0x203A, 0x2018, 0x2019,
         0x201C, 0x201D, 0x2022]
# Symbols Saira has not got, drawn here (synth()): the adjust arrows of the
# menus and the keyboard's shift and backspace keys.
SYMBOLS = [0x25C2, 0x25B8, 0x25B4, 0x25BE, 0x21E7, 0x232B]
TEXT = LATIN1 + EXTRA + SYMBOLS
TIMES = [ord(c) for c in " 0123456789:-−/"]
DIGITS = [ord(c) for c in " 0123456789"]

# name, weight file, pixel size, characters
FONTS = [
    ("r13", "Regular", 13, TEXT),
    ("r15", "Regular", 15, TEXT),
    ("r16", "Regular", 16, TEXT),
    ("r18", "Regular", 18, TEXT),
    ("r20", "Regular", 20, TEXT),
    ("r22", "Regular", 22, TEXT),
    ("r24", "Regular", 24, TEXT),
    ("r26", "Regular", 26, TEXT),
    ("r28", "Regular", 28, TEXT),
    ("r30", "Regular", 30, TEXT),
    ("r38", "Regular", 38, TEXT),
    ("s10", "SemiBold", 10, TEXT),
    ("s11", "SemiBold", 11, TEXT),
    ("s12", "SemiBold", 12, TEXT),
    ("s13", "SemiBold", 13, TEXT),
    ("m12", "Medium", 12, TIMES),
    ("l58", "Light", 58, DIGITS),
]


SS = 8  # supersampling of the drawn symbols


def synth(cp, size):
    """A symbol in em units, rasterised: (width, height, left, top, advance
    in 1/16 px, alpha rows 0..255), or None."""
    em = size * SS
    stroke = max(SS, round(0.085 * em))

    def pt(x, y):  # em coordinates, y up from the baseline
        return (x * em, (0.9 - y) * em)

    shapes = {
        0x25C2: ("fill", [(0.36, 0.17), (0.36, 0.55), (0.06, 0.36)], 0.42),
        0x25B8: ("fill", [(0.06, 0.17), (0.06, 0.55), (0.36, 0.36)], 0.42),
        0x25B4: ("fill", [(0.04, 0.2), (0.42, 0.2), (0.23, 0.5)], 0.46),
        0x25BE: ("fill", [(0.04, 0.5), (0.42, 0.5), (0.23, 0.2)], 0.46),
        0x21E7: ("line", [(0.18, 0.06), (0.18, 0.36), (0.04, 0.36),
                          (0.32, 0.66), (0.6, 0.36), (0.46, 0.36),
                          (0.46, 0.06), (0.18, 0.06)], 0.66),
        0x232B: ("line", [(0.26, 0.08), (0.84, 0.08), (0.84, 0.6),
                          (0.26, 0.6), (0.04, 0.34), (0.26, 0.08)], 0.9),
    }
    if cp not in shapes:
        return None
    kind, points, advance = shapes[cp]
    img = Image.new("L", (em, em), 0)
    d = ImageDraw.Draw(img)
    poly = [pt(x, y) for x, y in points]
    if kind == "fill":
        d.polygon(poly, fill=255)
    else:
        d.line(poly, fill=255, width=stroke, joint="curve")
        if cp == 0x232B:  # the cross inside the key
            d.line([pt(0.44, 0.2), pt(0.66, 0.48)], fill=255, width=stroke)
            d.line([pt(0.44, 0.48), pt(0.66, 0.2)], fill=255, width=stroke)
    small = img.resize((size, size), Image.BOX)
    box = small.getbbox()
    if not box:
        return None
    x0, y0, x1, y1 = box
    crop = small.crop(box)
    rows = [[crop.getpixel((x, y)) for x in range(x1 - x0)]
            for y in range(y1 - y0)]
    top = round(0.9 * size) - y0
    return (x1 - x0, y1 - y0, x0, top, round(advance * size * 16), rows)


def render(name, weight, size, chars):
    face = freetype.Face(str(TTF / f"SairaCondensed-{weight}.ttf"))
    face.set_pixel_sizes(0, size)
    ascent = (face.size.ascender + 32) >> 6
    descent = (-face.size.descender + 32) >> 6
    line = (face.size.height + 32) >> 6
    glyphs = []
    bitmaps = bytearray()
    for cp in sorted(set(chars)):
        drawn = synth(cp, size) if face.get_char_index(cp) == 0 else None
        if drawn:
            w, h, left, top, advance, rows = drawn
        elif face.get_char_index(cp) == 0:
            continue
        else:
            face.load_char(cp, freetype.FT_LOAD_RENDER |
                           freetype.FT_LOAD_TARGET_LIGHT)
            g = face.glyph
            bm = g.bitmap
            w, h, left, top = bm.width, bm.rows, g.bitmap_left, g.bitmap_top
            advance = (g.advance.x * 16 + 32) >> 6  # 26.6 -> 1/16 px
            rows = [bm.buffer[y * bm.pitch:y * bm.pitch + w]
                    for y in range(h)]
        offset = len(bitmaps)
        for row in rows:
            for x in range(0, w, 2):
                hi = row[x] >> 4
                lo = row[x + 1] >> 4 if x + 1 < w else 0
                bitmaps.append((hi << 4) | lo)
        glyphs.append(struct.pack("<HBBbbHI", cp, w, h, left, top, advance,
                                  offset))
    header = struct.pack("<4sHBbbBH", b"MF01", len(glyphs), size, ascent,
                         -descent, line, 0)
    blob = header + b"".join(glyphs) + bytes(bitmaps)
    (FONT_DIR / f"{name}.bin").write_bytes(blob)
    print(f"{name}: {weight} {size}px, {len(glyphs)} glyphs, {len(blob)} B")
    return len(blob)


def main():
    total = sum(render(*f) for f in FONTS)
    print(f"total {total} B")


if __name__ == "__main__":
    main()
