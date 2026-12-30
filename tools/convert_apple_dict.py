#!/usr/bin/env python3
"""Convert macOS Apple Dictionaries (via LookItUp .lkiindex + Body.data)
into compact Gadget3000 .g3kdict files for fast offline lookup on ESP32-P4.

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
    116..127 uint8 reserved[12]

  Index record at index_off + entry_off[i]:
    uint32 block_idx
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
from html.parser import HTMLParser
import glob
import html
import json
import os
import re
import struct
import sys
import time
import zlib

DICT_META = {
    "com.apple.dictionary.zh_CN-en.OCD":  ("01_en_zh.g3kdict",   "EN-ZH",   "Oxford Chinese-English"),
    "com.apple.dictionary.NOAD":          ("02_noad.g3kdict",    "NOAD",    "New Oxford American"),
    "com.apple.dictionary.zh_CN.SDCC":    ("03_zh_sdcc.g3kdict", "现代汉语", "现代汉语规范词典"),
    "com.apple.dictionary.zh_CN.idioms":  ("04_idioms.g3kdict",  "成语",    "汉语成语词典"),
    "com.apple.dictionary.OAWT":          ("05_thes_en.g3kdict", "ThesEN",  "Oxford Writer's Thesaurus"),
    "com.apple.dictionary.zh_CN.thes":    ("06_thes_zh.g3kdict", "同义词",   "现代汉语同义词典"),
    "com.apple.dictionary.zhs-ja.Crown":  ("07_zh_ja.g3kdict",   "中日",    "超級クラウン中日・日中辞典"),
    "com.apple.dictionary.ja-en.WISDOM":  ("08_en_ja.g3kdict",   "英日",    "ウィズダム英和・和英辞典"),
}

BLOCK_TARGET_BYTES = 24 * 1024
MAX_ENTRY_TEXT_BYTES = 8192
DICT_BLK_FLAG_JA = 0x80000000
DICT_LANG_DEFAULT = 0
DICT_LANG_JA = 1
DICT_LANG_MIXED = 2
MARK_JA = "\x0E"
MARK_ZH = "\x0F"

BLOCK_TAGS = {"div", "p", "br", "li", "tr"}
BLOCK_CLASSES = {
    "gramb", "semb", "se1", "se2", "eg", "subentryblock",
    "etym", "note", "x_xd0", "x_xd1", "x_xdh", "trgg",
}

# Insert clean structural newlines before major Apple Dictionary XML block spans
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
RE_DINDEX = re.compile(r'<d:index\b[^>]*\bd:value="([^"]+)"')
RE_HW_SPAN = re.compile(r'<span\b[^>]*\bclass="[^"]*\bhw\b[^"]*"[^>]*>(.*?)</span>', re.DOTALL | re.IGNORECASE)
RE_KANA_ONLY = re.compile(r'^[\u3040-\u30ff\u30fc\u30fb・ー\s]+$')


def normalize_key(s: str) -> bytes:
    s = html.unescape(s).strip().lower()
    s = RE_MULTI_SP.sub(" ", s)
    return s.encode("utf-8")[:250]


def write_g3kdict(entries_with_text, fname: str, short_name: str, full_name: str, out_dir: str, t0: float,
                  extra_aliases=None, lang_hint: int = DICT_LANG_DEFAULT) -> None:
    """entries_with_text: sorted list of (key_b, title_b, plain_utf8_bytes) or
       (key_b, title_b, plain_utf8_bytes, is_ja_bool).
    extra_aliases: optional list of (alias_key_b, title_b, primary_idx, is_ja_bool)."""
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

    # Build unified sorted index (primary entries + optional alias keys sharing text blocks)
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
            blk_idx, txt_off, txt_len, len(key_b), len(title_b)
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
    print(f"[OK] {fname:20s} ({short_name:8s}) entries={n_entries:6d} blocks={n_blocks:5d} size={sz_mb:5.2f} MB ({time.time()-t0:.1f}s)")


class _LangXMLParser(HTMLParser):
    """Parse Apple Dictionary XML preserving exact span-level lang='ja' vs lang='zh*' markers."""

    def __init__(self, default_ja: bool):
        super().__init__(convert_charrefs=True)
        self.lang_stack = [default_ja]  # True = ja, False = zh/default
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
            ll = lang.lower()
            is_ja = ll.startswith("ja")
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
        # Only switch active language when emitting non-whitespace visible text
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


def convert_raw_body(body_path: str, fname: str, short_name: str, full_name: str, out_dir: str,
                     index_kana_hw: bool = False, emit_lang_marks: bool = False,
                     lang_hint: int = DICT_LANG_DEFAULT) -> None:
    """Directly parse an Apple Dictionary Body.data without needing a LookItUp index."""
    t0 = time.time()
    records = []  # (key_b, title_b, plain_bytes, hw_is_ja, alias_keys)
    default_ja = (lang_hint in (DICT_LANG_JA, DICT_LANG_MIXED))
    with open(body_path, "rb") as f:
        f.seek(0x40)
        limit = struct.unpack("<I", f.read(4))[0] + 0x40
        f.seek(0x60)
        while f.tell() + 12 <= limit:
            chunk_total, comp_plus4, raw_len = struct.unpack("<III", f.read(12))
            if chunk_total < 8 or comp_plus4 < 4:
                break
            comp_len = comp_plus4 - 4
            zdata = f.read(comp_len)
            if len(zdata) < comp_len:
                break
            # Advance to next chunk boundary (chunk_total includes comp_plus4 field)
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

    records.sort(key=lambda r: (r[0], r[1]))
    primary = [(r[0], r[1], r[2], r[3]) for r in records]
    aliases = []
    for pidx, r in enumerate(records):
        for ak in r[4]:
            aliases.append((ak, r[1], pidx, r[3]))
    write_g3kdict(primary, fname, short_name, full_name, out_dir, t0,
                  extra_aliases=aliases or None, lang_hint=lang_hint)


def xml_to_plain(xml_str: str) -> str:
    s = RE_STYLE_SCRIPT.sub("", xml_str)
    s = RE_BLOCK_BREAK.sub(lambda m: "\n" + m.group(0), s)
    s = RE_TAGS.sub("", s)
    s = html.unescape(s)
    # Clean per-line whitespace while preserving clean structure
    lines = []
    for raw_line in s.split("\n"):
        ln = RE_MULTI_SP.sub(" ", raw_line).strip()
        if ln:
            lines.append(ln)
    out = "\n".join(lines)
    out = RE_MULTI_NL.sub("\n\n", out)
    b = out.encode("utf-8")
    if len(b) > MAX_ENTRY_TEXT_BYTES:
        # Trim safely on UTF-8 boundary
        b = b[:MAX_ENTRY_TEXT_BYTES]
        while b and (b[-1] & 0xC0) == 0x80:
            b = b[:-1]
        if b and (b[-1] & 0x80):
            b = b[:-1]
        out = b.decode("utf-8", "ignore") + "\n..."
    return out


def convert_one(idx_path: str, out_dir: str) -> None:
    t0 = time.time()
    with open(idx_path, "rb") as f:
        if f.read(8) != b"LKIIDX01":
            raise ValueError(f"Bad magic in {idx_path}")
        jlen = struct.unpack("<I", f.read(4))[0]
        hdr = json.loads(f.read(jlen).decode("utf-8"))
        dict_id = hdr["dictionaryID"]
        if dict_id not in DICT_META:
            print(f"Skipping unknown dict {dict_id}")
            return

        fname, short_name, full_name = DICT_META[dict_id]
        chunks = [struct.unpack("<QII", f.read(16)) for _ in range(hdr["chunkCount"])]
        entry_count = hdr["entryCount"]

        # Read all LookItUp index entries (already sorted by normalized UTF-8 key!)
        # Record: (key_bytes, title_bytes, chunk_idx, off, length)
        entries = []
        for _ in range(entry_count):
            tl, kl, idl, pl, ci, off, ln = struct.unpack("<IIIIIII", f.read(28))
            title_b = f.read(tl)
            key_b = f.read(kl)
            if idl != 0xFFFFFFFF:
                f.seek(idl, 1)
            f.seek(pl, 1)
            if not key_b or not title_b:
                continue
            entries.append((key_b[:250], title_b[:250], ci, off, ln))

    # Decompress each Body.data chunk once (group entries by chunk_idx to avoid repeated inflate!)
    by_chunk = {}
    for ei, (_, _, ci, off, ln) in enumerate(entries):
        by_chunk.setdefault(ci, []).append((ei, off, ln))

    plain_texts = [None] * len(entries)
    with open(hdr["bodyPath"], "rb") as bf:
        for ci, items in by_chunk.items():
            co, cl, dl = chunks[ci]
            bf.seek(co)
            raw = zlib.decompress(bf.read(cl))
            for ei, off, ln in items:
                xml_str = raw[off:off + ln].decode("utf-8", "ignore")
                plain_texts[ei] = xml_to_plain(xml_str).encode("utf-8")

    # Pack plain texts in sorted-entry order into ~24 KiB zlib blocks for great locality + compression
    blocks_comp = []   # list of (comp_bytes, raw_len)
    cur_buf = bytearray()
    index_records = bytearray()
    entry_offsets = []

    for ei, (key_b, title_b, _, _, _) in enumerate(entries):
        txt = plain_texts[ei] or b""
        if len(cur_buf) > 0 and len(cur_buf) + len(txt) > BLOCK_TARGET_BYTES:
            comp = zlib.compress(bytes(cur_buf), level=6)
            blocks_comp.append((comp, len(cur_buf)))
            cur_buf.clear()

        blk_idx = len(blocks_comp)
        txt_off = len(cur_buf)
        cur_buf.extend(txt)

        entry_offsets.append(len(index_records))
        index_records.extend(struct.pack(
            "<IIHBB",
            blk_idx, txt_off, len(txt), len(key_b), len(title_b)
        ))
        index_records.extend(key_b)
        index_records.extend(title_b)

    if len(cur_buf) > 0:
        comp = zlib.compress(bytes(cur_buf), level=6)
        blocks_comp.append((comp, len(cur_buf)))

    # Free memory early
    plain_texts.clear()

    n_entries = len(entry_offsets)
    n_blocks = len(blocks_comp)
    header_sz = 128
    offsets_off = header_sz
    index_off = offsets_off + n_entries * 4
    blocks_tbl_off = index_off + len(index_records)
    # 4-byte align blocks_tbl_off
    pad = (4 - (blocks_tbl_off % 4)) % 4
    blocks_tbl_off += pad
    blocks_data_off = blocks_tbl_off + n_blocks * 12

    out_path = os.path.join(out_dir, fname)
    os.makedirs(out_dir, exist_ok=True)
    with open(out_path, "wb") as out:
        short_b = short_name.encode("utf-8")[:15]
        full_b = full_name.encode("utf-8")[:63]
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
            b"\x00" * 12,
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
    print(f"[OK] {fname:20s} ({short_name:8s}) entries={n_entries:6d} blocks={n_blocks:5d} size={sz_mb:5.2f} MB ({time.time()-t0:.1f}s)")


def main():
    idx_dir = os.path.expanduser("~/Library/Application Support/LookItUp/Indexes")
    out_dir = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "build", "dict_sd"
    )
    files = sorted(glob.glob(os.path.join(idx_dir, "*.lkiindex")))
    if not files:
        sys.exit(f"No .lkiindex files found in {idx_dir}")
    for p in files:
        convert_one(p, out_dir)
    # Also convert any raw Body.data dictionaries staged under build/dict_src/
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    raw_sources = [
        (
            "com.apple.dictionary.zhs-ja.Crown",
            os.path.join(
                repo_root, "build", "dict_src", "zh_ja_crown", "AssetData",
                "Simplified Chinese - Japanese.dictionary", "Contents", "Resources", "Body.data",
            ),
            True,
            True,
            DICT_LANG_MIXED,
        ),
        (
            "com.apple.dictionary.ja-en.WISDOM",
            os.path.join(
                repo_root, "build", "dict_src", "ja_en_wisdom", "AssetData",
                "Sanseido The WISDOM English-Japanese Japanese-English Dictionary.dictionary",
                "Contents", "Resources", "Body.data",
            ),
            True,
            True,
            DICT_LANG_JA,
        ),
    ]
    for dict_id, body_path, index_kana, emit_lang, lhint in raw_sources:
        if os.path.exists(body_path):
            fname, short_name, full_name = DICT_META[dict_id]
            convert_raw_body(body_path, fname, short_name, full_name, out_dir,
                             index_kana_hw=index_kana, emit_lang_marks=emit_lang, lang_hint=lhint)
    total = sum(os.path.getsize(os.path.join(out_dir, f)) for f in os.listdir(out_dir) if f.endswith(".g3kdict"))
    print(f"Total converted dictionary pack: {total / (1024 * 1024):.2f} MB in {out_dir}")


if __name__ == "__main__":
    main()
