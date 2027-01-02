#!/usr/bin/env python3
"""Convert macOS system Apple Dictionaries (*.dictionary/Contents/Resources/Body.data)
directly into compact Gadget3000 .g3kdict files for fast offline lookup on ESP32-P4.

No third-party index tools required — automatically scans installed macOS system
dictionaries (enabled in macOS Dictionary.app -> Settings):
  - /System/Library/AssetsV2/com_apple_MobileAsset_DictionaryServices_*
  - /System/Library/Dictionaries
  - /Library/Dictionaries
  - ~/Library/Dictionaries
  - Optional extra paths via --src <dir-or-.dictionary> (and build/dict_src/ if present)

Usage:
  python3 tools/convert_apple_dict.py                       # Convert all to build/dict_sd/
  python3 tools/convert_apple_dict.py /Volumes/SD/dict      # Convert directly to SD card
  python3 tools/convert_apple_dict.py --list                # List discovered dictionaries
  python3 tools/convert_apple_dict.py --only NOAD --only OCD

Output binary format (G3KDICT1, all integers little-endian):
  Header (128 bytes):
    0..7    char magic[8] = "G3KDICT1"
    8..11   uint32 version = 1
    12..15  uint32 entry_count
    16..19  uint32 block_count
    20..23  uint32 offsets_off     (uint32 entry_off[entry_count])
    24..27  uint32 index_off       (packed index records, sorted by key)
    28..31  uint32 blocks_tbl_off  (block_desc[block_count], 12 bytes each)
    32..35  uint32 blocks_data_off (zlib-compressed UTF-8 plain text blocks)
    36..51  char short_name[16]    (NUL-terminated)
    52..115 char full_name[64]     (NUL-terminated)
    116..127 uint8 reserved[12]    (byte 0 = lang_hint: 0=default, 1=ja, 2=mixed)

  Index record at index_off + entry_off[i]:
    uint32 block_idx               (bit 31 = DICT_BLK_FLAG_JA)
    uint32 text_off
    uint16 text_len
    uint8  key_len
    uint8  title_len
    bytes  key[key_len]            (normalized UTF-8 search key, sorted)
    bytes  title[title_len]        (display headword)

  Block descriptor (12 bytes):
    uint32 file_off                (absolute offset from file start)
    uint32 comp_len
    uint32 raw_len
"""
import argparse
import html
from html.parser import HTMLParser
import os
from pathlib import Path
import plistlib
import re
import struct
import sys
import time
import zlib

BLOCK_TARGET_BYTES = 24 * 1024
MAX_ENTRY_TEXT_BYTES = 8192
DICT_BLK_FLAG_JA = 0x80000000
DICT_LANG_DEFAULT = 0
DICT_LANG_JA = 1
DICT_LANG_MIXED = 2
MARK_JA = "\x0E"
MARK_ZH = "\x0F"

# Curated metadata for common macOS Apple Dictionaries:
#   CFBundleIdentifier -> (filename, short_name, full_name, index_kana_hw, emit_lang_marks, lang_hint)
DICT_META = {
    "com.apple.dictionary.zh_CN-en.OCD": (
        "01_en_zh.g3kdict", "EN-ZH", "Oxford Chinese-English", False, False, DICT_LANG_DEFAULT,
    ),
    "com.apple.dictionary.NOAD": (
        "02_noad.g3kdict", "NOAD", "New Oxford American", False, False, DICT_LANG_DEFAULT,
    ),
    "com.apple.dictionary.ODE": (
        "02_ode.g3kdict", "ODE", "Oxford Dictionary of English", False, False, DICT_LANG_DEFAULT,
    ),
    "com.apple.dictionary.zh_CN.SDCC": (
        "03_zh_sdcc.g3kdict", "现代汉语", "现代汉语规范词典", False, False, DICT_LANG_DEFAULT,
    ),
    "com.apple.dictionary.zh_CN.idioms": (
        "04_idioms.g3kdict", "成语", "汉语成语词典", False, False, DICT_LANG_DEFAULT,
    ),
    "com.apple.dictionary.OAWT": (
        "05_thes_en.g3kdict", "ThesEN", "Oxford Writer's Thesaurus", False, False, DICT_LANG_DEFAULT,
    ),
    "com.apple.dictionary.OTE": (
        "05_thes_uk.g3kdict", "ThesUK", "Oxford Thesaurus of English", False, False, DICT_LANG_DEFAULT,
    ),
    "com.apple.dictionary.zh_CN.thes": (
        "06_thes_zh.g3kdict", "同义词", "现代汉语同义词典", False, False, DICT_LANG_DEFAULT,
    ),
    "com.apple.dictionary.zhs-ja.Crown": (
        "07_zh_ja.g3kdict", "中日", "超級クラウン中日・日中辞典", True, True, DICT_LANG_MIXED,
    ),
    "com.apple.dictionary.ja-en.WISDOM": (
        "08_en_ja.g3kdict", "英日", "ウィズダム英和・和英辞典", True, True, DICT_LANG_JA,
    ),
    "com.apple.dictionary.ja.Daijisen": (
        "09_ja_daijisen.g3kdict", "大辞泉", "スーパー大辞林 / デジタル大辞泉", True, True, DICT_LANG_JA,
    ),
    "com.apple.dictionary.ja.Daijirin": (
        "09_ja_daijirin.g3kdict", "大辞林", "スーパー大辞林", True, True, DICT_LANG_JA,
    ),
}

BLOCK_TAGS = {"div", "p", "br", "li", "tr"}
BLOCK_CLASSES = {
    "gramb", "semb", "se1", "se2", "eg", "subentryblock",
    "etym", "note", "x_xd0", "x_xd1", "x_xdh", "trgg",
}

RE_BLOCK_BREAK = re.compile(
    r'<(?:div|p|br|li|tr)\b|'
    r'<span\b[^>]*class="[^"]*\b(?:gramb|semb|se1|se2|eg|subEntryBlock|etym|note|x_xd0|x_xd1|x_xdh|trgg)\b[^"]*"',
    re.IGNORECASE,
)
RE_STYLE_SCRIPT = re.compile(r'<(?:style|script)\b[^>]*>.*?</(?:style|script)>', re.DOTALL | re.IGNORECASE)
RE_TAGS = re.compile(r'<[^>]+>')
RE_MULTI_SP = re.compile(r'[ \t\r\f\v]+')
RE_MULTI_NL = re.compile(r'\n{3,}')
RE_DTITLE = re.compile(r'\bd:title="([^"]+)"')
RE_HW_SPAN = re.compile(r'<span\b[^>]*\bclass="[^"]*\bhw\b[^"]*"[^>]*>(.*?)</span>', re.DOTALL | re.IGNORECASE)
RE_KANA_ONLY = re.compile(r'^[\u3040-\u30ff\u30fc\u30fb・ー\s]+$')
RE_SLUG = re.compile(r'[^a-z0-9]+')


def normalize_key(s: str) -> bytes:
    s = html.unescape(s).strip().lower()
    s = RE_MULTI_SP.sub(" ", s)
    return s.encode("utf-8")[:250]


def write_g3kdict(entries_with_text, fname: str, short_name: str, full_name: str, out_dir: str, t0: float,
                  extra_aliases=None, lang_hint: int = DICT_LANG_DEFAULT) -> None:
    """Pack sorted entries into 24 KiB zlib blocks and write a G3KDICT1 file."""
    blocks_comp = []
    cur_buf = bytearray()
    primary_loc = []

    for rec in entries_with_text:
        key_b, title_b, txt = rec[0], rec[1], rec[2]
        is_ja = bool(rec[3]) if len(rec) > 3 else False
        if len(cur_buf) > 0 and len(cur_buf) + len(txt) > BLOCK_TARGET_BYTES:
            comp = zlib.compress(bytes(cur_buf), level=6)
            blocks_comp.append((comp, len(cur_buf)))
            cur_buf.clear()

        blk_idx = len(blocks_comp)
        txt_off = len(cur_buf)
        cur_buf.extend(txt)
        primary_loc.append((blk_idx | (DICT_BLK_FLAG_JA if is_ja else 0), txt_off, len(txt)))

    if len(cur_buf) > 0:
        comp = zlib.compress(bytes(cur_buf), level=6)
        blocks_comp.append((comp, len(cur_buf)))

    idx_items = []
    for i, rec in enumerate(entries_with_text):
        blk_idx, txt_off, txt_len = primary_loc[i]
        idx_items.append((rec[0], rec[1], blk_idx, txt_off, txt_len))
    if extra_aliases:
        for alias in extra_aliases:
            alias_key_b, title_b, pidx = alias[0], alias[1], alias[2]
            blk_idx, txt_off, txt_len = primary_loc[pidx]
            if len(alias) > 3:
                blk_idx = (blk_idx & 0x7FFFFFFF) | (DICT_BLK_FLAG_JA if alias[3] else 0)
            idx_items.append((alias_key_b, title_b, blk_idx, txt_off, txt_len))
        idx_items.sort(key=lambda r: (r[0], r[1]))

    index_records = bytearray()
    entry_offsets = []
    for key_b, title_b, blk_idx, txt_off, txt_len in idx_items:
        entry_offsets.append(len(index_records))
        index_records.extend(struct.pack(
            "<IIHBB",
            blk_idx, txt_off, txt_len, len(key_b), len(title_b),
        ))
        index_records.extend(key_b)
        index_records.extend(title_b)

    n_entries = len(entry_offsets)
    n_blocks = len(blocks_comp)
    header_sz = 128
    offsets_off = header_sz
    index_off = offsets_off + n_entries * 4
    blocks_tbl_off = index_off + len(index_records)
    pad = (4 - (blocks_tbl_off % 4)) % 4
    blocks_tbl_off += pad
    blocks_data_off = blocks_tbl_off + n_blocks * 12

    out_path = os.path.join(out_dir, fname)
    os.makedirs(out_dir, exist_ok=True)
    with open(out_path, "wb") as out:
        short_b = short_name.encode("utf-8")[:15]
        full_b = full_name.encode("utf-8")[:63]
        reserved = bytes([lang_hint & 0xFF]) + b"\x00" * 11
        header = struct.pack(
            "<8sIIIIIII16s64s12s",
            b"G3KDICT1",
            1,
            n_entries,
            n_blocks,
            offsets_off,
            index_off,
            blocks_tbl_off,
            blocks_data_off,
            short_b,
            full_b,
            reserved,
        )
        assert len(header) == 128
        out.write(header)
        out.write(struct.pack(f"<{n_entries}I", *entry_offsets))
        out.write(index_records)
        if pad:
            out.write(b"\x00" * pad)

        cur_off = blocks_data_off
        for comp, raw_len in blocks_comp:
            out.write(struct.pack("<III", cur_off, len(comp), raw_len))
            cur_off += len(comp)

        for comp, _ in blocks_comp:
            out.write(comp)

    sz_mb = os.path.getsize(out_path) / (1024 * 1024)
    print(f"[OK] {fname:22s} ({short_name:8s}) entries={n_entries:6d} blocks={n_blocks:5d} size={sz_mb:5.2f} MB ({time.time()-t0:.1f}s)")


class _LangXMLParser(HTMLParser):
    """Parse Apple Dictionary XML preserving exact span-level lang='ja' vs lang='zh*' markers."""

    def __init__(self, default_ja: bool):
        super().__init__(convert_charrefs=True)
        self.lang_stack = [default_ja]
        self.skip_depth = 0
        self.cur_ja = None
        self.hw_ja = None
        self.parts = []

    def handle_starttag(self, tag, attrs):
        t = tag.lower()
        if t in ("style", "script"):
            self.skip_depth += 1
            return
        adict = dict(attrs)
        lang = adict.get("lang") or adict.get("xml:lang")
        if lang is not None:
            is_ja = lang.lower().startswith("ja")
        else:
            is_ja = self.lang_stack[-1]
        self.lang_stack.append(is_ja)

        if self.hw_ja is None and (adict.get("d:dhw") == "1" or "hw" in (adict.get("class") or "").split()):
            self.hw_ja = is_ja

        if self.skip_depth == 0:
            if t in BLOCK_TAGS:
                self.parts.append("\n")
            else:
                cls = adict.get("class")
                if cls:
                    for c in cls.lower().split():
                        if c in BLOCK_CLASSES:
                            self.parts.append("\n")
                            break

    def handle_endtag(self, tag):
        t = tag.lower()
        if t in ("style", "script"):
            if self.skip_depth > 0:
                self.skip_depth -= 1
            return
        if len(self.lang_stack) > 1:
            self.lang_stack.pop()

    def handle_data(self, data):
        if self.skip_depth > 0 or not data:
            return
        if data.strip():
            want_ja = self.lang_stack[-1]
            if self.cur_ja != want_ja:
                self.parts.append(MARK_JA if want_ja else MARK_ZH)
                self.cur_ja = want_ja
        self.parts.append(data)


def xml_to_plain_lang(xml_str: str, default_ja: bool = False):
    """Return (plain_utf8_with_lang_markers, headword_is_ja)."""
    p = _LangXMLParser(default_ja=default_ja)
    p.feed(xml_str)
    p.close()
    raw = "".join(p.parts)
    lines = []
    for raw_line in raw.split("\n"):
        ln = RE_MULTI_SP.sub(" ", raw_line).strip()
        if ln and ln not in (MARK_JA, MARK_ZH):
            lines.append(ln)
    out = "\n".join(lines)
    out = RE_MULTI_NL.sub("\n\n", out)
    b = out.encode("utf-8")
    if len(b) > MAX_ENTRY_TEXT_BYTES:
        b = b[:MAX_ENTRY_TEXT_BYTES]
        while b and (b[-1] & 0xC0) == 0x80:
            b = b[:-1]
        if b and (b[-1] & 0x80):
            b = b[:-1]
        out = b.decode("utf-8", "ignore") + "\n..."
    hw_ja = p.hw_ja if p.hw_ja is not None else default_ja
    return out, hw_ja


def xml_to_plain(xml_str: str) -> str:
    s = RE_STYLE_SCRIPT.sub("", xml_str)
    s = RE_BLOCK_BREAK.sub(lambda m: "\n" + m.group(0), s)
    s = RE_TAGS.sub("", s)
    s = html.unescape(s)
    lines = []
    for raw_line in s.split("\n"):
        ln = RE_MULTI_SP.sub(" ", raw_line).strip()
        if ln:
            lines.append(ln)
    out = "\n".join(lines)
    out = RE_MULTI_NL.sub("\n\n", out)
    b = out.encode("utf-8")
    if len(b) > MAX_ENTRY_TEXT_BYTES:
        b = b[:MAX_ENTRY_TEXT_BYTES]
        while b and (b[-1] & 0xC0) == 0x80:
            b = b[:-1]
        if b and (b[-1] & 0x80):
            b = b[:-1]
        out = b.decode("utf-8", "ignore") + "\n..."
    return out


def convert_raw_body(body_path: str, fname: str, short_name: str, full_name: str, out_dir: str,
                     index_kana_hw: bool = False, emit_lang_marks: bool = False,
                     lang_hint: int = DICT_LANG_DEFAULT) -> None:
    """Directly parse an Apple Dictionary Body.data file."""
    t0 = time.time()
    records = []  # (key_b, title_b, plain_bytes, hw_is_ja, alias_keys)
    default_ja = (lang_hint in (DICT_LANG_JA, DICT_LANG_MIXED))
    with open(body_path, "rb") as f:
        f.seek(0x40)
        limit = struct.unpack("<I", f.read(4))[0] + 0x40
        f.seek(0x60)
        while f.tell() + 12 <= limit:
            chunk_start = f.tell()
            chunk_total, comp_plus4, _raw_len = struct.unpack("<III", f.read(12))
            if chunk_total < 8 or comp_plus4 < 4:
                break
            comp_len = comp_plus4 - 4
            zdata = f.read(comp_len)
            if len(zdata) < comp_len:
                break
            raw = zlib.decompress(zdata)
            pos = 0
            rlen = len(raw)
            while pos + 4 <= rlen:
                elen = struct.unpack_from("<I", raw, pos)[0]
                pos += 4
                if elen == 0 or pos + elen > rlen:
                    break
                xml_str = raw[pos:pos + elen].decode("utf-8", "ignore")
                pos += elen
                m = RE_DTITLE.search(xml_str)
                if not m:
                    continue
                title = html.unescape(m.group(1)).strip()
                if not title:
                    continue
                key_b = normalize_key(title)
                title_b = title.encode("utf-8")[:250]
                if not key_b or not title_b:
                    continue
                if emit_lang_marks:
                    plain_str, hw_ja = xml_to_plain_lang(xml_str, default_ja=default_ja)
                    plain_b = plain_str.encode("utf-8")
                else:
                    plain_b = xml_to_plain(xml_str).encode("utf-8")
                    hw_ja = (lang_hint == DICT_LANG_JA)
                alias_keys = []
                if index_kana_hw and hw_ja:
                    hm = RE_HW_SPAN.search(xml_str[:512])
                    if hm:
                        hw_txt = html.unescape(RE_TAGS.sub("", hm.group(1))).strip()
                        hw_clean = hw_txt.replace("・", "").replace("･", "").replace(" ", "")
                        if hw_clean and RE_KANA_ONLY.match(hw_clean):
                            ak = normalize_key(hw_clean)
                            if ak and ak != key_b:
                                alias_keys.append(ak)
                records.append((key_b, title_b, plain_b, hw_ja, alias_keys))
            f.seek(chunk_start + 4 + chunk_total)

    records.sort(key=lambda r: (r[0], r[1]))
    primary = [(r[0], r[1], r[2], r[3]) for r in records]
    aliases = []
    for pidx, r in enumerate(records):
        for ak in r[4]:
            aliases.append((ak, r[1], pidx, r[3]))
    write_g3kdict(primary, fname, short_name, full_name, out_dir, t0,
                  extra_aliases=aliases or None, lang_hint=lang_hint)


def _meta_for_bundle(dict_id: str, disp_name: str, bundle_path: Path, auto_idx: int):
    if dict_id in DICT_META:
        return DICT_META[dict_id]

    slug = RE_SLUG.sub("_", (dict_id.split(".")[-1] or bundle_path.stem).lower()).strip("_") or f"dict{auto_idx}"
    fname = f"{auto_idx:02d}_{slug[:24]}.g3kdict"
    # Build a compact ASCII/UTF-8 short label (<= 15 UTF-8 bytes)
    short_name = (disp_name or bundle_path.stem).strip()
    while len(short_name.encode("utf-8")) > 15:
        short_name = short_name[:-1]
    full_name = (disp_name or bundle_path.stem).strip()

    low_id = dict_id.lower()
    is_ja = (".ja." in low_id or ".ja-" in low_id or "-ja." in low_id or low_id.endswith(".ja"))
    is_zh_ja = is_ja and ("zh" in low_id or "zhs" in low_id or "zht" in low_id)
    if is_zh_ja:
        return (fname, short_name, full_name, True, True, DICT_LANG_MIXED)
    if is_ja:
        return (fname, short_name, full_name, True, True, DICT_LANG_JA)
    return (fname, short_name, full_name, False, False, DICT_LANG_DEFAULT)


def discover_dictionaries(extra_paths: list[Path]) -> list[dict]:
    """Scan macOS system DictionaryServices assets & standard Dictionary folders."""
    roots: list[Path] = []
    assets_v2 = Path("/System/Library/AssetsV2")
    if assets_v2.is_dir():
        roots.extend(sorted(assets_v2.glob("com_apple_MobileAsset_DictionaryServices_*")))
    roots.extend([
        Path("/System/Library/Dictionaries"),
        Path("/Library/Dictionaries"),
        Path.home() / "Library" / "Dictionaries",
    ])
    # Also pick up locally staged dictionaries under build/dict_src/ if present
    repo_root = Path(__file__).resolve().parents[1]
    staged = repo_root / "build" / "dict_src"
    if staged.is_dir():
        roots.append(staged)
    roots.extend(extra_paths)

    seen: dict[str, dict] = {}
    auto_idx = 20

    def inspect_bundle(bundle: Path) -> None:
        nonlocal auto_idx
        info_plist = bundle / "Contents" / "Info.plist"
        body_data = bundle / "Contents" / "Resources" / "Body.data"
        if not info_plist.is_file() or not body_data.is_file():
            return
        try:
            with info_plist.open("rb") as fp:
                pl = plistlib.load(fp)
        except Exception:
            return
        dict_id = str(pl.get("CFBundleIdentifier") or bundle.stem)
        if dict_id in seen:
            return
        disp = str(pl.get("CFBundleDisplayName") or pl.get("CFBundleName") or bundle.stem)
        meta = _meta_for_bundle(dict_id, disp, bundle, auto_idx)
        if dict_id not in DICT_META:
            auto_idx += 1
        fname, short_name, full_name, index_kana, emit_lang, lang_hint = meta
        seen[dict_id] = {
            "id": dict_id,
            "bundle": bundle,
            "body": body_data,
            "fname": fname,
            "short_name": short_name,
            "full_name": full_name,
            "index_kana": index_kana,
            "emit_lang": emit_lang,
            "lang_hint": lang_hint,
        }

    for root in roots:
        if not root.exists():
            continue
        if root.is_dir() and root.suffix == ".dictionary":
            inspect_bundle(root)
        elif root.is_dir():
            for bundle in sorted(root.rglob("*.dictionary")):
                inspect_bundle(bundle)

    return sorted(seen.values(), key=lambda d: (d["fname"], d["id"]))


def main() -> None:
    repo_root = Path(__file__).resolve().parents[1]
    default_out = repo_root / "build" / "dict_sd"

    ap = argparse.ArgumentParser(
        description="Convert macOS system Apple Dictionaries directly to Gadget3000 .g3kdict files."
    )
    ap.add_argument("out_pos", nargs="?", help="Optional output directory (default: build/dict_sd)")
    ap.add_argument("-o", "--out", dest="out_opt", help="Output directory (default: build/dict_sd)")
    ap.add_argument("--src", action="append", default=[], help="Extra directory or .dictionary bundle path to scan")
    ap.add_argument("--only", action="append", default=[], help="Only convert dictionaries matching this substring (ID, filename, or name)")
    ap.add_argument("--list", action="store_true", help="List discovered macOS system dictionaries and exit")
    args = ap.parse_args()

    out_dir = Path(args.out_opt or args.out_pos or default_out)
    dicts = discover_dictionaries([Path(p).expanduser() for p in args.src])

    if not dicts:
        sys.exit(
            "No macOS Apple Dictionaries found.\n"
            "Open macOS Dictionary.app -> Settings, check the dictionaries you want, wait for macOS to download them, then re-run."
        )

    if args.only:
        needles = [s.lower() for s in args.only]
        dicts = [
            d for d in dicts
            if any(
                n in d["id"].lower() or n in d["fname"].lower()
                or n in d["short_name"].lower() or n in d["full_name"].lower()
                for n in needles
            )
        ]
        if not dicts:
            sys.exit(f"No discovered dictionaries matched --only {args.only}")

    if args.list:
        for d in dicts:
            sz_mb = d["body"].stat().st_size / (1024 * 1024)
            print(f"{d['fname']:22s} | {d['short_name']:8s} | {sz_mb:6.2f} MB | {d['id']} -> {d['bundle']}")
        return

    print(f"Found {len(dicts)} dictionary bundle(s) -> {out_dir}")
    for d in dicts:
        convert_raw_body(
            str(d["body"]),
            d["fname"],
            d["short_name"],
            d["full_name"],
            str(out_dir),
            index_kana_hw=d["index_kana"],
            emit_lang_marks=d["emit_lang"],
            lang_hint=d["lang_hint"],
        )

    total = sum(p.stat().st_size for p in out_dir.glob("*.g3kdict"))
    print(f"Total converted dictionary pack: {total / (1024 * 1024):.2f} MB in {out_dir}")


if __name__ == "__main__":
    main()
