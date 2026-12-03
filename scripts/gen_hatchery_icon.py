#!/usr/bin/env python3
"""Draw the 32x32 Hatchery icon in the badge UI's colours.

A speaker with two sound waves, yellow and lilac on the aubergine of the
screen. Drawn at 8x and scaled down, for smooth edges. Needs Pillow.

    python3 scripts/gen_hatchery_icon.py hatchery/icon.png
"""

import sys

from PIL import Image, ImageDraw

AUBERGINE = (0x33, 0x1A, 0x38, 255)  # C_BG in components/display/mch2022/ui.c
YELLOW = (0xFE, 0xC8, 0x59, 255)  # C_YELLOW
LILAC = (0xCB, 0xBD, 0xE6, 255)  # C_LILAC

SIZE = 32
SCALE = 8


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "hatchery/icon.png"
    s = SIZE * SCALE
    img = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)

    def px(v):
        return int(round(v * SCALE))

    d.rounded_rectangle([0, 0, s - 1, s - 1], radius=px(6), fill=AUBERGINE)

    # Speaker: a box and a cone.
    d.rectangle([px(5), px(12), px(9), px(20)], fill=YELLOW)
    d.polygon([(px(9), px(12)), (px(15), px(7)), (px(15), px(25)),
               (px(9), px(20))], fill=YELLOW)

    # Two waves, centred on the cone's mouth.
    cx, cy = px(14), px(16)
    for r, w in ((6.5, 2.2), (11.5, 2.2)):
        box = [cx - px(r), cy - px(r), cx + px(r), cy + px(r)]
        d.arc(box, start=-45, end=45, fill=LILAC, width=px(w))

    img.resize((SIZE, SIZE), Image.LANCZOS).save(out, optimize=True)
    print(f"wrote {out}")


if __name__ == "__main__":
    main()
