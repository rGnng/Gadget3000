#!/usr/bin/env python3
"""Rasterize unified Lucide (Iconify lucide:*) uniform-stroke SVGs into LVGL 9 A8 bitmaps.

Inputs:
  assets/icons/status/lucide_*.svg  (24x24 Lucide icons, uniform stroke-width=2)

Outputs:
  main/ui/ui_status_icons.h
  main/ui/ui_status_icons.c
"""
import subprocess
import tempfile
from pathlib import Path
from PIL import Image

ROOT = Path(__file__).resolve().parents[1]
SVG_DIR = ROOT / "assets" / "icons" / "status"
OUT_H = ROOT / "main" / "ui" / "ui_status_icons.h"
OUT_C = ROOT / "main" / "ui" / "ui_status_icons.c"

# Uniform 20x20 optical size across the entire top-right status cluster
ICON_SIZE = 20

ICONS = [
    ("cloud_up",     "lucide_cloud-upload.svg"),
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


def rasterize_alpha(svg_path: Path, size: int) -> bytes:
    svg_text = svg_path.read_text(encoding="utf-8")
    white_svg = svg_text.replace("currentColor", "#FFFFFF")
    with tempfile.TemporaryDirectory() as td:
        sp = Path(td) / "in.svg"
        pp = Path(td) / "out.png"
        sp.write_text(white_svg, encoding="utf-8")
        subprocess.run(
            ["rsvg-convert", "-w", str(size), "-h", str(size), "-o", str(pp), str(sp)],
            check=True,
        )
        im = Image.open(pp).convert("RGBA")
        assert im.size == (size, size), f"Expected {(size, size)}, got {im.size}"
        return bytes(im.getchannel("A").getdata())


def main():
    h_decls = []
    c_arrays = []
    c_descs = []

    for name, fname in ICONS:
        svg_path = SVG_DIR / fname
        alpha = rasterize_alpha(svg_path, ICON_SIZE)
        sym = f"g3k_st_icon_{name}"
        h_decls.append(f"extern const lv_image_dsc_t {sym};")

        rows = []
        for y in range(ICON_SIZE):
            chunk = alpha[y * ICON_SIZE : (y + 1) * ICON_SIZE]
            rows.append("    " + ", ".join(f"0x{b:02X}" for b in chunk) + ",")
        c_arrays.append(
            f"static const uint8_t {sym}_map[{ICON_SIZE * ICON_SIZE}] = {{\n"
            + "\n".join(rows)
            + "\n};\n"
        )
        c_descs.append(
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
        "// Auto-generated from assets/icons/status/lucide_*.svg (Lucide Icons) by tools/gen_status_icons.py\n"
        "#include \"ui/ui_status_icons.h\"\n\n"
        + "\n".join(c_arrays)
        + "\n"
        + "\n".join(c_descs),
        encoding="utf-8",
    )
    print(f"Generated {len(ICONS)} Lucide status icons ({ICON_SIZE}x{ICON_SIZE}) -> {OUT_C}")


if __name__ == "__main__":
    main()
