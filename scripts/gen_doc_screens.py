#!/usr/bin/env python3
"""Put screens rendered by tests/mch2022_ui together for the documentation.

The renders come from the firmware's own drawing code (ui.c, gfx.c) with the
real fonts, so run the UI test first. Each sheet is a grid of screens at
twice their size, nearest-neighbour, so the pixels stay sharp. Needs Pillow.

    python3 tests/mch2022_ui/run.py
    python3 scripts/gen_doc_screens.py
"""

import os

from PIL import Image

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RENDERS = os.path.join(ROOT, "tests", "mch2022_ui", "out")
IMAGES = os.path.join(ROOT, "docs", "images")

SCALE = 2
GAP = 16
BACKGROUND = (0x33, 0x1A, 0x38)  # C_BG in components/display/mch2022/ui.c

# Sheet name: rows of render names.
SHEETS = {
    "screens.png": [["playing-cover", "menu-streaming"],
                    ["eq-advanced", "eq-pro"]],
    "eq-pro.png": [["eq-pro", "eq-filter"]],
}


def sheet(rows):
    screens = [[Image.open(os.path.join(RENDERS, f"{name}.png")).convert("RGB")
                for name in row] for row in rows]
    w, h = screens[0][0].size
    w, h = w * SCALE, h * SCALE
    cols = max(len(row) for row in screens)
    out = Image.new("RGB", (cols * w + (cols + 1) * GAP,
                            len(screens) * h + (len(screens) + 1) * GAP),
                    BACKGROUND)
    for r, row in enumerate(screens):
        for c, img in enumerate(row):
            out.paste(img.resize((w, h), Image.NEAREST),
                      (GAP + c * (w + GAP), GAP + r * (h + GAP)))
    return out


def main():
    os.makedirs(IMAGES, exist_ok=True)
    for name, rows in SHEETS.items():
        path = os.path.join(IMAGES, name)
        sheet(rows).save(path, optimize=True)
        print(f"wrote {os.path.relpath(path, ROOT)}")


if __name__ == "__main__":
    main()
