#!/usr/bin/env python3
"""Rasterize unified Lucide (Iconify lucide:*) SVGs + iOS 5 12-spoke spinner into LVGL 9 A8 bitmaps.

Inputs:
  assets/icons/status/lucide_*.svg  (24x24 Lucide icons, uniform stroke-width=2)

Outputs:
  main/ui/ui_status_icons.h
  main/ui/ui_status_icons.c
"""
import math
import struct
import subprocess
import tempfile
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SVG_DIR = ROOT / "assets" / "icons" / "status"
OUT_H = ROOT / "main" / "ui" / "ui_status_icons.h"
OUT_C = ROOT / "main" / "ui" / "ui_status_icons.c"

# Uniform 20x20 optical size across the entire top-right status cluster
ICON_SIZE = 20
SPIN_FRAMES = 12

ICONS = [
    ("cloud",        "lucide_cloud.svg"),
    ("cloud_up",     "lucide_cloud-upload.svg"),
    ("cloud_x",      "lucide_cloud-x.svg"),
    ("sync",         "lucide_refresh-cw.svg"),
    ("warn",         "lucide_triangle-exclamation-point.svg"),
    ("keyboard",     "lucide_keyboard.svg"),
    ("scanner",      "lucide_scan-barcode.svg"),
    ("mouse",        "lucide_mouse.svg"),
    ("gamepad",      "lucide_gamepad-2.svg"),
    ("usb_plug",     "lucide_usb.svg"),
    ("bluetooth",    "lucide_bluetooth.svg"),
    ("wifi",         "lucide_wifi.svg"),
    ("wifi_off",     "lucide_wifi-off.svg"),
    ("bat_empty",    "lucide_battery-low.svg"),
    ("bat_half",     "lucide_battery-medium.svg"),
    ("bat_full",     "lucide_battery-full.svg"),
    ("bat_charging", "lucide_battery-charging.svg"),
    ("plug",         "lucide_plug.svg"),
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


def read_png_alpha(png_path: Path, expected_size: int) -> bytes:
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

    assert w == expected_size and h == expected_size, f"Expected {expected_size}x{expected_size}, got {w}x{h}"
    assert bit_depth == 8 and color_type == 6, f"Expected 8-bit RGBA PNG, got depth={bit_depth} type={color_type}"

    bpp = 4
    stride = w * bpp
    decomp = zlib.decompress(bytes(idat))
    prev = bytearray(stride)
    alpha = bytearray(w * h)

    for y in range(h):
        ftype = decomp[y * (stride + 1)]
        row = bytearray(decomp[y * (stride + 1) + 1 : (y + 1) * (stride + 1)])
        if ftype == 1:  # Sub
            for i in range(bpp, stride):
                row[i] = (row[i] + row[i - bpp]) & 0xFF
        elif ftype == 2:  # Up
            for i in range(stride):
                row[i] = (row[i] + prev[i]) & 0xFF
        elif ftype == 3:  # Average
            for i in range(stride):
                a = row[i - bpp] if i >= bpp else 0
                row[i] = (row[i] + ((a + prev[i]) >> 1)) & 0xFF
        elif ftype == 4:  # Paeth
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


def rasterize_svg_str(svg_text: str, size: int) -> bytes:
    white_svg = svg_text.replace("currentColor", "#FFFFFF")
    with tempfile.TemporaryDirectory() as td:
        sp = Path(td) / "in.svg"
        pp = Path(td) / "out.png"
        sp.write_text(white_svg, encoding="utf-8")
        subprocess.run(
            ["rsvg-convert", "-w", str(size), "-h", str(size), "-o", str(pp), str(sp)],
            check=True,
        )
        return read_png_alpha(pp, size)


def make_ios5_spinner_svg(frame: int) -> str:
    """Classic iOS 5 UIActivityIndicatorView: 12 radial rounded spokes with fading trail."""
    opacities = [1.00, 0.88, 0.76, 0.64, 0.52, 0.42, 0.34, 0.27, 0.21, 0.16, 0.12, 0.09]
    cx, cy = 12.0, 12.0
    r0, r1 = 4.6, 9.6
    lines = []
    for i in range(SPIN_FRAMES):
        # Clockwise rotation: leading spoke is at index `frame`, trailing spokes behind it
        age = (frame - i) % SPIN_FRAMES
        opa = opacities[age]
        ang = math.radians(i * 30.0 - 90.0)
        x1 = cx + r0 * math.cos(ang)
        y1 = cy + r0 * math.sin(ang)
        x2 = cx + r1 * math.cos(ang)
        y2 = cy + r1 * math.sin(ang)
        lines.append(
            f'<line x1="{x1:.2f}" y1="{y1:.2f}" x2="{x2:.2f}" y2="{y2:.2f}" '
            f'stroke="#FFFFFF" stroke-width="2.1" stroke-linecap="round" stroke-opacity="{opa:.2f}"/>'
        )
    return (
        '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">'
        + "".join(lines)
        + "</svg>"
    )


def format_map(sym: str, alpha: bytes) -> str:
    rows = []
    for y in range(ICON_SIZE):
        chunk = alpha[y * ICON_SIZE : (y + 1) * ICON_SIZE]
        rows.append("    " + ", ".join(f"0x{b:02X}" for b in chunk) + ",")
    return f"static const uint8_t {sym}_map[{ICON_SIZE * ICON_SIZE}] = {{\n" + "\n".join(rows) + "\n};\n"


def format_dsc(sym: str) -> str:
    return (
        f"const lv_image_dsc_t {sym} = {{\n"
        f"    .header = {{\n"
        f"        .magic = LV_IMAGE_HEADER_MAGIC,\n"
        f"        .cf = LV_COLOR_FORMAT_A8,\n"
        f"        .flags = 0,\n"
        f"        .w = {ICON_SIZE},\n"
        f"        .h = {ICON_SIZE},\n"
        f"        .stride = {ICON_SIZE},\n"
        f"    }},\n"
        f"    .data_size = {ICON_SIZE * ICON_SIZE},\n"
        f"    .data = {sym}_map,\n"
        f"}};\n"
    )


def main():
    h_decls = []
    c_arrays = []
    c_descs = []

    for name, fname in ICONS:
        svg_path = SVG_DIR / fname
        alpha = rasterize_svg_str(svg_path.read_text(encoding="utf-8"), ICON_SIZE)
        sym = f"g3k_st_icon_{name}"
        h_decls.append(f"extern const lv_image_dsc_t {sym};")
        c_arrays.append(format_map(sym, alpha))
        c_descs.append(format_dsc(sym))

    # iOS 5 12-frame radial activity spinner
    h_decls.append(f"#define G3K_IOS_SPIN_FRAMES {SPIN_FRAMES}")
    h_decls.append(f"extern const lv_image_dsc_t g3k_st_icon_ios_spin[{SPIN_FRAMES}];")

    spin_inits = []
    for fidx in range(SPIN_FRAMES):
        alpha = rasterize_svg_str(make_ios5_spinner_svg(fidx), ICON_SIZE)
        msym = f"g3k_st_icon_ios_spin_{fidx}"
        c_arrays.append(format_map(msym, alpha))
        spin_inits.append(
            f"    {{\n"
            f"        .header = {{ .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_A8, .flags = 0, "
            f".w = {ICON_SIZE}, .h = {ICON_SIZE}, .stride = {ICON_SIZE} }},\n"
            f"        .data_size = {ICON_SIZE * ICON_SIZE},\n"
            f"        .data = {msym}_map,\n"
            f"    }},"
        )
    c_descs.append(
        f"const lv_image_dsc_t g3k_st_icon_ios_spin[{SPIN_FRAMES}] = {{\n"
        + "\n".join(spin_inits)
        + "\n};\n"
    )

    OUT_H.write_text(
        "#pragma once\n\n"
        "#include \"lvgl.h\"\n\n"
        "#ifdef __cplusplus\n"
        "extern \"C\" {\n"
        "#endif\n\n"
        + "\n".join(h_decls)
        + "\n\n#ifdef __cplusplus\n"
        "}\n"
        "#endif\n",
        encoding="utf-8",
    )

    OUT_C.write_text(
        "// Auto-generated from assets/icons/status/lucide_*.svg + iOS 5 spinner by tools/gen_status_icons.py\n"
        "#include \"ui/ui_status_icons.h\"\n\n"
        + "\n".join(c_arrays)
        + "\n"
        + "\n".join(c_descs),
        encoding="utf-8",
    )
    print(f"Generated {len(ICONS)} Lucide icons + {SPIN_FRAMES}-frame iOS 5 spinner ({ICON_SIZE}x{ICON_SIZE}) -> {OUT_C}")


if __name__ == "__main__":
    main()
