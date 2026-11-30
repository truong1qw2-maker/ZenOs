#ifndef ZENOS_FEATURES_H
#define ZENOS_FEATURES_H

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_DAYS 120
#define MAX_REC_M 16
#define MAX_DONE_B 64
#define MAX_HL 64

typedef struct { int y, m, d, pages, secs; bool active, recovered; } DayRec;
typedef struct { int y, m, used; } RecMonth;
typedef struct { char path[256], book[96], text[160]; int page; float x0, y0, x1, y1; } HLItem;

static DayRec g_days[MAX_DAYS];
static int g_day_n = 0;
static RecMonth g_rec_m[MAX_REC_M];
static int g_rec_mn = 0;
static char g_done_books[MAX_DONE_B][256];
static int g_done_n = 0;

static HLItem g_hls[MAX_HL];
static int g_hl_n = 0;

static int g_year_goal = 12, g_day_goal = 30;
static int g_font_pt10 = 105; /* 10.5 pt */
static int g_font_family = 0; /* 0: Có chân (Serif), 1: Không chân (Sans) */
extern bool g_dark_mode;
extern int g_cur_book, g_cur_page;

static void today_ymd(int *y, int *m, int *d) {
    time_t t = time(NULL); struct tm *tm = localtime(&t);
    *y = tm ? (tm->tm_year + 1900) : 2026;
    *m = tm ? (tm->tm_mon + 1) : 11;
    *d = tm ? tm->tm_mday : 30;
}

static int ymd_to_days(int y, int m, int d) {
    struct tm t = {0}; t.tm_year = y - 1900; t.tm_mon = m - 1; t.tm_mday = d; t.tm_hour = 12;
    return (int)(mktime(&t) / 86400);
}

static void days_to_ymd(int day_num, int *y, int *m, int *d) {
    time_t t = (time_t)day_num * 86400 + 43200;
    struct tm *tm = localtime(&t);
    *y = tm->tm_year + 1900; *m = tm->tm_mon + 1; *d = tm->tm_mday;
}

static DayRec *find_or_add_day(int y, int m, int d, bool create) {
    for (int i = 0; i < g_day_n; i++)
        if (g_days[i].y == y && g_days[i].m == m && g_days[i].d == d) return &g_days[i];
    if (!create || g_day_n >= MAX_DAYS) return NULL;
    DayRec *r = &g_days[g_day_n++];
    memset(r, 0, sizeof(*r)); r->y = y; r->m = m; r->d = d;
    return r;
}

static bool is_day_ok(int y, int m, int d, bool *out_rec) {
    DayRec *r = find_or_add_day(y, m, d, false);
    if (out_rec) *out_rec = (r && r->recovered);
    return (r && (r->active || r->recovered));
}

static int get_rec_used(int y, int m) {
    for (int i = 0; i < g_rec_mn; i++) if (g_rec_m[i].y == y && g_rec_m[i].m == m) return g_rec_m[i].used;
    return 0;
}

static void inc_rec_used(int y, int m) {
    for (int i = 0; i < g_rec_mn; i++) if (g_rec_m[i].y == y && g_rec_m[i].m == m) { g_rec_m[i].used++; return; }
    if (g_rec_mn < MAX_REC_M) { g_rec_m[g_rec_mn++] = (RecMonth){y, m, 1}; }
}

static void stats_save(void) {
    FILE *fp = fopen("/mnt/us/my_os/stats.txt", "w");
    if (!fp) return;
    fprintf(fp, "CFG|%d|%d|%d|%d|%d|%d|%d\n", g_cur_book, g_cur_page, g_dark_mode ? 1 : 0,
            g_year_goal, g_day_goal, g_font_pt10, g_font_family);
    for (int i = 0; i < g_rec_mn; i++) fprintf(fp, "REC|%d-%02d|%d\n", g_rec_m[i].y, g_rec_m[i].m, g_rec_m[i].used);
    for (int i = 0; i < g_done_n; i++) fprintf(fp, "DONE|%s\n", g_done_books[i]);
    for (int i = 0; i < g_day_n; i++)
        fprintf(fp, "DAY|%d-%02d-%02d|%d|%d|%d|%d\n", g_days[i].y, g_days[i].m, g_days[i].d,
                g_days[i].pages, g_days[i].secs, g_days[i].active ? 1 : 0, g_days[i].recovered ? 1 : 0);
    fclose(fp);
}

static void stats_load(int *ob, int *op) {
    FILE *fp = fopen("/mnt/us/my_os/stats.txt", "r");
    if (!fp) return;
    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, "CFG|", 4) == 0) {
            int d = 0;
            sscanf(line + 4, "%d|%d|%d|%d|%d|%d|%d", ob, op, &d, &g_year_goal, &g_day_goal, &g_font_pt10, &g_font_family);
            g_dark_mode = (d == 1);
            if (g_font_pt10 < 80 || g_font_pt10 > 180) g_font_pt10 = 105;
        } else if (strncmp(line, "REC|", 4) == 0 && g_rec_mn < MAX_REC_M) {
            int y, m, u;
            if (sscanf(line + 4, "%d-%d|%d", &y, &m, &u) == 3) g_rec_m[g_rec_mn++] = (RecMonth){y, m, u};
        } else if (strncmp(line, "DONE|", 5) == 0 && g_done_n < MAX_DONE_B) {
            snprintf(g_done_books[g_done_n++], 256, "%s", line + 5);
        } else if (strncmp(line, "DAY|", 4) == 0 && g_day_n < MAX_DAYS) {
            int y, m, d, pg, sc, ac, rc;
            if (sscanf(line + 4, "%d-%d-%d|%d|%d|%d|%d", &y, &m, &d, &pg, &sc, &ac, &rc) == 7)
                g_days[g_day_n++] = (DayRec){y, m, d, pg, sc, ac != 0, rc != 0};
        }
    }
    fclose(fp);
}

static bool is_book_done(const char *path) {
    for (int i = 0; i < g_done_n; i++) if (strcmp(g_done_books[i], path) == 0) return true;
    return false;
}
static void mark_book_done(const char *path) {
    if (is_book_done(path) || g_done_n >= MAX_DONE_B) return;
    snprintf(g_done_books[g_done_n++], 256, "%s", path);
    stats_save();
}

static void stats_record_open(void) {
    int y, m, d; today_ymd(&y, &m, &d);
    DayRec *r = find_or_add_day(y, m, d, true);
    if (r && !r->active) { r->active = true; stats_save(); }
}

static void stats_add_read(int add_pages, int add_secs) {
    int y, m, d; today_ymd(&y, &m, &d);
    DayRec *r = find_or_add_day(y, m, d, true);
    if (r) {
        r->active = true; r->pages += add_pages;
        if (add_secs > 0 && add_secs < 300) r->secs += add_secs;
        stats_save();
    }
}

static int stats_calc_streak(void) {
    int y, m, d; today_ymd(&y, &m, &d);
    int dn = ymd_to_days(y, m, d), s = 0;
    if (!is_day_ok(y, m, d, NULL)) dn--;
    for (int i = 0; i < 365; i++) {
        int cy, cm, cd; days_to_ymd(dn - i, &cy, &cm, &cd);
        if (is_day_ok(cy, cm, cd, NULL)) s++; else break;
    }
    return s;
}

static bool stats_find_missed(int *oy, int *om, int *od) {
    int y, m, d; today_ymd(&y, &m, &d);
    int dn = ymd_to_days(y, m, d);
    if (!is_day_ok(y, m, d, NULL)) dn--;
    for (int i = 0; i < 30; i++) {
        int cy, cm, cd; days_to_ymd(dn - i, &cy, &cm, &cd);
        if (!is_day_ok(cy, cm, cd, NULL)) {
            int py, pm, pd; days_to_ymd(dn - i - 1, &py, &pm, &pd);
            if (cm == m && cy == y && is_day_ok(py, pm, pd, NULL)) { *oy = cy; *om = cm; *od = cd; return true; }
            return false;
        }
    }
    return false;
}

static bool stats_recover_now(void) {
    int ty, tm, td, my, mm, md;
    today_ymd(&ty, &tm, &td);
    if (get_rec_used(ty, tm) >= 3) return false;
    if (!stats_find_missed(&my, &mm, &md)) return false;
    DayRec *r = find_or_add_day(my, mm, md, true);
    if (!r) return false;
    r->recovered = true;
    inc_rec_used(ty, tm);
    stats_save();
    return true;
}

/* Highlights */
static void hl_load(void) {
    g_hl_n = 0;
    FILE *fp = fopen("/mnt/us/my_os/highlights.txt", "r");
    if (!fp) return;
    char line[600];
    while (fgets(line, sizeof(line), fp) && g_hl_n < MAX_HL) {
        line[strcspn(line, "\r\n")] = '\0';
        HLItem *h = &g_hls[g_hl_n];
        char *p1 = strchr(line, '|'); if (!p1) continue; *p1++ = '\0';
        char *p2 = strchr(p1, '|');   if (!p2) continue; *p2++ = '\0';
        char *p3 = strchr(p2, '|');   if (!p3) continue; *p3++ = '\0';
        char *p4 = strchr(p3, '|');   if (!p4) continue; *p4++ = '\0';
        snprintf(h->path, sizeof(h->path), "%s", line);
        snprintf(h->book, sizeof(h->book), "%s", p1);
        h->page = atoi(p2);
        sscanf(p3, "%f,%f,%f,%f", &h->x0, &h->y0, &h->x1, &h->y1);
        snprintf(h->text, sizeof(h->text), "%s", p4);
        g_hl_n++;
    }
    fclose(fp);
}

static void hl_save(void) {
    FILE *fp = fopen("/mnt/us/my_os/highlights.txt", "w");
    if (!fp) return;
    for (int i = 0; i < g_hl_n; i++) {
        HLItem *h = &g_hls[i];
        fprintf(fp, "%s|%s|%d|%.1f,%.1f,%.1f,%.1f|%s\n", h->path, h->book, h->page, h->x0, h->y0, h->x1, h->y1, h->text);
    }
    fclose(fp);
}

static void hl_add(const char *path, const char *book, int page, float x0, float y0, float x1, float y1, const char *txt) {
    if (g_hl_n >= MAX_HL) return;
    HLItem *h = &g_hls[g_hl_n++];
    snprintf(h->path, sizeof(h->path), "%s", path);
    snprintf(h->book, sizeof(h->book), "%s", book);
    h->page = page; h->x0 = x0; h->y0 = y0; h->x1 = x1; h->y1 = y1;
    snprintf(h->text, sizeof(h->text), "%s", txt);
    for (char *p = h->text; *p; p++) if (*p == '\n' || *p == '\r' || *p == '|') *p = ' ';
    hl_save();
}

/* Bàn phím Telex Tiếng Việt UTF-8 */
static const char *TELEX_TBL[12][6] = {
    {"a","á","à","ả","ã","ạ"}, {"ă","ắ","ằ","ẳ","ẵ","ặ"}, {"â","ấ","ầ","ẩ","ẫ","ậ"},
    {"e","é","è","ẻ","ẽ","ẹ"}, {"ê","ế","ề","ể","ễ","ệ"}, {"i","í","ì","ỉ","ĩ","ị"},
    {"o","ó","ò","ỏ","õ","ọ"}, {"ô","ố","ồ","ổ","ỗ","ộ"}, {"ơ","ớ","ờ","ở","ỡ","ợ"},
    {"u","ú","ù","ủ","ũ","ụ"}, {"ư","ứ","ừ","ử","ữ","ự"}, {"y","ý","ỳ","ỷ","ỹ","ỵ"}
};

static void utf8_pop(char *s) {
    size_t n = strlen(s);
    while (n > 0 && ((unsigned char)s[n - 1] & 0xC0) == 0x80) n--;
    if (n > 0) n--;
    s[n] = '\0';
}

static void telex_type(char *buf, size_t max_sz, char ch, bool telex_on) {
    size_t len = strlen(buf);
    if (!telex_on || ch == ' ') {
        if (len + 1 < max_sz) { buf[len] = ch; buf[len + 1] = '\0'; }
        return;
    }
    char *sp = strrchr(buf, ' ');
    char *w = sp ? (sp + 1) : buf;
    size_t wl = strlen(w);

    int tone = (ch=='s')?1:(ch=='f')?2:(ch=='r')?3:(ch=='x')?4:(ch=='j')?5:(ch=='z')?0:-1;
    if (tone >= 0 && wl > 0) {
        for (int pos = (int)wl - 1; pos >= 0; pos--) {
            if (((unsigned char)w[pos] & 0xC0) == 0x80) continue;
            size_t cl = ((unsigned char)w[pos] < 0x80) ? 1 : (((unsigned char)w[pos] & 0xE0) == 0xC0 ? 2 : 3);
            for (int r = 0; r < 12; r++) {
                for (int t = 0; t < 6; t++) {
                    if (strlen(TELEX_TBL[r][t]) == cl && strncmp(w + pos, TELEX_TBL[r][t], cl) == 0) {
                        const char *rep = TELEX_TBL[r][tone];
                        size_t rl = strlen(rep), tail = strlen(w + pos + cl);
                        if (len - cl + rl < max_sz) {
                            memmove(w + pos + rl, w + pos + cl, tail + 1);
                            memcpy(w + pos, rep, rl);
                            return;
                        }
                    }
                }
            }
        }
    }
    if (wl >= 1) {
        const char *rep = NULL;
        size_t cl = 1;
        char lc = w[wl - 1];
        if (ch == 'd' && lc == 'd') rep = "đ";
        else if (ch == 'a' && lc == 'a') rep = "â";
        else if (ch == 'e' && lc == 'e') rep = "ê";
        else if (ch == 'o' && lc == 'o') rep = "ô";
        else if (ch == 'w') {
            if (lc == 'a') rep = "ă"; else if (lc == 'o') rep = "ơ"; else if (lc == 'u') rep = "ư"; else { rep = "ư"; cl = 0; }
        }
        if (rep) {
            size_t rl = strlen(rep);
            if (len - cl + rl < max_sz) { memcpy(w + wl - cl, rep, rl); w[wl - cl + rl] = '\0'; return; }
        }
    }
    if (len + 1 < max_sz) { buf[len] = ch; buf[len + 1] = '\0'; }
}

#endif
