#!/usr/bin/env python3
"""Rasterize V2 Apple/iOS-style bold solid status icons + 12-frame iOS 5 spinner into LVGL 9 A8 bitmaps.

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
OUT_H = ROOT / "main" / "ui" / "ui_status_icons.h"
OUT_C = ROOT / "main" / "ui" / "ui_status_icons.c"

SPIN_SIZE = 24
SPIN_FRAMES = 12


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


def make_bat_svg(fill_ratio: float, charging: bool) -> str:
    """36x20 iOS-style proportional solid battery with optional crisp cutout lightning bolt."""
    w, h = 36, 20
    inner_max = 26.0
    fill_w = max(3.0, round(inner_max * fill_ratio, 1))
    bolt_path = "M17.4 2.8 L11.8 10.6 H16.1 L14.6 17.2 L20.4 9.4 H16.0 Z"

    if charging:
        # Punch a clean halo around the bolt out of the fill+shell, then draw crisp solid bolt inside
        return f'''<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}">
          <defs>
            <mask id="bcut">
              <rect width="{w}" height="{h}" fill="#FFFFFF"/>
              <path d="{bolt_path}" fill="#000000" stroke="#000000" stroke-width="2.2" stroke-linejoin="round"/>
            </mask>
          </defs>
          <g mask="url(#bcut)">
            <rect x="1.1" y="2.1" width="30.2" height="15.8" rx="3.2" fill="none" stroke="#FFFFFF" stroke-width="1.9"/>
            <rect x="32.4" y="6.6" width="2.6" height="6.8" rx="1.2" fill="#FFFFFF"/>
            <rect x="3.2" y="4.2" width="{fill_w}" height="11.6" rx="1.5" fill="#FFFFFF"/>
          </g>
          <path d="{bolt_path}" fill="#FFFFFF"/>
        </svg>'''

    return f'''<svg xmlns="http://www.w3.org/2000/svg" width="{w}" height="{h}" viewBox="0 0 {w} {h}">
      <rect x="1.1" y="2.1" width="30.2" height="15.8" rx="3.2" fill="none" stroke="#FFFFFF" stroke-width="1.9"/>
      <rect x="32.4" y="6.6" width="2.6" height="6.8" rx="1.2" fill="#FFFFFF"/>
      <rect x="3.2" y="4.2" width="{fill_w}" height="11.6" rx="1.5" fill="#FFFFFF"/>
    </svg>'''


def make_ios5_spinner_svg(frame: int) -> str:
    """Classic iOS 5 UIActivityIndicatorView: 12 radial rounded spokes with fading trail."""
    opacities = [1.00, 0.88, 0.76, 0.64, 0.52, 0.42, 0.34, 0.27, 0.21, 0.16, 0.12, 0.09]
    cx, cy = 12.0, 12.0
    r0, r1 = 4.6, 9.8
    lines = []
    for i in range(SPIN_FRAMES):
        age = (frame - i) % SPIN_FRAMES
        opa = opacities[age]
        ang = math.radians(i * 30.0 - 90.0)
        x1 = cx + r0 * math.cos(ang)
        y1 = cy + r0 * math.sin(ang)
        x2 = cx + r1 * math.cos(ang)
        y2 = cy + r1 * math.sin(ang)
        lines.append(
            f'<line x1="{x1:.2f}" y1="{y1:.2f}" x2="{x2:.2f}" y2="{y2:.2f}" '
            f'stroke="#FFFFFF" stroke-width="2.2" stroke-linecap="round" stroke-opacity="{opa:.2f}"/>'
        )
    return (
        '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">'
        + "".join(lines)
        + "</svg>"
    )


def make_ime_badge_alpha(ch: str, w: int = 26, h: int = 24, font_size: int = 17) -> bytes:
    """Render a solid inverted w x h badge with the glyph mathematically centered by inked bbox."""
    cw = ch_sz = 64
    svg = (
        f'<svg xmlns="http://www.w3.org/2000/svg" width="{cw}" height="{ch_sz}" viewBox="0 0 {cw} {ch_sz}">'
        f'<text x="32" y="42" text-anchor="middle" '
        f'font-family="PingFang SC, Hiragino Sans GB, Helvetica Neue, sans-serif" '
        f'font-size="{font_size}" font-weight="600" fill="#FFFFFF">{ch}</text>'
        f'</svg>'
    )
    glyph = rasterize_svg(svg, cw, ch_sz)

    # Measure exact inked bounding box (alpha >= 24)
    min_x, min_y, max_x, max_y = cw, ch_sz, -1, -1
    for y in range(ch_sz):
        row_off = y * cw
        for x in range(cw):
            if glyph[row_off + x] >= 24:
                if x < min_x: min_x = x
                if x > max_x: max_x = x
                if y < min_y: min_y = y
                if y > max_y: max_y = y

    gw = max_x - min_x + 1
    gh = max_y - min_y + 1
    # Exact centered origin inside w x h
    dst_x = (w - gw) // 2
    dst_y = (h - gh) // 2

    badge = bytearray([0xFF] * (w * h))
    # Punch glyph out of the solid rectangle using full anti-aliased glyph alpha
    for y in range(h):
        sy = min_y + (y - dst_y)
        if sy < 0 or sy >= ch_sz:
            continue
        for x in range(w):
            sx = min_x + (x - dst_x)
            if sx < 0 or sx >= cw:
                continue
            ga = glyph[sy * cw + sx]
            if ga > 0:
                badge[y * w + x] = max(0, 255 - ga)

    ml, mr = dst_x, w - (dst_x + gw)
    mt, mb = dst_y, h - (dst_y + gh)
    print(f"  IME '{ch}': glyph={gw}x{gh} in {w}x{h} -> margins L={ml} R={mr} T={mt} B={mb}")
    return bytes(badge)


# V2 Solid Apple / modern iOS icon set (24-26px square + 36x20 proportional battery)
ICONS = [
    # Solid Apple/SF Cloud (26x26)
    ("cloud", 26, 26,
     '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">'
     '<path fill="#FFFFFF" d="M17.5 19H7a5 5 0 0 1-.58-9.97A7 7 0 0 1 19.6 9.5a4.5 4.5 0 0 1-2.1 9.5Z"/>'
     '</svg>'),

    # Solid Cloud with punched-out X (26x26)
    ("cloud_x", 26, 26,
     '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">'
     '<defs><mask id="cx"><rect width="24" height="24" fill="#FFFFFF"/>'
     '<path d="m9.5 11.2 5 5m0-5-5 5" stroke="#000000" stroke-width="2.7" stroke-linecap="round"/>'
     '</mask></defs>'
     '<path mask="url(#cx)" fill="#FFFFFF" d="M17.5 19H7a5 5 0 0 1-.58-9.97A7 7 0 0 1 19.6 9.5a4.5 4.5 0 0 1-2.1 9.5Z"/>'
     '</svg>'),

    # Modern iOS 3-level Wi-Fi (2 bold arcs + 1 solid dot = 3 clean tiers, 26x26)
    ("wifi", 26, 26,
     '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">'
     '<path fill="none" stroke="#FFFFFF" stroke-width="2.9" stroke-linecap="round" d="M2.6 9.6a13.6 13.6 0 0 1 18.8 0"/>'
     '<path fill="none" stroke="#FFFFFF" stroke-width="2.9" stroke-linecap="round" d="M6.6 14.0a7.8 7.8 0 0 1 10.8 0"/>'
     '<circle cx="12" cy="18.8" r="2.2" fill="#FFFFFF"/>'
     '</svg>'),

    # Modern iOS 3-level Wi-Fi Off (diagonal slash cleanly masked, 26x26)
    ("wifi_off", 26, 26,
     '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">'
     '<defs><mask id="wo"><rect width="24" height="24" fill="#FFFFFF"/>'
     '<line x1="3" y1="3" x2="21" y2="21" stroke="#000000" stroke-width="4.4" stroke-linecap="round"/>'
     '</mask></defs>'
     '<g mask="url(#wo)">'
     '<path fill="none" stroke="#FFFFFF" stroke-width="2.9" stroke-linecap="round" d="M2.6 9.6a13.6 13.6 0 0 1 18.8 0"/>'
     '<path fill="none" stroke="#FFFFFF" stroke-width="2.9" stroke-linecap="round" d="M6.6 14.0a7.8 7.8 0 0 1 10.8 0"/>'
     '<circle cx="12" cy="18.8" r="2.2" fill="#FFFFFF"/>'
     '</g>'
     '<line x1="3.2" y1="3.2" x2="20.8" y2="20.8" stroke="#FFFFFF" stroke-width="2.5" stroke-linecap="round"/>'
     '</svg>'),

    # USB Network / iPhone Tethering (andrsrxn:phone-keyboard, 26x26 matching Wi-Fi)
    ("usb_net", 26, 26,
     '<svg xmlns="http://www.w3.org/2000/svg" width="26" height="26" viewBox="0 0 24 24">'
     '<g fill="none">'
     '<path fill="#FFFFFF" opacity="0.25" d="M10.77 14.2L9.7 13.15c-.77-.78-1.16-1.16-1.3-1.64a2 2 0 0 1-.1-.68'
     'c.03-.5.3-.97.86-1.91c.43-.72.65-1.09.7-1.48a2 2 0 0 0 0-.55c-.05-.4-.26-.76-.68-1.48L7.8 3.03'
     'c-.47-.8-.7-1.21-1.1-1.32c-.4-.1-.8.12-1.61.58l-1.13.64c-.46.26-.69.39-.93.68s-.3.48-.4.83'
     'C2 6.4 1.42 11.13 7.09 16.8s10.39 5.1 12.37 4.48c.35-.11.53-.17.83-.41s.43-.47.69-.94l.63-1.13'
     'c.46-.8.68-1.21.58-1.6s-.51-.64-1.32-1.1l-2.38-1.4c-.72-.41-1.08-.62-1.47-.68a2 2 0 0 0-.58 0'
     'c-.39.07-.75.28-1.46.7c-.93.56-1.4.84-1.88.87a2 2 0 0 1-.72-.1c-.47-.14-.85-.52-1.61-1.28"/>'
     '<path stroke="#FFFFFF" stroke-linecap="round" stroke-linejoin="round" stroke-width="1.8" '
     'd="m10.02 13.46l.43.43c.54.54.8.8 1.1.99a3 3 0 0 0 2.5.3c.33-.1.66-.3 1.32-.68c.33-.2.5-.3.67-.37'
     'a2 2 0 0 1 1.37 0c.18.05.35.15.69.35l1.53.9c1.16.67 1.75 1 2.01 1.53a2 2 0 0 1 .22.8'
     'c.04.59-.3 1.17-.95 2.35c-.18.31-.27.47-.46.66a2 2 0 0 1-.86.51c-1.88.64-6.7 1.38-12.5-4.43'
     'S2.03 6.18 2.67 4.3c.08-.22.11-.32.26-.54c.05-.08.19-.24.25-.31c.2-.19.35-.27.66-.45'
     'C5 2.34 5.6 2 6.18 2.04a2 2 0 0 1 .81.22c.52.27.86.85 1.53 2.01L9.4 5.8c.2.34.3.52.37.7'
     'a2 2 0 0 1 0 1.34c-.07.17-.17.35-.38.7c-.4.66-.6 1-.7 1.33a3 3 0 0 0 .32 2.47c.18.3.46.57 1 1.13"/>'
     '<path fill="#FFFFFF" stroke="#FFFFFF" stroke-linecap="round" stroke-linejoin="round" stroke-width="1.5" '
     'd="M16.69 7.9a.65.65 0 1 1-1.3 0a.65.65 0 0 1 1.3 0m4.91 0a.65.65 0 1 1-1.3 0a.65.65 0 0 1 1.3 0'
     'm-4.91-4.95a.65.65 0 1 1-1.3 0a.65.65 0 0 1 1.3 0m4.91 0a.65.65 0 1 1-1.3 0a.65.65 0 0 1 1.3 0"/>'
     '</g></svg>'),

    # Bold crisp Bluetooth (24x24)
    ("bluetooth", 24, 24,
     '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">'
     '<path fill="none" stroke="#FFFFFF" stroke-width="2.5" stroke-linecap="round" stroke-linejoin="round" '
     'd="m7 7 10 10-5 5V2l5 5L7 17"/>'
     '</svg>'),

    # Solid SF-style USB Peripherals (26x26)
    ("keyboard", 26, 26,
     '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">'
     '<defs><mask id="kb"><rect width="24" height="24" fill="#FFFFFF"/>'
     '<rect x="5" y="8.2" width="2.2" height="2.2" rx="0.5" fill="#000000"/>'
     '<rect x="8.8" y="8.2" width="2.2" height="2.2" rx="0.5" fill="#000000"/>'
     '<rect x="12.6" y="8.2" width="2.2" height="2.2" rx="0.5" fill="#000000"/>'
     '<rect x="16.4" y="8.2" width="2.2" height="2.2" rx="0.5" fill="#000000"/>'
     '<rect x="7" y="13.2" width="10" height="2.2" rx="0.6" fill="#000000"/>'
     '</mask></defs>'
     '<rect mask="url(#kb)" x="2" y="5" width="20" height="14" rx="2.5" fill="#FFFFFF"/>'
     '</svg>'),

    ("scanner", 26, 26,
     '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">'
     '<path fill="none" stroke="#FFFFFF" stroke-width="2.4" stroke-linecap="round" '
     'd="M3 7V5a2 2 0 0 1 2-2h2M17 3h2a2 2 0 0 1 2 2v2M21 17v2a2 2 0 0 1-2 2h-2M7 21H5a2 2 0 0 1-2-2v-2"/>'
     '<rect x="7" y="7" width="2.2" height="10" rx="0.6" fill="#FFFFFF"/>'
     '<rect x="11" y="7" width="1.6" height="10" rx="0.5" fill="#FFFFFF"/>'
     '<rect x="14.5" y="7" width="2.5" height="10" rx="0.6" fill="#FFFFFF"/>'
     '</svg>'),

    ("mouse", 26, 26,
     '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">'
     '<defs><mask id="ms"><rect width="24" height="24" fill="#FFFFFF"/>'
     '<rect x="11" y="5.5" width="2" height="5" rx="1" fill="#000000"/>'
     '</mask></defs>'
     '<rect mask="url(#ms)" x="5.5" y="2.5" width="13" height="19" rx="6.5" fill="#FFFFFF"/>'
     '</svg>'),

    ("gamepad", 26, 26,
     '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">'
     '<defs><mask id="gp"><rect width="24" height="24" fill="#FFFFFF"/>'
     '<path d="M6.5 11.5h4M8.5 9.5v4" stroke="#000000" stroke-width="2" stroke-linecap="round"/>'
     '<circle cx="15.2" cy="10.2" r="1.2" fill="#000000"/>'
     '<circle cx="17.4" cy="12.4" r="1.2" fill="#000000"/>'
     '</mask></defs>'
     '<path mask="url(#gp)" fill="#FFFFFF" d="M6.5 6h11a4.5 4.5 0 0 1 4.4 5.4l-.8 4.2A3 3 0 0 1 18.2 18c-1.1 0-2-.6-2.5-1.5l-.7-1.2h-6l-.7 1.2A2.8 2.8 0 0 1 5.8 18a3 3 0 0 1-2.9-2.4l-.8-4.2A4.5 4.5 0 0 1 6.5 6Z"/>'
     '</svg>'),

    ("usb_plug", 26, 26,
     '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">'
     '<g fill="none" stroke="#FFFFFF" stroke-width="2.3" stroke-linecap="round" stroke-linejoin="round">'
     '<path d="M12 20V5"/><path d="m9 8 3-3 3 3"/>'
     '<path d="M12 16l-5-3v-2"/><path d="M12 14l5-3V9"/>'
     '</g>'
     '<circle cx="12" cy="20" r="2.2" fill="#FFFFFF"/>'
     '<circle cx="7" cy="10" r="1.8" fill="#FFFFFF"/>'
     '<rect x="15.4" y="7.4" width="3.2" height="3.2" rx="0.5" fill="#FFFFFF"/>'
     '</svg>'),

    # Solid USB Power Plug (when running on USB without battery, 24x24)
    ("plug", 24, 24,
     '<svg xmlns="http://www.w3.org/2000/svg" width="24" height="24" viewBox="0 0 24 24">'
     '<path fill="none" stroke="#FFFFFF" stroke-width="2.4" stroke-linecap="round" d="M9 3v5M15 3v5M12 16v5"/>'
     '<path fill="#FFFFFF" d="M6 8h12v4a6 6 0 0 1-12 0V8Z"/>'
     '</svg>'),

    # 36x20 iOS proportional battery states (solid fill + crisp cutout charging bolt)
    ("bat_low",      36, 20, make_bat_svg(0.18, False)),
    ("bat_25",       36, 20, make_bat_svg(0.32, False)),
    ("bat_50",       36, 20, make_bat_svg(0.55, False)),
    ("bat_75",       36, 20, make_bat_svg(0.78, False)),
    ("bat_100",      36, 20, make_bat_svg(1.00, False)),
    ("bat_chg_low",  36, 20, make_bat_svg(0.35, True)),
    ("bat_chg_mid",  36, 20, make_bat_svg(0.68, True)),
    ("bat_chg_full", 36, 20, make_bat_svg(1.00, True)),

    # Minimalist SD Card + '?' icon (144x176, shown centered when SD card is missing/abnormal)
    ("sd_missing", 144, 176,
     '<svg xmlns="http://www.w3.org/2000/svg" width="144" height="176" viewBox="0 0 144 176">'
     '<path fill="none" stroke="#FFFFFF" stroke-width="6.5" stroke-linecap="round" stroke-linejoin="round" '
     'd="M28 14 H88 Q92 14 95 17 L123 45 Q126 48 126 52 V152 Q126 162 116 162 H28 Q18 162 18 152 V24 Q18 14 28 14 Z"/>'
     '<rect x="35" y="29" width="7" height="22" rx="3.5" fill="#FFFFFF"/>'
     '<rect x="51" y="29" width="7" height="22" rx="3.5" fill="#FFFFFF"/>'
     '<rect x="67" y="29" width="7" height="22" rx="3.5" fill="#FFFFFF"/>'
     '<path fill="none" stroke="#FFFFFF" stroke-width="8.5" stroke-linecap="round" stroke-linejoin="round" '
     'd="M55 86 C55 75.5 62.5 69 72 69 C81.5 69 89 75.2 89 84.5 C89 92.5 83.5 96.5 76.5 100.5 C73.5 102.3 72 104.5 72 108.5 V114"/>'
     '<circle cx="72" cy="133" r="5.5" fill="#FFFFFF"/>'
     '</svg>'),
]


def format_map(sym: str, alpha: bytes, w: int, h: int) -> str:
    rows = []
    for y in range(h):
        chunk = alpha[y * w : (y + 1) * w]
        rows.append("    " + ", ".join(f"0x{b:02X}" for b in chunk) + ",")
    return f"static const uint8_t {sym}_map[{w * h}] = {{\n" + "\n".join(rows) + "\n};\n"


def format_dsc(sym: str, w: int, h: int) -> str:
    return (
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


def main():
    h_decls = []
    c_arrays = []
    c_descs = []

    for name, w, h, svg in ICONS:
        alpha = rasterize_svg(svg, w, h)
        sym = f"g3k_st_icon_{name}"
        h_decls.append(f"extern const lv_image_dsc_t {sym};")
        c_arrays.append(format_map(sym, alpha, w, h))
        c_descs.append(format_dsc(sym, w, h))

    # Pixel-centered 26x24 solid inverted IME badges (A / 拼 / 五)
    for name, ch, fsz in [("ime_en", "A", 21), ("ime_py", "拼", 17), ("ime_wb", "五", 17)]:
        alpha = make_ime_badge_alpha(ch, 26, 24, fsz)
        sym = f"g3k_st_icon_{name}"
        h_decls.append(f"extern const lv_image_dsc_t {sym};")
        c_arrays.append(format_map(sym, alpha, 26, 24))
        c_descs.append(format_dsc(sym, 26, 24))

    # iOS 5 12-frame radial activity spinner (24x24)
    h_decls.append(f"#define G3K_IOS_SPIN_FRAMES {SPIN_FRAMES}")
    h_decls.append(f"extern const lv_image_dsc_t g3k_st_icon_ios_spin[{SPIN_FRAMES}];")

    spin_inits = []
    for fidx in range(SPIN_FRAMES):
        alpha = rasterize_svg(make_ios5_spinner_svg(fidx), SPIN_SIZE, SPIN_SIZE)
        msym = f"g3k_st_icon_ios_spin_{fidx}"
        c_arrays.append(format_map(msym, alpha, SPIN_SIZE, SPIN_SIZE))
        spin_inits.append(
            f"    {{\n"
            f"        .header = {{ .magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_A8, .flags = 0, "
            f".w = {SPIN_SIZE}, .h = {SPIN_SIZE}, .stride = {SPIN_SIZE} }},\n"
            f"        .data_size = {SPIN_SIZE * SPIN_SIZE},\n"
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
        "// Auto-generated V2 Apple/iOS bold status icons + iOS 5 spinner by tools/gen_status_icons.py\n"
        "#include \"ui/ui_status_icons.h\"\n\n"
        + "\n".join(c_arrays)
        + "\n"
        + "\n".join(c_descs),
        encoding="utf-8",
    )
    print(f"Generated {len(ICONS)} V2 solid icons + {SPIN_FRAMES}-frame iOS 5 spinner -> {OUT_C}")


if __name__ == "__main__":
    main()
