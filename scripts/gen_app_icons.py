#!/usr/bin/env python3
"""Convert official app icons to 32x32 1-bit C arrays for InxAppIcons.

Usage: python gen_app_icons.py <source.png> <IconName> [margin] [threshold]
Bit layout: 32 rows x 32 bits, MSB first, 0 = ink, 1 = white (matching inx_apps.h).
Colors are converted to grayscale after compositing over white, then thresholded.
"""
import sys
from PIL import Image

def convert(src, name, margin=2, threshold=192):
    im = Image.open(src).convert("RGBA")
    bg = Image.new("RGBA", im.size, (255, 255, 255, 255))
    bg.alpha_composite(im)
    im = bg.convert("RGB").resize((32 - 2 * margin, 32 - 2 * margin), Image.Resampling.LANCZOS)
    canvas = Image.new("RGB", (32, 32), (255, 255, 255))
    canvas.paste(im, (margin, margin))
    px = canvas.convert("L").load()
    rows = []
    for y in range(32):
        bits = [(0 if px[x, y] < threshold else 1) for x in range(32)]
        rows += [sum(bits[b * 8 + k] << (7 - k) for k in range(8)) for b in range(4)]
    print(f"inline constexpr Icon {name} = {{")
    for i in range(0, 128, 4):
        print("    " + ", ".join("0x%02X" % v for v in rows[i:i + 4]) + ",")
    print("};")

if __name__ == "__main__":
    convert(sys.argv[1], sys.argv[2], int(sys.argv[3]) if len(sys.argv) > 3 else 2,
            int(sys.argv[4]) if len(sys.argv) > 4 else 192)
