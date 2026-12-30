#include "app_osd.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_timer.h"

#define TAG "app_osd"

/* Top-left box: timestamp + hostname (dynamic width up to 26 MCUs = 416x16 px) */
#define OSD_MAX_TOP_MCUS 26
#define OSD_MAX_TOP_W    (OSD_MAX_TOP_MCUS * 16) /* 416 px */
/* Bottom-right box: 3-bar RSSI icon (2 MCUs = 32px) or RSSI + "VPN" (4 MCUs = 64px) */
#define OSD_MAX_BR_MCUS  5
#define OSD_MAX_BR_W     (OSD_MAX_BR_MCUS * 16)  /* 80 px */
#define OSD_BOX_H        16
#define OSD_CHAR_PITCH   11  /* 10px glyph + 1px gap */

/* Standard JPEG zigzag order (zigzag index -> natural 8x8 index) */
static const uint8_t s_zz[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63
};

/* Crisp 5x7 ASCII bitmap font (rows 0..6, bits 4..0 left-to-right), scaled 2x -> 10x14 */
typedef struct {
    char    ch;
    uint8_t r[7];
} glyph5x7_t;

static const glyph5x7_t s_font[] = {
    { '0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E} },
    { '1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E} },
    { '2', {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F} },
    { '3', {0x1E, 0x01, 0x01, 0x0E, 0x01, 0x01, 0x1E} },
    { '4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02} },
    { '5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E} },
    { '6', {0x0E, 0x10, 0x10, 0x1E, 0x11, 0x11, 0x0E} },
    { '7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08} },
    { '8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E} },
    { '9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C} },
    { 'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11} },
    { 'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E} },
    { 'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E} },
    { 'D', {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C} },
    { 'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F} },
    { 'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10} },
    { 'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F} },
    { 'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11} },
    { 'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E} },
    { 'J', {0x07, 0x02, 0x02, 0x02, 0x12, 0x12, 0x0C} },
    { 'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11} },
    { 'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F} },
    { 'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11} },
    { 'N', {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11} },
    { 'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E} },
    { 'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10} },
    { 'Q', {0x0E, 0x11, 0x11, 0x11, 0x15, 0x12, 0x0D} },
    { 'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11} },
    { 'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E} },
    { 'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04} },
    { 'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E} },
    { 'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04} },
    { 'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11} },
    { 'X', {0x11, 0x11, 0x0A, 0x04, 0x0A, 0x11, 0x11} },
    { 'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04} },
    { 'Z', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x10, 0x1F} },
    { '-', {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00} },
    { '_', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1F} },
    { ':', {0x00, 0x04, 0x04, 0x00, 0x04, 0x04, 0x00} },
    { '/', {0x01, 0x02, 0x02, 0x04, 0x08, 0x08, 0x10} },
    { '.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C} },
    { '+', {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00} },
    { ' ', {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00} },
};

static const uint8_t *find_glyph(char c)
{
    c = (char)toupper((unsigned char)c);
    for (size_t i = 0; i < sizeof(s_font) / sizeof(s_font[0]); i++) {
        if (s_font[i].ch == c) return s_font[i].r;
    }
    return NULL;
}

static void draw_text_2x(uint8_t *buf, int stride, int x0, int max_x, const char *txt, uint8_t luma)
{
    int x = x0;
    for (const char *p = txt; *p && x + 10 <= max_x; p++, x += OSD_CHAR_PITCH) {
        const uint8_t *g = find_glyph(*p);
        if (!g) continue;
        for (int r = 0; r < 7; r++) {
            uint8_t bits = g[r];
            int y = 1 + r * 2;
            for (int c = 0; c < 5; c++) {
                if (bits & (1U << (4 - c))) {
                    int px = x + c * 2;
                    buf[y * stride + px]           = luma;
                    buf[y * stride + px + 1]       = luma;
                    buf[(y + 1) * stride + px]     = luma;
                    buf[(y + 1) * stride + px + 1] = luma;
                }
            }
        }
    }
}

/* ---------- Fast 8-bit LUT Huffman tables ---------- */
typedef struct {
    int32_t  maxcode[17];
    int32_t  valoffset[17];
    uint8_t  huffval[256];
    uint8_t  fast_sym[256];   /* symbol for codes <= 8 bits */
    uint8_t  fast_len[256];   /* bit length (1..8), or 0 if code > 8 bits */
    uint16_t enc_code[256];
    uint8_t  enc_len[256];
    bool     valid;
} huff_tbl_t;

typedef struct {
    uint8_t    dqt[2][64];
    bool       has_dqt[2];
    huff_tbl_t dc[2];
    huff_tbl_t ac[2];
    uint16_t   width;
    uint16_t   height;
    uint8_t    h_samp;
    uint8_t    v_samp;
    uint8_t    y_qt;
    uint8_t    c_qt;
    size_t     sos_end;
    bool       has_dri;
} jpg_hdr_t;

static void build_huff_table(huff_tbl_t *t, const uint8_t bits[16], const uint8_t *vals, size_t nvals)
{
    memset(t, 0, sizeof(*t));
    if (nvals > 256) nvals = 256;
    memcpy(t->huffval, vals, nvals);

    int32_t code = 0;
    size_t idx = 0;
    for (int l = 1; l <= 16; l++) {
        int cnt = bits[l - 1];
        if (cnt == 0) {
            t->maxcode[l] = -1;
        } else {
            t->valoffset[l] = (int32_t)idx - code;
            for (int k = 0; k < cnt && idx < nvals; k++) {
                uint8_t sym = vals[idx++];
                t->enc_code[sym] = (uint16_t)code;
                t->enc_len[sym]  = (uint8_t)l;
                if (l <= 8) {
                    int shift = 8 - l;
                    int base = code << shift;
                    int rep  = 1 << shift;
                    for (int r = 0; r < rep; r++) {
                        t->fast_sym[base + r] = sym;
                        t->fast_len[base + r] = (uint8_t)l;
                    }
                }
                code++;
            }
            t->maxcode[l] = code - 1;
        }
        code <<= 1;
    }
    t->valid = true;
}

static bool parse_jpg_headers(const uint8_t *buf, size_t len, jpg_hdr_t *hdr)
{
    memset(hdr, 0, sizeof(*hdr));
    if (len < 64 || buf[0] != 0xFF || buf[1] != 0xD8) return false;

    size_t i = 2;
    while (i + 4 <= len) {
        if (buf[i] != 0xFF) return false;
        while (i < len && buf[i] == 0xFF) i++;
        if (i >= len) return false;
        uint8_t m = buf[i++];
        if (m == 0xD9 || m == 0x00) return false;
        if (i + 2 > len) return false;
        uint16_t seg_len = (uint16_t)((buf[i] << 8) | buf[i + 1]);
        if (seg_len < 2 || i + seg_len > len) return false;
        const uint8_t *seg = buf + i + 2;
        size_t slen = seg_len - 2;

        if (m == 0xDB) {
            size_t p = 0;
            while (p < slen) {
                uint8_t pq_tq = seg[p++];
                uint8_t pq = pq_tq >> 4;
                uint8_t tq = pq_tq & 0x0F;
                if (pq != 0 || p + 64 > slen) return false;
                if (tq < 2) {
                    memcpy(hdr->dqt[tq], seg + p, 64);
                    hdr->has_dqt[tq] = true;
                }
                p += 64;
            }
        } else if (m == 0xC4) {
            size_t p = 0;
            while (p < slen) {
                if (p + 17 > slen) return false;
                uint8_t tc_th = seg[p++];
                uint8_t tc = tc_th >> 4;
                uint8_t th = tc_th & 0x0F;
                const uint8_t *bits = seg + p;
                p += 16;
                size_t cnt = 0;
                for (int k = 0; k < 16; k++) cnt += bits[k];
                if (p + cnt > slen) return false;
                if (tc == 0 && th < 2)      build_huff_table(&hdr->dc[th], bits, seg + p, cnt);
                else if (tc == 1 && th < 2) build_huff_table(&hdr->ac[th], bits, seg + p, cnt);
                p += cnt;
            }
        } else if (m == 0xDD) {
            if (slen >= 2 && ((seg[0] << 8) | seg[1]) != 0) {
                hdr->has_dri = true;
                return false;
            }
        } else if (m == 0xC0) {
            if (slen < 15 || seg[0] != 8 || seg[5] != 3) return false;
            hdr->height = (uint16_t)((seg[1] << 8) | seg[2]);
            hdr->width  = (uint16_t)((seg[3] << 8) | seg[4]);
            hdr->h_samp = seg[7] >> 4;
            hdr->v_samp = seg[7] & 0x0F;
            hdr->y_qt   = seg[8];
            if (hdr->h_samp != 2 || (hdr->v_samp != 1 && hdr->v_samp != 2)) return false;
            if (seg[10] != 0x11 || seg[13] != 0x11) return false;
            hdr->c_qt = seg[11];
        } else if (m == 0xDA) {
            hdr->sos_end = i + seg_len;
            break;
        }
        i += seg_len;
    }

    return hdr->sos_end > 0 && hdr->width >= 256 && hdr->height >= 48 &&
           hdr->y_qt < 2 && hdr->has_dqt[hdr->y_qt] &&
           hdr->dc[0].valid && hdr->ac[0].valid &&
           hdr->dc[1].valid && hdr->ac[1].valid;
}

/* ---------- Fast 32-bit BitReader with exact byte-position ring ---------- */
typedef struct {
    size_t  start_pos;
    size_t  end_pos;
    uint8_t val;
} br_byte_t;

typedef struct {
    const uint8_t *buf;
    size_t         len;
    size_t         pos;
    uint32_t       bitbuf;
    int            bits_in_buf;
    br_byte_t      q[4];
    uint32_t       q_head;
    uint32_t       q_tail;
    int            head_rem;
    bool           err;
} bit_reader_t;

static inline void br_fill(bit_reader_t *br)
{
    while (br->bits_in_buf <= 24 && br->pos < br->len) {
        size_t sp = br->pos;
        uint8_t b = br->buf[br->pos++];
        if (b == 0xFF) {
            if (br->pos >= br->len) {
                br->pos = sp;
                break;
            }
            if (br->buf[br->pos] == 0x00) {
                br->pos++;
            } else {
                /* Reached a real JPEG marker (e.g. FF D9) */
                br->pos = sp;
                break;
            }
        }
        br->bitbuf |= ((uint32_t)b << (24 - br->bits_in_buf));
        br->bits_in_buf += 8;
        if (br->q_head == br->q_tail) br->head_rem = 8;
        br->q[br->q_tail & 3] = (br_byte_t){ .start_pos = sp, .end_pos = br->pos, .val = b };
        br->q_tail++;
    }
}

static inline void br_consume(bit_reader_t *br, int n)
{
    if (n == 0) return;
    if (n > br->bits_in_buf) {
        br->err = true;
        return;
    }
    br->bitbuf = (n >= 32) ? 0 : (br->bitbuf << n);
    br->bits_in_buf -= n;
    int rem = n;
    while (rem > 0) {
        if (rem < br->head_rem) {
            br->head_rem -= rem;
            return;
        }
        rem -= br->head_rem;
        br->q_head++;
        br->head_rem = (br->q_head != br->q_tail) ? 8 : 0;
    }
}

static inline int32_t br_read_bits(bit_reader_t *br, int n)
{
    if (n == 0) return 0;
    if (br->bits_in_buf < n) br_fill(br);
    if (br->bits_in_buf < n) { br->err = true; return 0; }
    int32_t v = (int32_t)(br->bitbuf >> (32 - n));
    br_consume(br, n);
    return v;
}

static inline void br_skip_bits(bit_reader_t *br, int n)
{
    if (n == 0) return;
    if (br->bits_in_buf < n) br_fill(br);
    if (br->bits_in_buf < n) { br->err = true; return; }
    br_consume(br, n);
}

static inline int br_decode_huff(bit_reader_t *br, const huff_tbl_t *t)
{
    if (br->bits_in_buf < 16) br_fill(br);
    if (br->bits_in_buf == 0) { br->err = true; return -1; }

    /* Fast path: <= 8 bit code via single LUT lookup (95%+ of all JPEG symbols) */
    uint8_t top8 = (uint8_t)(br->bitbuf >> 24);
    uint8_t flen = t->fast_len[top8];
    if (flen > 0 && flen <= br->bits_in_buf) {
        br_consume(br, flen);
        return t->fast_sym[top8];
    }

    /* Slow path: 9..16 bit code */
    int32_t code = (int32_t)(br->bitbuf >> 24);
    for (int l = 9; l <= 16; l++) {
        if (br->bits_in_buf < l) { br->err = true; return -1; }
        code = (int32_t)(br->bitbuf >> (32 - l));
        if (t->maxcode[l] >= 0 && code <= t->maxcode[l]) {
            int idx = code + t->valoffset[l];
            if (idx < 0 || idx >= 256) { br->err = true; return -1; }
            br_consume(br, l);
            return t->huffval[idx];
        }
    }
    br->err = true;
    return -1;
}

typedef struct {
    int     rem_used;     /* 0..7 bits consumed in cur_byte */
    uint8_t cur_byte;     /* valid when rem_used > 0 */
    size_t  cur_byte_pos; /* offset of cur_byte (or next byte if rem_used==0) */
    size_t  next_pos;     /* offset of first complete unread byte */
} br_cp_t;

static inline br_cp_t br_checkpoint(const bit_reader_t *br)
{
    br_cp_t cp = {0};
    if (br->q_head == br->q_tail) {
        cp.rem_used     = 0;
        cp.cur_byte_pos = br->pos;
        cp.next_pos     = br->pos;
    } else if (br->head_rem == 8) {
        size_t p = br->q[br->q_head & 3].start_pos;
        cp.rem_used     = 0;
        cp.cur_byte_pos = p;
        cp.next_pos     = p;
    } else {
        const br_byte_t *b = &br->q[br->q_head & 3];
        cp.rem_used     = 8 - br->head_rem;
        cp.cur_byte     = b->val;
        cp.cur_byte_pos = b->start_pos;
        cp.next_pos     = b->end_pos;
    }
    return cp;
}

static inline int16_t jpg_extend(int32_t v, int n)
{
    if (n == 0) return 0;
    if (v < (1 << (n - 1))) return (int16_t)(v - ((1 << n) - 1));
    return (int16_t)v;
}

static inline bool decode_block_skip(bit_reader_t *br, int16_t *dc_pred,
                                     const huff_tbl_t *dc_t, const huff_tbl_t *ac_t)
{
    int c = br_decode_huff(br, dc_t);
    if (c < 0 || c > 15) return false;
    if (c) {
        int16_t diff = jpg_extend(br_read_bits(br, c), c);
        *dc_pred = (int16_t)(*dc_pred + diff);
    }

    int k = 1;
    while (k < 64) {
        int sym = br_decode_huff(br, ac_t);
        if (sym <= 0) {
            if (sym == 0) break;
            return false;
        }
        if (sym == 0xF0) {
            k += 16;
            continue;
        }
        k += (sym >> 4) + 1;
        br_skip_bits(br, sym & 0x0F);
    }
    return !br->err && k <= 64;
}

static bool decode_block_keep(bit_reader_t *br, int16_t *dc_pred,
                              const huff_tbl_t *dc_t, const huff_tbl_t *ac_t,
                              int16_t zz_out[64])
{
    int c = br_decode_huff(br, dc_t);
    if (c < 0 || c > 15 || br->err) return false;
    int16_t diff = c ? jpg_extend(br_read_bits(br, c), c) : 0;
    if (br->err) return false;
    int16_t dc = (int16_t)(*dc_pred + diff);
    *dc_pred = dc;

    memset(zz_out, 0, 64 * sizeof(int16_t));
    zz_out[0] = dc;

    int k = 1;
    while (k < 64) {
        int sym = br_decode_huff(br, ac_t);
        if (sym < 0 || br->err) return false;
        if (sym == 0x00) break;
        if (sym == 0xF0) {
            k += 16;
            continue;
        }
        int run = sym >> 4;
        int sz  = sym & 0x0F;
        k += run;
        if (k >= 64) return false;
        int16_t v = sz ? jpg_extend(br_read_bits(br, sz), sz) : 0;
        if (br->err) return false;
        zz_out[k] = v;
        k++;
    }
    return !br->err;
}

static inline bool skip_mcu_422(bit_reader_t *br, int16_t *dy, int16_t *dcb, int16_t *dcr, const jpg_hdr_t *h)
{
    return decode_block_skip(br, dy,  &h->dc[0], &h->ac[0]) &&
           decode_block_skip(br, dy,  &h->dc[0], &h->ac[0]) &&
           decode_block_skip(br, dcb, &h->dc[1], &h->ac[1]) &&
           decode_block_skip(br, dcr, &h->dc[1], &h->ac[1]);
}

/* ---------- Fast BitWriter (with 0xFF 0x00 stuffing) ---------- */
typedef struct {
    uint8_t *buf;
    size_t   cap;
    size_t   len;
    uint8_t  cur;
    int      nbits;
    bool     err;
    bool     count_only;
} bit_writer_t;

static inline void bw_put_bits(bit_writer_t *bw, uint32_t val, int n)
{
    if (bw->count_only) {
        bw->nbits = (bw->nbits + n) & 7;
        return;
    }
    for (int k = n - 1; k >= 0; k--) {
        bw->cur = (uint8_t)((bw->cur << 1) | ((val >> k) & 1U));
        bw->nbits++;
        if (bw->nbits == 8) {
            if (bw->len + 2 > bw->cap) {
                bw->err = true;
                return;
            }
            bw->buf[bw->len++] = bw->cur;
            if (bw->cur == 0xFF) {
                bw->buf[bw->len++] = 0x00;
            }
            bw->cur = 0;
            bw->nbits = 0;
        }
    }
}

static inline int val_category(int16_t v, uint16_t *bits_out)
{
    if (v == 0) { *bits_out = 0; return 0; }
    int av = (v < 0) ? -v : v;
    int c = 0;
    while (av > 0) { av >>= 1; c++; }
    *bits_out = (uint16_t)((v > 0) ? v : ((1 << c) - 1 + v));
    return c;
}

static int16_t encode_block(bit_writer_t *bw, const int16_t zz[64], int16_t dc_pred,
                            const huff_tbl_t *dc_t, const huff_tbl_t *ac_t)
{
    int16_t diff = (int16_t)(zz[0] - dc_pred);
    uint16_t bits = 0;
    int c = val_category(diff, &bits);
    if (c > 15 || dc_t->enc_len[c] == 0) { bw->err = true; return zz[0]; }
    bw_put_bits(bw, dc_t->enc_code[c], dc_t->enc_len[c]);
    if (c) bw_put_bits(bw, bits, c);

    int last = 63;
    while (last > 0 && zz[last] == 0) last--;

    int zrun = 0;
    for (int k = 1; k <= last; k++) {
        int16_t v = zz[k];
        if (v == 0) {
            zrun++;
        } else {
            while (zrun >= 16) {
                bw_put_bits(bw, ac_t->enc_code[0xF0], ac_t->enc_len[0xF0]);
                zrun -= 16;
            }
            int ac_c = val_category(v, &bits);
            uint8_t sym = (uint8_t)((zrun << 4) | ac_c);
            if (ac_t->enc_len[sym] == 0) { bw->err = true; return zz[0]; }
            bw_put_bits(bw, ac_t->enc_code[sym], ac_t->enc_len[sym]);
            bw_put_bits(bw, bits, ac_c);
            zrun = 0;
        }
    }
    if (last < 63) {
        bw_put_bits(bw, ac_t->enc_code[0x00], ac_t->enc_len[0x00]);
    }
    return zz[0];
}

/* ---------- Fast separable 8x8 FDCT (runs ONLY once per second!) ---------- */
static float s_cos[8][8];
static bool  s_cos_ready = false;

static void init_cos(void)
{
    if (s_cos_ready) return;
    const float pi = 3.14159265358979323846f;
    for (int u = 0; u < 8; u++) {
        float cu = (u == 0) ? 0.35355339f : 0.5f;
        for (int x = 0; x < 8; x++) {
            s_cos[u][x] = cu * cosf((float)((2 * x + 1) * u) * pi / 16.0f);
        }
    }
    s_cos_ready = true;
}

static void fdct8x8_quant(const uint8_t *strip, int stride, int x0, int y0,
                          const uint8_t qt_zz[64], int16_t zz_out[64])
{
    float tmp[8][8];
    for (int y = 0; y < 8; y++) {
        const uint8_t *row = strip + (y0 + y) * stride + x0;
        for (int u = 0; u < 8; u++) {
            float s = 0.0f;
            for (int x = 0; x < 8; x++) {
                s += ((float)row[x] - 128.0f) * s_cos[u][x];
            }
            tmp[y][u] = s;
        }
    }
    float dct[64];
    for (int v = 0; v < 8; v++) {
        for (int u = 0; u < 8; u++) {
            float s = 0.0f;
            for (int y = 0; y < 8; y++) {
                s += tmp[y][u] * s_cos[v][y];
            }
            dct[v * 8 + u] = s;
        }
    }
    for (int k = 0; k < 64; k++) {
        float q = (float)(qt_zz[k] ? qt_zz[k] : 1);
        float val = dct[s_zz[k]] / q;
        zz_out[k] = (int16_t)((val >= 0.0f) ? (val + 0.5f) : (val - 0.5f));
    }
}

/* ---------- Cached quantized DCT blocks for top-left & bottom-right boxes ---------- */
typedef struct {
    bool     valid;
    char     top_text[44];
    int      top_mcus;
    int      sig_bars;   /* -1=hidden, 0..3 */
    int      vpn_mode;   /* 0=hidden, 1=gray(down), 2=white(up) */
    int      br_mcus;
    uint8_t  y_qt[64];
    int16_t  black_dc_y;
    int16_t  top_y[2][OSD_MAX_TOP_MCUS * 2][64];
    int16_t  br_y[2][OSD_MAX_BR_MCUS * 2][64];
    uint8_t  pad_k1[8];
    uint8_t  pad_k2[8];
} osd_cache_t;

static osd_cache_t       s_cache;
static jpg_hdr_t         s_hdr;
static uint8_t           s_top_pix[OSD_BOX_H * OSD_MAX_TOP_W];
static uint8_t           s_br_pix[OSD_BOX_H * OSD_MAX_BR_W];
static SemaphoreHandle_t s_osd_mtx = NULL;

void app_osd_init(void)
{
    init_cos();
    if (!s_osd_mtx) {
        s_osd_mtx = xSemaphoreCreateMutex();
    }
}

static int pad_block_rem(const huff_tbl_t *dc_t, const huff_tbl_t *ac_t,
                         int16_t black_dc, int k1, int k2)
{
    int16_t z[64] = {0};
    z[0] = black_dc;
    if (k1 > 0) z[k1] = -1;
    if (k2 > 0) z[k2] = -1;
    bit_writer_t bw = { .count_only = true };
    encode_block(&bw, z, black_dc, dc_t, ac_t);
    return bw.err ? -1 : bw.nbits;
}

static void render_br_box(int sig_bars, int vpn_mode, int br_mcus)
{
    memset(s_br_pix, 0, sizeof(s_br_pix));
    if (sig_bars < 0) return;

    int box_w = br_mcus * 16;
    /* Keep leftmost 8px (Y0 of first BR MCU) pure black for invisible bit-alignment pad!
     * Right-align icon + optional "VPN" cleanly 3px from right edge. */
    int content_w = 16 + ((vpn_mode > 0) ? (5 + 32) : 0);
    int ix = box_w - 3 - content_w;
    if (ix < 8) ix = 8;

    static const int y_top[3] = { 10, 6, 2 };
    for (int b = 0; b < 3; b++) {
        uint8_t col = (b < sig_bars) ? 245 : 70;
        int bx = ix + b * 6;
        for (int y = y_top[b]; y < 14; y++) {
            for (int dx = 0; dx < 4; dx++) {
                s_br_pix[y * OSD_MAX_BR_W + bx + dx] = col;
            }
        }
    }

    if (vpn_mode > 0) {
        uint8_t vpn_col = (vpn_mode == 2) ? 245 : 115; /* bright white when UP, gray when not connected */
        draw_text_2x(s_br_pix, OSD_MAX_BR_W, ix + 21, box_w - 2, "VPN", vpn_col);
    }
}

static bool rebuild_cache(const jpg_hdr_t *hdr, const char *top_txt, int top_mcus,
                          int sig_bars, int vpn_mode, int br_mcus)
{
    init_cos();
    const uint8_t *yqt = hdr->dqt[hdr->y_qt];
    int16_t black_dc_y = (int16_t)lroundf(-1024.0f / (float)(yqt[0] ? yqt[0] : 1));

    /* 1. Top-left box: keep rightmost 8px pure black for alignment */
    memset(s_top_pix, 0, sizeof(s_top_pix));
    draw_text_2x(s_top_pix, OSD_MAX_TOP_W, 4, top_mcus * 16 - 8, top_txt, 245);
    for (int row = 0; row < 2; row++) {
        for (int bx = 0; bx < top_mcus * 2; bx++) {
            fdct8x8_quant(s_top_pix, OSD_MAX_TOP_W, bx * 8, row * 8, yqt, s_cache.top_y[row][bx]);
        }
    }

    /* 2. Bottom-right box (when enabled) */
    if (sig_bars >= 0 && br_mcus > 0) {
        render_br_box(sig_bars, vpn_mode, br_mcus);
        for (int row = 0; row < 2; row++) {
            for (int bx = 0; bx < br_mcus * 2; bx++) {
                fdct8x8_quant(s_br_pix, OSD_MAX_BR_W, bx * 8, row * 8, yqt, s_cache.br_y[row][bx]);
            }
        }
    }

    /* 3. Precompute O(1) bit-alignment lookup table for pure black blocks */
    memset(s_cache.pad_k1, 0xFF, sizeof(s_cache.pad_k1));
    memset(s_cache.pad_k2, 0xFF, sizeof(s_cache.pad_k2));
    int base_rem = pad_block_rem(&hdr->dc[0], &hdr->ac[0], black_dc_y, 0, 0);
    if (base_rem >= 0) {
        s_cache.pad_k1[0] = 0;
        s_cache.pad_k2[0] = 0;
    }
    for (int k1 = 50; k1 <= 63; k1++) {
        int r = pad_block_rem(&hdr->dc[0], &hdr->ac[0], black_dc_y, k1, 0);
        if (r >= 0) {
            int d = (r - base_rem) & 7;
            if (s_cache.pad_k1[d] == 0xFF) {
                s_cache.pad_k1[d] = (uint8_t)k1;
                s_cache.pad_k2[d] = 0;
            }
        }
    }
    for (int k1 = 50; k1 <= 62; k1++) {
        for (int k2 = k1 + 1; k2 <= 63; k2++) {
            int r = pad_block_rem(&hdr->dc[0], &hdr->ac[0], black_dc_y, k1, k2);
            if (r >= 0) {
                int d = (r - base_rem) & 7;
                if (s_cache.pad_k1[d] == 0xFF) {
                    s_cache.pad_k1[d] = (uint8_t)k1;
                    s_cache.pad_k2[d] = (uint8_t)k2;
                }
            }
        }
    }
    for (int d = 0; d < 8; d++) {
        if (s_cache.pad_k1[d] == 0xFF) return false;
    }

    strlcpy(s_cache.top_text, top_txt, sizeof(s_cache.top_text));
    s_cache.top_mcus   = top_mcus;
    s_cache.sig_bars   = sig_bars;
    s_cache.vpn_mode   = vpn_mode;
    s_cache.br_mcus    = br_mcus;
    memcpy(s_cache.y_qt, yqt, 64);
    s_cache.black_dc_y = black_dc_y;
    s_cache.valid      = true;
    return true;
}

static int rssi_to_bars(bool show_status, bool wifi_ok, int8_t rssi_dbm)
{
    if (!show_status) return -1;
    if (!wifi_ok || rssi_dbm >= 0 || rssi_dbm < -82) return 0;
    if (rssi_dbm < -72) return 1;
    if (rssi_dbm < -60) return 2;
    return 3;
}

static void format_top_text(int8_t tz_offset_hours, const char *hostname,
                            int max_chars, char *out, size_t cap)
{
    char ts[24];
    time_t now = time(NULL);
    if (now > 1700000000) {
        time_t local = now + (time_t)tz_offset_hours * 3600;
        struct tm tm;
        gmtime_r(&local, &tm);
        snprintf(ts, sizeof(ts), "%04u-%02u-%02u %02u:%02u:%02u",
                 (unsigned)((tm.tm_year + 1900) % 10000),
                 (unsigned)((tm.tm_mon + 1) % 100),
                 (unsigned)(tm.tm_mday % 100),
                 (unsigned)(tm.tm_hour % 100),
                 (unsigned)(tm.tm_min % 100),
                 (unsigned)(tm.tm_sec % 100));
    } else {
        int64_t s = esp_timer_get_time() / 1000000LL;
        int hh = (int)((s / 3600) % 100);
        int mm = (int)((s / 60) % 60);
        int ss = (int)(s % 60);
        snprintf(ts, sizeof(ts), "UP %02d:%02d:%02d", hh, mm, ss);
    }

    if (hostname && hostname[0]) {
        snprintf(out, cap, "%s %s", ts, hostname);
    } else {
        strlcpy(out, ts, cap);
    }

    size_t n = strlen(out);
    if (max_chars > 0 && (int)n > max_chars) {
        out[max_chars] = '\0';
        n = (size_t)max_chars;
    }
    for (size_t i = 0; i < n; i++) {
        out[i] = (char)toupper((unsigned char)out[i]);
    }
}

/* Emit top-left 4:2:2 box row (bit-aligned on rightmost pure-black Y1 of last box MCU) */
static bool emit_top_422_row(bit_writer_t *bw, int row_idx, int top_mcus,
                             int16_t start_dc_y, int16_t start_dc_cb, int16_t start_dc_cr,
                             const int16_t sp_y[2][64], const int16_t sp_cb[64], const int16_t sp_cr[64],
                             br_cp_t cp)
{
    int16_t zero_c[64]  = {0};
    int16_t black_y[64] = {0};
    black_y[0] = s_cache.black_dc_y;

    int16_t py = start_dc_y, pcb = start_dc_cb, pcr = start_dc_cr;
    for (int col = 0; col < top_mcus; col++) {
        py = encode_block(bw, s_cache.top_y[row_idx][col * 2], py, &s_hdr.dc[0], &s_hdr.ac[0]);
        if (col == top_mcus - 1) break;
        py  = encode_block(bw, s_cache.top_y[row_idx][col * 2 + 1], py, &s_hdr.dc[0], &s_hdr.ac[0]);
        pcb = encode_block(bw, zero_c, pcb, &s_hdr.dc[1], &s_hdr.ac[1]);
        pcr = encode_block(bw, zero_c, pcr, &s_hdr.dc[1], &s_hdr.ac[1]);
        if (bw->err) return false;
    }

    bit_writer_t cnt = { .nbits = bw->nbits, .count_only = true };
    int16_t tpy = encode_block(&cnt, black_y, py, &s_hdr.dc[0], &s_hdr.ac[0]);
    encode_block(&cnt, zero_c, pcb, &s_hdr.dc[1], &s_hdr.ac[1]);
    encode_block(&cnt, zero_c, pcr, &s_hdr.dc[1], &s_hdr.ac[1]);
    tpy = encode_block(&cnt, sp_y[0], tpy, &s_hdr.dc[0], &s_hdr.ac[0]);
    encode_block(&cnt, sp_y[1], tpy, &s_hdr.dc[0], &s_hdr.ac[0]);
    encode_block(&cnt, sp_cb, 0, &s_hdr.dc[1], &s_hdr.ac[1]);
    encode_block(&cnt, sp_cr, 0, &s_hdr.dc[1], &s_hdr.ac[1]);
    if (cnt.err) return false;

    int delta = (cp.rem_used - cnt.nbits) & 7;
    if (s_cache.pad_k1[delta] > 0) black_y[s_cache.pad_k1[delta]] = -1;
    if (s_cache.pad_k2[delta] > 0) black_y[s_cache.pad_k2[delta]] = -1;

    py  = encode_block(bw, black_y, py, &s_hdr.dc[0], &s_hdr.ac[0]);
    pcb = encode_block(bw, zero_c, pcb, &s_hdr.dc[1], &s_hdr.ac[1]);
    pcr = encode_block(bw, zero_c, pcr, &s_hdr.dc[1], &s_hdr.ac[1]);
    py  = encode_block(bw, sp_y[0], py, &s_hdr.dc[0], &s_hdr.ac[0]);
    py  = encode_block(bw, sp_y[1], py, &s_hdr.dc[0], &s_hdr.ac[0]);
    encode_block(bw, sp_cb, 0, &s_hdr.dc[1], &s_hdr.ac[1]);
    encode_block(bw, sp_cr, 0, &s_hdr.dc[1], &s_hdr.ac[1]);
    if (bw->err || bw->nbits != cp.rem_used) return false;

    if (cp.rem_used > 0) {
        if (bw->len + 2 > bw->cap) return false;
        uint8_t low_mask = (uint8_t)((1U << (8 - cp.rem_used)) - 1U);
        uint8_t stitched = (uint8_t)((bw->cur << (8 - cp.rem_used)) | (cp.cur_byte & low_mask));
        bw->buf[bw->len++] = stitched;
        if (stitched == 0xFF) bw->buf[bw->len++] = 0x00;
        bw->cur = 0;
        bw->nbits = 0;
    }
    return true;
}

/* Emit bottom-right 4:2:2 Row H-2 box (bit-aligned on leftmost pure-black Y0 of first BR MCU!),
 * followed by re-encoded splice MCU (Row H-1 Col 0), stitching into Row H-1 Col 1. */
static bool emit_br_422_row0(bit_writer_t *bw, int br_mcus,
                             int16_t start_dc_y, int16_t start_dc_cb, int16_t start_dc_cr,
                             const int16_t sp_y[2][64], const int16_t sp_cb[64], const int16_t sp_cr[64],
                             br_cp_t cp)
{
    int16_t zero_c[64]  = {0};
    int16_t black_y[64] = {0};
    black_y[0] = s_cache.black_dc_y;

    /* Count base bit remainder with unpadded pure-black Y0 on col 0 of BR box */
    bit_writer_t cnt = { .nbits = bw->nbits, .count_only = true };
    int16_t tpy = start_dc_y, tcb = start_dc_cb, tcr = start_dc_cr;
    for (int col = 0; col < br_mcus; col++) {
        tpy = encode_block(&cnt, (col == 0) ? black_y : s_cache.br_y[0][col * 2], tpy, &s_hdr.dc[0], &s_hdr.ac[0]);
        tpy = encode_block(&cnt, s_cache.br_y[0][col * 2 + 1], tpy, &s_hdr.dc[0], &s_hdr.ac[0]);
        tcb = encode_block(&cnt, zero_c, tcb, &s_hdr.dc[1], &s_hdr.ac[1]);
        tcr = encode_block(&cnt, zero_c, tcr, &s_hdr.dc[1], &s_hdr.ac[1]);
    }
    tpy = encode_block(&cnt, sp_y[0], tpy, &s_hdr.dc[0], &s_hdr.ac[0]);
    tpy = encode_block(&cnt, sp_y[1], tpy, &s_hdr.dc[0], &s_hdr.ac[0]);
    encode_block(&cnt, sp_cb, 0, &s_hdr.dc[1], &s_hdr.ac[1]);
    encode_block(&cnt, sp_cr, 0, &s_hdr.dc[1], &s_hdr.ac[1]);
    if (cnt.err) return false;

    int delta = (cp.rem_used - cnt.nbits) & 7;
    if (s_cache.pad_k1[delta] > 0) black_y[s_cache.pad_k1[delta]] = -1;
    if (s_cache.pad_k2[delta] > 0) black_y[s_cache.pad_k2[delta]] = -1;

    int16_t py = start_dc_y, pcb = start_dc_cb, pcr = start_dc_cr;
    for (int col = 0; col < br_mcus; col++) {
        py  = encode_block(bw, (col == 0) ? black_y : s_cache.br_y[0][col * 2], py, &s_hdr.dc[0], &s_hdr.ac[0]);
        py  = encode_block(bw, s_cache.br_y[0][col * 2 + 1], py, &s_hdr.dc[0], &s_hdr.ac[0]);
        pcb = encode_block(bw, zero_c, pcb, &s_hdr.dc[1], &s_hdr.ac[1]);
        pcr = encode_block(bw, zero_c, pcr, &s_hdr.dc[1], &s_hdr.ac[1]);
    }
    py = encode_block(bw, sp_y[0], py, &s_hdr.dc[0], &s_hdr.ac[0]);
    py = encode_block(bw, sp_y[1], py, &s_hdr.dc[0], &s_hdr.ac[0]);
    encode_block(bw, sp_cb, 0, &s_hdr.dc[1], &s_hdr.ac[1]);
    encode_block(bw, sp_cr, 0, &s_hdr.dc[1], &s_hdr.ac[1]);
    if (bw->err || bw->nbits != cp.rem_used) return false;

    if (cp.rem_used > 0) {
        if (bw->len + 2 > bw->cap) return false;
        uint8_t low_mask = (uint8_t)((1U << (8 - cp.rem_used)) - 1U);
        uint8_t stitched = (uint8_t)((bw->cur << (8 - cp.rem_used)) | (cp.cur_byte & low_mask));
        bw->buf[bw->len++] = stitched;
        if (stitched == 0xFF) bw->buf[bw->len++] = 0x00;
        bw->cur = 0;
        bw->nbits = 0;
    }
    return true;
}

/* Emit bottom-right 4:2:2 Row H-1 (the VERY LAST MCUs of the JPEG!) + flush 1-bits + EOI FF D9 */
static bool emit_br_422_row1_eoi(bit_writer_t *bw, int br_mcus,
                                 int16_t start_dc_y, int16_t start_dc_cb, int16_t start_dc_cr)
{
    int16_t zero_c[64] = {0};
    int16_t py = start_dc_y, pcb = start_dc_cb, pcr = start_dc_cr;
    for (int col = 0; col < br_mcus; col++) {
        py  = encode_block(bw, s_cache.br_y[1][col * 2],     py,  &s_hdr.dc[0], &s_hdr.ac[0]);
        py  = encode_block(bw, s_cache.br_y[1][col * 2 + 1], py,  &s_hdr.dc[0], &s_hdr.ac[0]);
        pcb = encode_block(bw, zero_c,                       pcb, &s_hdr.dc[1], &s_hdr.ac[1]);
        pcr = encode_block(bw, zero_c,                       pcr, &s_hdr.dc[1], &s_hdr.ac[1]);
        if (bw->err) return false;
    }
    /* Pad remaining bits with 1s per JPEG spec */
    if (bw->nbits > 0) {
        int pad = 8 - bw->nbits;
        bw_put_bits(bw, (1U << pad) - 1U, pad);
    }
    if (bw->err || bw->len + 2 > bw->cap) return false;
    bw->buf[bw->len++] = 0xFF;
    bw->buf[bw->len++] = 0xD9;
    return true;
}

void app_osd_patch_jpeg(const uint8_t *jpg, size_t jpg_len,
                        bool enable, int8_t tz_offset_hours, const char *hostname,
                        bool show_status, bool wifi_ok, int8_t rssi_dbm,
                        bool wg_enable, bool wg_up,
                        app_osd_frame_t *out)
{
    out->prefix_len = 0;
    out->mid        = jpg;
    out->mid_len    = jpg_len;
    out->suffix_len = 0;

    if (!enable || !jpg || jpg_len < 128) return;
    if (!s_osd_mtx) app_osd_init();

    xSemaphoreTake(s_osd_mtx, portMAX_DELAY);

    if (!parse_jpg_headers(jpg, jpg_len, &s_hdr) || s_hdr.sos_end + 128 >= APP_OSD_PREFIX_MAX) {
        xSemaphoreGive(s_osd_mtx);
        return;
    }

    int mcu_w = (s_hdr.width + 15) / 16;
    int mcu_h = (s_hdr.v_samp == 1) ? ((s_hdr.height + 7) / 8) : ((s_hdr.height + 15) / 16);

    int max_top_mcus = mcu_w - 2;
    if (max_top_mcus > OSD_MAX_TOP_MCUS) max_top_mcus = OSD_MAX_TOP_MCUS;
    if (max_top_mcus < 8) {
        xSemaphoreGive(s_osd_mtx);
        return;
    }
    int max_chars = (max_top_mcus * 16 - 12) / OSD_CHAR_PITCH;

    char top_txt[44];
    format_top_text(tz_offset_hours, hostname, max_chars, top_txt, sizeof(top_txt));
    int text_px  = 4 + (int)strlen(top_txt) * OSD_CHAR_PITCH + 8;
    int top_mcus = (text_px + 15) / 16;
    if (top_mcus > max_top_mcus) top_mcus = max_top_mcus;
    if (top_mcus < 8) top_mcus = 8;

    int sig_bars = rssi_to_bars(show_status, wifi_ok, rssi_dbm);
    int vpn_mode = (show_status && wg_enable) ? (wg_up ? 2 : 1) : 0;
    int br_mcus  = (sig_bars >= 0) ? ((vpn_mode > 0) ? 4 : 2) : 0;
    if (s_hdr.v_samp != 1 || mcu_h < 5 || mcu_w <= br_mcus + 2) {
        /* Bottom-right splice uses 4:2:2 layout (OV3660 native) */
        sig_bars = -1;
        vpn_mode = 0;
        br_mcus  = 0;
    }

    if (!s_cache.valid ||
        s_cache.top_mcus != top_mcus ||
        s_cache.sig_bars != sig_bars ||
        s_cache.vpn_mode != vpn_mode ||
        s_cache.br_mcus  != br_mcus ||
        strcmp(s_cache.top_text, top_txt) != 0 ||
        memcmp(s_cache.y_qt, s_hdr.dqt[s_hdr.y_qt], 64) != 0) {
        if (!rebuild_cache(&s_hdr, top_txt, top_mcus, sig_bars, vpn_mode, br_mcus)) {
            xSemaphoreGive(s_osd_mtx);
            return;
        }
    }

    bit_reader_t br = { .buf = jpg, .len = jpg_len, .pos = s_hdr.sos_end };
    int16_t dc_y = 0, dc_cb = 0, dc_cr = 0;

    if (s_hdr.v_samp == 1) {
        /* ===== 1. TOP-LEFT BOX (Rows 0..1, cols 0..top_mcus-1) ===== */
        for (int c = 0; c < top_mcus; c++) {
            if (!skip_mcu_422(&br, &dc_y, &dc_cb, &dc_cr, &s_hdr)) { xSemaphoreGive(s_osd_mtx); return; }
        }
        int16_t r0_sp_y[2][64], r0_sp_cb[64], r0_sp_cr[64];
        if (!decode_block_keep(&br, &dc_y,  &s_hdr.dc[0], &s_hdr.ac[0], r0_sp_y[0]) ||
            !decode_block_keep(&br, &dc_y,  &s_hdr.dc[0], &s_hdr.ac[0], r0_sp_y[1]) ||
            !decode_block_keep(&br, &dc_cb, &s_hdr.dc[1], &s_hdr.ac[1], r0_sp_cb) ||
            !decode_block_keep(&br, &dc_cr, &s_hdr.dc[1], &s_hdr.ac[1], r0_sp_cr)) {
            xSemaphoreGive(s_osd_mtx); return;
        }
        br_cp_t cp_r0_sp = br_checkpoint(&br);

        for (int c = top_mcus + 1; c < mcu_w; c++) {
            if (!skip_mcu_422(&br, &dc_y, &dc_cb, &dc_cr, &s_hdr)) { xSemaphoreGive(s_osd_mtx); return; }
        }
        int16_t r0_end_dc_y = dc_y, r0_end_dc_cb = dc_cb, r0_end_dc_cr = dc_cr;
        br_cp_t cp_r0_end = br_checkpoint(&br);
        size_t r0_mid_beg = cp_r0_sp.next_pos;
        size_t r0_mid_end = (cp_r0_end.rem_used > 0) ? cp_r0_end.cur_byte_pos : cp_r0_end.next_pos;
        if (r0_mid_end < r0_mid_beg) { xSemaphoreGive(s_osd_mtx); return; }
        size_t r0_mid_len = r0_mid_end - r0_mid_beg;

        for (int c = 0; c < top_mcus; c++) {
            if (!skip_mcu_422(&br, &dc_y, &dc_cb, &dc_cr, &s_hdr)) { xSemaphoreGive(s_osd_mtx); return; }
        }
        int16_t r1_sp_y[2][64], r1_sp_cb[64], r1_sp_cr[64];
        if (!decode_block_keep(&br, &dc_y,  &s_hdr.dc[0], &s_hdr.ac[0], r1_sp_y[0]) ||
            !decode_block_keep(&br, &dc_y,  &s_hdr.dc[0], &s_hdr.ac[0], r1_sp_y[1]) ||
            !decode_block_keep(&br, &dc_cb, &s_hdr.dc[1], &s_hdr.ac[1], r1_sp_cb) ||
            !decode_block_keep(&br, &dc_cr, &s_hdr.dc[1], &s_hdr.ac[1], r1_sp_cr)) {
            xSemaphoreGive(s_osd_mtx); return;
        }
        br_cp_t cp_r1_sp = br_checkpoint(&br);
        size_t mid_start = cp_r1_sp.next_pos;
        if (mid_start > jpg_len) { xSemaphoreGive(s_osd_mtx); return; }

        /* Build prefix (Header + Row0 box + Row0 right + Row1 box) */
        memcpy(out->prefix, jpg, s_hdr.sos_end);
        bit_writer_t bw = { .buf = out->prefix, .cap = APP_OSD_PREFIX_MAX, .len = s_hdr.sos_end };
        if (!emit_top_422_row(&bw, 0, top_mcus, 0, 0, 0, r0_sp_y, r0_sp_cb, r0_sp_cr, cp_r0_sp)) {
            xSemaphoreGive(s_osd_mtx); return;
        }
        if (bw.len + r0_mid_len + 128 > bw.cap) { xSemaphoreGive(s_osd_mtx); return; }
        if (r0_mid_len > 0) {
            memcpy(bw.buf + bw.len, jpg + r0_mid_beg, r0_mid_len);
            bw.len += r0_mid_len;
        }
        if (cp_r0_end.rem_used > 0) {
            bw.cur   = (uint8_t)(cp_r0_end.cur_byte >> (8 - cp_r0_end.rem_used));
            bw.nbits = cp_r0_end.rem_used;
        }
        if (!emit_top_422_row(&bw, 1, top_mcus, r0_end_dc_y, r0_end_dc_cb, r0_end_dc_cr,
                              r1_sp_y, r1_sp_cb, r1_sp_cr, cp_r1_sp)) {
            xSemaphoreGive(s_osd_mtx); return;
        }

        size_t prefix_len = bw.len;

        /* ===== 2. BOTTOM-RIGHT BOX (Rows H-2 & H-1, last br_mcus cols) ===== */
        if (br_mcus == 0) {
            xSemaphoreGive(s_osd_mtx);
            out->prefix_len = prefix_len;
            out->mid        = jpg + mid_start;
            out->mid_len    = jpg_len - mid_start;
            out->suffix_len = 0;
            return;
        }

        /* Fast-skip from Row 1 Col (top_mcus+1) up to Row (mcu_h-2) Col (mcu_w-br_mcus-1) */
        int mcus_to_br0 = (mcu_w - (top_mcus + 1))             /* rest of Row 1 */
                        + (mcu_h - 4) * mcu_w                  /* Rows 2 .. H-3 */
                        + (mcu_w - br_mcus);                   /* Row H-2 cols 0 .. W-br-1 */
        for (int m = 0; m < mcus_to_br0; m++) {
            if (!skip_mcu_422(&br, &dc_y, &dc_cb, &dc_cr, &s_hdr)) {
                /* Fallback: keep top-left OSD cleanly */
                xSemaphoreGive(s_osd_mtx);
                out->prefix_len = prefix_len;
                out->mid        = jpg + mid_start;
                out->mid_len    = jpg_len - mid_start;
                out->suffix_len = 0;
                return;
            }
        }
        int16_t br0_in_y = dc_y, br0_in_cb = dc_cb, br0_in_cr = dc_cr;
        br_cp_t cp_br0_in = br_checkpoint(&br);
        size_t mid_end = (cp_br0_in.rem_used > 0) ? cp_br0_in.cur_byte_pos : cp_br0_in.next_pos;
        if (mid_end < mid_start) {
            xSemaphoreGive(s_osd_mtx);
            out->prefix_len = prefix_len;
            out->mid        = jpg + mid_start;
            out->mid_len    = jpg_len - mid_start;
            out->suffix_len = 0;
            return;
        }

        /* Skip original Row H-2 last br_mcus */
        for (int c = 0; c < br_mcus; c++) {
            if (!skip_mcu_422(&br, &dc_y, &dc_cb, &dc_cr, &s_hdr)) {
                xSemaphoreGive(s_osd_mtx);
                out->prefix_len = prefix_len;
                out->mid        = jpg + mid_start;
                out->mid_len    = jpg_len - mid_start;
                out->suffix_len = 0;
                return;
            }
        }

        /* Decode Row H-1 Col 0 (splice MCU right after Row H-2 BR box) */
        int16_t lr_sp_y[2][64], lr_sp_cb[64], lr_sp_cr[64];
        if (!decode_block_keep(&br, &dc_y,  &s_hdr.dc[0], &s_hdr.ac[0], lr_sp_y[0]) ||
            !decode_block_keep(&br, &dc_y,  &s_hdr.dc[0], &s_hdr.ac[0], lr_sp_y[1]) ||
            !decode_block_keep(&br, &dc_cb, &s_hdr.dc[1], &s_hdr.ac[1], lr_sp_cb) ||
            !decode_block_keep(&br, &dc_cr, &s_hdr.dc[1], &s_hdr.ac[1], lr_sp_cr)) {
            xSemaphoreGive(s_osd_mtx);
            out->prefix_len = prefix_len;
            out->mid        = jpg + mid_start;
            out->mid_len    = jpg_len - mid_start;
            out->suffix_len = 0;
            return;
        }
        br_cp_t cp_lr_sp = br_checkpoint(&br);
        size_t lr_mid_beg = cp_lr_sp.next_pos;

        /* Skip untouched Row H-1 cols 1 .. W-br-1 */
        for (int c = 1; c < mcu_w - br_mcus; c++) {
            if (!skip_mcu_422(&br, &dc_y, &dc_cb, &dc_cr, &s_hdr)) {
                xSemaphoreGive(s_osd_mtx);
                out->prefix_len = prefix_len;
                out->mid        = jpg + mid_start;
                out->mid_len    = jpg_len - mid_start;
                out->suffix_len = 0;
                return;
            }
        }
        int16_t br1_in_y = dc_y, br1_in_cb = dc_cb, br1_in_cr = dc_cr;
        br_cp_t cp_br1_in = br_checkpoint(&br);
        size_t lr_mid_end = (cp_br1_in.rem_used > 0) ? cp_br1_in.cur_byte_pos : cp_br1_in.next_pos;
        if (lr_mid_end < lr_mid_beg) {
            xSemaphoreGive(s_osd_mtx);
            out->prefix_len = prefix_len;
            out->mid        = jpg + mid_start;
            out->mid_len    = jpg_len - mid_start;
            out->suffix_len = 0;
            return;
        }
        size_t lr_mid_len = lr_mid_end - lr_mid_beg;

        /* Build suffix: Row H-2 BR box + splice Row H-1 Col 0 + untouched Row H-1 cols + Row H-1 BR box + FF D9 */
        bit_writer_t sw = { .buf = out->suffix, .cap = APP_OSD_SUFFIX_MAX, .len = 0 };
        if (cp_br0_in.rem_used > 0) {
            sw.cur   = (uint8_t)(cp_br0_in.cur_byte >> (8 - cp_br0_in.rem_used));
            sw.nbits = cp_br0_in.rem_used;
        }
        if (!emit_br_422_row0(&sw, br_mcus, br0_in_y, br0_in_cb, br0_in_cr,
                              lr_sp_y, lr_sp_cb, lr_sp_cr, cp_lr_sp) ||
            sw.len + lr_mid_len + 256 > sw.cap) {
            xSemaphoreGive(s_osd_mtx);
            out->prefix_len = prefix_len;
            out->mid        = jpg + mid_start;
            out->mid_len    = jpg_len - mid_start;
            out->suffix_len = 0;
            return;
        }
        if (lr_mid_len > 0) {
            memcpy(sw.buf + sw.len, jpg + lr_mid_beg, lr_mid_len);
            sw.len += lr_mid_len;
        }
        if (cp_br1_in.rem_used > 0) {
            sw.cur   = (uint8_t)(cp_br1_in.cur_byte >> (8 - cp_br1_in.rem_used));
            sw.nbits = cp_br1_in.rem_used;
        }
        if (!emit_br_422_row1_eoi(&sw, br_mcus, br1_in_y, br1_in_cb, br1_in_cr)) {
            xSemaphoreGive(s_osd_mtx);
            out->prefix_len = prefix_len;
            out->mid        = jpg + mid_start;
            out->mid_len    = jpg_len - mid_start;
            out->suffix_len = 0;
            return;
        }

        xSemaphoreGive(s_osd_mtx);
        out->prefix_len = prefix_len;
        out->mid        = jpg + mid_start;
        out->mid_len    = mid_end - mid_start;
        out->suffix_len = sw.len;
        return;
    } else {
        /* ===== YUV 4:2:0 fallback (top-left box only) ===== */
        for (int c = 0; c < top_mcus; c++) {
            for (int b = 0; b < 4; b++) {
                if (!decode_block_skip(&br, &dc_y, &s_hdr.dc[0], &s_hdr.ac[0])) { xSemaphoreGive(s_osd_mtx); return; }
            }
            if (!decode_block_skip(&br, &dc_cb, &s_hdr.dc[1], &s_hdr.ac[1]) ||
                !decode_block_skip(&br, &dc_cr, &s_hdr.dc[1], &s_hdr.ac[1])) { xSemaphoreGive(s_osd_mtx); return; }
        }
        int16_t sp_y[4][64], sp_cb[64], sp_cr[64];
        for (int b = 0; b < 4; b++) {
            if (!decode_block_keep(&br, &dc_y, &s_hdr.dc[0], &s_hdr.ac[0], sp_y[b])) { xSemaphoreGive(s_osd_mtx); return; }
        }
        if (!decode_block_keep(&br, &dc_cb, &s_hdr.dc[1], &s_hdr.ac[1], sp_cb) ||
            !decode_block_keep(&br, &dc_cr, &s_hdr.dc[1], &s_hdr.ac[1], sp_cr)) { xSemaphoreGive(s_osd_mtx); return; }
        br_cp_t cp = br_checkpoint(&br);
        if (cp.next_pos > jpg_len) { xSemaphoreGive(s_osd_mtx); return; }

        memcpy(out->prefix, jpg, s_hdr.sos_end);
        bit_writer_t bw = { .buf = out->prefix, .cap = APP_OSD_PREFIX_MAX, .len = s_hdr.sos_end };
        int16_t zero_c[64]  = {0};
        int16_t black_y[64] = {0};
        black_y[0] = s_cache.black_dc_y;

        int16_t py = 0, pcb = 0, pcr = 0;
        for (int col = 0; col < top_mcus; col++) {
            py = encode_block(&bw, s_cache.top_y[0][col * 2],     py, &s_hdr.dc[0], &s_hdr.ac[0]);
            py = encode_block(&bw, s_cache.top_y[0][col * 2 + 1], py, &s_hdr.dc[0], &s_hdr.ac[0]);
            py = encode_block(&bw, s_cache.top_y[1][col * 2],     py, &s_hdr.dc[0], &s_hdr.ac[0]);
            if (col == top_mcus - 1) break;
            py  = encode_block(&bw, s_cache.top_y[1][col * 2 + 1], py, &s_hdr.dc[0], &s_hdr.ac[0]);
            pcb = encode_block(&bw, zero_c, pcb, &s_hdr.dc[1], &s_hdr.ac[1]);
            pcr = encode_block(&bw, zero_c, pcr, &s_hdr.dc[1], &s_hdr.ac[1]);
            if (bw.err) { xSemaphoreGive(s_osd_mtx); return; }
        }
        bit_writer_t cnt = { .nbits = bw.nbits, .count_only = true };
        int16_t tpy = encode_block(&cnt, black_y, py, &s_hdr.dc[0], &s_hdr.ac[0]);
        encode_block(&cnt, zero_c, pcb, &s_hdr.dc[1], &s_hdr.ac[1]);
        encode_block(&cnt, zero_c, pcr, &s_hdr.dc[1], &s_hdr.ac[1]);
        for (int b = 0; b < 4; b++) tpy = encode_block(&cnt, sp_y[b], tpy, &s_hdr.dc[0], &s_hdr.ac[0]);
        encode_block(&cnt, sp_cb, 0, &s_hdr.dc[1], &s_hdr.ac[1]);
        encode_block(&cnt, sp_cr, 0, &s_hdr.dc[1], &s_hdr.ac[1]);
        if (cnt.err) { xSemaphoreGive(s_osd_mtx); return; }

        int delta = (cp.rem_used - cnt.nbits) & 7;
        if (s_cache.pad_k1[delta] > 0) black_y[s_cache.pad_k1[delta]] = -1;
        if (s_cache.pad_k2[delta] > 0) black_y[s_cache.pad_k2[delta]] = -1;

        py  = encode_block(&bw, black_y, py, &s_hdr.dc[0], &s_hdr.ac[0]);
        encode_block(&bw, zero_c, pcb, &s_hdr.dc[1], &s_hdr.ac[1]);
        encode_block(&bw, zero_c, pcr, &s_hdr.dc[1], &s_hdr.ac[1]);
        for (int b = 0; b < 4; b++) py = encode_block(&bw, sp_y[b], py, &s_hdr.dc[0], &s_hdr.ac[0]);
        encode_block(&bw, sp_cb, 0, &s_hdr.dc[1], &s_hdr.ac[1]);
        encode_block(&bw, sp_cr, 0, &s_hdr.dc[1], &s_hdr.ac[1]);
        xSemaphoreGive(s_osd_mtx);

        if (bw.err || bw.nbits != cp.rem_used) return;
        if (cp.rem_used > 0) {
            if (bw.len + 2 > bw.cap) return;
            uint8_t low_mask = (uint8_t)((1U << (8 - cp.rem_used)) - 1U);
            uint8_t stitched = (uint8_t)((bw.cur << (8 - cp.rem_used)) | (cp.cur_byte & low_mask));
            bw.buf[bw.len++] = stitched;
            if (stitched == 0xFF) bw.buf[bw.len++] = 0x00;
        }
        out->prefix_len = bw.len;
        out->mid        = jpg + cp.next_pos;
        out->mid_len    = jpg_len - cp.next_pos;
        out->suffix_len = 0;
    }
}
