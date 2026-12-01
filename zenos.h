#ifndef ZENOS_H
#define ZENOS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include "fbink.h"

#define SW_PW5 1236
#define SH_PW5 1648
#define MAX_BOOKS 256
#define MAX_TRACKS 256
#define MAX_BT_DEVS 16
#define MAX_SEARCH_HITS 10
#define MAX_TOC 256
#define MAX_REC_M 32
#define MAX_DONE_B 256
#define MAX_HL_RECTS 8

typedef enum {
    VIEW_HOME = 0, VIEW_LIBRARY, VIEW_READER, VIEW_MUSIC, VIEW_BT, VIEW_PROGRESS, VIEW_SEARCH
} ViewMode;

typedef struct { char title[128], path[512], ext[8]; } BookItem;
typedef struct { char title[128], path[512], ext[8]; bool fav; } TrackItem;
typedef struct { char name[128], mac[32]; } BTDev;
typedef struct { int left, top, right, bottom; } HitBox;
typedef struct { int page; char snippet[96]; } SearchHit;
typedef struct { char title[96]; int page; } TocItem;
typedef struct { int y, m, d, pages, secs; bool active, recovered; } DayRec;
typedef struct { int y, m, used; } RecMonth;
typedef struct {
    char path[512], book[96], text[160];
    int page;
    int nrects;
    float x0[MAX_HL_RECTS], y0[MAX_HL_RECTS], x1[MAX_HL_RECTS], y1[MAX_HL_RECTS];
} HLItem;
typedef struct { char path[512], book[96]; int page; } BMItem;

/* --- Biến toàn cục chia sẻ giữa các module --- */
extern int g_fbfd;
extern uint32_t g_sw, g_sh;
extern FBInkOTConfig g_ot_serif, g_ot_sans;
extern bool g_has_serif, g_has_sans, g_dark_mode;

extern ViewMode g_view;
extern bool g_curtain_open, g_playlist_open, g_font_panel, g_hl_mode, g_toc_open;
extern int g_prog_tab, g_toc_tab;
extern int g_lib_page, g_music_page, g_hl_page, g_toc_page, g_bm_page, g_search_page;
extern int g_brightness, g_warmth;

extern BookItem g_books[MAX_BOOKS];
extern int g_book_count, g_page_count, g_cur_book, g_cur_page;
extern bool g_book_open_err;
extern uint8_t *g_cover_buf;
extern int g_cover_w, g_cover_h, g_last_ox, g_last_oy;
extern TocItem g_tocs[MAX_TOC];
extern int g_toc_n;

extern char g_search_q[96];
extern bool g_telex_on, g_kb_shift;
extern int g_search_scope;
extern SearchHit g_hits[MAX_SEARCH_HITS];
extern int g_hit_n;

extern TrackItem g_tracks[MAX_TRACKS];
extern int g_track_count;
extern atomic_int g_cur_track, g_track_pct, g_track_dur_sec, g_seek_req_pct, g_volume;
extern atomic_bool g_shuffle, g_repeat, g_audio_running;

extern BTDev g_bt_devs[MAX_BT_DEVS];
extern int g_bt_count;
extern volatile bool g_bt_is_conn, g_bt_busy;

extern DayRec *g_days;
extern int g_day_n, g_done_n;
extern char g_last_book_path[512];
extern HLItem *g_hls;
extern int g_hl_n;
extern BMItem *g_bms;
extern int g_bm_n;
extern int g_year_goal, g_day_goal, g_font_pt10, g_font_family, g_margin_pt, g_line_h10;

/* --- gfx.c --- */
void gfx_init(void);
void gfx_cleanup(void);
void gfx_begin_frame(uint8_t bg);
void gfx_blit_gray(const uint8_t *src, int w, int h, int x, int y);
void gfx_flush_dirty(void);
const uint8_t *gfx_get_backbuffer(void);
void draw_rect(int x, int y, int w, int h, uint8_t gray);
void draw_round_rect(int x, int y, int w, int h, int r, uint8_t gray);
void draw_round_border(int x, int y, int w, int h, int r, int t, uint8_t bc, uint8_t fc);
void draw_circle(int cx, int cy, int r, uint8_t gray);
void draw_ring(int cx, int cy, int r, int t, uint8_t gray);
void draw_line(int x0, int y0, int x1, int y1, int t, uint8_t gray);
void draw_tri_right(int cx, int cy, int hh, int w, uint8_t g);
void draw_tri_left(int cx, int cy, int hh, int w, uint8_t g);
void draw_heart(int cx, int cy, int s, bool filled, uint8_t fg, uint8_t bg);
void icon_flame_3layer(int cx, int cy, int h, uint8_t c_out, uint8_t c_mid, uint8_t c_in);
void icon_bookshelf(int cx, int cy, uint8_t c, uint8_t bg);
void icon_music_note(int cx, int cy, int sc, uint8_t c, uint8_t bg);
void icon_search(int cx, int cy, uint8_t c, uint8_t bg);
void icon_chart(int cx, int cy, uint8_t c);
void icon_bt(int cx, int cy, int h, uint8_t c);
void icon_moon(int cx, int cy, int r, uint8_t c, uint8_t bg);
void icon_clock(int cx, int cy, int r, uint8_t c, uint8_t bg);
void icon_power(int cx, int cy, int r, uint8_t c, uint8_t bg);
void icon_sun(int cx, int cy, uint8_t c);
void icon_battery(int x, int y, int pct, uint8_t c, uint8_t bg);
void icon_speaker(int cx, int cy, uint8_t c);
void icon_shuffle(int cx, int cy, uint8_t c);
void icon_repeat(int cx, int cy, uint8_t c, uint8_t bg);
void icon_chevron(int cx, int cy, bool right, uint8_t c);
void icon_minus(int cx, int cy, uint8_t c);
void icon_plus(int cx, int cy, uint8_t c);
int  draw_text(bool serif, float pt, int top, int left, int right, uint8_t fg_gray, const char *txt);
void utf8_trunc(const char *src, char *dst, size_t dst_sz, int max_chars);
void utf8_copy_trunc(char *dst, size_t dst_sz, const char *src);
bool contains_case_insensitive(const char *text, const char *query);
void draw_pager(int cur_p, int tot_items, int per_page, uint8_t fg, uint8_t border, uint8_t card_bg);
bool hit(HitBox b, int x, int y);

/* --- features.c --- */
bool is_valid_mac(const char *s);
void exec_lipc_safe(const char *a1, const char *a2, const char *a3, const char *a4);
int  get_lipc_int(const char *svc, const char *prop, int def_val);
int  read_battery_fast(void);
int  days_in_month(int y, int m);
void today_ymd(int *y, int *m, int *d);
int  ymd_to_days(int y, int m, int d);
void days_to_ymd(int day_num, int *y, int *m, int *d);
DayRec *find_or_add_day(int y, int m, int d, bool create);
bool is_day_ok(int y, int m, int d, bool *out_rec);
int  get_rec_used(int y, int m);
void stats_save(void);
void stats_load(int *ob, int *op);
int  book_pos_get(const char *path);
void book_pos_set(const char *path, int page);
bool is_book_done(const char *path);
int count_books_done_this_year(void);
void mark_book_done(const char *path);
void toggle_book_done(const char *path);
void stats_record_open(void);
void stats_add_read(int add_pages, int add_secs, bool save_now);
int  stats_calc_streak(void);
bool stats_find_missed(int *oy, int *om, int *od);
bool stats_recover_now(void);
void hl_load(void);
void hl_add_rects(const char *path, const char *book, int page, int nrects,
                  const float *x0, const float *y0, const float *x1, const float *y1, const char *txt);
void hl_delete(int idx);
void bm_load(void);
int  bm_find(const char *path, int page);
void bm_toggle(const char *path, const char *book, int page);
void utf8_pop(char *s);
void telex_type(char *buf, size_t max_sz, char raw_ch, bool telex_on, bool upper);
void features_cleanup(void);

/* --- audio_bt.c --- */
void load_tracks(void);
void save_favs(void);
void audio_play_idx(int idx);
void audio_stop(void);
void audio_get_state(bool *running, int *cur_track, int *pct, int *dur_sec);
void refresh_bt_info(void);
void start_bt_async(int mode, const char *mac);
int  bt_get_snapshot(BTDev *out, int max_n, bool *is_conn, bool *busy);
bool bt_consume_dirty(void);
void audio_bt_cleanup(void);

/* --- reader.c --- */
void reader_init(void);
void reader_cleanup(void);
void reader_invalidate_cache(void);
bool reader_has_doc(void);
void load_books(void);
void open_book_idx(int idx, int resume_page);
void apply_mupdf_layout(bool preserve_pos);
const uint8_t *mupdf_render_box_cached(int pnum, int max_w, int max_h, int *out_w, int *out_h, bool invert, bool apply_hl);
void do_highlight_drag(int sx, int sy, int ex, int ey);
void search_inside_book(void);
bool search_inside_book_active(void);
bool search_inside_book_step(void);
void search_inside_book_cancel(void);
void search_inside_book_user_cancel(void);
bool search_inside_book_cancelled(void);
void search_inside_book_progress(int *done, int *total);
/* Aliases used by main.c / ui_views.c (v6.0-fix) */
bool reader_search_active(void);
bool reader_search_cancelled(void);
void reader_search_progress(int *done, int *total);

/* --- ui_views.c --- */
void render_ui(bool full_flash);

#endif
