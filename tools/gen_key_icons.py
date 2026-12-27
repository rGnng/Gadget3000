#!/usr/bin/env python3
"""Generate crisp mechanical keyboard keycap SVGs and LVGL 9 A8 icon bitmaps.

Outputs:
  assets/icons/keys/key_*.svg  — standalone vector SVGs (used by HTML preview & docs)
  main/ui/ui_key_icons.h       — LVGL 9 A8 image declarations + lookup API
  main/ui/ui_key_icons.c       — embedded A8 alpha masks (recolored live by theme)
"""
import struct
import subprocess
import tempfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SVG_DIR = ROOT / "assets" / "icons" / "keys"
OUT_H = ROOT / "main" / "ui" / "ui_key_icons.h"
OUT_C = ROOT / "main" / "ui" / "ui_key_icons.c"


def keycap_frame(x: int, w: int, h: int = 22) -> str:
    """Square mechanical keycap outline with subtle 2px physical bottom bevel."""
    return (
        f'  <rect x="{x + 0.75:.2f}" y="0.75" width="{w - 1.5:.2f}" height="{h - 1.5:.2f}" '
        f'fill="none" stroke="currentColor" stroke-width="1.3"/>\n'
        f'  <line x1="{x + 1:.0f}" y1="{h - 2.6:.1f}" x2="{x + w - 1:.0f}" y2="{h - 2.6:.1f}" '
        f'stroke="currentColor" stroke-width="1.2" opacity="0.55"/>\n'
    )


def wrap_svg(w: int, h: int, body: str) -> str:
    return (
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" '
        f'viewBox="0 0 {w} {h}" fill="none">\n'
        f'{body}'
        f'</svg>\n'
    )


# Pure geometric vector paths (pixel-aligned at 22px height, zero font dependency)
ICONS = [
    (
        "up_down", 42, 22,
        keycap_frame(0, 20) + keycap_frame(22, 20) +
        # Up arrow in left keycap (center x=10, y=9.5)
        '  <path d="M10 14.5 V5.5 M6.5 9 L10 5.5 L13.5 9" '
        'stroke="currentColor" stroke-width="1.5" stroke-linecap="square" stroke-linejoin="miter"/>\n'
        # Down arrow in right keycap (center x=32, y=9.5)
        '  <path d="M32 5.5 V14.5 M28.5 11 L32 14.5 L35.5 11" '
        'stroke="currentColor" stroke-width="1.5" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "left_right", 42, 22,
        keycap_frame(0, 20) + keycap_frame(22, 20) +
        # Left arrow (center x=10, y=10)
        '  <path d="M14.5 10 H5.5 M9 6.5 L5.5 10 L9 13.5" '
        'stroke="currentColor" stroke-width="1.5" stroke-linecap="square" stroke-linejoin="miter"/>\n'
        # Right arrow (center x=32, y=10)
        '  <path d="M27.5 10 H36.5 M33 6.5 L36.5 10 L33 13.5" '
        'stroke="currentColor" stroke-width="1.5" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "arrows", 30, 22,
        keycap_frame(0, 30) +
        # Compact 4-way directional glyph
        '  <path d="M15 4.5 V15.5 M12.5 6.8 L15 4.3 L17.5 6.8 M12.5 13.2 L15 15.7 L17.5 13.2 '
        'M6.5 10 H23.5 M8.8 7.5 L6.3 10 L8.8 12.5 M21.2 7.5 L23.7 10 L21.2 12.5" '
        'stroke="currentColor" stroke-width="1.35" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "left", 22, 22,
        keycap_frame(0, 22) +
        '  <path d="M15.5 10 H6.5 M10 6.5 L6.5 10 L10 13.5" '
        'stroke="currentColor" stroke-width="1.5" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "enter", 32, 22,
        keycap_frame(0, 32) +
        # Classic return/enter bent arrow
        '  <path d="M23 5.5 V11 H9.5 M13 7.5 L9.5 11 L13 14.5" '
        'stroke="currentColor" stroke-width="1.55" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "esc", 34, 22,
        keycap_frame(0, 34) +
        # Crisp geometric E S C (each 5x8, y=6..14)
        '  <path d="M10.5 6 H6 V14 H10.5 M6 10 H9.5" '
        'stroke="currentColor" stroke-width="1.45" stroke-linecap="square"/>\n'
        '  <path d="M19.5 6 H14.5 V10 H19.5 V14 H14.5" '
        'stroke="currentColor" stroke-width="1.45" stroke-linecap="square"/>\n'
        '  <path d="M28 6 H23.5 V14 H28" '
        'stroke="currentColor" stroke-width="1.45" stroke-linecap="square"/>\n'
    ),
    (
        "tab", 32, 22,
        keycap_frame(0, 32) +
        # Tab arrow-to-bar glyph
        '  <path d="M7 10 H19.5 M16 6.5 L19.5 10 L16 13.5 M23.5 6 V14" '
        'stroke="currentColor" stroke-width="1.5" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "space", 32, 22,
        keycap_frame(0, 32) +
        # Compact spacebar open bracket glyph
        '  <path d="M8 9 V12.5 H24 V9" '
        'stroke="currentColor" stroke-width="1.55" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "c", 22, 22,
        keycap_frame(0, 22) +
        # Geometric C
        '  <path d="M14.5 6 H8 V14 H14.5" '
        'stroke="currentColor" stroke-width="1.6" stroke-linecap="square"/>\n'
    ),
    (
        "alt_z", 58, 22,
        keycap_frame(0, 34) + keycap_frame(36, 22) +
        # Crisp geometric A L T inside left 34x22 keycap (y=6..14)
        '  <path d="M6 14 L8.5 6 L11 14 M6.8 11.5 H10.2" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square" stroke-linejoin="miter"/>\n'
        '  <path d="M15 6 V14 H19.5" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square"/>\n'
        '  <path d="M22.5 6 H28.5 M25.5 6 V14" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square"/>\n'
        # Crisp geometric Z inside right 22x22 keycap (x=36..58, center 47)
        '  <path d="M43.5 6 H50.5 L43.5 14 H50.5" '
        'stroke="currentColor" stroke-width="1.5" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "alt_q", 58, 22,
        keycap_frame(0, 34) + keycap_frame(36, 22) +
        # Crisp geometric A L T inside left 34x22 keycap (y=6..14)
        '  <path d="M6 14 L8.5 6 L11 14 M6.8 11.5 H10.2" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square" stroke-linejoin="miter"/>\n'
        '  <path d="M15 6 V14 H19.5" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square"/>\n'
        '  <path d="M22.5 6 H28.5 M25.5 6 V14" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square"/>\n'
        # Crisp geometric Q inside right 22x22 keycap (x=36..58, center 47)
        '  <path d="M43.5 6 H50.5 V13.5 H43.5 Z M48 11.5 L51.5 15" '
        'stroke="currentColor" stroke-width="1.45" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "ctrl_s", 64, 22,
        keycap_frame(0, 40) + keycap_frame(42, 22) +
        # Crisp geometric C T R L inside left 40x22 keycap (y=6..14)
        '  <path d="M10 6 H5.5 V14 H10" '
        'stroke="currentColor" stroke-width="1.35" stroke-linecap="square"/>\n'
        '  <path d="M13 6 H18.5 M15.75 6 V14" '
        'stroke="currentColor" stroke-width="1.35" stroke-linecap="square"/>\n'
        '  <path d="M21.5 14 V6 H26 V10 H21.5 M24 10 L26.5 14" '
        'stroke="currentColor" stroke-width="1.35" stroke-linecap="square" stroke-linejoin="miter"/>\n'
        '  <path d="M30 6 V14 H34.5" '
        'stroke="currentColor" stroke-width="1.35" stroke-linecap="square"/>\n'
        # Crisp geometric S inside right 22x22 keycap (x=42..64, center 53)
        '  <path d="M56 6 H50 V10 H56 V14 H50" '
        'stroke="currentColor" stroke-width="1.45" stroke-linecap="square"/>\n'
    ),
    (
        "num", 36, 22,
        keycap_frame(0, 36) +
        # Geometric 1 - 9
        '  <path d="M7 7.5 L9 6 V14 M7 14 H11" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square"/>\n'
        '  <path d="M15.5 10 H20.5" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square"/>\n'
        '  <path d="M29.5 10 H24.5 V6 H29.5 V14 H24.5" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square"/>\n'
    ),
    (
        "brackets", 42, 22,
        keycap_frame(0, 20) + keycap_frame(22, 20) +
        # '[' in left keycap (center x=10, y=10)
        '  <path d="M12 5.5 H8 V14.5 H12" '
        'stroke="currentColor" stroke-width="1.5" stroke-linecap="square"/>\n'
        # ']' in right keycap (center x=32, y=10)
        '  <path d="M30 5.5 H34 V14.5 H30" '
        'stroke="currentColor" stroke-width="1.5" stroke-linecap="square"/>\n'
    ),
    (
        "ctrl_brackets", 84, 22,
        keycap_frame(0, 40) + keycap_frame(42, 20) + keycap_frame(64, 20) +
        # Crisp geometric C T R L inside left 40x22 keycap (y=6..14)
        '  <path d="M10 6 H5.5 V14 H10" '
        'stroke="currentColor" stroke-width="1.35" stroke-linecap="square"/>\n'
        '  <path d="M13 6 H18.5 M15.75 6 V14" '
        'stroke="currentColor" stroke-width="1.35" stroke-linecap="square"/>\n'
        '  <path d="M21.5 14 V6 H26 V10 H21.5 M24 10 L26.5 14" '
        'stroke="currentColor" stroke-width="1.35" stroke-linecap="square" stroke-linejoin="miter"/>\n'
        '  <path d="M30 6 V14 H34.5" '
        'stroke="currentColor" stroke-width="1.35" stroke-linecap="square"/>\n'
        # '[' in middle 20x22 keycap (x=42..62, center 52)
        '  <path d="M54 5.5 H50 V14.5 H54" '
        'stroke="currentColor" stroke-width="1.5" stroke-linecap="square"/>\n'
        # ']' in right 20x22 keycap (x=64..84, center 74)
        '  <path d="M72 5.5 H76 V14.5 H72" '
        'stroke="currentColor" stroke-width="1.5" stroke-linecap="square"/>\n'
    ),
    (
        "alt_brackets", 78, 22,
        keycap_frame(0, 34) + keycap_frame(36, 20) + keycap_frame(58, 20) +
        # Crisp geometric A L T inside left 34x22 keycap (y=6..14)
        '  <path d="M6 14 L8.5 6 L11 14 M6.8 11.5 H10.2" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square" stroke-linejoin="miter"/>\n'
        '  <path d="M15 6 V14 H19.5" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square"/>\n'
        '  <path d="M22.5 6 H28.5 M25.5 6 V14" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square"/>\n'
        # '[' in middle 20x22 keycap (x=36..56, center 46)
        '  <path d="M48 5.5 H44 V14.5 H48" '
        'stroke="currentColor" stroke-width="1.5" stroke-linecap="square"/>\n'
        # ']' in right 20x22 keycap (x=58..78, center 68)
        '  <path d="M66 5.5 H70 V14.5 H66" '
        'stroke="currentColor" stroke-width="1.5" stroke-linecap="square"/>\n'
    ),
    (
        "del", 34, 22,
        keycap_frame(0, 34) +
        # Crisp geometric D E L (matching ESC 34x22, y=6..14)
        '  <path d="M5.5 6 V14 H9 L10.5 12 V8 L9 6 Z" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square" stroke-linejoin="miter"/>\n'
        '  <path d="M19 6 H14.5 V14 H19 M14.5 10 H18" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square"/>\n'
        '  <path d="M23.5 6 V14 H28" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square"/>\n'
    ),
    (
        "f", 22, 22,
        keycap_frame(0, 22) +
        # Geometric F (matching C 22x22)
        '  <path d="M14.5 6 H8 V14 M8 10 H13.5" '
        'stroke="currentColor" stroke-width="1.6" stroke-linecap="square"/>\n'
    ),
    (
        "n", 22, 22,
        keycap_frame(0, 22) +
        # Geometric N (22x22)
        '  <path d="M7.5 14 V6 L14.5 14 V6" '
        'stroke="currentColor" stroke-width="1.55" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "r", 22, 22,
        keycap_frame(0, 22) +
        # Geometric R (22x22)
        '  <path d="M8 14 V6 H13.5 V10 H8 M11.5 10 L14.5 14" '
        'stroke="currentColor" stroke-width="1.55" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "t", 22, 22,
        keycap_frame(0, 22) +
        # Geometric T (22x22)
        '  <path d="M7.5 6 H14.5 M11 6 V14" '
        'stroke="currentColor" stroke-width="1.6" stroke-linecap="square"/>\n'
    ),
    (
        "slash", 22, 22,
        keycap_frame(0, 22) +
        # Geometric / (22x22)
        '  <path d="M13.5 5.5 L8.5 14.5" '
        'stroke="currentColor" stroke-width="1.6" stroke-linecap="square"/>\n'
    ),
]


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    return b if pb <= pc else c


def read_png_alpha(png_path: Path, exp_w: int, exp_h: int) -> bytes:
    """Pure-stdlib PNG reader returning the 8-bit alpha channel of an RGBA PNG."""
    raw = png_path.read_bytes()
    assert raw[:8] == b"\x89PNG\r\n\x1a\n", "Not a PNG file"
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
    assert bit_depth == 8 and color_type == 6, f"Expected RGBA8 PNG, got depth={bit_depth} type={color_type}"
    bpp = 4
    stride = w * bpp
    decomp = zlib.decompress(bytes(idat))
    prev = bytearray(stride)
    alpha = bytearray(w * h)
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
        for x in range(w):
            alpha[y * w + x] = row[x * bpp + 3]
        prev = row
    return bytes(alpha)


def rasterize_alpha(svg_text: str, w: int, h: int) -> bytes:
    """Rasterize SVG with rsvg-convert (white on transparent) -> raw A8 bytes."""
    white_svg = svg_text.replace("currentColor", "#FFFFFF")
    with tempfile.TemporaryDirectory() as td:
        sp = Path(td) / "in.svg"
        pp = Path(td) / "out.png"
        sp.write_text(white_svg, encoding="utf-8")
        subprocess.run(
            ["rsvg-convert", "-w", str(w), "-h", str(h), "-o", str(pp), str(sp)],
            check=True,
        )
        return read_png_alpha(pp, w, h)


def main():
    SVG_DIR.mkdir(parents=True, exist_ok=True)
    c_arrays = []
    c_descs = []
    h_decls = []

    for name, w, h, body in ICONS:
        svg = wrap_svg(w, h, body)
        (SVG_DIR / f"key_{name}.svg").write_text(svg, encoding="utf-8")
        alpha = rasterize_alpha(svg, w, h)

        sym = f"g3k_key_icon_{name}"
        h_decls.append(f"extern const lv_image_dsc_t {sym};")

        # Format byte array compactly
        rows = []
        for y in range(h):
            chunk = alpha[y * w : (y + 1) * w]
            rows.append("    " + ", ".join(f"0x{b:02X}" for b in chunk) + ",")
        c_arrays.append(
            f"static const uint8_t {sym}_map[{w * h}] = {{\n" + "\n".join(rows) + "\n};\n"
        )
        c_descs.append(
            f"const lv_image_dsc_t {sym} = {{\n"
            f"    .header = {{\n"
            f"        .magic = LV_IMAGE_HEADER_MAGIC,\n"
            f"        .cf = LV_COLOR_FORMAT_A8,\n"
            f"        .flags = 0,\n"
            f"        .w = {w},\n"
            f"        .h = {h},\n"
            f"        .stride = {w},\n"
            f"    }},\n"
            f"    .data_size = {w * h},\n"
            f"    .data = {sym}_map,\n"
            f"}};\n"
        )

    OUT_H.write_text(
        "#pragma once\n\n"
        "#include \"lvgl.h\"\n\n"
        "#ifdef __cplusplus\n"
        "extern \"C\" {\n"
        "#endif\n\n"
        + "\n".join(h_decls)
        + "\n\n"
        "/* Lookup keycap SVG bitmap by canonical hint key string (e.g. \"Up/Down\", \"Enter\", \"C\") */\n"
        "const lv_image_dsc_t *ui_key_icon_for(const char *key);\n\n"
        "#ifdef __cplusplus\n"
        "}\n"
        "#endif\n",
        encoding="utf-8",
    )

    OUT_C.write_text(
        "// Auto-generated from assets/icons/keys/ by tools/gen_key_icons.py\n"
        "#include \"ui/ui_key_icons.h\"\n"
        "#include <strings.h>\n\n"
        + "\n".join(c_arrays)
        + "\n"
        + "\n".join(c_descs)
        + "\n"
        "const lv_image_dsc_t *ui_key_icon_for(const char *key)\n"
        "{\n"
        "    if (!key) return NULL;\n"
        "    if (strcasecmp(key, \"Up/Down\") == 0)       return &g3k_key_icon_up_down;\n"
        "    if (strcasecmp(key, \"Left/Right\") == 0)    return &g3k_key_icon_left_right;\n"
        "    if (strcasecmp(key, \"Arrows\") == 0)        return &g3k_key_icon_arrows;\n"
        "    if (strcasecmp(key, \"Left\") == 0)          return &g3k_key_icon_left;\n"
        "    if (strcasecmp(key, \"Enter\") == 0)         return &g3k_key_icon_enter;\n"
        "    if (strcasecmp(key, \"Esc\") == 0)           return &g3k_key_icon_esc;\n"
        "    if (strcasecmp(key, \"Tab\") == 0)           return &g3k_key_icon_tab;\n"
        "    if (strcasecmp(key, \"Space\") == 0 || strcasecmp(key, \"Space / Enter\") == 0) return &g3k_key_icon_space;\n"
        "    if (strcasecmp(key, \"C\") == 0)             return &g3k_key_icon_c;\n"
        "    if (strcasecmp(key, \"Alt+Z\") == 0)         return &g3k_key_icon_alt_z;\n"
        "    if (strcasecmp(key, \"Alt+Q\") == 0)         return &g3k_key_icon_alt_q;\n"
        "    if (strcasecmp(key, \"Ctrl+S\") == 0)        return &g3k_key_icon_ctrl_s;\n"
        "    if (strcasecmp(key, \"1-6 / 9\") == 0 || strcasecmp(key, \"1-9\") == 0) return &g3k_key_icon_num;\n"
        "    if (strcasecmp(key, \"[/]\") == 0 || strcasecmp(key, \"[ ]\") == 0) return &g3k_key_icon_brackets;\n"
        "    if (strcasecmp(key, \"Ctrl+[/]\") == 0 || strcasecmp(key, \"Ctrl+[]\") == 0) return &g3k_key_icon_ctrl_brackets;\n"
        "    if (strcasecmp(key, \"Alt+[/]\") == 0 || strcasecmp(key, \"Alt+[]\") == 0) return &g3k_key_icon_alt_brackets;\n"
        "    if (strcasecmp(key, \"Del\") == 0)           return &g3k_key_icon_del;\n"
        "    if (strcasecmp(key, \"F\") == 0)             return &g3k_key_icon_f;\n"
        "    if (strcasecmp(key, \"N\") == 0)             return &g3k_key_icon_n;\n"
        "    if (strcasecmp(key, \"R\") == 0)             return &g3k_key_icon_r;\n"
        "    if (strcasecmp(key, \"T\") == 0)             return &g3k_key_icon_t;\n"
        "    if (strcasecmp(key, \"/\") == 0)             return &g3k_key_icon_slash;\n"
        "    return NULL;\n"
        "}\n",
        encoding="utf-8",
    )
    print(f"Generated {len(ICONS)} SVGs in {SVG_DIR} and LVGL A8 bitmaps in {OUT_C}")


if __name__ == "__main__":
    main()
