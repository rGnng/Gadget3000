#!/usr/bin/env python3
"""Generate crisp SVG weather icons and rasterize them into LVGL 9 A8 bitmaps.

Outputs:
  assets/icons/weather/*.svg
  main/ui/ui_weather_icons.h
  main/ui/ui_weather_icons.c
"""
import struct
import subprocess
import tempfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SVG_DIR = ROOT / "assets" / "icons" / "weather"
OUT_H = ROOT / "main" / "ui" / "ui_weather_icons.h"
OUT_C = ROOT / "main" / "ui" / "ui_weather_icons.c"

SM_SIZE = 28
LG_SIZE = 48

# Clean geometric monochrome icons on a 24x24 grid (white on transparent -> LVGL A8 mask)
CLOUD_MAIN = (
    "M6.5 18.5 H17.8 A4.2 4.2 0 0 0 18.3 10.2 "
    "A5.6 5.6 0 0 0 7.5 8.8 A3.8 3.8 0 0 0 6.5 18.5 Z"
)
CLOUD_HIGH = (
    "M6.2 14.0 H17.6 A3.6 3.6 0 0 0 18.1 6.9 "
    "A5.0 5.0 0 0 0 8.5 5.6 A3.4 3.4 0 0 0 6.2 14.0 Z"
)
CLOUD_SMALL = (
    "M5.5 19.5 H15.2 A3.3 3.3 0 0 0 15.6 13.0 "
    "A4.5 4.5 0 0 0 7.0 11.9 A3.1 3.1 0 0 0 5.5 19.5 Z"
)

ICONS: list[tuple[str, str]] = [
    (
        "sun",
        '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" '
        'fill="none" stroke="#FFFFFF" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round">'
        '<circle cx="12" cy="12" r="4.2"/>'
        '<path d="M12 2.4 V4.8 M12 19.2 V21.6 M2.4 12 H4.8 M19.2 12 H21.6 '
        'M5.2 5.2 L6.9 6.9 M17.1 17.1 L18.8 18.8 M18.8 5.2 L17.1 6.9 M6.9 17.1 L5.2 18.8"/>'
        '</svg>\n',
    ),
    (
        "moon",
        '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" '
        'fill="none" stroke="#FFFFFF" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round">'
        '<path d="M19.8 14.4 A7.8 7.8 0 1 1 9.6 4.2 A6.1 6.1 0 0 0 19.8 14.4 Z"/>'
        '</svg>\n',
    ),
    (
        "partly_cloudy",
        '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" '
        'fill="none" stroke="#FFFFFF" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round">'
        '<defs><mask id="pc-cut"><rect width="24" height="24" fill="#FFFFFF"/>'
        f'<path d="{CLOUD_SMALL}" fill="#000000" stroke="#000000" stroke-width="3.2"/>'
        '</mask></defs>'
        '<g mask="url(#pc-cut)">'
        '<circle cx="15.5" cy="9.2" r="3.4"/>'
        '<path d="M15.5 2.8 V4.2 M21.9 9.2 H20.5 M20.0 4.7 L19.0 5.7 M11.0 4.7 L12.0 5.7 M20.0 13.7 L19.0 12.7"/>'
        '</g>'
        f'<path d="{CLOUD_SMALL}"/>'
        '</svg>\n',
    ),
    (
        "partly_cloudy_night",
        '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" '
        'fill="none" stroke="#FFFFFF" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round">'
        '<defs><mask id="pcn-cut"><rect width="24" height="24" fill="#FFFFFF"/>'
        f'<path d="{CLOUD_SMALL}" fill="#000000" stroke="#000000" stroke-width="3.0"/>'
        '</mask></defs>'
        '<g mask="url(#pcn-cut)">'
        '<path d="M21.6 9.8 A4.8 4.8 0 1 1 15.2 3.0 A3.8 3.8 0 0 0 21.6 9.8 Z"/>'
        '</g>'
        f'<path d="{CLOUD_SMALL}"/>'
        '</svg>\n',
    ),
    (
        "cloud",
        '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" '
        'fill="none" stroke="#FFFFFF" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round">'
        f'<path d="{CLOUD_MAIN}"/>'
        '</svg>\n',
    ),
    (
        "fog",
        '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" '
        'fill="none" stroke="#FFFFFF" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round">'
        f'<path d="{CLOUD_HIGH}"/>'
        '<path d="M4.5 17.4 H19.5 M6.8 20.6 H17.2"/>'
        '</svg>\n',
    ),
    (
        "drizzle",
        '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" '
        'fill="none" stroke="#FFFFFF" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round">'
        f'<path d="{CLOUD_HIGH}"/>'
        '<path d="M9.0 17.2 L8.1 19.6 M15.0 17.2 L14.1 19.6"/>'
        '</svg>\n',
    ),
    (
        "rain",
        '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" '
        'fill="none" stroke="#FFFFFF" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round">'
        f'<path d="{CLOUD_HIGH}"/>'
        '<path d="M8.0 16.8 L6.6 21.0 M12.5 16.8 L11.1 21.0 M17.0 16.8 L15.6 21.0"/>'
        '</svg>\n',
    ),
    (
        "snow",
        '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" '
        'fill="none" stroke="#FFFFFF" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round">'
        f'<path d="{CLOUD_HIGH}"/>'
        '<circle cx="7.8" cy="17.8" r="1.35" fill="#FFFFFF" stroke="none"/>'
        '<circle cx="12.0" cy="20.6" r="1.35" fill="#FFFFFF" stroke="none"/>'
        '<circle cx="16.2" cy="17.8" r="1.35" fill="#FFFFFF" stroke="none"/>'
        '<circle cx="12.0" cy="16.8" r="1.05" fill="#FFFFFF" stroke="none"/>'
        '</svg>\n',
    ),
    (
        "storm",
        '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24" '
        'fill="none" stroke="#FFFFFF" stroke-width="1.9" stroke-linecap="round" stroke-linejoin="round">'
        '<defs><mask id="st-cut"><rect width="24" height="24" fill="#FFFFFF"/>'
        '<path d="M13.6 12.6 L9.4 17.6 H12.4 L10.8 22.0 L15.8 16.4 H12.7 Z" '
        'fill="#000000" stroke="#000000" stroke-width="2.4" stroke-linejoin="round"/>'
        '</mask></defs>'
        f'<path d="{CLOUD_HIGH}" mask="url(#st-cut)"/>'
        '<path d="M13.6 12.6 L9.4 17.6 H12.4 L10.8 22.0 L15.8 16.4 H12.7 Z" '
        'fill="#FFFFFF" stroke="none"/>'
        '</svg>\n',
    ),
]


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa = abs(p - a)
    pb = abs(p - b)
    pc = abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    if pb <= pc:
        return b
    return c


def read_png_alpha(png_path: Path, exp_w: int, exp_h: int) -> bytes:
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
    assert bit_depth == 8 and color_type == 6, f"Expected 8-bit RGBA PNG, got depth={bit_depth} type={color_type}"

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
        elif ftype != 0:
            raise ValueError(f"Unsupported PNG filter {ftype}")

        for x in range(w):
            alpha[y * w + x] = row[x * bpp + 3]
        prev = row

    return bytes(alpha)


def rasterize_svg(svg_text: str, w: int, h: int) -> bytes:
    with tempfile.TemporaryDirectory() as td:
        sp = Path(td) / "in.svg"
        pp = Path(td) / "out.png"
        sp.write_text(svg_text, encoding="utf-8")
        subprocess.run(
            ["rsvg-convert", "-w", str(w), "-h", str(h), "-o", str(pp), str(sp)],
            check=True,
        )
        return read_png_alpha(pp, w, h)


def format_map(sym: str, alpha: bytes, w: int, h: int) -> str:
    lines = [f"static const uint8_t {sym}_map[{w * h}] = {{"]
    for i in range(0, len(alpha), 16):
        chunk = ", ".join(f"0x{b:02x}" for b in alpha[i : i + 16])
        lines.append(f"    {chunk},")
    lines.append("};\n")
    return "\n".join(lines)


def format_dsc(sym: str, w: int, h: int) -> str:
    return (
        f"const lv_image_dsc_t {sym} = {{\n"
        f"    .header = {{ .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_A8, .flags = 0, "
        f".w = {w}, .h = {h}, .stride = {w} }},\n"
        f"    .data_size = {w * h},\n"
        f"    .data = {sym}_map,\n"
        f"}};\n"
    )


def main() -> None:
    SVG_DIR.mkdir(parents=True, exist_ok=True)
    h_decls: list[str] = []
    c_arrays: list[str] = []
    c_descs: list[str] = []

    for name, svg in ICONS:
        (SVG_DIR / f"{name}.svg").write_text(svg, encoding="utf-8")
        for tag, sz in (("sm", SM_SIZE), ("lg", LG_SIZE)):
            sym = f"g3k_wx_icon_{name}_{tag}"
            alpha = rasterize_svg(svg, sz, sz)
            h_decls.append(f"extern const lv_image_dsc_t {sym};")
            c_arrays.append(format_map(sym, alpha, sz, sz))
            c_descs.append(format_dsc(sym, sz, sz))

    OUT_H.write_text(
        "#pragma once\n\n"
        '#include "lvgl.h"\n'
        "#include <stdbool.h>\n\n"
        "#ifdef __cplusplus\n"
        'extern "C" {\n'
        "#endif\n\n"
        + "\n".join(h_decls)
        + "\n\nconst lv_image_dsc_t *g3k_wx_icon_for_wmo(int wmo_code, bool night, bool large);\n"
        + "\n#ifdef __cplusplus\n"
        "}\n"
        "#endif\n",
        encoding="utf-8",
    )

    helper = """
const lv_image_dsc_t *g3k_wx_icon_for_wmo(int wmo_code, bool night, bool large)
{
    if (wmo_code == 0) {
        if (night) return large ? &g3k_wx_icon_moon_lg : &g3k_wx_icon_moon_sm;
        return large ? &g3k_wx_icon_sun_lg : &g3k_wx_icon_sun_sm;
    }
    if (wmo_code == 1 || wmo_code == 2) {
        if (night) return large ? &g3k_wx_icon_partly_cloudy_night_lg : &g3k_wx_icon_partly_cloudy_night_sm;
        return large ? &g3k_wx_icon_partly_cloudy_lg : &g3k_wx_icon_partly_cloudy_sm;
    }
    if (wmo_code == 3) {
        return large ? &g3k_wx_icon_cloud_lg : &g3k_wx_icon_cloud_sm;
    }
    if (wmo_code == 45 || wmo_code == 48) {
        return large ? &g3k_wx_icon_fog_lg : &g3k_wx_icon_fog_sm;
    }
    if (wmo_code >= 51 && wmo_code <= 57) {
        return large ? &g3k_wx_icon_drizzle_lg : &g3k_wx_icon_drizzle_sm;
    }
    if ((wmo_code >= 61 && wmo_code <= 67) || (wmo_code >= 80 && wmo_code <= 82)) {
        return large ? &g3k_wx_icon_rain_lg : &g3k_wx_icon_rain_sm;
    }
    if ((wmo_code >= 71 && wmo_code <= 77) || (wmo_code >= 85 && wmo_code <= 86)) {
        return large ? &g3k_wx_icon_snow_lg : &g3k_wx_icon_snow_sm;
    }
    if (wmo_code >= 95) {
        return large ? &g3k_wx_icon_storm_lg : &g3k_wx_icon_storm_sm;
    }
    return large ? &g3k_wx_icon_cloud_lg : &g3k_wx_icon_cloud_sm;
}
"""

    OUT_C.write_text(
        "// Auto-generated SVG weather icons by tools/gen_weather_icons.py\n"
        '#include "ui/ui_weather_icons.h"\n\n'
        + "\n".join(c_arrays)
        + "\n"
        + "\n".join(c_descs)
        + helper,
        encoding="utf-8",
    )
    print(f"Generated {len(ICONS)} SVG weather icons ({SM_SIZE}px + {LG_SIZE}px) -> {OUT_C}")


if __name__ == "__main__":
    main()
