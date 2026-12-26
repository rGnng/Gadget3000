#!/usr/bin/env python3
"""Generate crisp ARGB8888 arrow mouse cursor for LVGL 9 (hotspot at top-left 0,0).

Outputs:
  assets/icons/cursor_arrow.svg
  main/ui/ui_cursor_icon.h
  main/ui/ui_cursor_icon.c
"""
import struct
import subprocess
import tempfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT_SVG = ROOT / "assets" / "icons" / "cursor_arrow.svg"
OUT_H = ROOT / "main" / "ui" / "ui_cursor_icon.h"
OUT_C = ROOT / "main" / "ui" / "ui_cursor_icon.c"

W, H = 22, 28

# Classic crisp workstation/macOS arrow pointer:
# Tip sits right at (1.2, 1.2) so top-left (0, 0) is the exact click hotspot.
# Solid black stroke + bright white fill -> razor-sharp on dark AND light themes.
CURSOR_SVG = f'''<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{H}" viewBox="0 0 {W} {H}" fill="none">
  <path d="M1.5 1.5 L1.5 22.8 L6.6 17.9 L10.3 26.0 L13.4 24.6 L9.7 16.6 L16.8 16.6 Z"
        fill="#F4F4F4" stroke="#080808" stroke-width="2.0" stroke-linejoin="miter" stroke-miterlimit="6"/>
</svg>
'''


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    return b if pb <= pc else c


def read_png_rgba(png_path: Path, exp_w: int, exp_h: int) -> bytes:
    raw = png_path.read_bytes()
    assert raw[:8] == b"\x89PNG\r\n\x1a\n"
    pos = 8
    w = h = bit_depth = color_type = 0
    idat = bytearray()
    while pos < len(raw):
        length, ctype = struct.unpack(">I4s", raw[pos : pos + 8])
        data = raw[pos + 8 : pos + 8 + length]
        pos += 12 + length
        if ctype == b"IHDR":
            w, h, bit_depth, color_type = struct.unpack(">IIBB", data[:10])
        elif ctype == b"IDAT":
            idat.extend(data)
        elif ctype == b"IEND":
            break
    assert w == exp_w and h == exp_h, f"Expected {exp_w}x{exp_h}, got {w}x{h}"
    assert bit_depth == 8 and color_type == 6
    bpp = 4
    stride = w * bpp
    decomp = zlib.decompress(bytes(idat))
    prev = bytearray(stride)
    out = bytearray(w * h * 4)
    for y in range(h):
        ftype = decomp[y * (stride + 1)]
        row = bytearray(decomp[y * (stride + 1) + 1 : (y + 1) * (stride + 1)])
        if ftype == 1:
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif ftype == 2:
            for i in range(stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif ftype == 3:
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif ftype == 4:
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                b = prev[i]
                c = prev[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + _paeth(a, b, c)) & 0xFF
        # LVGL 9 LV_COLOR_FORMAT_ARGB8888 little-endian memory order: [B, G, R, A]
        for x in range(w):
            r, g, b, a = row[x * 4 : x * 4 + 4]
            dst = (y * w + x) * 4
            out[dst + 0] = b
            out[dst + 1] = g
            out[dst + 2] = r
            out[dst + 3] = a
        prev = row
    return bytes(out)


def main():
    OUT_SVG.parent.mkdir(parents=True, exist_ok=True)
    OUT_SVG.write_text(CURSOR_SVG, encoding="utf-8")

    with tempfile.TemporaryDirectory() as td:
        pp = Path(td) / "cursor.png"
        subprocess.run(
            ["rsvg-convert", "-w", str(W), "-h", str(H), "-o", str(pp), str(OUT_SVG)],
            check=True,
        )
        bgra = read_png_rgba(pp, W, H)

    OUT_H.write_text(
        "#pragma once\n\n"
        "#include \"lvgl.h\"\n\n"
        "#ifdef __cplusplus\n"
        "extern \"C\" {\n"
        "#endif\n\n"
        "extern const lv_image_dsc_t g3k_cursor_arrow;\n\n"
        "#ifdef __cplusplus\n"
        "} /* extern \"C\" */\n"
        "#endif\n",
        encoding="utf-8",
    )

    rows = []
    for y in range(H):
        chunk = bgra[y * W * 4 : (y + 1) * W * 4]
        rows.append("    " + ", ".join(f"0x{b:02X}" for b in chunk) + ",")

    OUT_C.write_text(
        "// Auto-generated from assets/icons/cursor_arrow.svg by tools/gen_cursor.py\n"
        "#include \"ui/ui_cursor_icon.h\"\n\n"
        f"static const uint8_t g3k_cursor_arrow_map[{W * H * 4}] = {{\n"
        + "\n".join(rows)
        + "\n};\n\n"
        "const lv_image_dsc_t g3k_cursor_arrow = {\n"
        "    .header = {\n"
        "        .magic = LV_IMAGE_HEADER_MAGIC,\n"
        "        .cf = LV_COLOR_FORMAT_ARGB8888,\n"
        "        .flags = 0,\n"
        f"        .w = {W},\n"
        f"        .h = {H},\n"
        f"        .stride = {W * 4},\n"
        "    },\n"
        f"    .data_size = {W * H * 4},\n"
        "    .data = g3k_cursor_arrow_map,\n"
        "};\n",
        encoding="utf-8",
    )
    print(f"Generated {W}x{H} ARGB8888 cursor ({len(bgra)} bytes)")


if __name__ == "__main__":
    main()
