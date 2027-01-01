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


def pad_circle_frame(cx: float, cy: float = 11.0, r: float = 9.5) -> str:
    """Circular console gamepad face button outline."""
    return (
        f'  <circle cx="{cx:.2f}" cy="{cy:.2f}" r="{r:.2f}" '
        f'fill="none" stroke="currentColor" stroke-width="1.45"/>\n'
    )


def pad_bumper_frame(x: int, w: int, h: int = 22) -> str:
    """Shoulder bumper rounded-top badge outline (L / R / L2 / R2)."""
    return (
        f'  <rect x="{x + 0.8:.2f}" y="2.2" width="{w - 1.6:.2f}" height="{h - 4.4:.2f}" '
        f'rx="5.5" ry="5.5" fill="none" stroke="currentColor" stroke-width="1.4"/>\n'
    )


def pad_pill_frame(x: int, w: int, h: int = 22) -> str:
    """Capsule pill outline for START / SELECT."""
    return (
        f'  <rect x="{x + 0.8:.2f}" y="2.6" width="{w - 1.6:.2f}" height="{h - 5.2:.2f}" '
        f'rx="8.4" ry="8.4" fill="none" stroke="currentColor" stroke-width="1.35"/>\n'
    )


def dpad_base() -> str:
    """Crisp 22x22 D-pad cross outline."""
    return (
        '  <path d="M8 2 H14 V8 H20 V14 H14 V20 H8 V14 H2 V8 H8 Z" '
        'fill="none" stroke="currentColor" stroke-width="1.35" stroke-linejoin="miter"/>\n'
    )


def remote_ring_base() -> str:
    """Crisp 22x22 circular remote navigation ring with subtle OK center."""
    return (
        '  <circle cx="11" cy="11" r="9.6" fill="none" stroke="currentColor" stroke-width="1.35"/>\n'
        '  <circle cx="11" cy="11" r="2.2" fill="none" stroke="currentColor" stroke-width="1.15" opacity="0.55"/>\n'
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
    (
        "num_1_4", 36, 22,
        keycap_frame(0, 36) +
        # Geometric 1 - 4 (matching 1-9 36x22)
        '  <path d="M7 7.5 L9 6 V14 M7 14 H11" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square"/>\n'
        '  <path d="M15.5 10 H20.5" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square"/>\n'
        '  <path d="M29 14 V6 L24.5 11.5 H30.5" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "num_0_9", 36, 22,
        keycap_frame(0, 36) +
        # Geometric 0 - 9 (matching 1-9 36x22)
        '  <rect x="6.2" y="6" width="5.0" height="8" fill="none" '
        'stroke="currentColor" stroke-width="1.4"/>\n'
        '  <path d="M15.5 10 H20.5" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square"/>\n'
        '  <path d="M29.5 10 H24.5 V6 H29.5 V14 H24.5" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square"/>\n'
    ),
    (
        "zero", 22, 22,
        keycap_frame(0, 22) +
        # Geometric 0 (22x22)
        '  <rect x="8.2" y="6" width="5.6" height="8" fill="none" '
        'stroke="currentColor" stroke-width="1.55"/>\n'
    ),
    (
        "a", 22, 22,
        keycap_frame(0, 22) +
        # Geometric A (22x22)
        '  <path d="M7.5 14 L11 6 L14.5 14 M8.6 11.4 H13.4" '
        'stroke="currentColor" stroke-width="1.55" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "e", 22, 22,
        keycap_frame(0, 22) +
        # Geometric E (22x22)
        '  <path d="M14.5 6 H8 V14 H14.5 M8 10 H13.5" '
        'stroke="currentColor" stroke-width="1.6" stroke-linecap="square"/>\n'
    ),
    (
        "l", 22, 22,
        keycap_frame(0, 22) +
        # Geometric L (22x22)
        '  <path d="M8.5 6 V14 H14.5" '
        'stroke="currentColor" stroke-width="1.6" stroke-linecap="square"/>\n'
    ),
    (
        "w", 22, 22,
        keycap_frame(0, 22) +
        # Geometric W (22x22)
        '  <path d="M6.2 6 L8.2 14 L11 8.5 L13.8 14 L15.8 6" '
        'stroke="currentColor" stroke-width="1.45" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "bksp", 32, 22,
        keycap_frame(0, 32) +
        # Crisp geometric Backspace arrow + X glyph
        '  <path d="M12 6 H24 V14 H12 L8 10 Z M15.5 8 L20.5 12 M20.5 8 L15.5 12" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "type", 36, 22,
        keycap_frame(0, 36) +
        # Geometric A - Z (36x22)
        '  <path d="M6 14 L8.5 6 L11 14 M6.8 11.6 H10.2" '
        'stroke="currentColor" stroke-width="1.35" stroke-linecap="square" stroke-linejoin="miter"/>\n'
        '  <path d="M15.5 10 H20.5" '
        'stroke="currentColor" stroke-width="1.35" stroke-linecap="square"/>\n'
        '  <path d="M24.5 6 H30 L24.5 14 H30" '
        'stroke="currentColor" stroke-width="1.35" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "shift_up_down", 64, 22,
        keycap_frame(0, 20) + keycap_frame(22, 20) + keycap_frame(44, 20) +
        # Shift up-hollow arrow in left keycap (center x=10)
        '  <path d="M10 5.5 L5.8 10.2 H8.3 V14.2 H11.7 V10.2 H14.2 Z" '
        'stroke="currentColor" stroke-width="1.35" stroke-linejoin="miter"/>\n'
        # Up arrow in middle keycap (center x=32)
        '  <path d="M32 14.5 V5.5 M28.5 9 L32 5.5 L35.5 9" '
        'stroke="currentColor" stroke-width="1.5" stroke-linecap="square" stroke-linejoin="miter"/>\n'
        # Down arrow in right keycap (center x=54)
        '  <path d="M54 5.5 V14.5 M50.5 11 L54 14.5 L57.5 11" '
        'stroke="currentColor" stroke-width="1.5" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    # ==================== GAMEPAD BUTTON SVG ICONS ====================
    (
        "gp_up_down", 22, 22,
        dpad_base() +
        # Highlighted Up & Down arms
        '  <rect x="9.3" y="3.3" width="3.4" height="4.8" fill="currentColor"/>\n'
        '  <rect x="9.3" y="13.9" width="3.4" height="4.8" fill="currentColor"/>\n'
        '  <circle cx="11" cy="11" r="1.2" fill="currentColor" opacity="0.45"/>\n'
    ),
    (
        "gp_left_right", 22, 22,
        dpad_base() +
        # Highlighted Left & Right arms
        '  <rect x="3.3" y="9.3" width="4.8" height="3.4" fill="currentColor"/>\n'
        '  <rect x="13.9" y="9.3" width="4.8" height="3.4" fill="currentColor"/>\n'
        '  <circle cx="11" cy="11" r="1.2" fill="currentColor" opacity="0.45"/>\n'
    ),
    (
        "gp_dpad", 22, 22,
        dpad_base() +
        # All 4 directional arms filled subtly
        '  <rect x="9.4" y="3.5" width="3.2" height="4.5" fill="currentColor"/>\n'
        '  <rect x="9.4" y="14.0" width="3.2" height="4.5" fill="currentColor"/>\n'
        '  <rect x="3.5" y="9.4" width="4.5" height="3.2" fill="currentColor"/>\n'
        '  <rect x="14.0" y="9.4" width="4.5" height="3.2" fill="currentColor"/>\n'
        '  <circle cx="11" cy="11" r="1.3" fill="currentColor" opacity="0.45"/>\n'
    ),
    (
        "gp_left", 22, 22,
        dpad_base() +
        # Highlighted Left arm only
        '  <rect x="3.3" y="9.2" width="5.0" height="3.6" fill="currentColor"/>\n'
        '  <circle cx="11" cy="11" r="1.2" fill="currentColor" opacity="0.45"/>\n'
    ),
    (
        "gp_a", 22, 22,
        pad_circle_frame(11.0) +
        # Crisp geometric A inside 22x22 circle
        '  <path d="M7.6 15.2 L11 6.8 L14.4 15.2 M8.8 12.6 H13.2" '
        'stroke="currentColor" stroke-width="1.65" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "gp_b", 22, 22,
        pad_circle_frame(11.0) +
        # Crisp geometric B inside 22x22 circle
        '  <path d="M8.3 15 V7 H12.4 C13.7 7 14.3 7.7 14.3 8.9 C14.3 10.1 13.6 10.8 12.2 10.9 H8.3 '
        'M12.5 10.9 C13.9 11 14.6 11.7 14.6 13 C14.6 14.3 13.8 15 12.4 15 H8.3" '
        'stroke="currentColor" stroke-width="1.6" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "gp_x", 22, 22,
        pad_circle_frame(11.0) +
        # Crisp geometric X inside 22x22 circle
        '  <path d="M7.8 7.2 L14.2 14.8 M14.2 7.2 L7.8 14.8" '
        'stroke="currentColor" stroke-width="1.7" stroke-linecap="square"/>\n'
    ),
    (
        "gp_y", 22, 22,
        pad_circle_frame(11.0) +
        # Crisp geometric Y inside 22x22 circle
        '  <path d="M7.6 7 L11 11.4 L14.4 7 M11 11.4 V15.2" '
        'stroke="currentColor" stroke-width="1.65" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "gp_lr", 46, 22,
        pad_bumper_frame(0, 22) + pad_bumper_frame(24, 22) +
        # L inside left bumper (center x=11)
        '  <path d="M8.5 7 V15 H14" '
        'stroke="currentColor" stroke-width="1.6" stroke-linecap="square"/>\n'
        # R inside right bumper (center x=35)
        '  <path d="M32.2 15 V7 H36.8 V11 H32.2 M35.2 11 L37.8 15" '
        'stroke="currentColor" stroke-width="1.6" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "gp_l2r2", 54, 22,
        pad_bumper_frame(0, 26) + pad_bumper_frame(28, 26) +
        # L 2 inside left bumper
        '  <path d="M5.5 7.2 V14.8 H9.5" '
        'stroke="currentColor" stroke-width="1.45" stroke-linecap="square"/>\n'
        '  <path d="M13 8.2 C13 7.2 14.2 7.2 16 7.2 C17.5 7.2 18.2 7.9 18.2 9.1 C18.2 10.6 13 13 13 14.8 H18.5" '
        'stroke="currentColor" stroke-width="1.45" stroke-linecap="square"/>\n'
        # R 2 inside right bumper
        '  <path d="M33 14.8 V7.2 H36.8 V10.8 H33 M35.5 10.8 L37.5 14.8" '
        'stroke="currentColor" stroke-width="1.45" stroke-linecap="square" stroke-linejoin="miter"/>\n'
        '  <path d="M41.2 8.2 C41.2 7.2 42.4 7.2 44.2 7.2 C45.7 7.2 46.4 7.9 46.4 9.1 C46.4 10.6 41.2 13 41.2 14.8 H46.7" '
        'stroke="currentColor" stroke-width="1.45" stroke-linecap="square"/>\n'
    ),
    (
        "gp_start", 22, 22,
        pad_circle_frame(11.0) +
        # Crisp Heart inside 22x22 circle (8BitDo right Heart / Home / Menu button)
        '  <path d="M11 16.0 L6.3 11.4 C5.2 10.3 5.2 8.4 6.4 7.3 C7.5 6.3 9.2 6.5 10.3 7.6 L11 8.3 L11.7 7.6 C12.8 6.5 14.5 6.3 15.6 7.3 C16.8 8.4 16.8 10.3 15.7 11.4 Z" '
        'fill="none" stroke="currentColor" stroke-width="1.45" stroke-linejoin="round"/>\n'
    ),
    (
        "gp_select", 52, 22,
        pad_pill_frame(0, 52) +
        # Crisp geometric S E L E C T (y=7.5..14.5)
        '  <path d="M10.8 7.5 H7.2 V11 H10.8 V14.5 H7.2" '
        'stroke="currentColor" stroke-width="1.3" stroke-linecap="square"/>\n'
        '  <path d="M17.2 7.5 H13.8 V14.5 H17.2 M13.8 11 H16.5" '
        'stroke="currentColor" stroke-width="1.3" stroke-linecap="square"/>\n'
        '  <path d="M20.2 7.5 V14.5 H23.6" '
        'stroke="currentColor" stroke-width="1.3" stroke-linecap="square"/>\n'
        '  <path d="M29.8 7.5 H26.4 V14.5 H29.8 M26.4 11 H29.1" '
        'stroke="currentColor" stroke-width="1.3" stroke-linecap="square"/>\n'
        '  <path d="M36.4 7.5 H32.8 V14.5 H36.4" '
        'stroke="currentColor" stroke-width="1.3" stroke-linecap="square"/>\n'
        '  <path d="M39.4 7.5 H44.2 M41.8 7.5 V14.5" '
        'stroke="currentColor" stroke-width="1.3" stroke-linecap="square"/>\n'
    ),
    # ==================== BLE REMOTE BUTTON SVG ICONS ====================
    (
        "rm_up_down", 22, 22,
        remote_ring_base() +
        # Filled Up & Down directional triangles on remote ring
        '  <path d="M11 3.3 L13.7 6.8 H8.3 Z" fill="currentColor"/>\n'
        '  <path d="M11 18.7 L13.7 15.2 H8.3 Z" fill="currentColor"/>\n'
    ),
    (
        "rm_left_right", 22, 22,
        remote_ring_base() +
        # Filled Left & Right directional triangles on remote ring
        '  <path d="M3.3 11 L6.8 8.3 V13.7 Z" fill="currentColor"/>\n'
        '  <path d="M18.7 11 L15.2 8.3 V13.7 Z" fill="currentColor"/>\n'
    ),
    (
        "rm_dpad", 22, 22,
        remote_ring_base() +
        # All 4 directional triangles on remote ring
        '  <path d="M11 3.3 L13.4 6.5 H8.6 Z" fill="currentColor"/>\n'
        '  <path d="M11 18.7 L13.4 15.5 H8.6 Z" fill="currentColor"/>\n'
        '  <path d="M3.3 11 L6.5 8.6 V13.4 Z" fill="currentColor"/>\n'
        '  <path d="M18.7 11 L15.5 8.6 V13.4 Z" fill="currentColor"/>\n'
    ),
    (
        "rm_left", 22, 22,
        remote_ring_base() +
        # Highlighted Left triangle on remote ring
        '  <path d="M3.2 11 L7.0 8.1 V13.9 Z" fill="currentColor"/>\n'
    ),
    (
        "rm_ok", 28, 22,
        pad_pill_frame(0, 28) +
        # Crisp geometric O K inside pill
        '  <rect x="6.6" y="7.4" width="5.2" height="7.2" rx="2.4" fill="none" stroke="currentColor" stroke-width="1.45"/>\n'
        '  <path d="M15.4 7.4 V14.6 M20.6 7.4 L15.8 11 L20.8 14.6" '
        'stroke="currentColor" stroke-width="1.45" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "rm_back", 22, 22,
        pad_circle_frame(11.0) +
        # Classic remote U-turn Back arrow inside circle
        '  <path d="M9.4 6.4 L6.4 9.0 L9.4 11.6 M6.8 9.0 H12.6 C14.6 9.0 15.6 10.2 15.6 11.9 C15.6 13.6 14.6 14.7 12.6 14.7 H8.8" '
        'fill="none" stroke="currentColor" stroke-width="1.5" stroke-linecap="square" stroke-linejoin="miter"/>\n'
    ),
    (
        "rm_back_hold", 58, 22,
        pad_circle_frame(11.0) +
        # Circular Back arrow on left (0..22)
        '  <path d="M9.4 6.4 L6.4 9.0 L9.4 11.6 M6.8 9.0 H12.6 C14.6 9.0 15.6 10.2 15.6 11.9 C15.6 13.6 14.6 14.7 12.6 14.7 H8.8" '
        'fill="none" stroke="currentColor" stroke-width="1.5" stroke-linecap="square" stroke-linejoin="miter"/>\n' +
        # Pill badge "HOLD" on right (24..58)
        pad_pill_frame(24, 34) +
        # H O L D (y=7.5..14.5)
        '  <path d="M29.2 7.5 V14.5 M33.0 7.5 V14.5 M29.2 11 H33.0" '
        'stroke="currentColor" stroke-width="1.3" stroke-linecap="square"/>\n'
        '  <rect x="35.6" y="7.5" width="4.2" height="7.0" rx="1.8" fill="none" stroke="currentColor" stroke-width="1.3"/>\n'
        '  <path d="M42.4 7.5 V14.5 H45.8" '
        'stroke="currentColor" stroke-width="1.3" stroke-linecap="square"/>\n'
        '  <path d="M48.2 7.5 V14.5 H50.8 C52.2 14.5 52.8 13.4 52.8 11 C52.8 8.6 52.2 7.5 50.8 7.5 Z" '
        'fill="none" stroke="currentColor" stroke-width="1.3" stroke-linecap="square"/>\n'
    ),
    (
        "rm_menu", 22, 22,
        pad_circle_frame(11.0) +
        # Classic remote 3-bar Menu glyph inside circle
        '  <path d="M6.8 7.6 H15.2 M6.8 11 H15.2 M6.8 14.4 H15.2" '
        'stroke="currentColor" stroke-width="1.65" stroke-linecap="square"/>\n'
    ),
    (
        "rm_ch", 38, 22,
        pad_pill_frame(0, 38) +
        # Remote CH +/- page rocker badge: C H + up/down arrows
        '  <path d="M12.2 7.5 H8.2 V14.5 H12.2" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square"/>\n'
        '  <path d="M15.6 7.5 V14.5 M20.4 7.5 V14.5 M15.6 11 H20.4" '
        'stroke="currentColor" stroke-width="1.4" stroke-linecap="square"/>\n'
        '  <path d="M27.8 6.4 L30.6 9.6 H25.0 Z" fill="currentColor"/>\n'
        '  <path d="M27.8 15.6 L30.6 12.4 H25.0 Z" fill="currentColor"/>\n'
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
        "const lv_image_dsc_t *ui_key_icon_for(const char *key);\n"
        "/* Mode-aware lookup: mode 0=keyboard, 1=gamepad, 2=BLE remote (unmapped falls back to keyboard) */\n"
        "const lv_image_dsc_t *ui_key_icon_for_mode(const char *key, int input_mode);\n\n"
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
        "    if (strcasecmp(key, \"1-4\") == 0)           return &g3k_key_icon_num_1_4;\n"
        "    if (strcasecmp(key, \"0-9\") == 0)           return &g3k_key_icon_num_0_9;\n"
        "    if (strcasecmp(key, \"0\") == 0)             return &g3k_key_icon_zero;\n"
        "    if (strcasecmp(key, \"A\") == 0)             return &g3k_key_icon_a;\n"
        "    if (strcasecmp(key, \"E\") == 0)             return &g3k_key_icon_e;\n"
        "    if (strcasecmp(key, \"L\") == 0)             return &g3k_key_icon_l;\n"
        "    if (strcasecmp(key, \"W\") == 0)             return &g3k_key_icon_w;\n"
        "    if (strcasecmp(key, \"Bksp\") == 0 || strcasecmp(key, \"Backspace\") == 0) return &g3k_key_icon_bksp;\n"
        "    if (strcasecmp(key, \"Type\") == 0 || strcasecmp(key, \"A-Z\") == 0) return &g3k_key_icon_type;\n"
        "    if (strcasecmp(key, \"Shift+Up/Dn\") == 0 || strcasecmp(key, \"Shift+Up/Down\") == 0) return &g3k_key_icon_shift_up_down;\n"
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
        "}\n\n"
        "const lv_image_dsc_t *ui_key_icon_for_mode(const char *key, int input_mode)\n"
        "{\n"
        "    if (!key) return NULL;\n"
        "    if (input_mode == 1) { /* HAL_INPUT_MODE_GAMEPAD */\n"
        "        if (strcasecmp(key, \"Up/Down\") == 0)       return &g3k_key_icon_gp_up_down;\n"
        "        if (strcasecmp(key, \"Left/Right\") == 0)    return &g3k_key_icon_gp_left_right;\n"
        "        if (strcasecmp(key, \"Arrows\") == 0)        return &g3k_key_icon_gp_dpad;\n"
        "        if (strcasecmp(key, \"Left\") == 0)          return &g3k_key_icon_gp_left;\n"
        "        if (strcasecmp(key, \"Enter\") == 0)         return &g3k_key_icon_gp_a;\n"
        "        if (strcasecmp(key, \"Esc\") == 0)           return &g3k_key_icon_gp_b;\n"
        "        if (strcasecmp(key, \"Space\") == 0 || strcasecmp(key, \"Space / Enter\") == 0) return &g3k_key_icon_gp_x;\n"
        "        if (strcasecmp(key, \"Tab\") == 0)           return &g3k_key_icon_gp_y;\n"
        "        if (strcasecmp(key, \"[/]\") == 0 || strcasecmp(key, \"[ ]\") == 0) return &g3k_key_icon_gp_lr;\n"
        "        if (strcasecmp(key, \"Ctrl+[/]\") == 0 || strcasecmp(key, \"Ctrl+[]\") == 0) return &g3k_key_icon_gp_l2r2;\n"
        "        if (strcasecmp(key, \"Alt+Z\") == 0)         return &g3k_key_icon_gp_start;\n"
        "        if (strcasecmp(key, \"Alt+Q\") == 0)         return &g3k_key_icon_gp_select;\n"
        "    } else if (input_mode == 2) { /* HAL_INPUT_MODE_REMOTE */\n"
        "        if (strcasecmp(key, \"Up/Down\") == 0)       return &g3k_key_icon_rm_up_down;\n"
        "        if (strcasecmp(key, \"Left/Right\") == 0)    return &g3k_key_icon_rm_left_right;\n"
        "        if (strcasecmp(key, \"Arrows\") == 0)        return &g3k_key_icon_rm_dpad;\n"
        "        if (strcasecmp(key, \"Left\") == 0)          return &g3k_key_icon_rm_left;\n"
        "        if (strcasecmp(key, \"Enter\") == 0)         return &g3k_key_icon_rm_ok;\n"
        "        if (strcasecmp(key, \"Esc\") == 0)           return &g3k_key_icon_rm_back;\n"
        "        if (strcasecmp(key, \"Alt+Q\") == 0)         return &g3k_key_icon_rm_back_hold;\n"
        "        if (strcasecmp(key, \"Alt+Z\") == 0)         return &g3k_key_icon_rm_menu;\n"
        "        if (strcasecmp(key, \"PgUp/PgDn\") == 0 || strcasecmp(key, \"Page\") == 0) return &g3k_key_icon_rm_ch;\n"
        "    }\n"
        "    return ui_key_icon_for(key);\n"
        "}\n",
        encoding="utf-8",
    )
    print(f"Generated {len(ICONS)} SVGs in {SVG_DIR} and LVGL A8 bitmaps in {OUT_C}")


if __name__ == "__main__":
    main()
