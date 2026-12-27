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

# Essential Chinese & Japanese punctuation, Kana, Shinjitai Kanji & UI glyphs (incl. 拼, 五)
_HIRAGANA = "".join(chr(c) for c in range(0x3041, 0x3097)) + "ゝゞ"
_KATAKANA = "".join(chr(c) for c in range(0x30A1, 0x30FB)) + "・ーヽヾ"
_JP_SHINJITAI = (
    "亜唖悪圧囲為医壱逸稲飲隠営栄衛駅悦閲円縁艶応欧殴桜奥横温穏仮価画会回壊懐絵拡覚学岳楽額"
    "巻歓缶観関陥韓館器気偽戯犠旧拠挙虚峡挟狭郷響暁勤謹区駆愚偶遇屈掘繰勲薫径恵掲渓経継茎蛍"
    "軽鶏芸欠決潔結月犬剣険圏検権献県研謙賢顕厳幻弦減源厳個孤弧故枯湖雇誇鼓互五午呉後御悟語"
    "誤護交候光公功効厚口向后坑好孔孝工巧幸広康恒慌抗拘控攻更校構江洪港溝甲皇硬稿紅絞綱耕考肯"
    "航荒行衡講購郊酵鉱鋼降項香高剛号合拷強国穀黒獄腰骨込今困墾婚恨懇紺魂佐唆左差査沙鎖座債催"
    "再最妻宰彩才採栽歳済災砕祭斎細菜裁載際剤在材罪財坂咲崎作削搾昨策索錯桜冊刷察撮擦札殺雑皿"
    "賛残仕伺使刺司史嗣四士始姉姿子市師志思指支施旨枝止死氏私糸紙紫肢脂至視詞詩試誌諮資賜雌飼"
    "歯事似侍児字寺慈持時次滋治爾璽磁示耳自辞式識軸七執失室湿漆疾質実芝舎写射捨赦斜煮社紗者謝"
    "車遮蛇邪借勺尺爵酌釈若寂弱主取守手朱殊狩珠種趣酒首儒受寿授樹需囚収周宗就州修愁拾秀秋終習"
    "臭舟衆襲週酬集醜住充十従柔汁渋獣縦重銃叔宿淑祝縮粛塾熟出術述俊春瞬准循旬殉準潤盾純巡遵順"
    "処初所暑署緒諸助叙女序徐除傷償勝匠升召商唱奨宵将小少尚床彰承抄招掌昇晶松沼消渉焼焦照症省"
    "硝礁祥称章笑粧紹肖衝訟証詔詳象賞障鞘上丈乗冗剰城場壌嬢常情条浄状畳蒸譲醸錠嘱飾植殖織職色"
    "触食辱伸信侵唇娠寝審心慎振新森浸深申真神紳臣薪親診身辛進針震人仁刃尋甚尽迅陣酢図吹垂帥推"
    "水炊睡粋翠衰遂酔錘随髄崇数枢据杉澄寸世瀬畝是制勢姓征性成政整星晴正清牲生盛精聖声製西誠誓"
    "請逝青静斉税隻席惜斥昔析石積籍績責赤跡切拙接摂折設窃節説雪絶舌仙先千占宣専川戦扇栓泉浅洗"
    "染潜煎旋線繊船薦践選遷銭銑鮮前善漸然全禅繕塑措疎礎祖租粗素組蘇訴阻僧創双倉喪壮奏層想捜掃"
    "挿操早曹巣争相窓総草荘葬蒼藻装走送遭霜騒像増憎臓蔵贈造促側則即息束測足速俗属賊族続卒存孫"
    "尊損村他多太堕妥惰打舵駄体対耐帯待怠態替泰滞胎袋貸退逮隊代台大第題滝卓宅択拓沢濯託濁諾但"
    "達奪脱棚谷丹単嘆担探淡炭短端胆誕鍛団壇弾断暖段男談値知地池痴稚置致遅築畜竹蓄逐秩窒茶着嫡"
    "中仲宙忠抽昼柱注虫衷鋳駐著貯丁兆帳庁弔張彫徴懲挑朝潮町眺聴脹腸調超跳長頂鳥勅直朕沈珍賃鎮"
    "陳津墜追痛通塚漬坪釣亭低停偵剃貞呈堤定帝底庭廷弟抵提程締艇訂逓邸泥摘敵滴的笛適哲徹撤迭鉄"
    "典天展店添転点伝殿電徒斗吐塗土奴怒倒党冬凍刀唐塔塘島悼投搭東桃棟盗湯灯当痘等答筒糖統到討"
    "謄豆踏逃透陶頭騰闘働動同堂導洞童胴道銅峠匿得徳特督篤毒独読栃凸突届屯豚曇鈍内南軟難二尼弐"
    "肉日乳入如尿任妊忍認寧猫熱年念燃粘悩濃納能脳農把覇波派破婆馬俳廃拝排敗杯背肺輩配倍培媒梅"
    "買売賠陪伯博拍泊白舶薄迫漠爆縛麦箱肌畑八鉢発髪伐罰抜閥伴判半反帆搬板版犯班畔繁般藩販範煩"
    "頒飯挽晩番盤蛮卑否妃彼悲扉批披比泌疲皮碑秘罷肥被費避非飛備尾微美鼻匹必筆姫百氷表俵票評漂"
    "標苗秒病描猫品浜貧賓頻敏瓶不付夫婦富布府怖扶敷普浮父符腐膚譜負賦赴附侮武舞部封風伏副復幅"
    "服福腹複覆払沸仏物分噴墳憤奮粉紛雰文聞丙併兵塀幣平弊柄並閉陛米壁癖別偏変片編辺返遍便勉弁"
    "保舗捕歩補穂募墓慕暮母簿倣俸包呆報奉宝峰崩抱放方朋法泡砲縫胞芳褒訪豊邦飽乏亡傍剖坊妨帽忘"
    "忙房暴望某棒冒紡肪膨謀貿防北僕墨撲朴牧没堀本奔翻凡盆麻摩磨魔毎妹枚埋幕膜又抹末繭万慢満漫"
    "味未魅岬密脈妙民眠務夢無矛霧婿娘名命明盟迷銘鳴滅免綿面麺茂模毛妄盲耗猛網目黙紋門匁也冶夜"
    "野弥矢厄役約薬訳躍靖柳愉油癒諭輸唯優勇友宥幽悠憂有猶由裕誘遊郵雄融夕予余与誉預幼容庸揚揺"
    "擁曜様洋溶用窯羊葉要謡踊陽養抑欲浴翌翼羅裸来頼雷絡落酪辣乱卵覧略流留硫粒隆竜慮旅虜了僚両"
    "寮料涼猟療糧良量陵領力緑倫厘林臨輪隣塁涙累類令例冷励礼鈴隷零霊麗齢暦歴列劣烈裂廉恋練連錬"
    "炉路露労廊弄朗楼浪漏老郎六録論和話賄脇惑枠湾腕"
    # Everyday Japanese Kanji (Kyujitai/Traditional forms still standard in Japan, absent from GB2312)
    "義碼書見間業機軍問異現産計開運過記員顔議験離違魚係帰規慣劇級漢擬愛確撃掛許誰極況給願競階貨恥雲汚陰戸裏遺簡銀協換華儀頃詰環塩貴陸驚喩煙戻輝庫橋課監傾扱宮鋭揮訓緊漁鏡縄紀幹堅維鑑憶頑絹韻叱顧叩貫菓幾鍋穫貼較偉棄窮懸黏揃叨腫軒嘟貝刈還殻喫傘鐘艦飢嗒卦賭尻呂欄閣慶鉛傑憲拶脅緩勧闇獲橘劉蓋詐遜餅塵軌潰轄瞭陝檐啓廟閑賀寛儲噂猥籠噛痩禍湧鍵阪侶貢頓魯憩億詠斬釘騎瘍夭鬱嵐璧娯祀喋賂渇蹴藍褶緯濫塊"
)
EXTRA_GLYPHS = (
    "拼五中英标点符号，。？！；：“”‘’（）【】《》、—…·￥～"
    "「」『』〔〕〈〉々〆〇"
    "一二三四五六七八九十百千万亿零"
    + _HIRAGANA + _KATAKANA + _JP_SHINJITAI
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

    # Rank and keep top MAX_CJK_CHARS Simplified Chinese characters, then union EXTRA_GLYPHS (Kana + JP Shinjitai + punctuation)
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
