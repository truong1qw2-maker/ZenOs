#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "zenos.h"

static uint8_t *g_fb_buf = NULL;
static uint8_t *g_flush_buf = NULL;
static size_t g_fb_cap = 0;
static bool g_fb_dirty = false;
static int g_dx0 = 0, g_dy0 = 0, g_dx1 = 0, g_dy1 = 0;

static void ensure_fb_buf(void) {
    size_t need = (size_t)g_sw * (size_t)g_sh;
    if (need == 0) return;
    if (need > g_fb_cap) {
        uint8_t *nb = realloc(g_fb_buf, need);
        uint8_t *nf = realloc(g_flush_buf, need);
        if (nb) g_fb_buf = nb;
        if (nf) g_flush_buf = nf;
        if (nb && nf) g_fb_cap = need;
    }
}

void gfx_init(void) {
    ensure_fb_buf();
    g_fb_dirty = false;
}

void gfx_cleanup(void) {
    free(g_fb_buf); g_fb_buf = NULL;
    free(g_flush_buf); g_flush_buf = NULL;
    g_fb_cap = 0;
    g_fb_dirty = false;
}

const uint8_t *gfx_get_backbuffer(void) {
    return g_fb_buf;
}

static void mark_dirty(int x0, int y0, int x1, int y1) {
    if (!g_fb_dirty) {
        g_dx0 = x0; g_dy0 = y0; g_dx1 = x1; g_dy1 = y1;
        g_fb_dirty = true;
    } else {
        if (x0 < g_dx0) g_dx0 = x0;
        if (y0 < g_dy0) g_dy0 = y0;
        if (x1 > g_dx1) g_dx1 = x1;
        if (y1 > g_dy1) g_dy1 = y1;
    }
}

void gfx_begin_frame(uint8_t bg) {
    ensure_fb_buf();
    if (!g_fb_buf) return;
    memset(g_fb_buf, bg, (size_t)g_sw * (size_t)g_sh);
    g_fb_dirty = false;
    mark_dirty(0, 0, (int)g_sw - 1, (int)g_sh - 1);
}

void gfx_blit_gray(const uint8_t *src, int w, int h, int x, int y) {
    if (!src || w <= 0 || h <= 0) return;
    ensure_fb_buf();
    if (!g_fb_buf) return;
    int sx0 = 0, sy0 = 0, dw = w, dh = h, dx = x, dy = y;
    if (dx < 0) { sx0 = -dx; dw += dx; dx = 0; }
    if (dy < 0) { sy0 = -dy; dh += dy; dy = 0; }
    if (dx + dw > (int)g_sw) dw = (int)g_sw - dx;
    if (dy + dh > (int)g_sh) dh = (int)g_sh - dy;
    if (dw <= 0 || dh <= 0) return;
    for (int r = 0; r < dh; r++) {
        memcpy(g_fb_buf + (size_t)(dy + r) * g_sw + dx, src + (size_t)(sy0 + r) * w + sx0, (size_t)dw);
    }
    mark_dirty(dx, dy, dx + dw - 1, dy + dh - 1);
}

void gfx_flush_dirty(void) {
    if (!g_fb_dirty || !g_fb_buf) return;
    g_fb_dirty = false;
    if (g_fbfd < 0) return;
    int x0 = g_dx0 < 0 ? 0 : g_dx0;
    int y0 = g_dy0 < 0 ? 0 : g_dy0;
    int x1 = g_dx1 >= (int)g_sw ? (int)g_sw - 1 : g_dx1;
    int y1 = g_dy1 >= (int)g_sh ? (int)g_sh - 1 : g_dy1;
    int w = x1 - x0 + 1, h = y1 - y0 + 1;
    if (w <= 0 || h <= 0) return;
    FBInkConfig rc = {0};
    rc.no_refresh = true;
    rc.ignore_alpha = true;
    if (x0 == 0 && w == (int)g_sw) {
        fbink_print_raw_data(g_fbfd, g_fb_buf + (size_t)y0 * g_sw, w, h, (size_t)w * (size_t)h, 0, (short)y0, &rc);
    } else if (g_flush_buf) {
        for (int r = 0; r < h; r++) {
            memcpy(g_flush_buf + (size_t)r * (size_t)w, g_fb_buf + (size_t)(y0 + r) * g_sw + x0, (size_t)w);
        }
        fbink_print_raw_data(g_fbfd, g_flush_buf, w, h, (size_t)w * (size_t)h, (short)x0, (short)y0, &rc);
    }
}

void draw_rect(int x, int y, int w, int h, uint8_t gray) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (int)g_sw) w = (int)g_sw - x;
    if (y + h > (int)g_sh) h = (int)g_sh - y;
    if (w <= 0 || h <= 0) return;
    ensure_fb_buf();
    if (g_fb_buf) {
        for (int r = 0; r < h; r++) {
            memset(g_fb_buf + (size_t)(y + r) * g_sw + x, gray, (size_t)w);
        }
        mark_dirty(x, y, x + w - 1, y + h - 1);
    } else if (g_fbfd >= 0) {
        FBInkConfig c = {0}; c.no_refresh = true;
        FBInkRect r = { (uint16_t)x, (uint16_t)y, (uint16_t)w, (uint16_t)h };
        fbink_fill_rect_rgba(g_fbfd, &c, &r, false, gray, gray, gray, 0xFF);
    }
}

void draw_round_rect(int x, int y, int w, int h, int r, uint8_t gray) {
    if (w <= 0 || h <= 0) return;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    if (r <= 0) { draw_rect(x, y, w, h, gray); return; }
    draw_rect(x, y + r, w, h - 2 * r, gray);
    for (int dy = 0; dy < r; dy++) {
        double d = (double)r - dy - 0.5;
        int ins = r - (int)sqrt((double)r * r - d * d);
        draw_rect(x + ins, y + dy, w - 2 * ins, 1, gray);
        draw_rect(x + ins, y + h - 1 - dy, w - 2 * ins, 1, gray);
    }
}

void draw_round_border(int x, int y, int w, int h, int r, int t, uint8_t bc, uint8_t fc) {
    draw_round_rect(x, y, w, h, r, bc);
    draw_round_rect(x + t, y + t, w - 2 * t, h - 2 * t, (r > t ? r - t : 0), fc);
}

void draw_circle(int cx, int cy, int r, uint8_t gray) {
    if (r <= 0) return;
    for (int dy = -r; dy <= r; dy++) {
        int dx = (int)sqrt((double)r * r - (double)dy * dy);
        if (dx > 0) draw_rect(cx - dx, cy + dy, dx * 2, 1, gray);
    }
}

void draw_ring(int cx, int cy, int r, int t, uint8_t gray) {
    if (r <= 0 || t <= 0) return;
    int ri = r - t;
    for (int dy = -r; dy <= r; dy++) {
        int dxo = (int)sqrt((double)r * r - (double)dy * dy);
        if (ri > 0 && abs(dy) < ri) {
            int dxi = (int)sqrt((double)ri * ri - (double)dy * dy);
            draw_rect(cx - dxo, cy + dy, dxo - dxi, 1, gray);
            draw_rect(cx + dxi, cy + dy, dxo - dxi, 1, gray);
        } else if (dxo > 0) {
            draw_rect(cx - dxo, cy + dy, dxo * 2, 1, gray);
        }
    }
}

void draw_line(int x0, int y0, int x1, int y1, int t, uint8_t gray) {
    if (t <= 0) t = 1;
    int dx = abs(x1 - x0), dy = abs(y1 - y0), st = (dx > dy) ? dx : dy;
    if (st == 0) { draw_rect(x0 - t / 2, y0 - t / 2, t, t, gray); return; }
    for (int i = 0; i <= st; i++) {
        draw_rect(x0 + (x1 - x0) * i / st - t / 2, y0 + (y1 - y0) * i / st - t / 2, t, t, gray);
    }
}

void draw_tri_right(int cx, int cy, int hh, int w, uint8_t g) {
    if (hh <= 0 || w <= 0) return;
    for (int dy = -hh; dy <= hh; dy++) {
        int s = w * (hh - abs(dy)) / hh;
        if (s > 0) draw_rect(cx - w / 3, cy + dy, s, 1, g);
    }
}

void draw_tri_left(int cx, int cy, int hh, int w, uint8_t g) {
    if (hh <= 0 || w <= 0) return;
    for (int dy = -hh; dy <= hh; dy++) {
        int s = w * (hh - abs(dy)) / hh;
        if (s > 0) draw_rect(cx + w / 3 - s, cy + dy, s, 1, g);
    }
}

void draw_heart(int cx, int cy, int s, bool filled, uint8_t fg, uint8_t bg) {
    if (s <= 0) return;
    int r = s / 2 + 1;
    draw_circle(cx - s / 2, cy - s / 4, r, fg);
    draw_circle(cx + s / 2, cy - s / 4, r, fg);
    for (int dy = 0; dy <= s; dy++) {
        int hw = (s - dy) * (s + 2) / s;
        if (hw > 0) draw_rect(cx - hw, cy + dy, hw * 2, 1, fg);
    }
    if (!filled && s > 6) {
        int s2 = s - 6, r2 = s2 / 2 + 1;
        draw_circle(cx - s2 / 2, cy - s2 / 4 + 1, r2, bg);
        draw_circle(cx + s2 / 2, cy - s2 / 4 + 1, r2, bg);
        for (int dy = 0; dy <= s2; dy++) {
            int hw = (s2 - dy) * (s2 + 2) / s2;
            if (hw > 0) draw_rect(cx - hw, cy + dy + 1, hw * 2, 1, bg);
        }
    }
}

static void draw_flame_layer(int cx, int cy, int h, uint8_t g) {
    int hh = h / 2, hw = (int)(h * 0.42f);
    if (hh <= 0) return;
    for (int dy = -hh; dy <= hh; dy++) {
        float t = (float)(dy + hh) / (float)(2 * hh);
        int lx = 0, rx = 0;
        if (t < 0.42f) {
            float k = t / 0.42f, tip_x = -hw * 0.28f * (1.0f - k * 0.8f), w = hw * 0.48f * powf(k, 0.72f);
            lx = (int)(tip_x - w * 0.65f); rx = (int)(tip_x + w * 1.15f);
        } else {
            float k = (t - 0.42f) / 0.58f;
            float base_w = hw * sinf((0.25f + 0.75f * (1.0f - k * 0.65f)) * 1.57f);
            if (t > 0.75f) base_w = hw * sqrtf(fmaxf(0.0f, 1.0f - powf((t - 0.62f) / 0.38f, 2.0f)));
            lx = (int)(-base_w); rx = (int)(base_w);
            if (t > 0.35f && t < 0.68f) rx += (int)(hw * 0.22f * sinf((t - 0.35f) / 0.33f * 3.14f));
            if (t > 0.44f && t < 0.70f) lx -= (int)(hw * 0.16f * sinf((t - 0.44f) / 0.26f * 3.14f));
        }
        if (rx > lx) draw_rect(cx + lx, cy + dy, rx - lx, 1, g);
    }
}

void icon_flame_3layer(int cx, int cy, int h, uint8_t c_out, uint8_t c_mid, uint8_t c_in) {
    draw_flame_layer(cx, cy, h, c_out);
    draw_flame_layer(cx + 1, cy + h / 10, (int)(h * 0.74f), c_mid);
    draw_flame_layer(cx, cy + h / 4, (int)(h * 0.44f), c_in);
}

void icon_bookshelf(int cx, int cy, uint8_t c, uint8_t bg) {
    draw_round_border(cx - 42, cy - 34, 22, 68, 4, 4, c, bg);
    draw_round_border(cx - 12, cy - 34, 22, 68, 4, 4, c, bg);
    draw_line(cx + 18, cy - 32, cx + 34, cy + 32, 4, c); draw_line(cx + 34, cy - 36, cx + 50, cy + 28, 4, c);
    draw_line(cx + 18, cy - 32, cx + 34, cy - 36, 4, c); draw_line(cx + 34, cy + 32, cx + 50, cy + 28, 4, c);
}

void icon_music_note(int cx, int cy, int sc, uint8_t c, uint8_t bg) {
    int r = (sc > 1) ? 13 : 9, dx1 = (sc > 1) ? -20 : -14, dy1 = (sc > 1) ? 22 : 14;
    int dx2 = (sc > 1) ? 20 : 12, dy2 = (sc > 1) ? 15 : 10, ty = (sc > 1) ? -30 : -20;
    draw_ring(cx + dx1, cy + dy1, r, 4, c); draw_circle(cx + dx1, cy + dy1, r - 4, bg);
    draw_ring(cx + dx2, cy + dy2, r, 4, c); draw_circle(cx + dx2, cy + dy2, r - 4, bg);
    draw_line(cx + dx1 + r - 2, cy + dy1, cx + dx1 + r - 2, cy + ty, 4, c);
    draw_line(cx + dx2 + r - 2, cy + dy2, cx + dx2 + r - 2, cy + ty - 7, 4, c);
    draw_line(cx + dx1 + r - 2, cy + ty, cx + dx2 + r - 2, cy + ty - 7, 5, c);
}

void icon_search(int cx, int cy, uint8_t c, uint8_t bg) {
    draw_ring(cx - 8, cy - 8, 28, 5, c); draw_circle(cx - 8, cy - 8, 23, bg);
    draw_line(cx + 12, cy + 12, cx + 34, cy + 34, 6, c);
}

void icon_chart(int cx, int cy, uint8_t c) {
    draw_line(cx - 34, cy - 32, cx - 34, cy + 32, 4, c); draw_line(cx - 34, cy + 32, cx + 34, cy + 32, 4, c);
    draw_line(cx - 22, cy + 16, cx - 4, cy - 4, 4, c); draw_line(cx - 4, cy - 4, cx + 10, cy + 8, 4, c);
    draw_line(cx + 10, cy + 8, cx + 30, cy - 20, 4, c);
}

void icon_bt(int cx, int cy, int h, uint8_t c) {
    int hh = h / 2, hw = h / 3;
    draw_line(cx, cy - hh, cx, cy + hh, 4, c);
    draw_line(cx, cy - hh, cx + hw, cy - hh / 2, 4, c); draw_line(cx + hw, cy - hh / 2, cx - hw + 4, cy + hh / 2, 4, c);
    draw_line(cx, cy + hh, cx + hw, cy + hh / 2, 4, c); draw_line(cx + hw, cy + hh / 2, cx - hw + 4, cy - hh / 2, 4, c);
}

void icon_moon(int cx, int cy, int r, uint8_t c, uint8_t bg) { draw_circle(cx, cy, r, c); draw_circle(cx + r / 2, cy - r / 4, r - 2, bg); }

void icon_clock(int cx, int cy, int r, uint8_t c, uint8_t bg) {
    draw_ring(cx, cy, r, 3, c); draw_circle(cx, cy, r - 3, bg);
    draw_line(cx, cy, cx, cy - r / 2, 3, c); draw_line(cx, cy, cx + r / 2, cy + r / 4, 3, c);
}

void icon_power(int cx, int cy, int r, uint8_t c, uint8_t bg) {
    draw_ring(cx, cy + 3, r, 4, c); draw_rect(cx - 8, cy - r - 5, 16, 18, bg); draw_line(cx, cy - r - 5, cx, cy + 2, 4, c);
}

void icon_sun(int cx, int cy, uint8_t c) {
    draw_ring(cx, cy, 10, 3, c);
    draw_line(cx, cy - 20, cx, cy - 15, 3, c); draw_line(cx, cy + 15, cx, cy + 20, 3, c);
    draw_line(cx - 20, cy, cx - 15, cy, 3, c); draw_line(cx + 15, cy, cx + 20, cy, 3, c);
    draw_line(cx - 14, cy - 14, cx - 10, cy - 10, 3, c); draw_line(cx + 10, cy + 10, cx + 14, cy + 14, 3, c);
    draw_line(cx + 14, cy - 14, cx + 10, cy - 10, 3, c); draw_line(cx - 10, cy + 10, cx - 14, cy + 14, 3, c);
}

void icon_battery(int x, int y, int pct, uint8_t c, uint8_t bg) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    draw_round_border(x, y, 42, 22, 4, 3, c, bg); draw_rect(x + 42, y + 6, 4, 10, c);
    int f = 32 * pct / 100; if (f > 0) draw_rect(x + 5, y + 5, f, 12, c);
}

void icon_speaker(int cx, int cy, uint8_t c) {
    draw_rect(cx - 18, cy - 7, 10, 14, c);
    for (int i = 0; i <= 12; i++) draw_rect(cx - 8 + i, cy - 7 - i * 8 / 12, 1, 14 + i * 16 / 12, c);
    draw_line(cx + 11, cy - 8, cx + 14, cy, 3, c); draw_line(cx + 14, cy, cx + 11, cy + 8, 3, c);
    draw_line(cx + 19, cy - 13, cx + 23, cy, 3, c); draw_line(cx + 23, cy, cx + 19, cy + 13, 3, c);
}

void icon_shuffle(int cx, int cy, uint8_t c) {
    draw_line(cx - 24, cy - 12, cx - 10, cy - 12, 4, c); draw_line(cx - 10, cy - 12, cx + 10, cy + 12, 4, c); draw_line(cx + 10, cy + 12, cx + 24, cy + 12, 4, c);
    draw_line(cx - 24, cy + 12, cx - 10, cy + 12, 4, c); draw_line(cx - 10, cy + 12, cx + 10, cy - 12, 4, c); draw_line(cx + 10, cy - 12, cx + 24, cy - 12, 4, c);
    draw_line(cx + 16, cy - 19, cx + 24, cy - 12, 4, c); draw_line(cx + 16, cy - 5, cx + 24, cy - 12, 4, c);
    draw_line(cx + 16, cy + 5, cx + 24, cy + 12, 4, c); draw_line(cx + 16, cy + 19, cx + 24, cy + 12, 4, c);
}

void icon_repeat(int cx, int cy, uint8_t c, uint8_t bg) {
    draw_round_border(cx - 22, cy - 14, 44, 28, 10, 4, c, bg);
    draw_line(cx + 8, cy - 21, cx + 16, cy - 14, 4, c); draw_line(cx + 8, cy - 7, cx + 16, cy - 14, 4, c);
    draw_line(cx - 8, cy + 7, cx - 16, cy + 14, 4, c); draw_line(cx - 8, cy + 21, cx - 16, cy + 14, 4, c);
}

void icon_chevron(int cx, int cy, bool right, uint8_t c) {
    int dx = right ? 12 : -12;
    draw_line(cx - dx / 2, cy - 16, cx + dx / 2, cy, 4, c); draw_line(cx + dx / 2, cy, cx - dx / 2, cy + 16, 4, c);
}

void icon_minus(int cx, int cy, uint8_t c) { draw_rect(cx - 13, cy - 2, 26, 4, c); }
void icon_plus(int cx, int cy, uint8_t c) { draw_rect(cx - 13, cy - 2, 26, 4, c); draw_rect(cx - 2, cy - 13, 4, 26, c); }

int draw_text(bool serif, float pt, int top, int left, int right, uint8_t fg_gray, const char *txt) {
    gfx_flush_dirty();
    if (!txt) return top + 50;
    if (g_fbfd < 0) return top + 50;
    FBInkConfig c = {0};
    c.no_refresh = true;
    c.is_bgless = true;
    fbink_set_fg_pen_gray(fg_gray, false, false);
    bool has_ot = (serif && g_has_serif) || (!serif && g_has_sans);
    FBInkOTConfig ot = serif ? g_ot_serif : g_ot_sans;
    if (!has_ot) {
        if (g_has_serif) { ot = g_ot_serif; has_ot = true; }
        else if (g_has_sans) { ot = g_ot_sans; has_ot = true; }
    }
    if (has_ot) {
        ot.size_pt = pt;
        ot.margins.top = (short)top;
        ot.margins.left = (short)left;
        ot.margins.right = (short)right;
        FBInkOTFit fit = {0};
        fbink_print_ot(g_fbfd, txt, &ot, &c, &fit);
        return top + (fit.bbox.height > 0 ? (int)fit.bbox.height : 50);
    }
    fbink_print(g_fbfd, txt, &c);
    return top + 50;
}

static size_t utf8_char_len(const char *s) {
    unsigned char c = (unsigned char)s[0];
    size_t cl = (c < 0x80) ? 1 : (c >= 0xC2 && c <= 0xDF ? 2 :
                (c >= 0xE0 && c <= 0xEF ? 3 : (c >= 0xF0 && c <= 0xF4 ? 4 : 1)));
    if (cl == 1) return cl;
    for (size_t k = 1; k < cl; k++)
        if (s[k] == '\0' || ((unsigned char)s[k] & 0xC0) != 0x80) return 1;
    unsigned char c1 = (unsigned char)s[1];
    if ((c == 0xE0 && c1 < 0xA0) || (c == 0xED && c1 >= 0xA0) ||
        (c == 0xF0 && c1 < 0x90) || (c == 0xF4 && c1 >= 0x90)) return 1;
    return cl;
}

void utf8_trunc(const char *src, char *dst, size_t dst_sz, int max_chars) {
    if (!dst || dst_sz == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t i = 0, o = 0; int chars = 0;
    while (src[i] && chars < max_chars) {
        size_t cl = utf8_char_len(src + i);
        if (o + cl >= dst_sz) break;
        for (size_t k = 0; k < cl; k++) dst[o++] = src[i + k];
        i += cl; chars++;
    }
    if (src[i] && o + 3 < dst_sz) { dst[o++] = '.'; dst[o++] = '.'; dst[o++] = '.'; }
    dst[o] = '\0';
}

void utf8_copy_trunc(char *dst, size_t dst_sz, const char *src) {
    if (!dst || dst_sz == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t i = 0, o = 0;
    while (src[i]) {
        size_t cl = utf8_char_len(src + i);
        if (o + cl >= dst_sz) break;
        for (size_t k = 0; k < cl; k++) dst[o++] = src[i + k];
        i += cl;
    }
    dst[o] = '\0';
}

bool contains_case_insensitive(const char *text, const char *query) {
    if (!text || !query) return false;
    size_t query_len = strlen(query);
    if (query_len == 0) return true;
    for (const char *p = text; *p; p++)
        if (strncasecmp(p, query, query_len) == 0) return true;
    return false;
}

void draw_pager(int cur_p, int tot_items, int per_page, uint8_t fg, uint8_t border, uint8_t card_bg) {
    int tot_p = (tot_items + per_page - 1) / per_page;
    if (tot_p < 1) tot_p = 1;
    draw_round_border(72, 1456, 220, 74, 37, 2, border, card_bg);
    draw_text(false, 8.6f, 1474, 128, 960, fg, "‹ Trước");
    char ps[32]; snprintf(ps, sizeof(ps), "Trang %d / %d", cur_p + 1, tot_p);
    draw_text(false, 8.6f, 1474, 520, 480, fg, ps);
    draw_round_border(944, 1456, 220, 74, 37, 2, border, card_bg);
    draw_text(false, 8.6f, 1474, 1006, 90, fg, "Sau ›");
}

bool hit(HitBox b, int x, int y) { return (x >= b.left && x <= b.right && y >= b.top && y <= b.bottom); }
