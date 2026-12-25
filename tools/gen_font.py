# -*- coding: utf-8 -*-
"""gen_font.py - emit include/vx_font.h: a 5x7 font for the SSD1306 OLED.

Each glyph is written here as ASCII art (5 columns wide, 7 rows tall), which is
the only way to keep a hand-made font honest - you can see the letters.  The C
table stores one byte per column with bit 0 = top row, which is exactly the
SSD1306 "page" format, so the driver can copy columns straight into the
display without any bit fiddling.

    python tools\\gen_font.py            rewrite include/vx_font.h
"""
import os

G = {}


def g(ch, rows):
    assert len(rows) == 7, (ch, len(rows))
    for r in rows:
        assert len(r) == 5, (ch, r)
    G[ch] = rows


g(' ', [".....", ".....", ".....", ".....", ".....", ".....", "....."])
g('!', ["..X..", "..X..", "..X..", "..X..", "..X..", ".....", "..X.."])
g('"', [".X.X.", ".X.X.", ".....", ".....", ".....", ".....", "....."])
g('#', [".X.X.", ".X.X.", "XXXXX", ".X.X.", "XXXXX", ".X.X.", ".X.X."])
g('$', ["..X..", ".XXXX", "X.X..", ".XXX.", "..X.X", "XXXX.", "..X.."])
g('%', ["XX..X", "XX.X.", "..X..", ".X...", "X..XX", "..XX.", "....."])
g('&', [".XX..", "X..X.", "X.X..", ".X...", "X.X.X", "X..X.", ".XX.X"])
g("'", ["..X..", "..X..", ".....", ".....", ".....", ".....", "....."])
g('(', ["...X.", "..X..", ".X...", ".X...", ".X...", "..X..", "...X."])
g(')', [".X...", "..X..", "...X.", "...X.", "...X.", "..X..", ".X..."])
g('*', [".....", "..X..", "X.X.X", ".XXX.", "X.X.X", "..X..", "....."])
g('+', [".....", "..X..", "..X..", "XXXXX", "..X..", "..X..", "....."])
g(',', [".....", ".....", ".....", ".....", "..X..", "..X..", ".X..."])
g('-', [".....", ".....", ".....", "XXXXX", ".....", ".....", "....."])
g('.', [".....", ".....", ".....", ".....", ".....", "..X..", "..X.."])
g('/', ["....X", "...X.", "..X..", ".X...", "X....", ".....", "....."])
g('0', [".XXX.", "X...X", "X..XX", "X.X.X", "XX..X", "X...X", ".XXX."])
g('1', ["..X..", ".XX..", "..X..", "..X..", "..X..", "..X..", "XXXXX"])
g('2', [".XXX.", "X...X", "....X", "...X.", "..X..", ".X...", "XXXXX"])
g('3', ["XXXXX", "...X.", "..X..", "...X.", "....X", "X...X", ".XXX."])
g('4', ["...X.", "..XX.", ".X.X.", "X..X.", "XXXXX", "...X.", "...X."])
g('5', ["XXXXX", "X....", "XXXX.", "....X", "....X", "X...X", ".XXX."])
g('6', ["..XX.", ".X...", "X....", "XXXX.", "X...X", "X...X", ".XXX."])
g('7', ["XXXXX", "....X", "...X.", "..X..", ".X...", ".X...", ".X..."])
g('8', [".XXX.", "X...X", "X...X", ".XXX.", "X...X", "X...X", ".XXX."])
g('9', [".XXX.", "X...X", "X...X", ".XXXX", "....X", "...X.", ".XX.."])
g(':', [".....", "..X..", "..X..", ".....", "..X..", "..X..", "....."])
g(';', [".....", "..X..", "..X..", ".....", "..X..", "..X..", ".X..."])
g('<', ["...X.", "..X..", ".X...", "X....", ".X...", "..X..", "...X."])
g('=', [".....", ".....", "XXXXX", ".....", "XXXXX", ".....", "....."])
g('>', [".X...", "..X..", "...X.", "....X", "...X.", "..X..", ".X..."])
g('?', [".XXX.", "X...X", "....X", "...X.", "..X..", ".....", "..X.."])
g('@', [".XXX.", "X...X", "X.XXX", "X.X.X", "X.XXX", "X....", ".XXX."])
g('A', ["..X..", ".X.X.", "X...X", "X...X", "XXXXX", "X...X", "X...X"])
g('B', ["XXXX.", "X...X", "X...X", "XXXX.", "X...X", "X...X", "XXXX."])
g('C', [".XXX.", "X...X", "X....", "X....", "X....", "X...X", ".XXX."])
g('D', ["XXXX.", "X...X", "X...X", "X...X", "X...X", "X...X", "XXXX."])
g('E', ["XXXXX", "X....", "X....", "XXXX.", "X....", "X....", "XXXXX"])
g('F', ["XXXXX", "X....", "X....", "XXXX.", "X....", "X....", "X...."])
g('G', [".XXX.", "X...X", "X....", "X..XX", "X...X", "X...X", ".XXX."])
g('H', ["X...X", "X...X", "X...X", "XXXXX", "X...X", "X...X", "X...X"])
g('I', ["XXXXX", "..X..", "..X..", "..X..", "..X..", "..X..", "XXXXX"])
g('J', ["..XXX", "...X.", "...X.", "...X.", "...X.", "X..X.", ".XX.."])
g('K', ["X...X", "X..X.", "X.X..", "XX...", "X.X..", "X..X.", "X...X"])
g('L', ["X....", "X....", "X....", "X....", "X....", "X....", "XXXXX"])
g('M', ["X...X", "XX.XX", "X.X.X", "X.X.X", "X...X", "X...X", "X...X"])
g('N', ["X...X", "XX..X", "X.X.X", "X..XX", "X...X", "X...X", "X...X"])
g('O', [".XXX.", "X...X", "X...X", "X...X", "X...X", "X...X", ".XXX."])
g('P', ["XXXX.", "X...X", "X...X", "XXXX.", "X....", "X....", "X...."])
g('Q', [".XXX.", "X...X", "X...X", "X...X", "X.X.X", "X..X.", ".XX.X"])
g('R', ["XXXX.", "X...X", "X...X", "XXXX.", "X.X..", "X..X.", "X...X"])
g('S', [".XXXX", "X....", "X....", ".XXX.", "....X", "....X", "XXXX."])
g('T', ["XXXXX", "..X..", "..X..", "..X..", "..X..", "..X..", "..X.."])
g('U', ["X...X", "X...X", "X...X", "X...X", "X...X", "X...X", ".XXX."])
g('V', ["X...X", "X...X", "X...X", "X...X", "X...X", ".X.X.", "..X.."])
g('W', ["X...X", "X...X", "X...X", "X.X.X", "X.X.X", "XX.XX", "X...X"])
g('X', ["X...X", "X...X", ".X.X.", "..X..", ".X.X.", "X...X", "X...X"])
g('Y', ["X...X", "X...X", ".X.X.", "..X..", "..X..", "..X..", "..X.."])
g('Z', ["XXXXX", "....X", "...X.", "..X..", ".X...", "X....", "XXXXX"])
g('[', [".XXX.", ".X...", ".X...", ".X...", ".X...", ".X...", ".XXX."])
g('\\', ["X....", ".X...", "..X..", "...X.", "....X", ".....", "....."])
g(']', [".XXX.", "...X.", "...X.", "...X.", "...X.", "...X.", ".XXX."])
g('^', ["..X..", ".X.X.", "X...X", ".....", ".....", ".....", "....."])
g('_', [".....", ".....", ".....", ".....", ".....", ".....", "XXXXX"])
# not ASCII art but the one symbol a thermometer needs: ~ is the degree sign
g('~', [".XX..", "X..X.", ".XX..", ".....", ".....", ".....", "....."])

ORDER = "".join(chr(c) for c in range(0x20, 0x60)) + "~"


def columns(rows):
    """ASCII art -> 5 column bytes, bit 0 = top row."""
    out = []
    for col in range(5):
        b = 0
        for row in range(7):
            if rows[row][col] == 'X':
                b |= 1 << row
        out.append(b)
    return out


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    path = os.path.join(here, "..", "include", "vx_font.h")
    lines = []
    lines.append("/* vx_font.h - 5x7 font for the SSD1306 OLED.  GENERATED by "
                 "tools/gen_font.py - do not edit by hand.")
    lines.append(" *")
    lines.append(" * 64 glyphs for ASCII 0x20..0x5F plus '~' as the degree sign.")
    lines.append(" * One byte per column, bit 0 = top row: that is the SSD1306 page")
    lines.append(" * format, so the driver can copy a column straight into display RAM.")
    lines.append(" * Lower case is rendered as upper case (the driver folds it),")
    lines.append(" * and a character cell is 6 pixels wide (5 + 1 of spacing). */")
    lines.append("#ifndef VX_FONT_H")
    lines.append("#define VX_FONT_H")
    lines.append("")
    lines.append("/* index = c - 0x20 for 0x20..0x5F, index 64 = the degree sign */")
    lines.append("static const unsigned char vx_font5x7[][5] = {")
    for ch in ORDER:
        cols = columns(G[ch])
        label = ch if ch not in ("\\",) else "backslash"
        lines.append("    { %s },   /* %s */"
                     % (", ".join("0x%02X" % b for b in cols), label))
    lines.append("};")
    lines.append("")
    lines.append("#define VX_FONT_DEGREE  64")
    lines.append("#define VX_FONT_CHARS   %d" % len(ORDER))
    lines.append("")
    lines.append("#endif /* VX_FONT_H */")
    with open(path, "w", encoding="ascii", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    print("wrote %s (%d glyphs)" % (os.path.normpath(path), len(ORDER)))


if __name__ == "__main__":
    main()
