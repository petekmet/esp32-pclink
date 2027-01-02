#!/usr/bin/env python3
"""
Writes components/webui/www/atari8x8.woff: the OLED's Atari-style 8x8 font
(components/oled/font_atari8x8.h, drawn for this project by
tools/atari_font.py) as a web font for the board's page. Each lit pixel is a
square; a size of 8, 16 or 24 px draws it sharp. Needs fontTools.

    tools/web_font.py        after changing the font with tools/atari_font.py
"""
import pathlib
import re

from fontTools.fontBuilder import FontBuilder
from fontTools.pens.ttGlyphPen import TTGlyphPen

ROOT = pathlib.Path(__file__).resolve().parent.parent
HEADER = ROOT / "components/oled/font_atari8x8.h"
OUT = ROOT / "components/webui/www/atari8x8.woff"

PX = 128            # font units per pixel: 8 pixels to the em
ASCENT = 7 * PX     # rows 0-6 above the baseline (capitals are rows 1-6)
DESCENT = 1 * PX    # row 7 below it (descenders)


def glyphs():
    """95 glyphs for 0x20-0x7E, each as 8 rows of 8 booleans, top row first."""
    rows = re.findall(r"\{((?:\s*0x[0-9A-Fa-f]{2},?){8})\}", HEADER.read_text())
    out = []
    for r in rows:
        cols = [int(v, 16) for v in re.findall(r"0x[0-9A-Fa-f]{2}", r)]
        out.append([[bool(cols[x] >> y & 1) for x in range(8)] for y in range(8)])
    assert len(out) == 95, len(out)
    return out


def draw(bitmap):
    pen = TTGlyphPen(None)
    for y, row in enumerate(bitmap):
        top = ASCENT - y * PX
        x = 0
        while x < 8:
            if not row[x]:
                x += 1
                continue
            start = x
            while x < 8 and row[x]:
                x += 1
            # One rectangle per run of lit pixels, clockwise
            x0, x1, y0, y1 = start * PX, x * PX, top - PX, top
            pen.moveTo((x0, y0))
            pen.lineTo((x0, y1))
            pen.lineTo((x1, y1))
            pen.lineTo((x1, y0))
            pen.closePath()
    return pen.glyph()


def main():
    names = [".notdef"] + ["g%02X" % c for c in range(0x20, 0x7F)]
    fb = FontBuilder(8 * PX, isTTF=True)
    fb.setupGlyphOrder(names)
    fb.setupCharacterMap({c: "g%02X" % c for c in range(0x20, 0x7F)})
    shapes = {".notdef": TTGlyphPen(None).glyph()}
    for c, bm in zip(range(0x20, 0x7F), glyphs()):
        shapes["g%02X" % c] = draw(bm)
    fb.setupGlyf(shapes)
    fb.setupHorizontalMetrics({n: (8 * PX, 0) for n in names})
    fb.setupHorizontalHeader(ascent=ASCENT, descent=-DESCENT)
    fb.setupNameTable({"familyName": "PCLINK Atari 8x8", "styleName": "Regular"})
    fb.setupOS2(sTypoAscender=ASCENT, sTypoDescender=-DESCENT, sTypoLineGap=0,
                usWinAscent=ASCENT, usWinDescent=DESCENT)
    fb.setupPost(isFixedPitch=1)
    fb.font.flavor = "woff"
    fb.save(str(OUT))
    print("%s: %d bytes" % (OUT.relative_to(ROOT), OUT.stat().st_size))


if __name__ == "__main__":
    main()
