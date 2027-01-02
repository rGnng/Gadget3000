#include "apps/app_calc.h"
#include "core/fonts.h"
#include "core/theme.h"
#include "ui/ui_shell.h"
#include "hal/hal_audio.h"
#include "hal/hal_input.h"
#include "app_config.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#ifndef M_E
#define M_E  2.71828182845904523536
#endif

#define CALC_EXPR_MAX 160
#define CALC_HIST_MAX 24

typedef struct {
    char expr[CALC_EXPR_MAX];
    char result[48];
    double val;
} calc_hist_t;

static lv_obj_t *s_root      = NULL;
static lv_obj_t *s_lbl_mode  = NULL;
static lv_obj_t *s_lbl_expr  = NULL;
static lv_obj_t *s_lbl_res   = NULL;
static lv_obj_t *s_lbl_hex     = NULL;
static lv_obj_t *s_lbl_bin     = NULL;
static lv_obj_t *s_hist_box    = NULL;
static lv_obj_t *s_lbl_deg_btn = NULL;
static bool      s_res_is_err  = false;

static char        s_expr[CALC_EXPR_MAX] = "";
static char        s_res_str[48]         = "0";
static double      s_ans                 = 0.0;
static double      s_mem                 = 0.0;
static bool        s_deg                 = true;
static bool        s_just_eval           = false;
static calc_hist_t s_hist[CALC_HIST_MAX];
static int         s_hist_n              = 0;

/* ==================== RECURSIVE DESCENT MATH EVALUATOR ==================== */
typedef struct {
    const char *p;
    bool        err;
    char        errmsg[48];
} eval_ctx_t;

static double parse_expr(eval_ctx_t *c);

static void skip_ws(eval_ctx_t *c)
{
    while (*c->p == ' ' || *c->p == '\t') c->p++;
}

static void set_err(eval_ctx_t *c, const char *msg)
{
    if (!c->err) {
        c->err = true;
        snprintf(c->errmsg, sizeof(c->errmsg), "%s", msg);
    }
}

static double to_rad(double x) { return s_deg ? (x * M_PI / 180.0) : x; }
static double from_rad(double x) { return s_deg ? (x * 180.0 / M_PI) : x; }

static double parse_primary(eval_ctx_t *c)
{
    skip_ws(c);
    if (c->err) return 0.0;

    if (*c->p == '(') {
        c->p++;
        double v = parse_expr(c);
        skip_ws(c);
        if (*c->p == ')') c->p++;
        else set_err(c, "Missing ')'");
        return v;
    }

    if (isdigit((unsigned char)*c->p) || *c->p == '.') {
        char *end = NULL;
        double v = strtod(c->p, &end);
        if (end == c->p) { set_err(c, "Bad number"); return 0.0; }
        c->p = end;
        return v;
    }

    if (isalpha((unsigned char)*c->p)) {
        char id[16];
        size_t n = 0;
        while (isalnum((unsigned char)*c->p) && n + 1 < sizeof(id)) {
            id[n++] = (char)tolower((unsigned char)*c->p++);
        }
        id[n] = '\0';

        if (strcmp(id, "pi") == 0)  return M_PI;
        if (strcmp(id, "e") == 0)   return M_E;
        if (strcmp(id, "ans") == 0) return s_ans;

        skip_ws(c);
        double arg = 0.0;
        if (*c->p == '(') {
            c->p++;
            arg = parse_expr(c);
            skip_ws(c);
            if (*c->p == ')') c->p++;
            else set_err(c, "Missing ')'");
        } else {
            arg = parse_primary(c);
        }
        if (c->err) return 0.0;

        if (strcmp(id, "sin") == 0)   return sin(to_rad(arg));
        if (strcmp(id, "cos") == 0)   return cos(to_rad(arg));
        if (strcmp(id, "tan") == 0)   return tan(to_rad(arg));
        if (strcmp(id, "asin") == 0)  return from_rad(asin(arg));
        if (strcmp(id, "acos") == 0)  return from_rad(acos(arg));
        if (strcmp(id, "atan") == 0)  return from_rad(atan(arg));
        if (strcmp(id, "sinh") == 0)  return sinh(arg);
        if (strcmp(id, "cosh") == 0)  return cosh(arg);
        if (strcmp(id, "tanh") == 0)  return tanh(arg);
        if (strcmp(id, "sqrt") == 0)  { if (arg < 0) { set_err(c, "Domain error"); return 0; } return sqrt(arg); }
        if (strcmp(id, "cbrt") == 0)  return cbrt(arg);
        if (strcmp(id, "ln") == 0)    { if (arg <= 0) { set_err(c, "Domain error"); return 0; } return log(arg); }
        if (strcmp(id, "log") == 0)   { if (arg <= 0) { set_err(c, "Domain error"); return 0; } return log10(arg); }
        if (strcmp(id, "log2") == 0)  { if (arg <= 0) { set_err(c, "Domain error"); return 0; } return log2(arg); }
        if (strcmp(id, "exp") == 0)   return exp(arg);
        if (strcmp(id, "abs") == 0)   return fabs(arg);

        set_err(c, "Unknown func");
        return 0.0;
    }

    set_err(c, "Syntax error");
    return 0.0;
}

static double parse_postfix(eval_ctx_t *c)
{
    double v = parse_primary(c);
    while (!c->err) {
        skip_ws(c);
        if (*c->p == '!') {
            c->p++;
            if (v < 0 || v > 170 || fabs(v - round(v)) > 1e-9) {
                set_err(c, "Bad factorial");
                return 0.0;
            }
            double r = 1.0;
            int n = (int)llround(v);
            for (int i = 2; i <= n; i++) r *= (double)i;
            v = r;
        } else {
            break;
        }
    }
    return v;
}

static double parse_unary(eval_ctx_t *c)
{
    skip_ws(c);
    if (*c->p == '+') { c->p++; return parse_unary(c); }
    if (*c->p == '-') { c->p++; return -parse_unary(c); }
    return parse_postfix(c);
}

static double parse_power(eval_ctx_t *c)
{
    double base = parse_unary(c);
    skip_ws(c);
    if (!c->err && *c->p == '^') {
        c->p++;
        double expv = parse_power(c);
        base = pow(base, expv);
    }
    return base;
}

static double parse_term(eval_ctx_t *c)
{
    double v = parse_power(c);
    while (!c->err) {
        skip_ws(c);
        if (*c->p == '*') { c->p++; v *= parse_power(c); }
        else if (*c->p == '/') {
            c->p++;
            double d = parse_power(c);
            if (d == 0.0) { set_err(c, "Div by 0"); return 0.0; }
            v /= d;
        } else if (*c->p == '%') {
            c->p++;
            double d = parse_power(c);
            if (d == 0.0) { set_err(c, "Mod by 0"); return 0.0; }
            v = fmod(v, d);
        } else if (*c->p == '(' || isalpha((unsigned char)*c->p)) {
            /* Implicit multiplication: 2pi, 3(4+5) */
            v *= parse_power(c);
        } else {
            break;
        }
    }
    return v;
}

static double parse_expr(eval_ctx_t *c)
{
    double v = parse_term(c);
    while (!c->err) {
        skip_ws(c);
        if (*c->p == '+')      { c->p++; v += parse_term(c); }
        else if (*c->p == '-') { c->p++; v -= parse_term(c); }
        else break;
    }
    return v;
}

static void fmt_double(double v, char *out, size_t sz)
{
    if (isnan(v))      { snprintf(out, sz, "NaN"); return; }
    if (isinf(v))      { snprintf(out, sz, v < 0 ? "-Inf" : "Inf"); return; }
    if (fabs(v) < 1e-13) v = 0.0;
    snprintf(out, sz, "%.12g", v);
}

static void update_display(void);
static void render_history(void);

static void eval_current(bool record_hist)
{
    if (!s_expr[0]) {
        snprintf(s_res_str, sizeof(s_res_str), "0");
        update_display();
        return;
    }
    eval_ctx_t ctx = { .p = s_expr, .err = false, .errmsg = "" };
    double v = parse_expr(&ctx);
    skip_ws(&ctx);
    if (!ctx.err && *ctx.p != '\0') set_err(&ctx, "Syntax error");

    if (ctx.err) {
        if (record_hist) {
            snprintf(s_res_str, sizeof(s_res_str), "%.44s", ctx.errmsg);
            s_res_is_err = true;
        }
    } else {
        s_res_is_err = false;
        fmt_double(v, s_res_str, sizeof(s_res_str));
        if (record_hist) {
            s_ans = v;
            s_just_eval = true;
            if (s_hist_n >= CALC_HIST_MAX) {
                memmove(&s_hist[0], &s_hist[1], (CALC_HIST_MAX - 1) * sizeof(calc_hist_t));
                s_hist_n = CALC_HIST_MAX - 1;
            }
            snprintf(s_hist[s_hist_n].expr, sizeof(s_hist[0].expr), "%s", s_expr);
            snprintf(s_hist[s_hist_n].result, sizeof(s_hist[0].result), "%s", s_res_str);
            s_hist[s_hist_n].val = v;
            s_hist_n++;
            render_history();
        }
    }
    update_display();
}

static void append_token(const char *tok)
{
    if (s_just_eval) {
        bool is_op = (tok[0] == '+' || tok[0] == '-' || tok[0] == '*' ||
                      tok[0] == '/' || tok[0] == '^' || tok[0] == '%' || tok[0] == '!');
        if (is_op) snprintf(s_expr, sizeof(s_expr), "Ans");
        else       s_expr[0] = '\0';
        s_just_eval = false;
    }
    size_t cur = strlen(s_expr);
    size_t add = strlen(tok);
    if (cur + add < sizeof(s_expr) - 1) {
        memcpy(s_expr + cur, tok, add + 1);
    }
    eval_current(false);
}

static void do_backspace(void)
{
    s_just_eval = false;
    size_t n = strlen(s_expr);
    if (n > 0) s_expr[n - 1] = '\0';
    eval_current(false);
}

static void do_clear(void)
{
    s_expr[0] = '\0';
    snprintf(s_res_str, sizeof(s_res_str), "0");
    s_res_is_err = false;
    s_just_eval = false;
    update_display();
}

static void update_display(void)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    if (s_lbl_mode) {
        if (s_mem != 0.0) {
            char m[64], mval[24];
            fmt_double(s_mem, mval, sizeof(mval));
            snprintf(m, sizeof(m), "%s  |  MEM %s", s_deg ? "DEG" : "RAD", mval);
            lv_label_set_text(s_lbl_mode, m);
        } else {
            lv_label_set_text(s_lbl_mode, s_deg ? "DEG" : "RAD");
        }
    }
    if (s_lbl_deg_btn) lv_label_set_text(s_lbl_deg_btn, s_deg ? "DEG" : "RAD");
    if (s_lbl_expr) lv_label_set_text(s_lbl_expr, s_expr[0] ? s_expr : " ");
    if (s_lbl_res) {
        lv_obj_set_style_text_font(s_lbl_res, s_res_is_err ? f->ui_lg : f->ui_xl, 0);
        lv_obj_set_style_text_color(s_lbl_res, s_res_is_err ? G3K_COL_DANGER : G3K_COL_TEXT, 0);
        lv_label_set_text(s_lbl_res, s_res_str);
    }

    if (s_lbl_hex || s_lbl_bin) {
        bool idle_zero = (!s_expr[0] && s_ans == 0.0);
        eval_ctx_t ctx = { .p = s_expr, .err = false };
        double v = s_expr[0] ? parse_expr(&ctx) : s_ans;
        skip_ws(&ctx);
        if (!idle_zero && !ctx.err && (!s_expr[0] || *ctx.p == '\0') &&
            isfinite(v) && fabs(v) < 2147483647.0 && fabs(v - round(v)) < 1e-9) {
            int64_t iv = llround(v);
            uint32_t uv = (uint32_t)iv;
            char htxt[32];
            snprintf(htxt, sizeof(htxt), "0x%lX", (unsigned long)uv);
            if (s_lbl_hex) lv_label_set_text(s_lbl_hex, htxt);
            if (s_lbl_bin) {
                if (iv >= -32768 && iv <= 65535) {
                    char bin[40], btxt[48];
                    int bp = 0;
                    for (int b = 15; b >= 0; b--) {
                        bin[bp++] = ((uv >> b) & 1) ? '1' : '0';
                        if (b > 0 && (b % 4) == 0) bin[bp++] = ' ';
                    }
                    bin[bp] = '\0';
                    snprintf(btxt, sizeof(btxt), "BIN16  %s", bin);
                    lv_label_set_text(s_lbl_bin, btxt);
                } else {
                    lv_label_set_text(s_lbl_bin, " ");
                }
            }
        } else {
            if (s_lbl_hex) lv_label_set_text(s_lbl_hex, " ");
            if (s_lbl_bin) lv_label_set_text(s_lbl_bin, " ");
        }
    }
}

static void on_hist_click(lv_event_t *e)
{
    int idx = (int)(intptr_t)lv_event_get_user_data(e);
    if (idx >= 0 && idx < s_hist_n) {
        snprintf(s_expr, sizeof(s_expr), "%s", s_hist[idx].expr);
        snprintf(s_res_str, sizeof(s_res_str), "%s", s_hist[idx].result);
        s_just_eval = false;
        hal_audio_play(HAL_SFX_NAV);
        update_display();
    }
}

static void render_history(void)
{
    if (!s_hist_box) return;
    lv_obj_clean(s_hist_box);
    const g3k_fonts_t *f = g3k_fonts_get();
    if (s_hist_n == 0) {
        lv_obj_t *l = lv_label_create(s_hist_box);
        lv_label_set_text(l, "Empty");
        lv_obj_set_style_text_font(l, f->mono_sm, 0);
        lv_obj_set_style_text_color(l, G3K_COL_TEXT_DIM, 0);
        lv_obj_set_style_pad_all(l, 16, 0);
        return;
    }
    for (int i = s_hist_n - 1; i >= 0; i--) {
        g3k_ui_menu_row(s_hist_box, s_hist[i].expr, s_hist[i].result, false, false, 44,
                        on_hist_click, (void *)(intptr_t)i);
    }
}

static void on_pad_btn(lv_event_t *e)
{
    const char *act = (const char *)lv_event_get_user_data(e);
    if (!act) return;

    if (strcmp(act, "=") == 0)          { hal_audio_play(HAL_SFX_CONFIRM); eval_current(true); return; }
    hal_audio_play(HAL_SFX_NAV);
    if (strcmp(act, "AC") == 0)         { do_clear(); }
    else if (strcmp(act, "DEL") == 0)   { do_backspace(); }
    else if (strcmp(act, "DEG") == 0)   { s_deg = !s_deg; eval_current(false); }
    else if (strcmp(act, "M+") == 0)    { s_mem += s_ans; update_display(); }
    else if (strcmp(act, "M-") == 0)    { s_mem -= s_ans; update_display(); }
    else if (strcmp(act, "MR") == 0)    { char b[32]; fmt_double(s_mem, b, sizeof(b)); append_token(b); }
    else if (strcmp(act, "MC") == 0)    { s_mem = 0.0; update_display(); }
    else if (strcmp(act, "1/x") == 0)   { append_token("^(-1)"); }
    else                                { append_token(act); }
}

static void ctx_deg(void *ud)    { (void)ud; s_deg = !s_deg; eval_current(false); }
static void ctx_clr_h(void *ud)  { (void)ud; s_hist_n = 0; render_history(); }
static void ctx_clr_m(void *ud)  { (void)ud; s_mem = 0.0; update_display(); }

static void open_calc_ctx(void)
{
    const g3k_ctx_item_t items[] = {
        { "Angle Unit",    s_deg ? "DEG" : "RAD", ctx_deg,   NULL, NULL },
        { "Clear Memory",  "",                    ctx_clr_m, NULL, NULL },
        { "Clear History", "",                    ctx_clr_h, NULL, NULL },
    };
    ui_shell_open_ctx("CALCULATOR", items, sizeof(items) / sizeof(items[0]));
}

static bool calc_key_cb(uint32_t lv_key, uint8_t mod, uint8_t hid, void *ctx)
{
    (void)ctx;
    if (HAL_IS_MENU_KEY(lv_key, mod, hid)) { open_calc_ctx(); return true; }
    if (lv_key == LV_KEY_ESC) {
        if (s_expr[0]) { do_clear(); return true; }
        ui_shell_open_app(G3K_APP_LAUNCHER);
        return true;
    }
    if (lv_key == '\t') { s_deg = !s_deg; eval_current(false); return true; }
    if (lv_key == LV_KEY_ENTER || lv_key == '=') { hal_audio_play(HAL_SFX_CONFIRM); eval_current(true); return true; }
    if (lv_key == LV_KEY_BACKSPACE || lv_key == LV_KEY_DEL) { do_backspace(); return true; }
    if (lv_key >= 0x20 && lv_key < 0x7F) {
        char ch = (char)lv_key;
        if (isalnum((unsigned char)ch) || strchr("+-*/^%.()!", ch) != NULL) {
            char tmp[2] = { ch, '\0' };
            append_token(tmp);
            return true;
        }
    }
    return false;
}

void app_calc_create(lv_obj_t *parent)
{
    const g3k_fonts_t *f = g3k_fonts_get();
    s_root = g3k_ui_pane(parent, G3K_COL_BG);
    lv_obj_set_size(s_root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_flex_flow(s_root, LV_FLEX_FLOW_ROW);

    /* Left pane: Display + History */
    lv_obj_t *left = g3k_ui_pane(s_root, G3K_COL_SURFACE);
    lv_obj_set_size(left, 560, LV_PCT(100));
    lv_obj_set_style_border_side(left, LV_BORDER_SIDE_RIGHT, 0);
    lv_obj_set_style_border_width(left, 1, 0);
    lv_obj_set_style_border_color(left, G3K_COL_BORDER, 0);
    lv_obj_set_flex_flow(left, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(left, LV_DIR_NONE);
    lv_obj_set_scrollbar_mode(left, LV_SCROLLBAR_MODE_OFF);

    lv_obj_t *disp = g3k_ui_pane(left, G3K_COL_PANEL);
    lv_obj_set_size(disp, LV_PCT(100), LV_SIZE_CONTENT);
    lv_obj_set_style_border_side(disp, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(disp, 1, 0);
    lv_obj_set_style_border_color(disp, G3K_COL_BORDER, 0);
    lv_obj_set_style_pad_ver(disp, 14, 0);
    lv_obj_set_style_pad_hor(disp, 18, 0);
    lv_obj_set_flex_flow(disp, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(disp, 4, 0);
    lv_obj_set_scroll_dir(disp, LV_DIR_NONE);
    lv_obj_set_scrollbar_mode(disp, LV_SCROLLBAR_MODE_OFF);

    s_lbl_mode = lv_label_create(disp);
    lv_obj_set_style_text_font(s_lbl_mode, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_lbl_mode, G3K_COL_TEXT_MUTED, 0);

    s_lbl_expr = lv_label_create(disp);
    lv_obj_set_width(s_lbl_expr, LV_PCT(100));
    lv_label_set_long_mode(s_lbl_expr, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_font(s_lbl_expr, f->mono_md, 0);
    lv_obj_set_style_text_color(s_lbl_expr, G3K_COL_TEXT_MUTED, 0);
    lv_obj_set_style_text_align(s_lbl_expr, LV_TEXT_ALIGN_RIGHT, 0);

    s_lbl_res = lv_label_create(disp);
    lv_obj_set_width(s_lbl_res, LV_PCT(100));
    lv_label_set_long_mode(s_lbl_res, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_font(s_lbl_res, f->ui_xl, 0);
    lv_obj_set_style_text_color(s_lbl_res, G3K_COL_TEXT, 0);
    lv_obj_set_style_text_align(s_lbl_res, LV_TEXT_ALIGN_RIGHT, 0);

    s_lbl_hex = lv_label_create(disp);
    lv_obj_set_width(s_lbl_hex, LV_PCT(100));
    lv_label_set_long_mode(s_lbl_hex, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_font(s_lbl_hex, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_lbl_hex, G3K_COL_TEXT_DIM, 0);
    lv_obj_set_style_text_align(s_lbl_hex, LV_TEXT_ALIGN_RIGHT, 0);

    s_lbl_bin = lv_label_create(disp);
    lv_obj_set_width(s_lbl_bin, LV_PCT(100));
    lv_label_set_long_mode(s_lbl_bin, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_font(s_lbl_bin, f->mono_sm, 0);
    lv_obj_set_style_text_color(s_lbl_bin, G3K_COL_TEXT_DIM, 0);
    lv_obj_set_style_text_align(s_lbl_bin, LV_TEXT_ALIGN_RIGHT, 0);

    g3k_ui_pane_hdr(left, "HISTORY", "", NULL);

    s_hist_box = g3k_ui_pane(left, G3K_COL_SURFACE);
    lv_obj_set_width(s_hist_box, LV_PCT(100));
    lv_obj_set_flex_grow(s_hist_box, 1);
    lv_obj_set_flex_flow(s_hist_box, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_scroll_dir(s_hist_box, LV_DIR_VER);

    /* Right pane: 7x6 scientific keypad */
    lv_obj_t *right = g3k_ui_pane(s_root, G3K_COL_BG);
    lv_obj_set_flex_grow(right, 1);
    lv_obj_set_height(right, LV_PCT(100));
    lv_obj_set_style_pad_all(right, 12, 0);
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(right, 8, 0);

    static const struct { const char *lbl; const char *tok; bool hi; } k_pad[7][6] = {
        { {"sin","sin(",0}, {"cos","cos(",0}, {"tan","tan(",0}, {"ln","ln(",0}, {"log","log(",0}, {"DEG","DEG",0} },
        { {"asin","asin(",0}, {"acos","acos(",0}, {"atan","atan(",0}, {"sqrt","sqrt(",0}, {"x^y","^",0}, {"x!","!",0} },
        { {"(","(",0}, {")",")",0}, {"pi","pi",0}, {"e","e",0}, {"Ans","Ans",0}, {"DEL","DEL",0} },
        { {"7","7",0}, {"8","8",0}, {"9","9",0}, {"/","/",0}, {"M+","M+",0}, {"MR","MR",0} },
        { {"4","4",0}, {"5","5",0}, {"6","6",0}, {"*","*",0}, {"M-","M-",0}, {"MC","MC",0} },
        { {"1","1",0}, {"2","2",0}, {"3","3",0}, {"-","-",0}, {"%","%",0}, {"AC","AC",0} },
        { {"0","0",0}, {".",".",0}, {"00","00",0}, {"+","+",0}, {"1/x","1/x",0}, {"=","=",1} },
    };

    for (int r = 0; r < 7; r++) {
        lv_obj_t *row = lv_obj_create(right);
        lv_obj_set_width(row, LV_PCT(100));
        lv_obj_set_flex_grow(row, 1);
        lv_obj_set_style_bg_opa(row, LV_OPA_TRANSP, 0);
        lv_obj_set_style_border_width(row, 0, 0);
        lv_obj_set_style_pad_all(row, 0, 0);
        lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
        lv_obj_set_style_pad_column(row, 8, 0);

        for (int c = 0; c < 6; c++) {
            lv_obj_t *b = lv_button_create(row);
            lv_group_t *grp = hal_input_get_group();
            if (grp) lv_group_remove_obj(b);
            lv_obj_set_flex_grow(b, 1);
            lv_obj_set_height(b, LV_PCT(100));
            lv_obj_set_style_radius(b, 0, 0);
            lv_obj_set_style_shadow_width(b, 0, 0);
            lv_obj_set_style_bg_color(b, k_pad[r][c].hi ? G3K_COL_FOCUS_BG : G3K_COL_SURFACE_ALT, 0);
            lv_obj_set_style_bg_color(b, G3K_COL_SEL_BG, LV_STATE_PRESSED);
            lv_obj_set_style_border_color(b, G3K_COL_BORDER_STRONG, 0);
            lv_obj_set_style_border_width(b, 1, 0);
            lv_obj_add_event_cb(b, on_pad_btn, LV_EVENT_CLICKED, (void *)k_pad[r][c].tok);

            lv_obj_t *lbl = lv_label_create(b);
            lv_label_set_text(lbl, k_pad[r][c].lbl);
            lv_obj_center(lbl);
            lv_obj_set_style_text_font(lbl, f->mono_md, 0);
            lv_obj_set_style_text_color(lbl, k_pad[r][c].hi ? G3K_COL_FOCUS_FG : G3K_COL_TEXT, 0);
            if (r == 0 && c == 5) s_lbl_deg_btn = lbl;
        }
    }

    const g3k_hint_t hints[] = {
        { "Enter", "=" },
        { "Tab",   "DEG/RAD" },
        { "Esc",   "Clear/Home" },
        { "Alt+Z", "Menu" },
    };
    ui_shell_set_hints(hints, sizeof(hints) / sizeof(hints[0]));

    ui_shell_set_app_key_cb(calc_key_cb, NULL);
    update_display();
    render_history();
}

void app_calc_destroy(void)
{
    ui_shell_set_app_key_cb(NULL, NULL);
    s_root = s_lbl_mode = s_lbl_expr = s_lbl_res = s_lbl_hex = s_lbl_bin = s_hist_box = s_lbl_deg_btn = NULL;
}
