#!/usr/bin/env python3
"""Compile official Rime (Squirrel) Pinyin-Simp + Wubi86 YAML dicts into a compact
XIP-friendly binary lookup table, and subset NotoSansSC into a lightweight static TTF.

Outputs:
  assets/fonts/NotoSansSC-Subset.ttf
  assets/ime/ime_dict.bin

Binary format of assets/ime/ime_dict.bin (little-endian):
  Header (32 bytes):
    char     magic[4]     = "G3IM"
    uint32_t version      = 1
    uint32_t py_count     = number of Pinyin entries
    uint32_t py_idx_off   = byte offset of uint32_t py_offsets[py_count]
    uint32_t py_data_off  = byte offset of packed Pinyin records
    uint32_t wb_count     = number of Wubi86 entries
    uint32_t wb_idx_off   = byte offset of uint32_t wb_offsets[wb_count]
    uint32_t wb_data_off  = byte offset of packed Wubi86 records

  Each entry at (data_off + offsets[i]):
    uint8_t  key_len      (1..31)
    uint8_t  val_len      (1..63, UTF-8 byte length)
    char     key[key_len] (lowercase ASCII, NO null terminator)
    uint8_t  val[val_len] (UTF-8 Chinese text, NO null terminator)

  Entries in each table are strictly sorted by:
    1) key lexicographically ascending (standard byte order -> binary search!)
    2) weight descending (highest-frequency candidate first!)
"""

import os
import re
import struct
import sys
from collections import defaultdict
from pathlib import Path

from fontTools.subset import Subsetter, Options, load_font, save_font
from fontTools.varLib.instancer import instantiateVariableFont

ROOT = Path(__file__).resolve().parents[1]
RIME_PY = ROOT / "tools" / "rime" / "pinyin_simp.dict.yaml"
RIME_WB = ROOT / "tools" / "rime" / "wubi86.dict.yaml"
SRC_FONT = Path("/tmp/NotoSansSC-VF.ttf")
OUT_FONT = ROOT / "assets" / "fonts" / "NotoSansSC-Subset.ttf"
OUT_DICT = ROOT / "assets" / "ime" / "ime_dict.bin"

MAX_CJK_CHARS = 4500
MAX_PY_ENTRIES = 30000
MAX_WB_ENTRIES = 36000

# Essential Chinese punctuation & UI glyphs (incl. 拼, 五)
EXTRA_GLYPHS = (
    "拼五中英标点符号，。？！；：“”‘’（）【】《》、—…·￥～"
    "一二三四五六七八九十百千万亿零"
)


def is_cjk(ch: str) -> bool:
    cp = ord(ch)
    return (0x4E00 <= cp <= 0x9FFF) or (0x3400 <= cp <= 0x4DBF)


def parse_rime_yaml(path: Path, strip_spaces_in_key: bool):
    """Return list of (text, key, weight)."""
    entries = []
    in_body = False
    with path.open("r", encoding="utf-8") as f:
        for raw in f:
            line = raw.rstrip("\r\n")
            if not in_body:
                if line == "...":
                    in_body = True
                continue
            if not line or line.startswith("#"):
                continue
            parts = line.split("\t")
            if len(parts) < 2:
                continue
            text = parts[0].strip()
            key = parts[1].strip().lower()
            if strip_spaces_in_key:
                key = key.replace(" ", "")
            if not text or not key or not key.isalpha() or not key.isascii():
                continue
            if len(key) > 24 or len(text.encode("utf-8")) > 48:
                continue
            weight = 0
            if len(parts) >= 3 and parts[2].strip():
                try:
                    weight = int(float(parts[2].strip()))
                except ValueError:
                    weight = 0
            entries.append((text, key, weight))
    return entries


def select_charset(py_entries, wb_entries):
    """Select the top MAX_CJK_CHARS most useful Simplified Chinese characters."""
    char_score = defaultdict(int)

    # 1. Include all GB2312 Level-1 characters (3755 most common simplified chars) with a strong base boost
    for area in range(0xB0, 0xD8):
        for pos in range(0xA1, 0xFF):
            if area == 0xD7 and pos > 0xF9:
                continue
            try:
                ch = bytes([area, pos]).decode("gb2312")
                if len(ch) == 1 and is_cjk(ch):
                    char_score[ch] += 10_000_000
            except UnicodeDecodeError:
                pass

    # 2. Add frequency weights from Rime Pinyin-Simp and Wubi86 single chars
    for text, key, w in py_entries:
        if len(text) == 1 and is_cjk(text):
            char_score[text] += max(w, 1) * 5
        elif len(text) <= 4 and all(is_cjk(c) for c in text):
            for c in text:
                char_score[c] += max(w, 1)

    for text, key, w in wb_entries:
        if len(text) == 1 and is_cjk(text):
            char_score[text] += min(max(w, 1), 500_000)

    # 3. Guarantee extra UI & punctuation glyphs
    for ch in EXTRA_GLYPHS:
        char_score[ch] += 100_000_000

    # Rank and keep top MAX_CJK_CHARS
    ranked = sorted(char_score.items(), key=lambda kv: (-kv[1], ord(kv[0])))
    chosen = {ch for ch, _ in ranked[:MAX_CJK_CHARS]}
    for ch in EXTRA_GLYPHS:
        chosen.add(ch)
    return chosen


def filter_and_dedup(entries, charset, max_entries, keep_all_single_chars=True, max_per_key=18):
    """Keep entries whose characters are all in charset, deduplicate (key, text) by max weight."""
    best = {}
    for text, key, w in entries:
        if not all((c in charset) for c in text):
            continue
        k = (key, text)
        if k not in best or w > best[k]:
            best[k] = w

    singles = []
    phrases = []
    for (key, text), w in best.items():
        if len(text) == 1:
            singles.append((key, text, w))
        else:
            phrases.append((key, text, w))

    # Keep all single chars (so every char in charset can be typed!) + highest-weight phrases up to budget
    if keep_all_single_chars:
        rem = max(0, max_entries - len(singles))
        phrases.sort(key=lambda x: (-x[2], len(x[1]), x[0], x[1]))
        combined = singles + phrases[:rem]
    else:
        combined = singles + phrases
        combined.sort(key=lambda x: (-x[2], len(x[1]), x[0], x[1]))
        combined = combined[:max_entries]

    # Cap per-key candidates (preserve highest weight, single chars preferred at ties)
    by_key = defaultdict(list)
    for key, text, w in combined:
        by_key[key].append((text, w))

    final = []
    for key in sorted(by_key.keys()):
        items = by_key[key]
        items.sort(key=lambda x: (-x[1], len(x[0]), x[0]))
        for text, w in items[:max_per_key]:
            final.append((key, text, w))
    return final


def pack_table(entries):
    offsets = []
    data = bytearray()
    for key, text, _w in entries:
        kb = key.encode("ascii")
        vb = text.encode("utf-8")
        offsets.append(len(data))
        data.append(len(kb))
        data.append(len(vb))
        data.extend(kb)
        data.extend(vb)
    idx_bytes = struct.pack(f"<{len(offsets)}I", *offsets)
    return len(entries), idx_bytes, bytes(data)


def build_font(charset):
    print(f"[*] Loading {SRC_FONT} and instancing Regular (wght=400)...")
    font = load_font(str(SRC_FONT), Options())
    if "fvar" in font:
        font = instantiateVariableFont(font, {"wght": 400}, inplace=True)

    # Subset to chosen CJK + punctuation + a minimal space/ellipsis set
    unicodes = {ord(c) for c in charset}
    opts = Options()
    opts.layout_features = []  # TinyTTF doesn't use OpenType GSUB/GPOS; saves lots of space
    opts.hinting = False       # Unhinted outlines are much smaller and look clean with TinyTTF AA
    opts.desubroutinize = True
    opts.name_IDs = [1, 2, 4, 6]
    opts.drop_tables += ["DSIG", "GDEF", "GPOS", "GSUB", "kern", "hdmx", "LTSH", "VDMX", "vhea", "vmtx", "VORG"]

    subsetter = Subsetter(options=opts)
    subsetter.populate(unicodes=unicodes)
    subsetter.subset(font)

    OUT_FONT.parent.mkdir(parents=True, exist_ok=True)
    save_font(font, str(OUT_FONT), opts)
    sz = OUT_FONT.stat().st_size
    print(f"[+] Wrote {OUT_FONT} ({sz:,} bytes, {sz / 1024:.1f} KB) with {len(unicodes)} glyphs")


def main():
    print("[*] Parsing Rime dictionaries...")
    py_raw = parse_rime_yaml(RIME_PY, strip_spaces_in_key=True)
    wb_raw = parse_rime_yaml(RIME_WB, strip_spaces_in_key=False)
    print(f"    pinyin_simp raw: {len(py_raw):,} | wubi86 raw: {len(wb_raw):,}")

    charset = select_charset(py_raw, wb_raw)
    print(f"[*] Selected {len(charset):,} Simplified Chinese + punctuation glyphs")

    py_clean = filter_and_dedup(py_raw, charset, MAX_PY_ENTRIES, keep_all_single_chars=True, max_per_key=24)
    wb_clean = filter_and_dedup(wb_raw, charset, MAX_WB_ENTRIES, keep_all_single_chars=True, max_per_key=12)
    print(f"[*] Filtered -> Pinyin: {len(py_clean):,} entries | Wubi86: {len(wb_clean):,} entries")

    py_cnt, py_idx, py_data = pack_table(py_clean)
    wb_cnt, wb_idx, wb_data = pack_table(wb_clean)

    hdr_sz = 32
    py_idx_off = hdr_sz
    py_data_off = py_idx_off + len(py_idx)
    # 4-byte align wb_idx_off
    pad = (4 - (py_data_off + len(py_data)) % 4) % 4
    wb_idx_off = py_data_off + len(py_data) + pad
    wb_data_off = wb_idx_off + len(wb_idx)

    header = struct.pack(
        "<4s7I",
        b"G3IM",
        1,
        py_cnt,
        py_idx_off,
        py_data_off,
        wb_cnt,
        wb_idx_off,
        wb_data_off,
    )

    OUT_DICT.parent.mkdir(parents=True, exist_ok=True)
    with OUT_DICT.open("wb") as f:
        f.write(header)
        f.write(py_idx)
        f.write(py_data)
        if pad:
            f.write(b"\x00" * pad)
        f.write(wb_idx)
        f.write(wb_data)

    dsz = OUT_DICT.stat().st_size
    print(f"[+] Wrote {OUT_DICT} ({dsz:,} bytes, {dsz / 1024:.1f} KB)")

    # Quick sanity check
    py_map = defaultdict(list)
    for k, t, _ in py_clean:
        py_map[k].append(t)
    wb_map = defaultdict(list)
    for k, t, _ in wb_clean:
        wb_map[k].append(t)
    for probe in ("ni", "nihao", "zhongguo", "shuru", "wubi", "pinyin", "wo", "shi"):
        print(f"    PY '{probe}': {py_map.get(probe, [])[:6]}")
    for probe in ("a", "b", "k", "kh", "ggll", "gg", "wqt", "tf", "ip"):
        print(f"    WB '{probe}': {wb_map.get(probe, [])[:6]}")

    build_font(charset)


if __name__ == "__main__":
    main()
