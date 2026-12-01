#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "zenos.h"

#define MA_NO_DEVICE_IO
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

/* ======================== 1. CANVAS RAM & ICON ======================== */
#define MAX_TEXT_CMDS 160
typedef struct { bool active, serif; float pt; int top, left, right; uint8_t fg; char txt[192]; } TextCmd;
static uint8_t *g_canvas = NULL;
static TextCmd g_tcmds[MAX_TEXT_CMDS];
static int g_tcmd_n = 0;

void gfx_init(void) { if (!g_canvas) g_canvas = malloc((size_t)g_sw * g_sh); g_tcmd_n = 0; }
void gfx_cleanup(void) { free(g_canvas); g_canvas = NULL; }
void gfx_clear(uint8_t gray) { if (g_canvas) memset(g_canvas, gray, (size_t)g_sw * g_sh); g_tcmd_n = 0; }

void gfx_blit_raw(const uint8_t *src, int w, int h, int ox, int oy) {
    if (!g_canvas || !src || w <= 0 || h <= 0) return;
    for (int r = 0; r < h; r++) {
        int dy = oy + r; if (dy < 0 || dy >= (int)g_sh) continue;
        int sx = 0, dx = ox, cw = w;
        if (dx < 0) { sx = -dx; cw += dx; dx = 0; }
        if (dx + cw > (int)g_sw) cw = (int)g_sw - dx;
        if (cw > 0) memcpy(g_canvas + (size_t)dy * g_sw + dx, src + (size_t)r * w + sx, (size_t)cw);
    }
}

void gfx_clear_text_region(int x0, int y0, int x1, int y1) {
    for (int i = 0; i < g_tcmd_n; i++)
        if (g_tcmds[i].active && g_tcmds[i].top >= y0 && g_tcmds[i].top <= y1 && g_tcmds[i].left >= x0 && g_tcmds[i].left <= x1)
            g_tcmds[i].active = false;
}

static void render_one_text(const TextCmd *tc) {
    FBInkConfig c = {0}; c.no_refresh = true;
    if (tc->fg >= 0xE0) c.is_overlay = true;
    else {
        c.is_bgless = true;
        fbink_set_bg_pen_gray(tc->fg >= 0xA0 ? 0x00 : 0xFF, false, false);
        fbink_set_fg_pen_gray(tc->fg, false, false);
    }
    FBInkOTConfig ot = tc->serif ? g_ot_serif : g_ot_sans;
    if ((tc->serif && g_has_serif) || (!tc->serif && g_has_sans)) {
        ot.size_pt = tc->pt; ot.margins.top = (short)tc->top; ot.margins.left = (short)tc->left; ot.margins.right = (short)tc->right;
        fbink_print_ot(g_fbfd, tc->txt, &ot, &c, NULL);
    } else fbink_print(g_fbfd, tc->txt, &c);
}

void gfx_flush_and_refresh(bool full_flash) {
    if (g_canvas) {
        FBInkConfig rc = {0}; rc.no_refresh = true; rc.ignore_alpha = true;
        fbink_print_raw_data(g_fbfd, g_canvas, (int)g_sw, (int)g_sh, (size_t)g_sw * g_sh, 0, 0, &rc);
    }
    for (int i = 0; i < g_tcmd_n; i++) if (g_tcmds[i].active) render_one_text(&g_tcmds[i]);
    FBInkConfig ref_cfg = {0}; ref_cfg.is_flashing = full_flash;
    fbink_refresh(g_fbfd, 0, 0, g_sw, g_sh, &ref_cfg);
}

void draw_rect(int x, int y, int w, int h, uint8_t gray) {
    if (!g_canvas) return;
    if (x < 0) { w += x; x = 0; } if (y < 0) { h += y; y = 0; }
    if (x + w > (int)g_sw) w = (int)g_sw - x; if (y + h > (int)g_sh) h = (int)g_sh - y;
    if (w <= 0 || h <= 0) return;
    for (int r = 0; r < h; r++) memset(g_canvas + (size_t)(y + r) * g_sw + x, gray, (size_t)w);
}
void draw_round_rect(int x, int y, int w, int h, int r, uint8_t gray) {
    if (r * 2 > w) r = w / 2; if (r * 2 > h) r = h / 2;
    if (r <= 0) { draw_rect(x, y, w, h, gray); return; }
    draw_rect(x, y + r, w, h - 2 * r, gray);
    for (int dy = 0; dy < r; dy++) {
        double d = (double)r - dy - 0.5; int ins = r - (int)sqrt((double)r * r - d * d);
        draw_rect(x + ins, y + dy, w - 2 * ins, 1, gray); draw_rect(x + ins, y + h - 1 - dy, w - 2 * ins, 1, gray);
    }
}
void draw_round_border(int x, int y, int w, int h, int r, int t, uint8_t bc, uint8_t fc) {
    draw_round_rect(x, y, w, h, r, bc); draw_round_rect(x + t, y + t, w - 2 * t, h - 2 * t, (r > t ? r - t : 0), fc);
}
void draw_circle(int cx, int cy, int r, uint8_t gray) {
    for (int dy = -r; dy <= r; dy++) { int dx = (int)sqrt((double)r * r - (double)dy * dy); if (dx > 0) draw_rect(cx - dx, cy + dy, dx * 2, 1, gray); }
}
void draw_ring(int cx, int cy, int r, int t, uint8_t gray) {
    int ri = r - t;
    for (int dy = -r; dy <= r; dy++) {
        int dxo = (int)sqrt((double)r * r - (double)dy * dy);
        if (ri > 0 && abs(dy) < ri) {
            int dxi = (int)sqrt((double)ri * ri - (double)dy * dy);
            draw_rect(cx - dxo, cy + dy, dxo - dxi, 1, gray); draw_rect(cx + dxi, cy + dy, dxo - dxi, 1, gray);
        } else if (dxo > 0) draw_rect(cx - dxo, cy + dy, dxo * 2, 1, gray);
    }
}
void draw_line(int x0, int y0, int x1, int y1, int t, uint8_t gray) {
    int dx = abs(x1 - x0), dy = abs(y1 - y0), st = (dx > dy) ? dx : dy;
    if (st == 0) { draw_rect(x0 - t / 2, y0 - t / 2, t, t, gray); return; }
    for (int i = 0; i <= st; i++) draw_rect(x0 + (x1 - x0) * i / st - t / 2, y0 + (y1 - y0) * i / st - t / 2, t, t, gray);
}
void draw_tri_right(int cx, int cy, int hh, int w, uint8_t g) { for (int dy = -hh; dy <= hh; dy++) { int s = w * (hh - abs(dy)) / hh; if (s > 0) draw_rect(cx - w / 3, cy + dy, s, 1, g); } }
void draw_tri_left(int cx, int cy, int hh, int w, uint8_t g)  { for (int dy = -hh; dy <= hh; dy++) { int s = w * (hh - abs(dy)) / hh; if (s > 0) draw_rect(cx + w / 3 - s, cy + dy, s, 1, g); } }
void draw_heart(int cx, int cy, int s, bool filled, uint8_t fg, uint8_t bg) {
    int r = s / 2 + 1; draw_circle(cx - s / 2, cy - s / 4, r, fg); draw_circle(cx + s / 2, cy - s / 4, r, fg);
    for (int dy = 0; dy <= s; dy++) { int hw = (s - dy) * (s + 2) / s; if (hw > 0) draw_rect(cx - hw, cy + dy, hw * 2, 1, fg); }
    if (!filled && s > 6) {
        int s2 = s - 6, r2 = s2 / 2 + 1; draw_circle(cx - s2 / 2, cy - s2 / 4 + 1, r2, bg); draw_circle(cx + s2 / 2, cy - s2 / 4 + 1, r2, bg);
        for (int dy = 0; dy <= s2; dy++) { int hw = (s2 - dy) * (s2 + 2) / s2; if (hw > 0) draw_rect(cx - hw, cy + dy + 1, hw * 2, 1, bg); }
    }
}
static void draw_flame_layer(int cx, int cy, int h, uint8_t g) {
    int hh = h / 2, hw = (int)(h * 0.42f);
    for (int dy = -hh; dy <= hh; dy++) {
        float t = (float)(dy + hh) / (float)(2 * hh); int lx = 0, rx = 0;
        if (t < 0.42f) {
            float k = t / 0.42f, tx = -hw * 0.28f * (1.0f - k * 0.8f), w = hw * 0.48f * powf(k, 0.72f);
            lx = (int)(tx - w * 0.65f); rx = (int)(tx + w * 1.15f);
        } else {
            float k = (t - 0.42f) / 0.58f, bw = hw * sinf((0.25f + 0.75f * (1.0f - k * 0.65f)) * 1.57f);
            if (t > 0.75f) bw = hw * sqrtf(fmaxf(0.0f, 1.0f - powf((t - 0.62f) / 0.38f, 2.0f)));
            lx = (int)(-bw); rx = (int)(bw);
            if (t > 0.35f && t < 0.68f) rx += (int)(hw * 0.22f * sinf((t - 0.35f) / 0.33f * 3.14f));
            if (t > 0.44f && t < 0.70f) lx -= (int)(hw * 0.16f * sinf((t - 0.44f) / 0.26f * 3.14f));
        }
        if (rx > lx) draw_rect(cx + lx, cy + dy, rx - lx, 1, g);
    }
}
void icon_flame_3layer(int cx, int cy, int h, uint8_t co, uint8_t cm, uint8_t ci) {
    draw_flame_layer(cx, cy, h, co); draw_flame_layer(cx + 1, cy + h / 10, (int)(h * 0.74f), cm); draw_flame_layer(cx, cy + h / 4, (int)(h * 0.44f), ci);
}
void icon_bookshelf(int cx, int cy, uint8_t c, uint8_t bg) {
    draw_round_border(cx - 42, cy - 34, 22, 68, 4, 4, c, bg); draw_round_border(cx - 12, cy - 34, 22, 68, 4, 4, c, bg);
    draw_line(cx + 18, cy - 32, cx + 34, cy + 32, 4, c); draw_line(cx + 34, cy - 36, cx + 50, cy + 28, 4, c);
    draw_line(cx + 18, cy - 32, cx + 34, cy - 36, 4, c); draw_line(cx + 34, cy + 32, cx + 50, cy + 28, 4, c);
}
void icon_music_note(int cx, int cy, int sc, uint8_t c, uint8_t bg) {
    int r = (sc > 1) ? 13 : 9, dx1 = (sc > 1) ? -20 : -14, dy1 = (sc > 1) ? 22 : 14, dx2 = (sc > 1) ? 20 : 12, dy2 = (sc > 1) ? 15 : 10, ty = (sc > 1) ? -30 : -20;
    draw_ring(cx + dx1, cy + dy1, r, 4, c); draw_circle(cx + dx1, cy + dy1, r - 4, bg);
    draw_ring(cx + dx2, cy + dy2, r, 4, c); draw_circle(cx + dx2, cy + dy2, r - 4, bg);
    draw_line(cx + dx1 + r - 2, cy + dy1, cx + dx1 + r - 2, cy + ty, 4, c);
    draw_line(cx + dx2 + r - 2, cy + dy2, cx + dx2 + r - 2, cy + ty - 7, 4, c);
    draw_line(cx + dx1 + r - 2, cy + ty, cx + dx2 + r - 2, cy + ty - 7, 5, c);
}
void icon_search(int cx, int cy, uint8_t c, uint8_t bg) { draw_ring(cx - 8, cy - 8, 28, 5, c); draw_circle(cx - 8, cy - 8, 23, bg); draw_line(cx + 12, cy + 12, cx + 34, cy + 34, 6, c); }
void icon_chart(int cx, int cy, uint8_t c) { draw_line(cx-34,cy-32,cx-34,cy+32,4,c); draw_line(cx-34,cy+32,cx+34,cy+32,4,c); draw_line(cx-22,cy+16,cx-4,cy-4,4,c); draw_line(cx-4,cy-4,cx+10,cy+8,4,c); draw_line(cx+10,cy+8,cx+30,cy-20,4,c); }
void icon_bt(int cx, int cy, int h, uint8_t c) { int hh=h/2,hw=h/3; draw_line(cx,cy-hh,cx,cy+hh,4,c); draw_line(cx,cy-hh,cx+hw,cy-hh/2,4,c); draw_line(cx+hw,cy-hh/2,cx-hw+4,cy+hh/2,4,c); draw_line(cx,cy+hh,cx+hw,cy+hh/2,4,c); draw_line(cx+hw,cy+hh/2,cx-hw+4,cy-hh/2,4,c); }
void icon_moon(int cx, int cy, int r, uint8_t c, uint8_t bg) { draw_circle(cx, cy, r, c); draw_circle(cx + r / 2, cy - r / 4, r - 2, bg); }
void icon_clock(int cx, int cy, int r, uint8_t c, uint8_t bg) { draw_ring(cx,cy,r,3,c); draw_circle(cx,cy,r-3,bg); draw_line(cx,cy,cx,cy-r/2,3,c); draw_line(cx,cy,cx+r/2,cy+r/4,3,c); }
void icon_power(int cx, int cy, int r, uint8_t c, uint8_t bg) { draw_ring(cx,cy+3,r,4,c); draw_rect(cx-8,cy-r-5,16,18,bg); draw_line(cx,cy-r-5,cx,cy+2,4,c); }
void icon_sun(int cx, int cy, uint8_t c) { draw_ring(cx,cy,10,3,c); draw_line(cx,cy-20,cx,cy-15,3,c); draw_line(cx,cy+15,cx,cy+20,3,c); draw_line(cx-20,cy,cx-15,cy,3,c); draw_line(cx+15,cy,cx+20,cy,3,c); draw_line(cx-14,cy-14,cx-10,cy-10,3,c); draw_line(cx+10,cy+10,cx+14,cy+14,3,c); draw_line(cx+14,cy-14,cx+10,cy-10,3,c); draw_line(cx-10,cy+10,cx-14,cy+14,3,c); }
void icon_battery(int x, int y, int pct, uint8_t c, uint8_t bg) { draw_round_border(x,y,42,22,4,3,c,bg); draw_rect(x+42,y+6,4,10,c); int f=32*pct/100; if(f>0) draw_rect(x+5,y+5,f,12,c); }
void icon_speaker(int cx, int cy, uint8_t c) { draw_rect(cx-18,cy-7,10,14,c); for(int i=0;i<=12;i++) draw_rect(cx-8+i,cy-7-i*8/12,1,14+i*16/12,c); draw_line(cx+11,cy-8,cx+14,cy,3,c); draw_line(cx+14,cy,cx+11,cy+8,3,c); draw_line(cx+19,cy-13,cx+23,cy,3,c); draw_line(cx+23,cy,cx+19,cy+13,3,c); }
void icon_shuffle(int cx, int cy, uint8_t c) { draw_line(cx-24,cy-12,cx-10,cy-12,4,c); draw_line(cx-10,cy-12,cx+10,cy+12,4,c); draw_line(cx+10,cy+12,cx+24,cy+12,4,c); draw_line(cx-24,cy+12,cx-10,cy+12,4,c); draw_line(cx-10,cy+12,cx+10,cy-12,4,c); draw_line(cx+10,cy-12,cx+24,cy-12,4,c); draw_line(cx+16,cy-19,cx+24,cy-12,4,c); draw_line(cx+16,cy-5,cx+24,cy-12,4,c); draw_line(cx+16,cy+5,cx+24,cy+12,4,c); draw_line(cx+16,cy+19,cx+24,cy+12,4,c); }
void icon_repeat(int cx, int cy, uint8_t c, uint8_t bg) { draw_round_border(cx-22,cy-14,44,28,10,4,c,bg); draw_line(cx+8,cy-21,cx+16,cy-14,4,c); draw_line(cx+8,cy-7,cx+16,cy-14,4,c); draw_line(cx-8,cy+7,cx-16,cy+14,4,c); draw_line(cx-8,cy+21,cx-16,cy+14,4,c); }
void icon_chevron(int cx, int cy, bool right, uint8_t c) { int dx = right ? 12 : -12; draw_line(cx - dx / 2, cy - 16, cx + dx / 2, cy, 4, c); draw_line(cx + dx / 2, cy, cx - dx / 2, cy + 16, 4, c); }
void icon_minus(int cx, int cy, uint8_t c) { draw_rect(cx - 13, cy - 2, 26, 4, c); }
void icon_plus(int cx, int cy, uint8_t c)  { draw_rect(cx - 13, cy - 2, 26, 4, c); draw_rect(cx - 2, cy - 13, 4, 26, c); }

void draw_text(bool serif, float pt, int top, int left, int right, uint8_t fg_gray, const char *txt) {
    if (!txt || g_tcmd_n >= MAX_TEXT_CMDS) return;
    TextCmd *tc = &g_tcmds[g_tcmd_n++];
    tc->active = true; tc->serif = serif; tc->pt = pt; tc->top = top; tc->left = left; tc->right = right; tc->fg = fg_gray;
    snprintf(tc->txt, sizeof(tc->txt), "%s", txt);
}

void utf8_trunc(const char *src, char *dst, size_t dst_sz, int max_chars) {
    if (!src || !dst || dst_sz == 0) return;
    size_t i = 0, o = 0; int chars = 0;
    while (src[i] && chars < max_chars && o + 5 < dst_sz) {
        unsigned char c = (unsigned char)src[i];
        size_t cl = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : 4));
        if (o + cl >= dst_sz) break;
        size_t k = 0; for (; k < cl && src[i + k]; k++) dst[o++] = src[i + k];
        i += k; if (k < cl) break; chars++;
    }
    if (src[i] && o + 4 < dst_sz) { dst[o++] = '.'; dst[o++] = '.'; dst[o++] = '.'; }
    dst[o] = '\0';
}

void draw_pager(int cur_p, int tot_items, int per_page, uint8_t fg, uint8_t border, uint8_t card_bg) {
    int tot_p = (tot_items + per_page - 1) / per_page; if (tot_p < 1) tot_p = 1;
    draw_round_border(72, 1456, 220, 74, 37, 2, border, card_bg); draw_text(false, 8.6f, 1474, 128, 960, fg, "‹ Trước");
    char ps[32]; snprintf(ps, sizeof(ps), "Trang %d / %d", cur_p + 1, tot_p); draw_text(false, 8.6f, 1474, 520, 480, fg, ps);
    draw_round_border(944, 1456, 220, 74, 37, 2, border, card_bg); draw_text(false, 8.6f, 1474, 1006, 90, fg, "Sau ›");
}
bool hit(HitBox b, int x, int y) { return (x >= b.left && x <= b.right && y >= b.top && y <= b.bottom); }

/* ======================== 2. THỐNG KÊ, TELEX & HỆ THỐNG ======================== */
DayRec *g_days = NULL; int g_day_n = 0; static int g_day_cap = 0;
static RecMonth g_rec_m[MAX_REC_M]; static int g_rec_mn = 0;
static DoneBook *g_done_books = NULL; static int g_done_n = 0, g_done_cap = 0;
static BookPos *g_book_pos = NULL; static int g_pos_n = 0, g_pos_cap = 0;
HLItem *g_hls = NULL; int g_hl_n = 0; static int g_hl_cap = 0;
BMItem *g_bms = NULL; int g_bm_n = 0; static int g_bm_cap = 0;
int g_year_goal = 12, g_day_goal = 30, g_font_pt10 = 105, g_font_family = 0, g_margin_pt = 10, g_line_h10 = 15;
bool g_stats_dirty = false;

bool is_valid_mac(const char *s) {
    if (!s || strlen(s) != 17) return false;
    for (int i = 0; i < 17; i++) { if ((i % 3) == 2) { if (s[i] != ':') return false; } else if (!isxdigit((unsigned char)s[i])) return false; }
    return true;
}
void exec_lipc_safe(const char *a1, const char *a2, const char *a3, const char *a4) {
    pid_t p = fork();
    if (p == 0) {
        int dn = open("/dev/null", O_RDWR); if (dn >= 0) { dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO); close(dn); }
        if (a4) execlp("lipc-set-prop", "lipc-set-prop", a1, a2, a3, a4, (char *)NULL);
        else execlp("lipc-set-prop", "lipc-set-prop", a1, a2, a3, (char *)NULL);
        _exit(127);
    }
    if (p > 0) waitpid(p, NULL, 0);
}
int get_lipc_int(const char *svc, const char *prop, int def_val) {
    char cmd[256], buf[64] = ""; snprintf(cmd, sizeof(cmd), "lipc-get-prop %s %s 2>/dev/null", svc, prop);
    FILE *fp = popen(cmd, "r"); if (fp) { if (fgets(buf, sizeof(buf), fp)) buf[strcspn(buf, "\r\n")] = '\0'; pclose(fp); }
    return buf[0] ? atoi(buf) : def_val;
}
int read_battery_fast(void) {
    static int cached = -1; static time_t last_ts = 0; static char bat_path[128] = "";
    time_t now = time(NULL); if (cached >= 0 && (now - last_ts) < 60) return cached;
    last_ts = now;
    if (!bat_path[0]) {
        DIR *dp = opendir("/sys/class/power_supply");
        if (dp) {
            struct dirent *ep;
            while ((ep = readdir(dp))) {
                if (ep->d_name[0] == '.') continue;
                char t[128]; snprintf(t, sizeof(t), "/sys/class/power_supply/%s/capacity", ep->d_name);
                if (access(t, R_OK) == 0) { snprintf(bat_path, sizeof(bat_path), "%s", t); break; }
            }
            closedir(dp);
        }
    }
    if (bat_path[0]) {
        FILE *fp = fopen(bat_path, "r");
        if (fp) { int v = -1; if (fscanf(fp, "%d", &v) == 1 && v >= 0 && v <= 100) { fclose(fp); cached = v; return cached; } fclose(fp); }
    }
    cached = get_lipc_int("com.lab126.powerd", "battLevel", cached >= 0 ? cached : 80);
    return cached;
}

int days_in_month(int y, int m) {
    static const int dm[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (m < 1 || m > 12) return 30;
    return (m == 2 && (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0))) ? 29 : dm[m - 1];
}
void today_ymd(int *y, int *m, int *d) {
    time_t t = time(NULL); struct tm *tm = localtime(&t);
    *y = tm ? (tm->tm_year + 1900) : 2026; *m = tm ? (tm->tm_mon + 1) : 12; *d = tm ? tm->tm_mday : 1;
}
int ymd_to_days(int y, int m, int d) { struct tm t = {0}; t.tm_year = y - 1900; t.tm_mon = m - 1; t.tm_mday = d; t.tm_hour = 12; return (int)(mktime(&t) / 86400); }
void days_to_ymd(int dn, int *y, int *m, int *d) { time_t t = (time_t)dn * 86400 + 43200; struct tm *tm = localtime(&t); *y = tm->tm_year + 1900; *m = tm->tm_mon + 1; *d = tm->tm_mday; }

DayRec *find_or_add_day(int y, int m, int d, bool create) {
    for (int i = 0; i < g_day_n; i++) if (g_days[i].y == y && g_days[i].m == m && g_days[i].d == d) return &g_days[i];
    if (!create) return NULL;
    if (g_day_n >= g_day_cap) {
        int nc = (g_day_cap == 0) ? 128 : g_day_cap * 2;
        DayRec *nb = realloc(g_days, (size_t)nc * sizeof(DayRec)); if (!nb) return NULL; g_days = nb; g_day_cap = nc;
    }
    DayRec *r = &g_days[g_day_n++]; memset(r, 0, sizeof(*r)); r->y = y; r->m = m; r->d = d; return r;
}
bool is_day_ok(int y, int m, int d, bool *out_rec) { DayRec *r = find_or_add_day(y, m, d, false); if (out_rec) *out_rec = (r && r->recovered); return (r && (r->active || r->recovered)); }
int get_rec_used(int y, int m) { for (int i = 0; i < g_rec_mn; i++) if (g_rec_m[i].y == y && g_rec_m[i].m == m) return g_rec_m[i].used; return 0; }
static void inc_rec_used(int y, int m) {
    for (int i = 0; i < g_rec_mn; i++) if (g_rec_m[i].y == y && g_rec_m[i].m == m) { g_rec_m[i].used++; return; }
    if (g_rec_mn < MAX_REC_M) g_rec_m[g_rec_mn++] = (RecMonth){y, m, 1};
}
void set_book_pos(const char *path, int page) {
    if (!path || !path[0]) return;
    for (int i = 0; i < g_pos_n; i++) if (strcmp(g_book_pos[i].path, path) == 0) { g_book_pos[i].page = page; g_stats_dirty = true; return; }
    if (g_pos_n >= g_pos_cap) {
        int nc = (g_pos_cap == 0) ? 32 : g_pos_cap * 2;
        BookPos *nb = realloc(g_book_pos, (size_t)nc * sizeof(BookPos)); if (!nb) return; g_book_pos = nb; g_pos_cap = nc;
    }
    snprintf(g_book_pos[g_pos_n].path, 256, "%s", path); g_book_pos[g_pos_n].page = page; g_pos_n++; g_stats_dirty = true;
}
int get_book_pos(const char *path) { if (!path) return 0; for (int i = 0; i < g_pos_n; i++) if (strcmp(g_book_pos[i].path, path) == 0) return g_book_pos[i].page; return 0; }

void stats_save(void) {
    FILE *fp = fopen("/mnt/us/my_os/stats.txt", "w"); if (!fp) return;
    fprintf(fp, "CFG|%d|%d|%d|%d|%d|%d|%d|%d|%d\n", g_cur_book, g_cur_page, g_dark_mode ? 1 : 0,
            g_year_goal, g_day_goal, g_font_pt10, g_font_family, g_margin_pt, g_line_h10);
    for (int i = 0; i < g_rec_mn; i++) fprintf(fp, "REC|%d-%02d|%d\n", g_rec_m[i].y, g_rec_m[i].m, g_rec_m[i].used);
    for (int i = 0; i < g_done_n; i++) fprintf(fp, "DONE|%d|%s\n", g_done_books[i].year, g_done_books[i].path);
    for (int i = 0; i < g_pos_n; i++)  fprintf(fp, "POS|%d|%s\n", g_book_pos[i].page, g_book_pos[i].path);
    for (int i = 0; i < g_day_n; i++)
        fprintf(fp, "DAY|%d-%02d-%02d|%d|%d|%d|%d\n", g_days[i].y, g_days[i].m, g_days[i].d,
                g_days[i].pages, g_days[i].secs, g_days[i].active ? 1 : 0, g_days[i].recovered ? 1 : 0);
    fclose(fp); g_stats_dirty = false;
}
void stats_flush_if_dirty(void) { if (g_stats_dirty) stats_save(); }

void stats_load(int *ob, int *op) {
    FILE *fp = fopen("/mnt/us/my_os/stats.txt", "r"); if (!fp) return;
    char line[512]; int ty, tm, td; today_ymd(&ty, &tm, &td);
    while (fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, "CFG|", 4) == 0) {
            int d = 0; sscanf(line + 4, "%d|%d|%d|%d|%d|%d|%d|%d|%d", ob, op, &d, &g_year_goal, &g_day_goal, &g_font_pt10, &g_font_family, &g_margin_pt, &g_line_h10);
            g_dark_mode = (d == 1);
            if (g_font_pt10 < 80 || g_font_pt10 > 180) g_font_pt10 = 105;
            if (g_margin_pt < 2 || g_margin_pt > 30) g_margin_pt = 10;
            if (g_line_h10 < 11 || g_line_h10 > 22) g_line_h10 = 15;
        } else if (strncmp(line, "REC|", 4) == 0 && g_rec_mn < MAX_REC_M) {
            int y, m, u; if (sscanf(line + 4, "%d-%d|%d", &y, &m, &u) == 3) g_rec_m[g_rec_mn++] = (RecMonth){y, m, u};
        } else if (strncmp(line, "DONE|", 5) == 0) {
            int yr = ty; char *p = line + 5, *sep = strchr(p, '|');
            if (sep) { *sep = '\0'; yr = atoi(p); p = sep + 1; }
            if (g_done_n >= g_done_cap) { int nc = (g_done_cap == 0) ? 32 : g_done_cap * 2; DoneBook *nb = realloc(g_done_books, (size_t)nc * sizeof(DoneBook)); if (nb) { g_done_books = nb; g_done_cap = nc; } }
            if (g_done_n < g_done_cap) { g_done_books[g_done_n].year = yr; snprintf(g_done_books[g_done_n].path, 256, "%s", p); g_done_n++; }
        } else if (strncmp(line, "POS|", 4) == 0) {
            char *sep = strchr(line + 4, '|'); if (sep) { *sep = '\0'; set_book_pos(sep + 1, atoi(line + 4)); }
        } else if (strncmp(line, "DAY|", 4) == 0) {
            int y, m, d, pg, sc, ac, rc;
            if (sscanf(line + 4, "%d-%d-%d|%d|%d|%d|%d", &y, &m, &d, &pg, &sc, &ac, &rc) == 7) {
                DayRec *dr = find_or_add_day(y, m, d, true);
                if (dr) { dr->pages = pg; dr->secs = sc; dr->active = (ac != 0); dr->recovered = (rc != 0); }
            }
        }
    }
    fclose(fp); g_stats_dirty = false;
}

bool is_book_done(const char *path, int year) { for (int i = 0; i < g_done_n; i++) if (g_done_books[i].year == year && strcmp(g_done_books[i].path, path) == 0) return true; return false; }
void toggle_book_done(const char *path, int year) {
    for (int i = 0; i < g_done_n; i++) if (g_done_books[i].year == year && strcmp(g_done_books[i].path, path) == 0) {
        for (int k = i; k + 1 < g_done_n; k++) g_done_books[k] = g_done_books[k + 1]; g_done_n--; stats_save(); return;
    }
    if (g_done_n >= g_done_cap) { int nc = (g_done_cap == 0) ? 32 : g_done_cap * 2; DoneBook *nb = realloc(g_done_books, (size_t)nc * sizeof(DoneBook)); if (!nb) return; g_done_books = nb; g_done_cap = nc; }
    g_done_books[g_done_n].year = year; snprintf(g_done_books[g_done_n].path, 256, "%s", path); g_done_n++; stats_save();
}
int count_done_in_year(int year) { int c = 0; for (int i = 0; i < g_done_n; i++) if (g_done_books[i].year == year) c++; return c; }

void stats_record_open(void) { int y, m, d; today_ymd(&y, &m, &d); DayRec *r = find_or_add_day(y, m, d, true); if (r && !r->active) { r->active = true; g_stats_dirty = true; } }
void stats_add_read(int add_pages, int add_secs) {
    int y, m, d; today_ymd(&y, &m, &d); DayRec *r = find_or_add_day(y, m, d, true);
    if (r) { r->active = true; r->pages += add_pages; if (add_secs > 300) add_secs = 300; if (add_secs > 0) r->secs += add_secs; g_stats_dirty = true; }
}
int stats_calc_streak(void) {
    int y, m, d; today_ymd(&y, &m, &d); int dn = ymd_to_days(y, m, d), s = 0;
    if (!is_day_ok(y, m, d, NULL)) dn--;
    for (int i = 0; i < 3650; i++) { int cy, cm, cd; days_to_ymd(dn - i, &cy, &cm, &cd); if (is_day_ok(cy, cm, cd, NULL)) s++; else break; }
    return s;
}
bool stats_find_missed(int *oy, int *om, int *od) {
    int y, m, d; today_ymd(&y, &m, &d); int dn = ymd_to_days(y, m, d);
    if (!is_day_ok(y, m, d, NULL)) dn--;
    for (int i = 0; i < 31; i++) {
        int cy, cm, cd; days_to_ymd(dn - i, &cy, &cm, &cd);
        if (!is_day_ok(cy, cm, cd, NULL)) {
            int py, pm, pd; days_to_ymd(dn - i - 1, &py, &pm, &pd);
            if (cm == m && cy == y && is_day_ok(py, pm, pd, NULL)) { *oy = cy; *om = cm; *od = cd; return true; }
            return false;
        }
    }
    return false;
}
bool stats_recover_now(void) {
    int ty, tm, td, my, mm, md; today_ymd(&ty, &tm, &td);
    if (get_rec_used(ty, tm) >= 3 || !stats_find_missed(&my, &mm, &md)) return false;
    DayRec *r = find_or_add_day(my, mm, md, true); if (!r) return false;
    r->recovered = true; inc_rec_used(ty, tm); stats_save(); return true;
}

static void hl_save(void) {
    FILE *fp = fopen("/mnt/us/my_os/highlights.txt", "w"); if (!fp) return;
    for (int i = 0; i < g_hl_n; i++) {
        HLItem *h = &g_hls[i];
        fprintf(fp, "%s|%s|%d|%d,%d,%d,%d|%d|", h->path, h->book, h->page, h->font_pt10, h->font_family, h->margin_pt, h->line_h10, h->nrects);
        for (int q = 0; q < h->nrects; q++) fprintf(fp, "%.1f,%.1f,%.1f,%.1f%s", h->rects[q].x0, h->rects[q].y0, h->rects[q].x1, h->rects[q].y1, (q + 1 < h->nrects) ? ";" : "");
        fprintf(fp, "|%s\n", h->text);
    }
    fclose(fp);
}
void hl_load(void) {
    g_hl_n = 0; FILE *fp = fopen("/mnt/us/my_os/highlights.txt", "r"); if (!fp) return;
    char line[1024];
    while (fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *p1 = strchr(line, '|'); if (!p1) continue; *p1++ = '\0';
        char *p2 = strchr(p1, '|');   if (!p2) continue; *p2++ = '\0';
        char *p3 = strchr(p2, '|');   if (!p3) continue; *p3++ = '\0';
        char *p4 = strchr(p3, '|');   if (!p4) continue; *p4++ = '\0';
        char *p5 = strchr(p4, '|');   if (!p5) continue; *p5++ = '\0';
        char *p6 = strchr(p5, '|');   if (!p6) continue; *p6++ = '\0';
        if (g_hl_n >= g_hl_cap) { int nc = (g_hl_cap == 0) ? 64 : g_hl_cap * 2; HLItem *nb = realloc(g_hls, (size_t)nc * sizeof(HLItem)); if (!nb) break; g_hls = nb; g_hl_cap = nc; }
        HLItem *h = &g_hls[g_hl_n++]; memset(h, 0, sizeof(*h));
        snprintf(h->path, sizeof(h->path), "%s", line); snprintf(h->book, sizeof(h->book), "%s", p1);
        h->page = atoi(p2); sscanf(p3, "%d,%d,%d,%d", &h->font_pt10, &h->font_family, &h->margin_pt, &h->line_h10);
        int nr = atoi(p4); if (nr > MAX_HL_QUADS) nr = MAX_HL_QUADS;
        char *cur = p5;
        for (int q = 0; q < nr && cur && *cur; q++) { sscanf(cur, "%f,%f,%f,%f", &h->rects[q].x0, &h->rects[q].y0, &h->rects[q].x1, &h->rects[q].y1); h->nrects++; cur = strchr(cur, ';'); if (cur) cur++; }
        snprintf(h->text, sizeof(h->text), "%s", p6);
    }
    fclose(fp);
}
void hl_add(const char *path, const char *book, int page, const HLRect *rects, int nrects, const char *txt) {
    if (g_hl_n >= g_hl_cap) { int nc = (g_hl_cap == 0) ? 64 : g_hl_cap * 2; HLItem *nb = realloc(g_hls, (size_t)nc * sizeof(HLItem)); if (!nb) return; g_hls = nb; g_hl_cap = nc; }
    HLItem *h = &g_hls[g_hl_n++]; memset(h, 0, sizeof(*h));
    snprintf(h->path, sizeof(h->path), "%s", path); snprintf(h->book, sizeof(h->book), "%s", book);
    h->page = page; h->font_pt10 = g_font_pt10; h->font_family = g_font_family; h->margin_pt = g_margin_pt; h->line_h10 = g_line_h10;
    h->nrects = (nrects > MAX_HL_QUADS) ? MAX_HL_QUADS : nrects;
    for (int q = 0; q < h->nrects; q++) h->rects[q] = rects[q];
    snprintf(h->text, sizeof(h->text), "%s", txt);
    for (char *p = h->text; *p; p++) if (*p == '\n' || *p == '\r' || *p == '|') *p = ' ';
    g_hl_ver++; hl_save();
}
void hl_delete_idx(int idx) { if (idx < 0 || idx >= g_hl_n) return; for (int i = idx; i + 1 < g_hl_n; i++) g_hls[i] = g_hls[i + 1]; g_hl_n--; g_hl_ver++; hl_save(); }

static void bm_save(void) { FILE *fp = fopen("/mnt/us/my_os/bookmarks.txt", "w"); if (!fp) return; for (int i = 0; i < g_bm_n; i++) fprintf(fp, "%s|%s|%d\n", g_bms[i].path, g_bms[i].book, g_bms[i].page); fclose(fp); }
void bm_load(void) {
    g_bm_n = 0; FILE *fp = fopen("/mnt/us/my_os/bookmarks.txt", "r"); if (!fp) return;
    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\r\n")] = '\0'; char *p1 = strchr(line, '|'); if (!p1) continue; *p1++ = '\0'; char *p2 = strchr(p1, '|'); if (!p2) continue; *p2++ = '\0';
        if (g_bm_n >= g_bm_cap) { int nc = (g_bm_cap == 0) ? 32 : g_bm_cap * 2; BMItem *nb = realloc(g_bms, (size_t)nc * sizeof(BMItem)); if (!nb) break; g_bms = nb; g_bm_cap = nc; }
        BMItem *b = &g_bms[g_bm_n++]; snprintf(b->path, sizeof(b->path), "%s", line); snprintf(b->book, sizeof(b->book), "%s", p1); b->page = atoi(p2);
    }
    fclose(fp);
}
int bm_find(const char *path, int page) { for (int i = 0; i < g_bm_n; i++) if (g_bms[i].page == page && strcmp(g_bms[i].path, path) == 0) return i; return -1; }
void bm_toggle(const char *path, const char *book, int page) {
    int idx = bm_find(path, page);
    if (idx >= 0) { for (int i = idx; i + 1 < g_bm_n; i++) g_bms[i] = g_bms[i + 1]; g_bm_n--; }
    else {
        if (g_bm_n >= g_bm_cap) { int nc = (g_bm_cap == 0) ? 32 : g_bm_cap * 2; BMItem *nb = realloc(g_bms, (size_t)nc * sizeof(BMItem)); if (!nb) return; g_bms = nb; g_bm_cap = nc; }
        BMItem *b = &g_bms[g_bm_n++]; snprintf(b->path, sizeof(b->path), "%s", path); snprintf(b->book, sizeof(b->book), "%s", book); b->page = page;
    }
    bm_save();
}

static const char *TELEX_LO[12][6] = {{"a","á","à","ả","ã","ạ"},{"ă","ắ","ằ","ẳ","ẵ","ặ"},{"â","ấ","ầ","ẩ","ẫ","ậ"},{"e","é","è","ẻ","ẽ","ẹ"},{"ê","ế","ề","ể","ễ","ệ"},{"i","í","ì","ỉ","ĩ","ị"},{"o","ó","ò","ỏ","õ","ọ"},{"ô","ố","ồ","ổ","ỗ","ộ"},{"ơ","ớ","ờ","ở","ỡ","ợ"},{"u","ú","ù","ủ","ũ","ụ"},{"ư","ứ","ừ","ử","ữ","ự"},{"y","ý","ỳ","ỷ","ỹ","ỵ"}};
static const char *TELEX_UP[12][6] = {{"A","Á","À","Ả","Ã","Ạ"},{"Ă","Ắ","Ằ","Ẳ","Ẵ","Ặ"},{"Â","Ấ","Ầ","Ẩ","Ẫ","Ậ"},{"E","É","È","Ẻ","Ẽ","Ẹ"},{"Ê","Ế","Ề","Ể","Ễ","Ệ"},{"I","Í","Ì","Ỉ","Ĩ","Ị"},{"O","Ó","Ò","Ỏ","Õ","Ọ"},{"Ô","Ố","Ồ","Ổ","Ỗ","Ộ"},{"Ơ","Ớ","Ờ","Ở","Ỡ","Ợ"},{"U","Ú","Ù","Ủ","Ũ","Ụ"},{"Ư","Ứ","Ừ","Ử","Ữ","Ự"},{"Y","Ý","Ỳ","Ỷ","Ỹ","Ỵ"}};

void utf8_pop(char *s) { size_t n = strlen(s); while (n > 0 && ((unsigned char)s[n - 1] & 0xC0) == 0x80) n--; if (n > 0) n--; s[n] = '\0'; }
static int find_vowel_cell(const char *p, size_t cl, int *orow, int *otone, bool *oup) {
    for (int r = 0; r < 12; r++) for (int t = 0; t < 6; t++) {
        if (strlen(TELEX_LO[r][t]) == cl && strncmp(p, TELEX_LO[r][t], cl) == 0) { *orow = r; *otone = t; *oup = false; return 1; }
        if (strlen(TELEX_UP[r][t]) == cl && strncmp(p, TELEX_UP[r][t], cl) == 0) { *orow = r; *otone = t; *oup = true; return 1; }
    }
    return 0;
}
static bool replace_utf8_at(char *buf, size_t max_sz, char *pos, size_t old_len, const char *rep) {
    size_t rl = strlen(rep), bl = strlen(buf), tail = strlen(pos + old_len);
    if (bl - old_len + rl >= max_sz) return false;
    memmove(pos + rl, pos + old_len, tail + 1); memcpy(pos, rep, rl); return true;
}
void telex_type(char *buf, size_t max_sz, char raw_ch, bool telex_on, bool upper) {
    char ch = upper ? (char)toupper((unsigned char)raw_ch) : raw_ch, lc_ch = (char)tolower((unsigned char)raw_ch);
    size_t len = strlen(buf);
    if (!telex_on || raw_ch == ' ') { if (len + 1 < max_sz) { buf[len] = ch; buf[len + 1] = '\0'; } return; }
    char *sp = strrchr(buf, ' '), *w = sp ? (sp + 1) : buf; size_t wl = strlen(w);
    typedef struct { size_t off, cl; int row, tone; bool up; } VTok; VTok v[16]; int vn = 0;
    for (size_t i = 0; i < wl; ) {
        unsigned char c = (unsigned char)w[i]; size_t cl = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0 ? 2 : 3);
        int r, t; bool up; if (find_vowel_cell(w + i, cl, &r, &t, &up) && vn < 16) v[vn++] = (VTok){i, cl, r, t, up}; i += cl;
    }
    int tone = (lc_ch=='s')?1:(lc_ch=='f')?2:(lc_ch=='r')?3:(lc_ch=='x')?4:(lc_ch=='j')?5:(lc_ch=='z')?0:-1;
    if (tone >= 0 && vn > 0) {
        int tgt = 0;
        if (vn > 1) {
            int diac = -1;
            for (int k = 0; k < vn; k++) if (v[k].row==1||v[k].row==2||v[k].row==4||v[k].row==7||v[k].row==8||v[k].row==10) diac = k;
            if (diac >= 0) tgt = diac; else if (vn >= 3) tgt = 1;
            else { bool hc = (v[1].off + v[1].cl < wl); if (hc || (v[0].row==6&&(v[1].row==0||v[1].row==3)) || (v[0].row==9&&v[1].row==11)) tgt = 1; }
        }
        replace_utf8_at(buf, max_sz, w + v[tgt].off, v[tgt].cl, v[tgt].up ? TELEX_UP[v[tgt].row][tone] : TELEX_LO[v[tgt].row][tone]); return;
    }
    if (lc_ch == 'd' && wl >= 1 && (w[wl-1]=='d' || w[wl-1]=='D')) { replace_utf8_at(buf, max_sz, w+wl-1, 1, (w[wl-1]=='D')?"Đ":"đ"); return; }
    if ((lc_ch=='a'||lc_ch=='e'||lc_ch=='o') && vn > 0) {
        int want=(lc_ch=='a')?0:(lc_ch=='e'?3:6), into=(lc_ch=='a')?2:(lc_ch=='e'?4:7);
        for (int k = vn - 1; k >= 0; k--) if (v[k].row == want) { replace_utf8_at(buf, max_sz, w+v[k].off, v[k].cl, v[k].up?TELEX_UP[into][v[k].tone]:TELEX_LO[into][v[k].tone]); return; }
    }
    if (lc_ch == 'w') {
        for (int k = 0; k + 1 < vn; k++) if (v[k].row==9 && v[k+1].row==6) {
            replace_utf8_at(buf, max_sz, w+v[k+1].off, v[k+1].cl, v[k+1].up?TELEX_UP[8][v[k+1].tone]:TELEX_LO[8][v[k+1].tone]);
            replace_utf8_at(buf, max_sz, w+v[k].off, v[k].cl, v[k].up?TELEX_UP[10][v[k].tone]:TELEX_LO[10][v[k].tone]); return;
        }
        for (int k = vn - 1; k >= 0; k--) {
            int into = (v[k].row==0)?1:(v[k].row==6?8:(v[k].row==9?10:-1));
            if (into >= 0) { replace_utf8_at(buf, max_sz, w+v[k].off, v[k].cl, v[k].up?TELEX_UP[into][v[k].tone]:TELEX_LO[into][v[k].tone]); return; }
        }
        const char *u = upper ? "Ư" : "ư"; size_t ul = strlen(u); if (len + ul < max_sz) { memcpy(buf+len, u, ul); buf[len+ul]='\0'; } return;
    }
    if (len + 1 < max_sz) { buf[len] = ch; buf[len + 1] = '\0'; }
}
void features_cleanup(void) { free(g_days); free(g_hls); free(g_bms); free(g_book_pos); free(g_done_books); }

/* ======================== 3. AUDIO & BLUETOOTH ======================== */
TrackItem g_tracks[MAX_TRACKS]; int g_track_count = 0;
volatile int g_seek_req_pct = -1, g_volume = 75; volatile bool g_shuffle = false, g_repeat = false;
static pthread_mutex_t g_audio_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_audio_tid;
static bool g_audio_thread_alive = false, g_audio_running = false;
static volatile bool g_audio_stop_req = false;
static int g_cur_track = 0, g_track_pct = 0, g_track_dur_sec = 0; static pid_t g_gst_pid = -1;
static pthread_mutex_t g_bt_mtx = PTHREAD_MUTEX_INITIALIZER;
static BTDev g_bt_devs[MAX_BT_DEVS]; static int g_bt_count = 0; static bool g_bt_is_conn = false, g_bt_busy = false;

static int cmp_track(const void *a, const void *b) { return strcasecmp(((const TrackItem *)a)->title, ((const TrackItem *)b)->title); }
static FILE *popen_write_pid(const char *cmd, pid_t *out_pid) {
    int pfd[2]; if (pipe(pfd) != 0) return NULL; pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return NULL; }
    if (pid == 0) { dup2(pfd[0], STDIN_FILENO); close(pfd[0]); close(pfd[1]); int dn = open("/dev/null", O_RDWR); if (dn >= 0) { dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO); close(dn); } execl("/bin/sh", "sh", "-c", cmd, (char *)NULL); _exit(127); }
    *out_pid = pid; close(pfd[0]); return fdopen(pfd[1], "w");
}
void save_favs(void) { FILE *fp = fopen("/mnt/us/my_os/favs.txt", "w"); if (!fp) return; for (int i = 0; i < g_track_count; i++) if (g_tracks[i].fav) fprintf(fp, "%s\n", g_tracks[i].path); fclose(fp); }
static void load_favs(void) {
    FILE *fp = fopen("/mnt/us/my_os/favs.txt", "r"); if (!fp) return; char line[512];
    while (fgets(line, sizeof(line), fp)) { line[strcspn(line, "\r\n")] = '\0'; for (int i = 0; i < g_track_count; i++) if (strcmp(g_tracks[i].path, line) == 0) g_tracks[i].fav = true; }
    fclose(fp);
}
void load_tracks(void) {
    g_track_count = 0; DIR *dp = opendir("/mnt/us/music"); if (!dp) return; struct dirent *ep;
    while ((ep = readdir(dp)) && g_track_count < MAX_TRACKS) {
        size_t len = strlen(ep->d_name); const char *ext = NULL;
        if (len > 4 && strcasecmp(ep->d_name + len - 4, ".mp3") == 0) ext = "MP3";
        else if (len > 4 && strcasecmp(ep->d_name + len - 4, ".wav") == 0) ext = "WAV";
        else if (len > 5 && strcasecmp(ep->d_name + len - 5, ".flac") == 0) ext = "FLAC";
        if (ext) {
            TrackItem *t = &g_tracks[g_track_count++]; char *dot = strrchr(ep->d_name, '.'); int nlen = dot ? (int)(dot - ep->d_name) : (int)len;
            snprintf(t->title, sizeof(t->title), "%.*s", nlen, ep->d_name); for (char *p = t->title; *p; p++) if (*p == '_') *p = ' ';
            snprintf(t->path, sizeof(t->path), "/mnt/us/music/%s", ep->d_name); snprintf(t->ext, sizeof(t->ext), "%s", ext); t->fav = false;
        }
    }
    closedir(dp); if (g_track_count > 1) qsort(g_tracks, (size_t)g_track_count, sizeof(TrackItem), cmp_track); load_favs();
}
static void *audio_worker(void *arg) {
    (void)arg;
    const char *gst_cmd = (access("/usr/bin/gst-launch-1.0", X_OK) == 0) ? "gst-launch-1.0 -q fdsrc ! audio/x-raw,format=S16LE,layout=interleaved,rate=44100,channels=2 ! mixersink" : "gst-launch-0.10 -q fdsrc ! audio/x-raw-int,endianness=1234,signed=true,width=16,depth=16,rate=44100,channels=2 ! mixersink";
    pid_t pid = -1; FILE *gst_fp = popen_write_pid(gst_cmd, &pid);
    pthread_mutex_lock(&g_audio_mtx); g_gst_pid = pid; pthread_mutex_unlock(&g_audio_mtx);
    if (!gst_fp) { pthread_mutex_lock(&g_audio_mtx); g_audio_running = false; pthread_mutex_unlock(&g_audio_mtx); return NULL; }
    while (!g_audio_stop_req && g_track_count > 0) {
        pthread_mutex_lock(&g_audio_mtx); int idx = (g_cur_track >= 0 && g_cur_track < g_track_count) ? g_cur_track : 0; pthread_mutex_unlock(&g_audio_mtx);
        ma_decoder decoder; ma_decoder_config cfg = ma_decoder_config_init(ma_format_s16, 2, 44100);
        if (ma_decoder_init_file(g_tracks[idx].path, &cfg, &decoder) != MA_SUCCESS) break;
        ma_uint64 tot = 0, played = 0; ma_decoder_get_length_in_pcm_frames(&decoder, &tot);
        pthread_mutex_lock(&g_audio_mtx); g_track_dur_sec = (int)(tot / 44100); g_track_pct = 0; pthread_mutex_unlock(&g_audio_mtx);
        int16_t pcm[2048 * 2]; bool ended = false;
        while (!g_audio_stop_req) {
            int sk = g_seek_req_pct;
            if (sk >= 0 && tot > 0) { ma_uint64 tgt = (tot * (ma_uint64)sk) / 100; ma_decoder_seek_to_pcm_frame(&decoder, tgt); played = tgt; pthread_mutex_lock(&g_audio_mtx); g_track_pct = sk; pthread_mutex_unlock(&g_audio_mtx); g_seek_req_pct = -1; }
            ma_uint64 rd = 0; ma_result res = ma_decoder_read_pcm_frames(&decoder, pcm, 2048, &rd);
            if (rd == 0) { if (res == MA_AT_END) ended = true; break; }
            played += rd; if (tot > 0) { int np = (int)((played * 100) / tot); pthread_mutex_lock(&g_audio_mtx); g_track_pct = np; pthread_mutex_unlock(&g_audio_mtx); }
            int vol = g_volume; if (vol < 100) for (size_t i = 0; i < (size_t)rd * 2; i++) pcm[i] = (int16_t)(((int32_t)pcm[i] * vol) / 100);
            if (fwrite(pcm, sizeof(int16_t) * 2, (size_t)rd, gst_fp) == 0) break; fflush(gst_fp); if (res == MA_AT_END) { ended = true; break; }
        }
        ma_decoder_uninit(&decoder); if (!ended || g_audio_stop_req) break;
        if (!g_repeat) { int nxt = (g_shuffle && g_track_count > 1) ? (rand() % g_track_count) : ((idx + 1) % g_track_count); pthread_mutex_lock(&g_audio_mtx); g_cur_track = nxt; pthread_mutex_unlock(&g_audio_mtx); }
    }
    fclose(gst_fp);
    pthread_mutex_lock(&g_audio_mtx); pid_t kpid = g_gst_pid; g_gst_pid = -1; g_audio_running = false; pthread_mutex_unlock(&g_audio_mtx);
    if (kpid > 0) { kill(kpid, SIGTERM); waitpid(kpid, NULL, 0); }
    return NULL;
}
void audio_stop(void) {
    if (!g_audio_thread_alive) return;
    g_audio_stop_req = true; pthread_mutex_lock(&g_audio_mtx); pid_t kpid = g_gst_pid; pthread_mutex_unlock(&g_audio_mtx);
    if (kpid > 0) kill(kpid, SIGTERM);
    pthread_join(g_audio_tid, NULL); g_audio_thread_alive = false; g_audio_stop_req = false;
    pthread_mutex_lock(&g_audio_mtx); g_audio_running = false; pthread_mutex_unlock(&g_audio_mtx);
}
void audio_play_idx(int idx) {
    if (g_track_count <= 0) return; audio_stop();
    pthread_mutex_lock(&g_audio_mtx); g_cur_track = (idx >= 0 && idx < g_track_count) ? idx : 0; g_audio_running = true; pthread_mutex_unlock(&g_audio_mtx);
    g_seek_req_pct = -1; g_audio_stop_req = false;
    if (pthread_create(&g_audio_tid, NULL, audio_worker, NULL) == 0) g_audio_thread_alive = true;
    else { pthread_mutex_lock(&g_audio_mtx); g_audio_running = false; pthread_mutex_unlock(&g_audio_mtx); }
}
bool audio_get_state(int *cur_idx, int *pct, int *dur_sec, char *ext, size_t esz) {
    pthread_mutex_lock(&g_audio_mtx); bool r = g_audio_running; int ci = g_cur_track;
    if (cur_idx) *cur_idx = ci; if (pct) *pct = g_track_pct; if (dur_sec) *dur_sec = g_track_dur_sec;
    pthread_mutex_unlock(&g_audio_mtx);
    if (ext && esz > 0) snprintf(ext, esz, "%s", (g_track_count > 0 && ci >= 0 && ci < g_track_count) ? g_tracks[ci].ext : "MP3");
    return r;
}
void refresh_bt_info(void) {
    BTDev tmp[MAX_BT_DEVS]; int cnt = 0; char buf[256] = "";
    FILE *pf = popen("lipc-get-prop com.lab126.btfd BTconnectedDevName 2>/dev/null", "r");
    if (pf) { if (fgets(buf, sizeof(buf), pf)) buf[strcspn(buf, "\r\n")] = '\0'; pclose(pf); }
    bool conn = (buf[0] && strcmp(buf, "none") != 0);
    FILE *fp = fopen("/var/local/zbluetooth/bt_config.conf", "r");
    if (fp) {
        char line[256], cur_mac[32] = "";
        while (fgets(line, sizeof(line), fp) && cnt < MAX_BT_DEVS) {
            line[strcspn(line, "\r\n")] = '\0';
            if (line[0] == '[' && strlen(line) >= 19 && line[3] == ':') snprintf(cur_mac, sizeof(cur_mac), "%.17s", line + 1);
            else if (cur_mac[0] && strncmp(line, "Name", 4) == 0) {
                char *eq = strchr(line, '=');
                if (eq) {
                    eq++; while (*eq == ' ') eq++;
                    if (is_valid_mac(cur_mac)) { snprintf(tmp[cnt].mac, 32, "%s", cur_mac); snprintf(tmp[cnt].name, 128, "%s", *eq ? eq : cur_mac); cnt++; }
                    cur_mac[0] = '\0';
                }
            }
        }
        fclose(fp);
    }
    pthread_mutex_lock(&g_bt_mtx); g_bt_is_conn = conn; g_bt_count = cnt;
    if (cnt > 0) memcpy(g_bt_devs, tmp, (size_t)cnt * sizeof(BTDev));
    pthread_mutex_unlock(&g_bt_mtx);
}
typedef struct { int mode; char mac[32]; } BTJob;
static void *bt_worker(void *arg) {
    BTJob *job = (BTJob *)arg;
    if (job->mode == 0) { exec_lipc_safe("-s", "com.lab126.btfd", "BTenable", "0:1"); sleep(1); }
    else if (job->mode == 1) { exec_lipc_safe("-s", "com.lab126.btfd", "BTenable", "1:1"); exec_lipc_safe("com.lab126.btfd", "ensureBTconnection", "1", NULL); sleep(2); }
    else if (job->mode == 2 && is_valid_mac(job->mac)) { exec_lipc_safe("-s", "com.lab126.btfd", "BTenable", "1:1"); exec_lipc_safe("com.lab126.btfd", "Connect", job->mac, NULL); sleep(2); }
    free(job); refresh_bt_info(); pthread_mutex_lock(&g_bt_mtx); g_bt_busy = false; pthread_mutex_unlock(&g_bt_mtx); return NULL;
}
void start_bt_async(int mode, const char *mac) {
    pthread_mutex_lock(&g_bt_mtx); if (g_bt_busy) { pthread_mutex_unlock(&g_bt_mtx); return; } g_bt_busy = true; pthread_mutex_unlock(&g_bt_mtx);
    BTJob *j = malloc(sizeof(BTJob)); if (!j) { pthread_mutex_lock(&g_bt_mtx); g_bt_busy = false; pthread_mutex_unlock(&g_bt_mtx); return; }
    j->mode = mode; j->mac[0] = '\0'; if (mac) snprintf(j->mac, sizeof(j->mac), "%s", mac);
    pthread_t th; pthread_attr_t attr; pthread_attr_init(&attr); pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &attr, bt_worker, j); pthread_attr_destroy(&attr);
}
void bt_get_snapshot(BTDev *out_devs, int *out_cnt, bool *out_conn, bool *out_busy) {
    pthread_mutex_lock(&g_bt_mtx);
    if (out_cnt) *out_cnt = g_bt_count;
    if (out_devs && g_bt_count > 0) memcpy(out_devs, g_bt_devs, (size_t)g_bt_count * sizeof(BTDev));
    if (out_conn) *out_conn = g_bt_is_conn; if (out_busy) *out_busy = g_bt_busy;
    pthread_mutex_unlock(&g_bt_mtx);
}
