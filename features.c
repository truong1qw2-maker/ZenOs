#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "zenos.h"

DayRec *g_days = NULL;
int g_day_n = 0;
static int g_day_cap = 0;
static RecMonth g_rec_m[MAX_REC_M];
static int g_rec_mn = 0;
static char g_done_books[MAX_DONE_B][256];
int g_done_n = 0;

HLItem *g_hls = NULL;
int g_hl_n = 0;
static int g_hl_cap = 0;
BMItem *g_bms = NULL;
int g_bm_n = 0;
static int g_bm_cap = 0;

int g_year_goal = 12, g_day_goal = 30;
int g_font_pt10 = 105, g_font_family = 0, g_margin_pt = 10, g_line_h10 = 15;

bool is_valid_mac(const char *s) {
    if (!s || strlen(s) != 17) return false;
    for (int i = 0; i < 17; i++) {
        if ((i % 3) == 2) { if (s[i] != ':') return false; }
        else if (!isxdigit((unsigned char)s[i])) return false;
    }
    return true;
}

void exec_lipc_safe(const char *a1, const char *a2, const char *a3, const char *a4) {
    pid_t p = fork();
    if (p == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO); close(dn); }
        if (a4) execlp("lipc-set-prop", "lipc-set-prop", a1, a2, a3, a4, (char *)NULL);
        else execlp("lipc-set-prop", "lipc-set-prop", a1, a2, a3, (char *)NULL);
        _exit(127);
    }
    if (p > 0) waitpid(p, NULL, 0);
}

int get_lipc_int(const char *svc, const char *prop, int def_val) {
    char cmd[256], buf[64] = "";
    snprintf(cmd, sizeof(cmd), "lipc-get-prop %s %s 2>/dev/null", svc, prop);
    FILE *fp = popen(cmd, "r");
    if (fp) { if (fgets(buf, sizeof(buf), fp)) buf[strcspn(buf, "\r\n")] = '\0'; pclose(fp); }
    return buf[0] ? atoi(buf) : def_val;
}

int read_battery_fast(void) {
    static int cached = -1;
    static time_t last_ts = 0;
    static char bat_path[128] = "";
    time_t now = time(NULL);
    if (cached >= 0 && (now - last_ts) < 60) return cached;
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
        if (fp) {
            int v = -1;
            if (fscanf(fp, "%d", &v) == 1 && v >= 0 && v <= 100) { fclose(fp); cached = v; return cached; }
            fclose(fp);
        }
    }
    cached = get_lipc_int("com.lab126.powerd", "battLevel", cached >= 0 ? cached : 80);
    return cached;
}

int days_in_month(int y, int m) {
    static const int dm[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (m < 1 || m > 12) return 30;
    bool leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
    return (m == 2 && leap) ? 29 : dm[m - 1];
}
void today_ymd(int *y, int *m, int *d) {
    time_t t = time(NULL); struct tm *tm = localtime(&t);
    *y = tm ? (tm->tm_year + 1900) : 2026; *m = tm ? (tm->tm_mon + 1) : 11; *d = tm ? tm->tm_mday : 30;
}
int ymd_to_days(int y, int m, int d) {
    struct tm t = {0}; t.tm_year = y - 1900; t.tm_mon = m - 1; t.tm_mday = d; t.tm_hour = 12;
    return (int)(mktime(&t) / 86400);
}
void days_to_ymd(int day_num, int *y, int *m, int *d) {
    time_t t = (time_t)day_num * 86400 + 43200; struct tm *tm = localtime(&t);
    *y = tm->tm_year + 1900; *m = tm->tm_mon + 1; *d = tm->tm_mday;
}

DayRec *find_or_add_day(int y, int m, int d, bool create) {
    for (int i = 0; i < g_day_n; i++)
        if (g_days[i].y == y && g_days[i].m == m && g_days[i].d == d) return &g_days[i];
    if (!create) return NULL;
    if (g_day_n >= g_day_cap) {
        int nc = (g_day_cap == 0) ? 128 : g_day_cap * 2;
        DayRec *nb = realloc(g_days, (size_t)nc * sizeof(DayRec));
        if (!nb) return NULL;
        g_days = nb; g_day_cap = nc;
    }
    DayRec *r = &g_days[g_day_n++];
    memset(r, 0, sizeof(*r)); r->y = y; r->m = m; r->d = d;
    return r;
}

bool is_day_ok(int y, int m, int d, bool *out_rec) {
    DayRec *r = find_or_add_day(y, m, d, false);
    if (out_rec) *out_rec = (r && r->recovered);
    return (r && (r->active || r->recovered));
}
int get_rec_used(int y, int m) {
    for (int i = 0; i < g_rec_mn; i++) if (g_rec_m[i].y == y && g_rec_m[i].m == m) return g_rec_m[i].used;
    return 0;
}
static void inc_rec_used(int y, int m) {
    for (int i = 0; i < g_rec_mn; i++) if (g_rec_m[i].y == y && g_rec_m[i].m == m) { g_rec_m[i].used++; return; }
    if (g_rec_mn < MAX_REC_M) g_rec_m[g_rec_mn++] = (RecMonth){y, m, 1};
}

void stats_save(void) {
    FILE *fp = fopen("/mnt/us/my_os/stats.txt", "w"); if (!fp) return;
    fprintf(fp, "CFG|%d|%d|%d|%d|%d|%d|%d|%d|%d\n", g_cur_book, g_cur_page, g_dark_mode ? 1 : 0,
            g_year_goal, g_day_goal, g_font_pt10, g_font_family, g_margin_pt, g_line_h10);
    for (int i = 0; i < g_rec_mn; i++) fprintf(fp, "REC|%d-%02d|%d\n", g_rec_m[i].y, g_rec_m[i].m, g_rec_m[i].used);
    for (int i = 0; i < g_done_n; i++) fprintf(fp, "DONE|%s\n", g_done_books[i]);
    for (int i = 0; i < g_day_n; i++)
        fprintf(fp, "DAY|%d-%02d-%02d|%d|%d|%d|%d\n", g_days[i].y, g_days[i].m, g_days[i].d,
                g_days[i].pages, g_days[i].secs, g_days[i].active ? 1 : 0, g_days[i].recovered ? 1 : 0);
    fclose(fp);
}

void stats_load(int *ob, int *op) {
    FILE *fp = fopen("/mnt/us/my_os/stats.txt", "r"); if (!fp) return;
    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, "CFG|", 4) == 0) {
            int d = 0;
            sscanf(line + 4, "%d|%d|%d|%d|%d|%d|%d|%d|%d", ob, op, &d, &g_year_goal, &g_day_goal,
                   &g_font_pt10, &g_font_family, &g_margin_pt, &g_line_h10);
            g_dark_mode = (d == 1);
            if (g_font_pt10 < 80 || g_font_pt10 > 180) g_font_pt10 = 105;
            if (g_margin_pt < 2 || g_margin_pt > 30) g_margin_pt = 10;
            if (g_line_h10 < 11 || g_line_h10 > 22) g_line_h10 = 15;
        } else if (strncmp(line, "REC|", 4) == 0 && g_rec_mn < MAX_REC_M) {
            int y, m, u; if (sscanf(line + 4, "%d-%d|%d", &y, &m, &u) == 3) g_rec_m[g_rec_mn++] = (RecMonth){y, m, u};
        } else if (strncmp(line, "DONE|", 5) == 0 && g_done_n < MAX_DONE_B) {
            snprintf(g_done_books[g_done_n++], 256, "%s", line + 5);
        } else if (strncmp(line, "DAY|", 4) == 0) {
            int y, m, d, pg, sc, ac, rc;
            if (sscanf(line + 4, "%d-%d-%d|%d|%d|%d|%d", &y, &m, &d, &pg, &sc, &ac, &rc) == 7) {
                DayRec *dr = find_or_add_day(y, m, d, true);
                if (dr) { dr->pages = pg; dr->secs = sc; dr->active = (ac != 0); dr->recovered = (rc != 0); }
            }
        }
    }
    fclose(fp);
}

bool is_book_done(const char *path) {
    for (int i = 0; i < g_done_n; i++) if (strcmp(g_done_books[i], path) == 0) return true;
    return false;
}
void mark_book_done(const char *path) {
    if (is_book_done(path) || g_done_n >= MAX_DONE_B) return;
    snprintf(g_done_books[g_done_n++], 256, "%s", path); stats_save();
}
void stats_record_open(void) {
    int y, m, d; today_ymd(&y, &m, &d);
    DayRec *r = find_or_add_day(y, m, d, true);
    if (r && !r->active) { r->active = true; stats_save(); }
}
void stats_add_read(int add_pages, int add_secs) {
    int y, m, d; today_ymd(&y, &m, &d);
    DayRec *r = find_or_add_day(y, m, d, true);
    if (r) { r->active = true; r->pages += add_pages; if (add_secs > 0 && add_secs < 300) r->secs += add_secs; stats_save(); }
}
int stats_calc_streak(void) {
    int y, m, d; today_ymd(&y, &m, &d);
    int dn = ymd_to_days(y, m, d), s = 0;
    if (!is_day_ok(y, m, d, NULL)) dn--;
    for (int i = 0; i < 3650; i++) {
        int cy, cm, cd; days_to_ymd(dn - i, &cy, &cm, &cd);
        if (is_day_ok(cy, cm, cd, NULL)) s++; else break;
    }
    return s;
}
bool stats_find_missed(int *oy, int *om, int *od) {
    int y, m, d; today_ymd(&y, &m, &d);
    int dn = ymd_to_days(y, m, d);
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

void hl_load(void) {
    g_hl_n = 0; FILE *fp = fopen("/mnt/us/my_os/highlights.txt", "r"); if (!fp) return;
    char line[600];
    while (fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *p1 = strchr(line, '|'); if (!p1) continue; *p1++ = '\0';
        char *p2 = strchr(p1, '|');   if (!p2) continue; *p2++ = '\0';
        char *p3 = strchr(p2, '|');   if (!p3) continue; *p3++ = '\0';
        char *p4 = strchr(p3, '|');   if (!p4) continue; *p4++ = '\0';
        if (g_hl_n >= g_hl_cap) {
            int nc = (g_hl_cap == 0) ? 64 : g_hl_cap * 2;
            HLItem *nb = realloc(g_hls, (size_t)nc * sizeof(HLItem));
            if (!nb) break; g_hls = nb; g_hl_cap = nc;
        }
        HLItem *h = &g_hls[g_hl_n++];
        snprintf(h->path, sizeof(h->path), "%s", line); snprintf(h->book, sizeof(h->book), "%s", p1);
        h->page = atoi(p2); sscanf(p3, "%f,%f,%f,%f", &h->x0, &h->y0, &h->x1, &h->y1);
        snprintf(h->text, sizeof(h->text), "%s", p4);
    }
    fclose(fp);
}
void hl_add(const char *path, const char *book, int page, float x0, float y0, float x1, float y1, const char *txt) {
    if (g_hl_n >= g_hl_cap) {
        int nc = (g_hl_cap == 0) ? 64 : g_hl_cap * 2;
        HLItem *nb = realloc(g_hls, (size_t)nc * sizeof(HLItem));
        if (!nb) return; g_hls = nb; g_hl_cap = nc;
    }
    HLItem *h = &g_hls[g_hl_n++];
    snprintf(h->path, sizeof(h->path), "%s", path); snprintf(h->book, sizeof(h->book), "%s", book);
    h->page = page; h->x0 = x0; h->y0 = y0; h->x1 = x1; h->y1 = y1;
    snprintf(h->text, sizeof(h->text), "%s", txt);
    for (char *p = h->text; *p; p++) if (*p == '\n' || *p == '\r' || *p == '|') *p = ' ';
    FILE *fp = fopen("/mnt/us/my_os/highlights.txt", "w"); if (!fp) return;
    for (int i = 0; i < g_hl_n; i++)
        fprintf(fp, "%s|%s|%d|%.1f,%.1f,%.1f,%.1f|%s\n", g_hls[i].path, g_hls[i].book, g_hls[i].page,
                g_hls[i].x0, g_hls[i].y0, g_hls[i].x1, g_hls[i].y1, g_hls[i].text);
    fclose(fp);
}

static void bm_save(void) {
    FILE *fp = fopen("/mnt/us/my_os/bookmarks.txt", "w"); if (!fp) return;
    for (int i = 0; i < g_bm_n; i++) fprintf(fp, "%s|%s|%d\n", g_bms[i].path, g_bms[i].book, g_bms[i].page);
    fclose(fp);
}
void bm_load(void) {
    g_bm_n = 0; FILE *fp = fopen("/mnt/us/my_os/bookmarks.txt", "r"); if (!fp) return;
    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *p1 = strchr(line, '|'); if (!p1) continue; *p1++ = '\0';
        char *p2 = strchr(p1, '|');   if (!p2) continue; *p2++ = '\0';
        if (g_bm_n >= g_bm_cap) {
            int nc = (g_bm_cap == 0) ? 32 : g_bm_cap * 2;
            BMItem *nb = realloc(g_bms, (size_t)nc * sizeof(BMItem));
            if (!nb) break; g_bms = nb; g_bm_cap = nc;
        }
        BMItem *b = &g_bms[g_bm_n++];
        snprintf(b->path, sizeof(b->path), "%s", line); snprintf(b->book, sizeof(b->book), "%s", p1); b->page = atoi(p2);
    }
    fclose(fp);
}
int bm_find(const char *path, int page) {
    for (int i = 0; i < g_bm_n; i++) if (g_bms[i].page == page && strcmp(g_bms[i].path, path) == 0) return i;
    return -1;
}
void bm_toggle(const char *path, const char *book, int page) {
    int idx = bm_find(path, page);
    if (idx >= 0) { for (int i = idx; i + 1 < g_bm_n; i++) g_bms[i] = g_bms[i + 1]; g_bm_n--; }
    else {
        if (g_bm_n >= g_bm_cap) {
            int nc = (g_bm_cap == 0) ? 32 : g_bm_cap * 2;
            BMItem *nb = realloc(g_bms, (size_t)nc * sizeof(BMItem)); if (!nb) return;
            g_bms = nb; g_bm_cap = nc;
        }
        BMItem *b = &g_bms[g_bm_n++];
        snprintf(b->path, sizeof(b->path), "%s", path); snprintf(b->book, sizeof(b->book), "%s", book); b->page = page;
    }
    bm_save();
}

static const char *TELEX_LO[12][6] = {
    {"a","á","à","ả","ã","ạ"},{"ă","ắ","ằ","ẳ","ẵ","ặ"},{"â","ấ","ầ","ẩ","ẫ","ậ"},
    {"e","é","è","ẻ","ẽ","ẹ"},{"ê","ế","ề","ể","ễ","ệ"},{"i","í","ì","ỉ","ĩ","ị"},
    {"o","ó","ò","ỏ","õ","ọ"},{"ô","ố","ồ","ổ","ỗ","ộ"},{"ơ","ớ","ờ","ở","ỡ","ợ"},
    {"u","ú","ù","ủ","ũ","ụ"},{"ư","ứ","ừ","ử","ữ","ự"},{"y","ý","ỳ","ỷ","ỹ","ỵ"}
};
static const char *TELEX_UP[12][6] = {
    {"A","Á","À","Ả","Ã","Ạ"},{"Ă","Ắ","Ằ","Ẳ","Ẵ","Ặ"},{"Â","Ấ","Ầ","Ẩ","Ẫ","Ậ"},
    {"E","É","È","Ẻ","Ẽ","Ẹ"},{"Ê","Ế","Ề","Ể","Ê","Ệ"},{"I","Í","Ì","Ỉ","Ĩ","Ị"},
    {"O","Ó","Ò","Ỏ","Õ","Ọ"},{"Ô","Ố","Ồ","Ổ","Ỗ","Ộ"},{"Ơ","Ớ","Ờ","Ở","Ỡ","Ợ"},
    {"U","Ú","Ù","Ủ","Ũ","Ụ"},{"Ư","Ứ","Ừ","Ử","Ữ","Ự"},{"Y","Ý","Ỳ","Ỷ","Ỹ","Ỵ"}
};

void utf8_pop(char *s) {
    size_t n = strlen(s);
    while (n > 0 && ((unsigned char)s[n - 1] & 0xC0) == 0x80) n--;
    if (n > 0) n--; s[n] = '\0';
}

static int find_vowel_cell(const char *p, size_t cl, int *out_row, int *out_tone, bool *out_up) {
    for (int r = 0; r < 12; r++) for (int t = 0; t < 6; t++) {
        if (strlen(TELEX_LO[r][t]) == cl && strncmp(p, TELEX_LO[r][t], cl) == 0) { *out_row = r; *out_tone = t; *out_up = false; return 1; }
        if (strlen(TELEX_UP[r][t]) == cl && strncmp(p, TELEX_UP[r][t], cl) == 0) { *out_row = r; *out_tone = t; *out_up = true; return 1; }
    }
    return 0;
}

static bool replace_utf8_at(char *buf, size_t max_sz, char *pos, size_t old_len, const char *rep) {
    size_t rl = strlen(rep), bl = strlen(buf), tail = strlen(pos + old_len);
    if (bl - old_len + rl >= max_sz) return false;
    memmove(pos + rl, pos + old_len, tail + 1); memcpy(pos, rep, rl); return true;
}

void telex_type(char *buf, size_t max_sz, char raw_ch, bool telex_on, bool upper) {
    char ch = upper ? (char)toupper((unsigned char)raw_ch) : raw_ch;
    char lc_ch = (char)tolower((unsigned char)raw_ch);
    size_t len = strlen(buf);
    if (!telex_on || raw_ch == ' ') { if (len + 1 < max_sz) { buf[len] = ch; buf[len + 1] = '\0'; } return; }
    char *sp = strrchr(buf, ' '), *w = sp ? (sp + 1) : buf;
    size_t wl = strlen(w);
    typedef struct { size_t off, cl; int row, tone; bool up; } VTok;
    VTok v[16]; int vn = 0;
    for (size_t i = 0; i < wl; ) {
        unsigned char c = (unsigned char)w[i];
        size_t cl = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0 ? 2 : 3);
        int r, t; bool up;
        if (find_vowel_cell(w + i, cl, &r, &t, &up) && vn < 16) v[vn++] = (VTok){i, cl, r, t, up};
        i += cl;
    }
    int tone = (lc_ch=='s')?1:(lc_ch=='f')?2:(lc_ch=='r')?3:(lc_ch=='x')?4:(lc_ch=='j')?5:(lc_ch=='z')?0:-1;
    if (tone >= 0 && vn > 0) {
        int tgt = 0;
        if (vn > 1) {
            int diac = -1;
            for (int k = 0; k < vn; k++) if (v[k].row == 1 || v[k].row == 2 || v[k].row == 4 || v[k].row == 7 || v[k].row == 8 || v[k].row == 10) diac = k;
            if (diac >= 0) tgt = diac;
            else if (vn >= 3) tgt = 1;
            else {
                bool has_coda = (v[1].off + v[1].cl < wl);
                if (has_coda || (v[0].row == 6 && (v[1].row == 0 || v[1].row == 3)) || (v[0].row == 9 && v[1].row == 11)) tgt = 1;
            }
        }
        const char *rep = v[tgt].up ? TELEX_UP[v[tgt].row][tone] : TELEX_LO[v[tgt].row][tone];
        replace_utf8_at(buf, max_sz, w + v[tgt].off, v[tgt].cl, rep); return;
    }
    if (lc_ch == 'd' && wl >= 1 && (w[wl - 1] == 'd' || w[wl - 1] == 'D')) {
        replace_utf8_at(buf, max_sz, w + wl - 1, 1, (w[wl - 1] == 'D') ? "Đ" : "đ"); return;
    }
    if ((lc_ch == 'a' || lc_ch == 'e' || lc_ch == 'o') && vn > 0) {
        int want = (lc_ch == 'a') ? 0 : (lc_ch == 'e' ? 3 : 6), into = (lc_ch == 'a') ? 2 : (lc_ch == 'e' ? 4 : 7);
        for (int k = vn - 1; k >= 0; k--) if (v[k].row == want) {
            replace_utf8_at(buf, max_sz, w + v[k].off, v[k].cl, v[k].up ? TELEX_UP[into][v[k].tone] : TELEX_LO[into][v[k].tone]); return;
        }
    }
    if (lc_ch == 'w') {
        for (int k = 0; k + 1 < vn; k++) if (v[k].row == 9 && v[k + 1].row == 6) {
            replace_utf8_at(buf, max_sz, w + v[k + 1].off, v[k + 1].cl, v[k + 1].up ? TELEX_UP[8][v[k + 1].tone] : TELEX_LO[8][v[k + 1].tone]);
            replace_utf8_at(buf, max_sz, w + v[k].off, v[k].cl, v[k].up ? TELEX_UP[10][v[k].tone] : TELEX_LO[10][v[k].tone]);
            return;
        }
        for (int k = vn - 1; k >= 0; k--) {
            int into = (v[k].row == 0) ? 1 : (v[k].row == 6 ? 8 : (v[k].row == 9 ? 10 : -1));
            if (into >= 0) { replace_utf8_at(buf, max_sz, w + v[k].off, v[k].cl, v[k].up ? TELEX_UP[into][v[k].tone] : TELEX_LO[into][v[k].tone]); return; }
        }
        const char *u = upper ? "Ư" : "ư"; size_t ul = strlen(u);
        if (len + ul < max_sz) { memcpy(buf + len, u, ul); buf[len + ul] = '\0'; }
        return;
    }
    if (len + 1 < max_sz) { buf[len] = ch; buf[len + 1] = '\0'; }
}

void features_cleanup(void) { free(g_days); free(g_hls); free(g_bms); }
