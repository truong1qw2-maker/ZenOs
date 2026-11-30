#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "fbink.h"
#include "mupdf/fitz.h"
#include "zenos_gfx.h"
#include "zenos_features.h"

#define MA_NO_DEVICE_IO
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

#define MAX_BOOKS 32
#define MAX_TRACKS 128
#define MAX_BT_DEVS 16
#define MAX_SEARCH_HITS 10

typedef enum { VIEW_HOME = 0, VIEW_LIBRARY, VIEW_READER, VIEW_MUSIC, VIEW_BT, VIEW_PROGRESS, VIEW_SEARCH } ViewMode;
typedef struct { char title[128], path[512], ext[8]; } BookItem;
typedef struct { char title[128], path[512]; bool fav; } TrackItem;
typedef struct { char name[128], mac[32]; } BTDev;
typedef struct { int left, top, right, bottom; } HitBox;
typedef struct { int page; char snippet[96]; } SearchHit;

int g_fbfd = -1;
uint32_t g_sw = 1236, g_sh = 1648;
FBInkOTConfig g_ot_serif = {0}, g_ot_sans = {0};
bool g_has_serif = false, g_has_sans = false, g_dark_mode = false;

static ViewMode g_view = VIEW_HOME;
static bool g_curtain_open = false, g_playlist_open = false, g_font_panel = false, g_hl_mode = false;
static int g_prog_tab = 0; /* 0: Mục tiêu, 1: Chuỗi */
static int g_brightness = 10, g_warmth = 8;

static fz_context *g_fz = NULL;
static fz_document *g_doc = NULL;
static BookItem g_books[MAX_BOOKS];
static int g_book_count = 0, g_page_count = 0;
int g_cur_book = 0, g_cur_page = 0;
static time_t g_read_ts = 0;

static uint8_t *g_cover_buf = NULL;
static int g_cover_w = 0, g_cover_h = 0;
static fz_matrix g_last_ctm;
static int g_last_ox = 48, g_last_oy = 112;

static char g_search_q[96] = "";
static bool g_telex_on = true;
static int g_search_scope = 0; /* 0: Tên sách, 1: Trong sách */
static SearchHit g_hits[MAX_SEARCH_HITS];
static int g_hit_n = 0;

static TrackItem g_tracks[MAX_TRACKS];
static int g_track_count = 0;
static volatile int g_cur_track = 0, g_track_pct = 0, g_track_dur_sec = 0, g_seek_req_pct = -1;
static volatile bool g_shuffle = false, g_repeat = false;

static BTDev g_bt_devs[MAX_BT_DEVS];
static int g_bt_count = 0;
static bool g_bt_is_conn = false;

static pthread_t g_audio_tid;
static volatile bool g_audio_running = false, g_audio_stop_req = false;
static volatile int g_volume = 75;
static pid_t g_gst_pid = -1;
static bool g_fast_mode = false;

static void run_cmd_str(const char *cmd, char *out, size_t out_sz) {
    if (out && out_sz > 0) out[0] = '\0';
    FILE *fp = popen(cmd, "r");
    if (!fp) return;
    if (out && out_sz > 0 && fgets(out, (int)out_sz, fp)) out[strcspn(out, "\r\n")] = '\0';
    pclose(fp);
}
static int get_lipc_int(const char *svc, const char *prop, int def_val) {
    char cmd[256], buf[64];
    snprintf(cmd, sizeof(cmd), "lipc-get-prop %s %s 2>/dev/null", svc, prop);
    run_cmd_str(cmd, buf, sizeof(buf));
    return buf[0] ? atoi(buf) : def_val;
}
static void set_lipc_int(const char *svc, const char *prop, int val) {
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "lipc-set-prop %s %s %d >/dev/null 2>&1", svc, prop, val);
    system(cmd);
}
static FILE *popen_write_pid(const char *cmd, pid_t *out_pid) {
    int pfd[2];
    if (pipe(pfd) != 0) return NULL;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return NULL; }
    if (pid == 0) {
        dup2(pfd[0], STDIN_FILENO); close(pfd[0]); close(pfd[1]);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO); close(dn); }
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    *out_pid = pid; close(pfd[0]);
    return fdopen(pfd[1], "w");
}
static void utf8_trunc(const char *src, char *dst, size_t dst_sz, int max_chars) {
    size_t i = 0, o = 0; int chars = 0;
    while (src[i] && chars < max_chars && o + 5 < dst_sz) {
        unsigned char c = (unsigned char)src[i];
        size_t cl = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0 ? 2 : ((c & 0xF0) == 0xE0 ? 3 : 4));
        if (o + cl >= dst_sz) break;
        for (size_t k = 0; k < cl && src[i + k]; k++) dst[o++] = src[i + k];
        i += cl; chars++;
    }
    if (src[i] && o + 4 < dst_sz) { dst[o++] = '.'; dst[o++] = '.'; dst[o++] = '.'; }
    dst[o] = '\0';
}

/* Audio */
static void save_favs(void) {
    FILE *fp = fopen("/mnt/us/my_os/favs.txt", "w");
    if (!fp) return;
    for (int i = 0; i < g_track_count; i++) if (g_tracks[i].fav) fprintf(fp, "%s\n", g_tracks[i].path);
    fclose(fp);
}
static void load_favs(void) {
    FILE *fp = fopen("/mnt/us/my_os/favs.txt", "r");
    if (!fp) return;
    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\r\n")] = '\0';
        for (int i = 0; i < g_track_count; i++) if (strcmp(g_tracks[i].path, line) == 0) g_tracks[i].fav = true;
    }
    fclose(fp);
}
static void *audio_worker(void *arg) {
    (void)arg;
    const char *gst_cmd = (access("/usr/bin/gst-launch-1.0", X_OK) == 0)
        ? "gst-launch-1.0 -q fdsrc ! audio/x-raw,format=S16LE,layout=interleaved,rate=44100,channels=2 ! mixersink"
        : "gst-launch-0.10 -q fdsrc ! audio/x-raw-int,endianness=1234,signed=true,width=16,depth=16,rate=44100,channels=2 ! mixersink";
    FILE *gst_fp = popen_write_pid(gst_cmd, &g_gst_pid);
    if (!gst_fp) { g_audio_running = false; return NULL; }
    while (!g_audio_stop_req && g_track_count > 0) {
        int idx = (g_cur_track >= 0 && g_cur_track < g_track_count) ? g_cur_track : 0;
        ma_decoder decoder; ma_decoder_config cfg = ma_decoder_config_init(ma_format_s16, 2, 44100);
        if (ma_decoder_init_file(g_tracks[idx].path, &cfg, &decoder) != MA_SUCCESS) break;
        ma_uint64 tot = 0, played = 0; ma_decoder_get_length_in_pcm_frames(&decoder, &tot);
        g_track_dur_sec = (int)(tot / 44100); g_track_pct = 0;
        int16_t pcm[2048 * 2]; bool ended = false;
        while (!g_audio_stop_req) {
            if (g_seek_req_pct >= 0 && tot > 0) {
                ma_uint64 tgt = (tot * (ma_uint64)g_seek_req_pct) / 100;
                ma_decoder_seek_to_pcm_frame(&decoder, tgt); played = tgt; g_track_pct = g_seek_req_pct; g_seek_req_pct = -1;
            }
            ma_uint64 rd = 0; ma_result res = ma_decoder_read_pcm_frames(&decoder, pcm, 2048, &rd);
            if (rd == 0) { if (res == MA_AT_END) ended = true; break; }
            played += rd; if (tot > 0) g_track_pct = (int)((played * 100) / tot);
            int vol = g_volume;
            if (vol < 100) for (size_t i = 0; i < (size_t)rd * 2; i++) pcm[i] = (int16_t)(((int32_t)pcm[i] * vol) / 100);
            if (fwrite(pcm, sizeof(int16_t) * 2, (size_t)rd, gst_fp) == 0) break;
            fflush(gst_fp);
            if (res == MA_AT_END) { ended = true; break; }
        }
        ma_decoder_uninit(&decoder);
        if (!ended || g_audio_stop_req) break;
        if (!g_repeat) g_cur_track = (g_shuffle && g_track_count > 1) ? (rand() % g_track_count) : ((idx + 1) % g_track_count);
    }
    fclose(gst_fp);
    if (g_gst_pid > 0) { kill(g_gst_pid, SIGTERM); waitpid(g_gst_pid, NULL, 0); g_gst_pid = -1; }
    g_audio_running = false;
    return NULL;
}
static void audio_stop(void) {
    if (!g_audio_running) return;
    g_audio_stop_req = true; if (g_gst_pid > 0) kill(g_gst_pid, SIGTERM);
    pthread_join(g_audio_tid, NULL); g_audio_stop_req = false; g_audio_running = false;
}
static void audio_play_idx(int idx) {
    if (g_track_count <= 0) return;
    audio_stop(); g_cur_track = (idx >= 0 && idx < g_track_count) ? idx : 0;
    g_seek_req_pct = -1; g_audio_stop_req = false; g_audio_running = true;
    pthread_create(&g_audio_tid, NULL, audio_worker, NULL);
}

static void scan_book_dir(const char *dir) {
    DIR *dp = opendir(dir); if (!dp) return;
    struct dirent *ep;
    const char *exts[6] = {".epub", ".pdf", ".cbz", ".fb2", ".xps", ".txt"};
    const char *lbls[6] = {"EPUB", "PDF", "CBZ", "FB2", "XPS", "TXT"};
    while ((ep = readdir(dp)) && g_book_count < MAX_BOOKS) {
        size_t len = strlen(ep->d_name);
        for (int k = 0; k < 6; k++) {
            size_t el = strlen(exts[k]);
            if (len > el && strcasecmp(ep->d_name + len - el, exts[k]) == 0) {
                BookItem *b = &g_books[g_book_count++];
                snprintf(b->title, sizeof(b->title), "%.*s", (int)(len - el), ep->d_name);
                for (char *p = b->title; *p; p++) if (*p == '_') *p = ' ';
                snprintf(b->path, sizeof(b->path), "%s/%s", dir, ep->d_name);
                snprintf(b->ext, sizeof(b->ext), "%s", lbls[k]);
                break;
            }
        }
    }
    closedir(dp);
}
static void load_books(void) { g_book_count = 0; scan_book_dir("/mnt/us/books"); if (g_book_count == 0) scan_book_dir("/mnt/us/documents"); }
static void load_tracks(void) {
    g_track_count = 0; DIR *dp = opendir("/mnt/us/music"); if (!dp) return;
    struct dirent *ep;
    while ((ep = readdir(dp)) && g_track_count < MAX_TRACKS) {
        size_t len = strlen(ep->d_name);
        bool ok = (len > 4 && (!strcasecmp(ep->d_name + len - 4, ".mp3") || !strcasecmp(ep->d_name + len - 4, ".wav"))) || (len > 5 && !strcasecmp(ep->d_name + len - 5, ".flac"));
        if (ok) {
            TrackItem *t = &g_tracks[g_track_count++];
            char *dot = strrchr(ep->d_name, '.'); int nlen = dot ? (int)(dot - ep->d_name) : (int)len;
            snprintf(t->title, sizeof(t->title), "%.*s", nlen, ep->d_name);
            for (char *p = t->title; *p; p++) if (*p == '_') *p = ' ';
            snprintf(t->path, sizeof(t->path), "/mnt/us/music/%s", ep->d_name); t->fav = false;
        }
    }
    closedir(dp); load_favs();
}
static void refresh_bt_info(void) {
    g_bt_count = 0; char buf[256];
    run_cmd_str("lipc-get-prop com.lab126.btfd BTconnectedDevName 2>/dev/null", buf, sizeof(buf));
    g_bt_is_conn = (buf[0] && strcmp(buf, "none") != 0);
    FILE *fp = fopen("/var/local/zbluetooth/bt_config.conf", "r"); if (!fp) return;
    char line[256], cur_mac[32] = "";
    while (fgets(line, sizeof(line), fp) && g_bt_count < MAX_BT_DEVS) {
        line[strcspn(line, "\r\n")] = '\0';
        if (line[0] == '[' && strlen(line) >= 19 && line[3] == ':') snprintf(cur_mac, sizeof(cur_mac), "%.17s", line + 1);
        else if (cur_mac[0] && strncmp(line, "Name", 4) == 0) {
            char *eq = strchr(line, '=');
            if (eq) {
                eq++; while (*eq == ' ') eq++;
                BTDev *d = &g_bt_devs[g_bt_count++];
                snprintf(d->mac, sizeof(d->mac), "%s", cur_mac); snprintf(d->name, sizeof(d->name), "%s", *eq ? eq : cur_mac);
                cur_mac[0] = '\0';
            }
        }
    }
    fclose(fp);
}

/* MuPDF Layout + Font Size/Family + Highlight Overlay */
static void apply_mupdf_layout(bool preserve_pos) {
    if (!g_fz || !g_doc) return;
    int old_tot = g_page_count > 0 ? g_page_count : 1;
    fz_try(g_fz) {
        const char *css = (g_font_family == 0)
            ? "@page{margin:8pt 10pt;} body{font-family:serif;line-height:1.45;}"
            : "@page{margin:8pt 10pt;} body,p,div,span{font-family:sans-serif !important;line-height:1.45;}";
        fz_set_user_css(g_fz, css);
        fz_layout_document(g_fz, g_doc, 273.6f, 338.4f, (float)g_font_pt10 / 10.0f);
        g_page_count = fz_count_pages(g_fz, g_doc);
    } fz_catch(g_fz) { g_page_count = 0; }
    if (preserve_pos && g_page_count > 0) g_cur_page = g_cur_page * g_page_count / old_tot;
    if (g_cur_page >= g_page_count) g_cur_page = g_page_count > 0 ? g_page_count - 1 : 0;
}

static uint8_t *mupdf_render_box(int pnum, int max_w, int max_h, int *out_w, int *out_h, bool invert, bool apply_hl) {
    if (!g_fz || !g_doc || pnum < 0 || pnum >= g_page_count) return NULL;
    fz_page *page = NULL; fz_pixmap *pix = NULL; uint8_t *res = NULL;
    fz_var(page); fz_var(pix); fz_var(res);
    fz_try(g_fz) {
        page = fz_load_page(g_fz, g_doc, pnum);
        fz_rect b = fz_bound_page(g_fz, page);
        float pw = b.x1 - b.x0, ph = b.y1 - b.y0;
        if (pw > 1.0f && ph > 1.0f) {
            float sx = (float)max_w / pw, sy = (float)max_h / ph;
            float sc = (sx < sy) ? sx : sy;
            fz_matrix ctm = fz_concat(fz_translate(-b.x0, -b.y0), fz_scale(sc, sc));
            if (apply_hl) g_last_ctm = ctm;
            pix = fz_new_pixmap_from_page(g_fz, page, ctm, fz_device_gray(g_fz), 0);
            if (pix && pix->w > 0 && pix->h > 0) {
                if (apply_hl && g_book_count > 0) {
                    for (int i = 0; i < g_hl_n; i++) {
                        if (g_hls[i].page != pnum || strcmp(g_hls[i].path, g_books[g_cur_book].path) != 0) continue;
                        fz_rect hr = fz_transform_rect(fz_make_rect(g_hls[i].x0, g_hls[i].y0, g_hls[i].x1, g_hls[i].y1), ctm);
                        int x0 = (int)hr.x0, y0 = (int)hr.y0, x1 = (int)hr.x1, y1 = (int)hr.y1;
                        if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0;
                        if (x1 > pix->w) x1 = pix->w; if (y1 > pix->h) y1 = pix->h;
                        for (int ry = y0; ry < y1; ry++)
                            for (int rx = x0; rx < x1; rx++) {
                                uint8_t *px = &pix->samples[ry * pix->stride + rx];
                                *px = (uint8_t)((*px * 76) / 100);
                            }
                    }
                }
                if (invert) fz_invert_pixmap(g_fz, pix);
                int w = pix->w, h = pix->h, st = pix->stride;
                res = malloc((size_t)w * h);
                if (res) {
                    for (int r = 0; r < h; r++) memcpy(res + (size_t)r * w, pix->samples + (size_t)r * st, (size_t)w);
                    *out_w = w; *out_h = h;
                }
            }
        }
    } fz_always(g_fz) { if (pix) fz_drop_pixmap(g_fz, pix); if (page) fz_drop_page(g_fz, page); }
    fz_catch(g_fz) { free(res); res = NULL; }
    return res;
}

static void open_book_idx(int idx, int resume_page) {
    if (idx < 0 || idx >= g_book_count || !g_fz) return;
    g_cur_book = idx; g_page_count = 0; g_cur_page = 0;
    free(g_cover_buf); g_cover_buf = NULL; g_cover_w = 0; g_cover_h = 0;
    if (g_doc) { fz_drop_document(g_fz, g_doc); g_doc = NULL; }
    fz_try(g_fz) { g_doc = fz_open_document(g_fz, g_books[idx].path); }
    fz_catch(g_fz) { g_doc = NULL; }
    apply_mupdf_layout(false);
    if (resume_page >= 0 && resume_page < g_page_count) g_cur_page = resume_page;
    if (g_page_count > 0) g_cover_buf = mupdf_render_box(0, 372, 436, &g_cover_w, &g_cover_h, false, false);
}

static void do_highlight_drag(int sx, int sy, int ex, int ey) {
    if (!g_fz || !g_doc || g_book_count <= 0) return;
    fz_page *page = NULL; fz_stext_page *st = NULL;
    fz_var(page); fz_var(st);
    fz_try(g_fz) {
        page = fz_load_page(g_fz, g_doc, g_cur_page);
        st = fz_new_stext_page_from_page(g_fz, page, NULL);
        fz_matrix inv = fz_invert_matrix(g_last_ctm);
        fz_point pa = fz_transform_point(fz_make_point((float)(sx - g_last_ox), (float)(sy - g_last_oy)), inv);
        fz_point pb = fz_transform_point(fz_make_point((float)(ex - g_last_ox), (float)(ey - g_last_oy)), inv);
        fz_snap_selection(g_fz, st, &pa, &pb, FZ_SELECT_WORDS);
        fz_quad quads[16];
        int nq = fz_highlight_selection(g_fz, st, pa, pb, quads, 16);
        char *txt = fz_copy_selection(g_fz, st, pa, pb, 0);
        if (nq > 0 && txt && txt[0]) {
            fz_rect r = fz_rect_from_quad(quads[0]);
            for (int k = 1; k < nq; k++) r = fz_union_rect(r, fz_rect_from_quad(quads[k]));
            hl_add(g_books[g_cur_book].path, g_books[g_cur_book].title, g_cur_page, r.x0, r.y0, r.x1, r.y1, txt);
        }
        if (txt) fz_free(g_fz, txt);
    } fz_always(g_fz) { if (st) fz_drop_stext_page(g_fz, st); if (page) fz_drop_page(g_fz, page); }
    fz_catch(g_fz) {}
}

static void search_inside_book(void) {
    g_hit_n = 0;
    if (!g_fz || !g_doc || !g_search_q[0]) return;
    for (int p = 0; p < g_page_count && g_hit_n < MAX_SEARCH_HITS; p++) {
        fz_page *page = NULL; fz_stext_page *st = NULL;
        fz_var(page); fz_var(st);
        fz_try(g_fz) {
            page = fz_load_page(g_fz, g_doc, p);
            st = fz_new_stext_page_from_page(g_fz, page, NULL);
            fz_quad q[4];
            if (fz_search_stext_page(g_fz, st, g_search_q, NULL, q, 4) > 0) {
                g_hits[g_hit_n].page = p;
                snprintf(g_hits[g_hit_n].snippet, 96, "Trang %d: Tìm thấy \"%s\"", p + 1, g_search_q);
                g_hit_n++;
            }
        } fz_always(g_fz) { if (st) fz_drop_stext_page(g_fz, st); if (page) fz_drop_page(g_fz, page); }
        fz_catch(g_fz) {}
    }
}

static bool hit(HitBox b, int x, int y) { return (x >= b.left && x <= b.right && y >= b.top && y <= b.bottom); }

static void render_ui(bool full_flash) {
    uint8_t bg = g_dark_mode ? (g_view == VIEW_READER ? 0x00 : 0x14) : (g_view == VIEW_READER ? 0xFF : 0xF4);
    uint8_t card_bg = g_dark_mode ? 0x1E : 0xF9, cover_bg = g_dark_mode ? 0x26 : 0xEE;
    uint8_t fg = g_dark_mode ? 0xEE : 0x11, fg_mute = g_dark_mode ? 0x99 : 0x55;
    uint8_t border = g_dark_mode ? 0x88 : 0x22, hair = g_dark_mode ? 0x38 : 0xDF;

    FBInkConfig cls_cfg = {0}; cls_cfg.no_refresh = true;
    fbink_cls(g_fbfd, &cls_cfg, NULL, false);
    draw_rect(0, 0, (int)g_sw, (int)g_sh, bg);

    char time_buf[16];
    time_t now = time(NULL); struct tm *tm_now = localtime(&now);
    snprintf(time_buf, sizeof(time_buf), "%02d:%02d", tm_now ? tm_now->tm_hour : 0, tm_now ? tm_now->tm_min : 0);
    int batt = get_lipc_int("com.lab126.powerd", "battLevel", 80);

    /* THANH TRÊN CÙNG (DYNAMIC ISLAND HIỆN Ở TẤT CẢ MỌI MỤC!) */
    if (g_view == VIEW_READER) {
        char bshort[64];
        utf8_trunc((g_book_count > 0) ? g_books[g_cur_book].title : "ZenOS", bshort, sizeof(bshort), 14);
        draw_text(false, 7.6f, 36, 72, (int)g_sw - 340, fg_mute, bshort);
    } else {
        draw_text(false, 9.0f, 36, 72, 240, fg, time_buf);
    }

    if (g_audio_running && g_track_count > 0) {
        int px = ((int)g_sw - 500) / 2;
        draw_round_rect(px, 18, 500, 62, 31, g_dark_mode ? 0x26 : 0x11);
        draw_round_rect(px + 10, 27, 44, 44, 12, 0xEE);
        icon_music_note(px + 32, 49, 1, 0x16, 0xEE);
        char st[64]; utf8_trunc(g_tracks[g_cur_track].title, st, sizeof(st), 18);
        draw_text(false, 7.2f, 35, px + 66, (int)g_sw - (px + 400), 0xF0, st);
        for (int d = 0; d < 6; d++) draw_circle(px + 412 + d * 14, 49, 4, (d % 2 == 0) ? 0xDD : 0x88);
    }

    if (g_view == VIEW_READER) {
        draw_round_border((int)g_sw - 340, 24, 72, 52, 16, 2, g_font_panel ? fg : border, g_font_panel ? fg : card_bg);
        draw_text(false, 7.5f, 36, (int)g_sw - 322, 270, g_font_panel ? bg : fg, "Aa");
        draw_round_border((int)g_sw - 256, 24, 76, 52, 16, 2, g_hl_mode ? fg : border, g_hl_mode ? fg : card_bg);
        draw_text(false, 7.2f, 36, (int)g_sw - 242, 186, g_hl_mode ? bg : fg, "HL");
        char pinfo[24]; snprintf(pinfo, sizeof(pinfo), "%d/%d", g_page_count > 0 ? g_cur_page + 1 : 0, g_page_count);
        draw_text(false, 7.4f, 36, (int)g_sw - 168, 40, fg_mute, pinfo);
    } else {
        char bstr[16]; snprintf(bstr, sizeof(bstr), "%d%%", batt);
        draw_text(false, 8.8f, 36, (int)g_sw - 270, 190, fg, bstr);
        icon_battery((int)g_sw - 180, 40, batt, fg, bg);
        icon_power((int)g_sw - 92, 50, 16, fg, bg);
    }
    draw_rect(72, 98, (int)g_sw - 144, 2, border);

    int ty, tm, td; today_ymd(&ty, &tm, &td);
    DayRec *trec = find_or_add_day(ty, tm, td, false);
    int today_p = trec ? trec->pages : 0, today_m = trec ? (trec->secs / 60) : 0;

    if (g_view == VIEW_HOME) {
        draw_round_border(72, 134, (int)g_sw - 144, 444, 6, 3, border, card_bg);
        draw_rect(72, 137, 380, 438, cover_bg);
        const char *btitle = (g_book_count > 0) ? g_books[g_cur_book].title : "ZenOS";
        const char *btype = (g_book_count > 0) ? g_books[g_cur_book].ext : "TXT";
        if (g_cover_buf && g_cover_w > 0 && g_cover_h > 0) {
            FBInkConfig rc = {0}; rc.no_refresh = true; rc.ignore_alpha = true;
            int ox = 76 + (372 - g_cover_w) / 2, oy = 140 + (432 - g_cover_h) / 2;
            fbink_print_raw_data(g_fbfd, g_cover_buf, g_cover_w, g_cover_h, (size_t)g_cover_w * g_cover_h, (short)ox, (short)oy, &rc);
        } else {
            draw_text(true, 10.5f, 310, 92, (int)g_sw - 432, fg, btitle);
        }
        draw_rect(452, 134, 3, 444, border);
        draw_round_border(72, 528, 108, 50, 2, 2, border, card_bg);
        draw_text(false, 7.6f, 538, 88, (int)g_sw - 170, fg, btype);

        draw_text(false, 8.6f, 168, 492, 96, fg_mute, "Tiếp tục đọc");
        draw_text(true, 16.5f, 224, 492, 96, fg, btitle);
        int pct = (g_page_count > 0) ? ((g_cur_page + 1) * 100 / g_page_count) : 0;
        char p_pct[24], p_cnt[48];
        snprintf(p_pct, sizeof(p_pct), "%d%%", pct);
        snprintf(p_cnt, sizeof(p_cnt), "%d / %d trang", g_page_count > 0 ? g_cur_page + 1 : 0, g_page_count);
        draw_text(false, 8.8f, 466, 492, 400, fg, p_pct);
        draw_text(false, 8.6f, 466, 830, 96, fg_mute, p_cnt);
        draw_round_border(492, 524, 636, 15, 2, 2, border, hair);
        int fw = (g_page_count > 0) ? (632 * (g_cur_page + 1) / g_page_count) : 0;
        if (fw > 0) draw_rect(494, 526, fw, 11, fg);

        /* 1 Hàng 4 icon vuông bo góc */
        int cols[4] = {72, 364, 656, 948};
        const char *lbls[4] = {"Thư viện", "Âm nhạc", "Tìm kiếm", "Tiến trình đọc"};
        for (int i = 0; i < 4; i++) {
            int bx = cols[i], by = 640, cx = bx + 108, cy = by + 108;
            draw_round_border(bx, by, 216, 216, 34, 3, border, card_bg);
            if (i == 0) icon_bookshelf(cx, cy, fg, card_bg);
            else if (i == 1) icon_music_note(cx, cy, 2, fg, card_bg);
            else if (i == 2) icon_search(cx, cy, fg, card_bg);
            else icon_chart(cx, cy, fg);
            draw_text(false, 8.5f, by + 234, bx + 4, (int)g_sw - (bx + 216), fg, lbls[i]);
        }

        /* 2 Widget lớn cân đối ở khoảng trống phía dưới */
        draw_round_border(72, 996, 528, 396, 36, 3, border, card_bg);
        draw_text(false, 11.0f, 1036, 112, 700, fg_mute, "Hôm nay");
        icon_clock(538, 1058, 22, fg_mute, card_bg);
        char mstr[24]; snprintf(mstr, sizeof(mstr), "%dp", today_m);
        draw_text(false, 26.0f, 1136, 112, 700, fg, mstr);
        int yp = (g_year_goal > 0) ? (g_done_n * 100 / g_year_goal) : 0; if (yp > 100) yp = 100;
        char gsub[64]; snprintf(gsub, sizeof(gsub), "Mục tiêu năm: %d/%d cuốn (%d%%)", g_done_n, g_year_goal, yp);
        draw_text(false, 8.4f, 1306, 112, 650, fg_mute, gsub);

        draw_round_border(636, 996, 528, 396, 36, 3, border, card_bg);
        draw_text(false, 11.0f, 1036, 676, 180, fg_mute, "Chuỗi");
        icon_flame_3layer(1100, 1062, 54, fg, fg_mute, card_bg);
        int stk = stats_calc_streak();
        char sstr[32]; snprintf(sstr, sizeof(sstr), "%d ngày", stk);
        draw_text(false, 22.0f, 1142, 676, 120, fg, sstr);
        int today_dn = ymd_to_days(ty, tm, td);
        for (int k = 0; k < 7; k++) {
            int cy2, cm2, cd2; days_to_ymd(today_dn - (6 - k), &cy2, &cm2, &cd2);
            bool rec = false, ok = is_day_ok(cy2, cm2, cd2, &rec);
            draw_circle(698 + k * 66, 1326, 20, ok ? (rec ? fg_mute : fg) : hair);
        }
    } else if (g_view == VIEW_PROGRESS) {
        draw_round_rect(72, 132, 528, 76, 38, g_prog_tab == 0 ? fg : hair);
        draw_text(false, 9.2f, 152, 240, 680, g_prog_tab == 0 ? bg : fg, "Mục tiêu");
        draw_round_rect(636, 132, 528, 76, 38, g_prog_tab == 1 ? fg : hair);
        draw_text(false, 9.2f, 152, 825, 100, g_prog_tab == 1 ? bg : fg, "Chuỗi");

        if (g_prog_tab == 0) {
            int yp = (g_year_goal > 0) ? (g_done_n * 100 / g_year_goal) : 0; if (yp > 100) yp = 100;
            draw_round_border(72, 240, 1092, 236, 26, 3, border, card_bg);
            char yt[64], yps[16];
            snprintf(yt, sizeof(yt), "Mục tiêu năm %d: %d / %d cuốn", ty, g_done_n, g_year_goal);
            snprintf(yps, sizeof(yps), "%d%%", yp);
            draw_text(false, 9.2f, 268, 106, 260, fg, yt);
            draw_text(false, 11.5f, 262, 1020, 96, fg, yps);
            draw_round_rect(106, 336, 1024, 18, 9, hair);
            if (yp > 0) draw_round_rect(106, 336, 1024 * yp / 100, 18, 9, fg);
            draw_round_border(106, 386, 170, 64, 32, 2, border, card_bg);
            draw_text(false, 8.2f, 402, 148, 900, fg, "- 1 cuốn");
            draw_round_rect(296, 386, 170, 64, 32, 0x16);
            draw_text(false, 8.2f, 402, 338, 740, 0xF0, "+ 1 cuốn");
            if (g_book_count > 0) {
                bool done = is_book_done(g_books[g_cur_book].path);
                draw_round_border(680, 386, 450, 64, 32, 2, border, done ? fg : card_bg);
                draw_text(false, 8.0f, 402, 725, 110, done ? bg : fg, done ? "Đã xong cuốn đang mở" : "Đánh dấu xong cuốn này");
            }

            int dp = (g_day_goal > 0) ? (today_p * 100 / g_day_goal) : 0; if (dp > 100) dp = 100;
            draw_round_border(72, 504, 1092, 224, 26, 3, border, card_bg);
            char dt[80], dps[16];
            snprintf(dt, sizeof(dt), "Hôm nay: %d / %d trang  •  %dp đọc", today_p, g_day_goal, today_m);
            snprintf(dps, sizeof(dps), "%d%%", dp);
            draw_text(false, 9.2f, 532, 106, 260, fg, dt);
            draw_text(false, 11.5f, 526, 1020, 96, fg, dps);
            draw_round_rect(106, 600, 1024, 18, 9, hair);
            if (dp > 0) draw_round_rect(106, 600, 1024 * dp / 100, 18, 9, fg);
            draw_round_border(106, 646, 150, 60, 30, 2, border, card_bg);
            draw_text(false, 8.2f, 660, 152, 920, fg, "- 5");
            draw_round_rect(276, 646, 150, 60, 30, 0x16);
            draw_text(false, 8.2f, 660, 322, 760, 0xF0, "+ 5");

            draw_text(false, 7.8f, 764, 72, 80, fg_mute, "CÁC CÂU ĐÃ HIGHLIGHT");
            int hy = 816;
            for (int i = g_hl_n - 1; i >= 0 && hy < 1460; i--) {
                draw_rect(72, hy, 1092, 2, hair);
                char meta[128]; snprintf(meta, sizeof(meta), "%s  •  Trang %d", g_hls[i].book, g_hls[i].page + 1);
                draw_text(false, 7.4f, hy + 14, 72, 96, fg_mute, meta);
                draw_text(true, 10.0f, hy + 54, 72, 96, fg, g_hls[i].text);
                hy += 136;
            }
            if (g_hl_n == 0) draw_text(false, 9.0f, 840, 72, 96, fg_mute, "Chưa có câu Highlight nào. Bấm HL khi đọc sách để đánh dấu!");
        } else {
            int stk = stats_calc_streak();
            int today_dn = ymd_to_days(ty, tm, td);
            int wk_days = 0, wk_secs = 0, wk_pages = 0;
            for (int k = 0; k < 7; k++) {
                int cy, cm, cd; days_to_ymd(today_dn - k, &cy, &cm, &cd);
                DayRec *r = find_or_add_day(cy, cm, cd, false);
                if (r && (r->active || r->recovered)) { wk_days++; wk_secs += r->secs; wk_pages += r->pages; }
            }
            draw_round_border(72, 238, 528, 166, 24, 3, border, card_bg);
            icon_flame_3layer(136, 320, 66, fg, fg_mute, card_bg);
            draw_text(false, 8.0f, 264, 200, 660, fg_mute, "Chuỗi hiện tại");
            char stks[32]; snprintf(stks, sizeof(stks), "%d ngày", stk);
            draw_text(false, 13.5f, 314, 200, 660, fg, stks);

            draw_round_border(636, 238, 528, 166, 24, 3, border, card_bg);
            draw_text(false, 8.0f, 264, 670, 96, fg_mute, "Tổng kết tuần này");
            char wks[48]; snprintf(wks, sizeof(wks), "%d/7 ngày • %dp • %d tr", wk_days, wk_secs / 60, wk_pages);
            draw_text(false, 9.5f, 322, 670, 96, fg, wks);

            /* Khôi phục chuỗi 3 lần/tháng */
            int used = get_rec_used(ty, tm), left = 3 - used; if (left < 0) left = 0;
            int my, mm, md; bool has_miss = stats_find_missed(&my, &mm, &md);
            draw_round_border(72, 428, 1092, 128, 22, 2, border, hair);
            char rtitle[80], rsub[80];
            if (has_miss && left > 0) snprintf(rtitle, sizeof(rtitle), "Mất chuỗi ngày %02d/%02d", md, mm);
            else snprintf(rtitle, sizeof(rtitle), has_miss ? "Đã hết lượt khôi phục tháng" : "Chuỗi tự động đang nguyên vẹn");
            snprintf(rsub, sizeof(rsub), "Khôi phục tháng %02d: còn %d / 3 lượt", tm, left);
            draw_text(false, 8.6f, 448, 102, 420, fg, rtitle);
            draw_text(false, 7.6f, 496, 102, 420, fg_mute, rsub);
            if (has_miss && left > 0) {
                draw_round_rect(820, 456, 316, 72, 36, 0x16);
                draw_text(false, 8.4f, 474, 868, 120, 0xF0, "Khôi phục chuỗi");
            }

            /* Lịch tháng */
            draw_round_border(72, 578, 1092, 636, 26, 3, border, card_bg);
            char mhdr[48]; snprintf(mhdr, sizeof(mhdr), "Tháng %02d / %d", tm, ty);
            draw_text(false, 9.5f, 606, 112, 400, fg, mhdr);
            draw_text(false, 7.4f, 612, 740, 100, fg_mute, "Tự động khi mở sách");
            int cal_y = 682;
            for (int d = 1; d <= 31; d++) {
                if (d == 31 && (tm == 4 || tm == 6 || tm == 9 || tm == 11)) break;
                if (d > 28 && tm == 2) break;
                int c = (d - 1) % 7, r = (d - 1) / 7;
                int cx = 160 + c * 150, cy = cal_y + r * 98 + 44;
                bool rec = false, ok = is_day_ok(ty, tm, d, &rec);
                if (ok) {
                    draw_circle(cx, cy, 34, rec ? fg_mute : fg);
                    icon_flame_3layer(cx, cy, 42, bg, fg_mute, fg);
                } else {
                    draw_circle(cx, cy, 34, hair);
                    char ds[8]; snprintf(ds, sizeof(ds), "%d", d);
                    draw_text(false, 7.5f, cy - 18, cx - 14, (int)g_sw - (cx + 22), fg_mute, ds);
                }
            }

            /* Đánh giá & so sánh với tháng trước */
            int pm = (tm == 1) ? 12 : (tm - 1), py = (tm == 1) ? (ty - 1) : ty;
            int cur_md = 0, cur_mp = 0, prev_md = 0, prev_mp = 0;
            for (int i = 0; i < g_day_n; i++) {
                if (g_days[i].y == ty && g_days[i].m == tm && (g_days[i].active || g_days[i].recovered)) { cur_md++; cur_mp += g_days[i].pages; }
                if (g_days[i].y == py && g_days[i].m == pm && (g_days[i].active || g_days[i].recovered)) { prev_md++; prev_mp += g_days[i].pages; }
            }
            draw_round_border(72, 1236, 1092, 224, 24, 2, border, card_bg);
            draw_text(false, 8.8f, 1262, 104, 100, fg, "Đánh giá & So sánh tháng");
            char cmp1[96], cmp2[96];
            snprintf(cmp1, sizeof(cmp1), "Tháng %02d: %d ngày đọc (%d trang)  •  Tháng %02d: %d ngày (%d trang)", tm, cur_md, cur_mp, pm, prev_md, prev_mp);
            const char *eval = (cur_mp >= prev_mp) ? "Đánh giá: Tốt hơn hoặc bằng tháng trước, hãy giữ phong độ!" : "Đánh giá: Đang ít hơn tháng trước một chút, đọc thêm nhé!";
            snprintf(cmp2, sizeof(cmp2), "%s", eval);
            draw_text(false, 8.0f, 1320, 104, 100, fg_mute, cmp1);
            draw_text(false, 8.2f, 1380, 104, 100, fg, cmp2);
        }
    } else if (g_view == VIEW_SEARCH) {
        draw_text(true, 18.0f, 126, 72, 560, fg, "Tìm kiếm");
        draw_round_border(650, 132, 240, 64, 32, 2, border, g_search_scope == 0 ? fg : card_bg);
        draw_text(false, 8.0f, 148, 695, 360, g_search_scope == 0 ? bg : fg, "Tên sách");
        draw_round_border(914, 132, 250, 64, 32, 2, border, g_search_scope == 1 ? fg : card_bg);
        draw_text(false, 8.0f, 148, 956, 90, g_search_scope == 1 ? bg : fg, "Trong sách");

        draw_round_border(72, 226, 1092, 88, 20, 3, border, card_bg);
        draw_text(false, 9.5f, 248, 100, 320, g_search_q[0] ? fg : fg_mute, g_search_q[0] ? g_search_q : "Gõ từ khóa Telex...");
        draw_round_rect(950, 240, 194, 60, 16, g_telex_on ? fg : hair);
        draw_text(false, 7.6f, 254, 976, 110, g_telex_on ? bg : fg, g_telex_on ? "Telex: BẬT" : "Telex: TẮT");

        int ry = 340;
        if (g_search_scope == 0) {
            for (int i = 0; i < g_book_count && ry < 980; i++) {
                if (g_search_q[0] && !strcasestr(g_books[i].title, g_search_q)) continue;
                draw_rect(72, ry, 1092, 2, hair);
                draw_text(true, 11.5f, ry + 28, 72, 220, fg, g_books[i].title);
                draw_text(false, 7.5f, ry + 36, (int)g_sw - 190, 90, fg_mute, g_books[i].ext);
                ry += 110;
            }
        } else {
            for (int i = 0; i < g_hit_n && ry < 980; i++) {
                draw_rect(72, ry, 1092, 2, hair);
                draw_text(false, 8.8f, ry + 32, 72, 100, fg, g_hits[i].snippet);
                ry += 108;
            }
            if (g_hit_n == 0) draw_text(false, 8.8f, 360, 72, 100, fg_mute, "Gõ từ khóa rồi bấm nút 'Tìm' ở góc phải bàn phím để tìm trong sách đang mở.");
        }

        /* Bàn phím QWERTY Telex */
        draw_round_rect(42, 1040, 1152, 520, 24, hair);
        const char *r1 = "qwertyuiop", *r2 = "asdfghjkl", *r3 = "zxcvbnm";
        for (int k = 0; k < 10; k++) {
            int kx = 58 + k * 112; char s[2] = {r1[k], 0};
            draw_round_border(kx, 1064, 102, 100, 16, 2, border, card_bg);
            draw_text(false, 10.5f, 1092, kx + 36, (int)g_sw - (kx + 90), fg, s);
        }
        for (int k = 0; k < 9; k++) {
            int kx = 114 + k * 112; char s[2] = {r2[k], 0};
            draw_round_border(kx, 1184, 102, 100, 16, 2, border, card_bg);
            draw_text(false, 10.5f, 1212, kx + 36, (int)g_sw - (kx + 90), fg, s);
        }
        for (int k = 0; k < 7; k++) {
            int kx = 58 + k * 112; char s[2] = {r3[k], 0};
            draw_round_border(kx, 1304, 102, 100, 16, 2, border, card_bg);
            draw_text(false, 10.5f, 1332, kx + 36, (int)g_sw - (kx + 90), fg, s);
        }
        draw_round_border(846, 1304, 330, 100, 16, 2, border, card_bg);
        draw_text(false, 9.2f, 1334, 938, 80, fg, "Xóa ⌫");
        draw_round_border(58, 1424, 560, 100, 16, 2, border, card_bg);
        draw_text(false, 9.2f, 1454, 270, 620, fg, "Cách");
        draw_round_border(634, 1424, 250, 100, 16, 2, border, card_bg);
        draw_text(false, 9.0f, 1454, 686, 360, fg, "Xóa hết");
        draw_round_rect(900, 1424, 276, 100, 16, 0x16);
        draw_text(false, 9.5f, 1454, 996, 80, 0xF0, "Tìm");
    } else if (g_view == VIEW_LIBRARY) {
        draw_text(false, 7.8f, 134, 72, 80, fg_mute, "KHO SÁCH (EPUB / PDF / CBZ / TXT)");
        draw_text(true, 21.0f, 180, 72, 80, fg, "Thư viện sách");
        int ly = 320;
        for (int i = 0; i < g_book_count && i < 9; i++) {
            draw_rect(72, ly, (int)g_sw - 144, 2, hair);
            draw_text(true, 12.2f, ly + 32, 72, 260, fg, g_books[i].title);
            draw_text(false, 7.5f, ly + 42, (int)g_sw - 210, 120, fg_mute, g_books[i].ext);
            icon_chevron((int)g_sw - 96, ly + 62, true, fg_mute);
            ly += 124;
        }
        draw_rect(72, ly, (int)g_sw - 144, 2, hair);
        if (g_book_count == 0) draw_text(false, 9.5f, 380, 72, 80, fg_mute, "Chưa có sách. Hãy chép file .epub / .pdf / .cbz / .txt vào thư mục books/.");
    } else if (g_view == VIEW_READER) {
        if (g_doc && g_page_count > 0) {
            int pw = 0, ph = 0;
            uint8_t *page_raw = mupdf_render_box(g_cur_page, 1140, 1440, &pw, &ph, g_dark_mode, true);
            if (page_raw) {
                g_last_ox = 48 + (1140 - pw) / 2; g_last_oy = 112 + (1440 - ph) / 2;
                FBInkConfig rc = {0}; rc.no_refresh = true; rc.ignore_alpha = true;
                fbink_print_raw_data(g_fbfd, page_raw, pw, ph, (size_t)pw * ph, (short)g_last_ox, (short)g_last_oy, &rc);
                free(page_raw);
            }
        } else {
            draw_text(true, 13.5f, 300, 96, 96, fg_mute, "Hãy chép sách .epub, .pdf, .cbz hoặc .txt vào thư mục books/ trên Kindle.");
        }
        if (g_font_panel) {
            draw_round_border(72, 114, 1092, 290, 26, 3, border, card_bg);
            char fsz[48]; snprintf(fsz, sizeof(fsz), "Cỡ chữ:  %.1f pt", (float)g_font_pt10 / 10.0f);
            draw_text(false, 9.2f, 152, 112, 480, fg, fsz);
            draw_round_border(740, 138, 170, 68, 34, 2, border, card_bg);
            draw_text(false, 9.2f, 154, 796, 360, fg, "A −");
            draw_round_rect(936, 138, 170, 68, 34, 0x16);
            draw_text(false, 9.2f, 154, 992, 120, 0xF0, "A +");

            draw_text(false, 9.2f, 266, 112, 680, fg, "Phông chữ:");
            draw_round_border(440, 248, 310, 74, 37, 2, border, g_font_family == 0 ? 0x16 : card_bg);
            draw_text(true, 9.0f, 268, 515, 520, g_font_family == 0 ? 0xF0 : fg, "Có chân");
            draw_round_border(776, 248, 330, 74, 37, 2, border, g_font_family == 1 ? 0x16 : card_bg);
            draw_text(false, 9.0f, 268, 838, 140, g_font_family == 1 ? 0xF0 : fg, "Không chân");
        }
    } else if (g_view == VIEW_MUSIC) {
        if (g_playlist_open) {
            draw_text(true, 19.0f, 140, 72, 340, fg, "Nhạc trong máy");
            draw_round_border((int)g_sw - 270, 144, 198, 68, 34, 3, border, card_bg);
            draw_text(false, 8.8f, 160, (int)g_sw - 216, 80, fg, "Đóng");
            int ly = 266;
            for (int i = 0; i < g_track_count && i < 9; i++) {
                draw_rect(72, ly, (int)g_sw - 144, 2, hair);
                bool ic = (g_audio_running && i == g_cur_track);
                if (ic) draw_circle(92, ly + 62, 8, fg);
                draw_text(true, 12.2f, ly + 32, ic ? 120 : 72, 160, fg, g_tracks[i].title);
                draw_heart((int)g_sw - 104, ly + 62, 16, g_tracks[i].fav, fg, bg);
                ly += 124;
            }
            draw_rect(72, ly, (int)g_sw - 144, 2, hair);
            if (g_track_count == 0) draw_text(false, 9.2f, 320, 72, 80, fg_mute, "Thư mục /music đang trống.");
        } else {
            draw_text(false, 8.0f, 144, 72, 400, fg_mute, "THƯ MỤC /MUSIC");
            draw_round_border((int)g_sw - 320, 128, 248, 64, 32, 2, border, card_bg);
            draw_text(false, 8.2f, 144, (int)g_sw - 278, 80, fg, "Danh sách");
            draw_round_border(298, 224, 640, 640, 86, 9, fg, card_bg);
            draw_ring(618, 520, 140, 4, border); draw_ring(618, 520, 36, 4, border); draw_ring(618, 520, 92, 2, fg_mute);
            char dur_str[48];
            if (g_track_count > 0 && g_track_dur_sec > 0) snprintf(dur_str, sizeof(dur_str), "MP3 • %02d:%02d", g_track_dur_sec / 60, g_track_dur_sec % 60);
            else snprintf(dur_str, sizeof(dur_str), "%d BÀI HÁT", g_track_count);
            draw_text(false, 7.8f, 796, 520, 360, fg_mute, dur_str);
            const char *tn = (g_track_count > 0) ? g_tracks[g_cur_track].title : "Chưa có bài hát";
            draw_text(true, 15.0f, 906, 228, 320, fg, tn);
            draw_text(false, 9.0f, 974, 228, 320, fg_mute, g_audio_running ? "Đang phát qua Bluetooth" : "Chạm nút giữa để phát nhạc");
            draw_heart(974, 954, 24, (g_track_count > 0) ? g_tracks[g_cur_track].fav : false, fg, bg);
            draw_rect(228, 1054, 780, 7, fg); draw_circle(228 + (780 * g_track_pct / 100), 1057, 15, fg);
            int cy = 1168;
            icon_shuffle(266, cy, g_shuffle ? fg : fg_mute);
            draw_tri_left(414, cy, 18, 26, fg); draw_tri_left(444, cy, 18, 26, fg);
            draw_circle(618, cy, 56, fg);
            if (g_audio_running) { draw_rect(598, cy - 20, 12, 40, bg); draw_rect(626, cy - 20, 12, 40, bg); }
            else draw_tri_right(624, cy, 22, 30, bg);
            draw_tri_right(792, cy, 18, 26, fg); draw_tri_right(822, cy, 18, 26, fg);
            icon_repeat(970, cy, g_repeat ? fg : fg_mute, bg);
            static const int wh[27] = {46,84,60,118,96,42,74,108,54,88,124,62,78,104,48,92,126,64,82,110,50,86,102,58,90,114,48};
            for (int i = 0; i < 27; i++) draw_round_rect(228 + i * 29, 1368 - wh[i] / 2, 12, wh[i], 6, fg);
        }
    } else if (g_view == VIEW_BT) {
        draw_text(false, 7.8f, 138, 72, 80, fg_mute, "BLUETOOTH (BTFD)");
        draw_text(true, 21.0f, 184, 72, 80, fg, "Tai nghe không dây");
        draw_round_rect(72, 316, 524, 88, 44, 0x16);
        draw_text(false, 9.5f, 340, 155, 80, 0xF0, "Bật & Kết nối lại");
        draw_round_border(640, 316, 524, 88, 44, 3, border, card_bg);
        draw_text(false, 9.5f, 340, 795, 80, fg, "Tắt Bluetooth");
        draw_text(false, 7.8f, 464, 72, 80, fg_mute, "THIẾT BỊ ĐÃ GHÉP ĐÔI (CHẠM ĐỂ KẾT NỐI)");
        int by = 524;
        for (int i = 0; i < g_bt_count && i < 6; i++) {
            draw_rect(72, by, (int)g_sw - 144, 2, hair);
            draw_text(true, 12.2f, by + 20, 72, 200, fg, g_bt_devs[i].name);
            draw_text(false, 7.5f, by + 84, 72, 200, fg_mute, g_bt_devs[i].mac);
            icon_chevron((int)g_sw - 96, by + 64, true, fg_mute);
            by += 136;
        }
        if (g_bt_count == 0) draw_text(false, 9.2f, 548, 72, 80, fg_mute, "Chưa thấy tai nghe đã lưu. Với tai nghe mới, hãy ghép đôi 1 lần ngoài Kindle gốc.");
    }

    draw_round_rect(428, 1608, 380, 12, 6, fg);

    if (g_curtain_open) {
        uint8_t c_bg = g_dark_mode ? 0x1A : 0xF4, c_card = g_dark_mode ? 0x24 : 0xFF;
        draw_rect(0, 0, (int)g_sw, 1140, c_bg); draw_rect(0, 1140, (int)g_sw, 4, border);
        int cx4[4] = {200, 478, 756, 1034};
        const char *q_lbls[4] = {"Chế độ Đêm", "Bluetooth", "Kho nhạc", "Thoát nhanh"};
        for (int i = 0; i < 4; i++) {
            bool on = (i == 0 && g_dark_mode) || (i == 1 && g_bt_is_conn) || (i == 2 && g_audio_running);
            uint8_t cc = on ? 0x16 : (g_dark_mode ? 0x33 : 0xD5), ic = on ? 0xF0 : fg;
            draw_circle(cx4[i], 110, 62, cc);
            if (i == 0) icon_moon(cx4[i], 110, 26, ic, cc);
            else if (i == 1) icon_bt(cx4[i], 110, 52, ic);
            else if (i == 2) icon_music_note(cx4[i], 110, 1, ic, cc);
            else icon_power(cx4[i], 110, 22, ic, cc);
            draw_text(false, 8.2f, 186, cx4[i] - 80, (int)g_sw - (cx4[i] + 95), fg, q_lbls[i]);
        }
        draw_round_rect(72, 252, (int)g_sw - 144, 254, 30, 0x16);
        const char *ns = (g_track_count > 0) ? g_tracks[g_cur_track].title : "Chưa có nhạc";
        draw_text(false, 7.2f, 278, 108, 420, 0xAA, g_audio_running ? "ĐANG PHÁT QUA BLUETOOTH" : "ĐÃ TẠM DỪNG");
        draw_text(true, 11.5f, 316, 108, 420, 0xF0, ns);
        draw_round_border(850, 280, 76, 76, 38, 2, 0x66, 0x16);
        draw_rect(874, 304, 4, 28, 0xF4); draw_tri_left(894, 318, 14, 18, 0xF4);
        draw_circle(990, 318, 38, 0xF4);
        if (g_audio_running) { draw_rect(978, 304, 8, 28, 0x16); draw_rect(994, 304, 8, 28, 0x16); }
        else draw_tri_right(994, 318, 15, 22, 0x16);
        draw_round_border(1054, 280, 76, 76, 38, 2, 0x66, 0x16);
        draw_tri_right(1086, 318, 14, 18, 0xF4); draw_rect(1106, 304, 4, 28, 0xF4);
        draw_rect(108, 392, (int)g_sw - 216, 2, 0x33);

        icon_speaker(128, 448, 0xF4);
        char vstr[16]; snprintf(vstr, sizeof(vstr), "%d%%", g_volume);
        draw_text(false, 8.5f, 430, 174, 80, 0xF0, vstr);
        draw_round_border(280, 420, 72, 56, 28, 2, 0x66, 0x24); icon_minus(316, 448, 0xF4);
        draw_round_rect(380, 439, 640, 18, 9, 0x3A); draw_round_rect(380, 439, 640 * g_volume / 100, 18, 9, 0xF4);
        draw_round_border(1048, 420, 72, 56, 28, 2, 0x66, 0x24); icon_plus(1084, 448, 0xF4);

        draw_round_border(72, 534, (int)g_sw - 144, 190, 26, 2, hair, c_card);
        icon_sun(122, 578, fg);
        char lstr[32]; snprintf(lstr, sizeof(lstr), "Độ sáng: %d / 24", g_brightness);
        draw_text(false, 8.8f, 558, 162, 80, fg, lstr);
        draw_round_border(108, 634, 76, 58, 29, 3, border, c_card); icon_minus(146, 663, fg);
        draw_round_rect(212, 653, 796, 20, 10, hair);
        if (g_brightness > 0) draw_round_rect(212, 653, 796 * g_brightness / 24, 20, 10, fg);
        draw_round_rect(1036, 634, 76, 58, 29, 0x16); icon_plus(1074, 663, 0xF4);

        draw_round_border(72, 748, (int)g_sw - 144, 190, 26, 2, hair, c_card);
        icon_moon(122, 792, 16, fg, c_card);
        char wstr[36]; snprintf(wstr, sizeof(wstr), "Độ vàng (Đèn ấm): %d / 24", g_warmth);
        draw_text(false, 8.8f, 772, 162, 80, fg, wstr);
        draw_round_border(108, 848, 76, 58, 29, 3, border, c_card); icon_minus(146, 877, fg);
        draw_round_rect(212, 867, 796, 20, 10, hair);
        if (g_warmth > 0) draw_round_rect(212, 867, 796 * g_warmth / 24, 20, 10, fg);
        draw_round_rect(1036, 848, 76, 58, 29, 0x16); icon_plus(1074, 877, 0xF4);

        draw_rect(72, 982, (int)g_sw - 144, 2, hair);
        draw_line(92, 1068, 122, 1044, 5, fg); draw_line(122, 1044, 152, 1068, 5, fg);
        char fstr[64]; snprintf(fstr, sizeof(fstr), "%s  •  Pin %d%%", time_buf, batt);
        draw_text(false, 9.0f, 1042, (int)g_sw - 390, 72, fg_mute, fstr);
    }

    FBInkConfig ref_cfg = {0}; ref_cfg.is_flashing = full_flash;
    fbink_refresh(g_fbfd, 0, 0, g_sw, g_sh, &ref_cfg);
}

typedef struct { int fd; bool is_pwr; int min_x, max_x, min_y, max_y; } TouchDev;
static TouchDev g_touch[8]; static int g_touch_n = 0;

static void init_touch(void) {
    size_t cnt = 0;
    FBInkInputDevice *devs = fbink_input_scan(INPUT_TOUCHSCREEN | INPUT_POWER_BUTTON, 0, 0, &cnt);
    if (devs) {
        for (size_t i = 0; i < cnt && g_touch_n < 8; i++) {
            if (!devs[i].matched || devs[i].fd < 0) continue;
            TouchDev *td = &g_touch[g_touch_n++];
            td->fd = devs[i].fd;
            td->is_pwr = (devs[i].type & INPUT_POWER_BUTTON) && !(devs[i].type & INPUT_TOUCHSCREEN);
            if (g_fast_mode) ioctl(td->fd, EVIOCGRAB, 1);
            if (!td->is_pwr) {
                struct input_absinfo ax = {0}, ay = {0};
                if (ioctl(td->fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) != 0 || ax.maximum <= ax.minimum) ioctl(td->fd, EVIOCGABS(ABS_X), &ax);
                if (ioctl(td->fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) != 0 || ay.maximum <= ay.minimum) ioctl(td->fd, EVIOCGABS(ABS_Y), &ay);
                td->min_x = ax.minimum; td->max_x = (ax.maximum > ax.minimum) ? ax.maximum : (int)g_sw - 1;
                td->min_y = ay.minimum; td->max_y = (ay.maximum > ay.minimum) ? ay.maximum : (int)g_sh - 1;
            }
        }
        free(devs);
    }
}

static void release_touch(void) {
    for (int i = 0; i < g_touch_n; i++) {
        if (g_fast_mode) ioctl(g_touch[i].fd, EVIOCGRAB, 0);
        close(g_touch[i].fd);
    }
}

static bool wait_gesture(int *sx, int *sy, int *ex, int *ey) {
    if (g_touch_n == 0) { sleep(2); return false; }
    struct pollfd pfds[8];
    for (int i = 0; i < g_touch_n; i++) { pfds[i].fd = g_touch[i].fd; pfds[i].events = POLLIN; }
    static int cur_x = 0, cur_y = 0, down_x = 0, down_y = 0;
    static bool touching = false, has_start = false;
    bool released = false;
    while (1) {
        if (poll(pfds, (nfds_t)g_touch_n, 30000) <= 0) return false;
        for (int i = 0; i < g_touch_n; i++) {
            if (!(pfds[i].revents & POLLIN)) continue;
            struct input_event ev;
            while (read(g_touch[i].fd, &ev, sizeof(ev)) == sizeof(ev)) {
                if (g_touch[i].is_pwr) {
                    if (ev.type == EV_KEY && ev.code == KEY_POWER && ev.value == 1) { *sx = *sy = *ex = *ey = -999; return true; }
                    continue;
                }
                if (ev.type == EV_ABS) {
                    if (ev.code == ABS_MT_POSITION_X || ev.code == ABS_X) cur_x = ev.value;
                    else if (ev.code == ABS_MT_POSITION_Y || ev.code == ABS_Y) cur_y = ev.value;
                    else if (ev.code == ABS_MT_TRACKING_ID) { if (ev.value >= 0) touching = true; else released = true; }
                } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                    if (ev.value == 1) touching = true; else if (ev.value == 0) released = true;
                } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                    if (touching && !has_start) { down_x = cur_x; down_y = cur_y; has_start = true; }
                    if (released) {
                        if (!has_start) { down_x = cur_x; down_y = cur_y; }
                        TouchDev *td = &g_touch[i];
                        *sx = (down_x - td->min_x) * (int)g_sw / (td->max_x - td->min_x + 1);
                        *sy = (down_y - td->min_y) * (int)g_sh / (td->max_y - td->min_y + 1);
                        *ex = (cur_x - td->min_x) * (int)g_sw / (td->max_x - td->min_x + 1);
                        *ey = (cur_y - td->min_y) * (int)g_sh / (td->max_y - td->min_y + 1);
                        touching = false; has_start = false; released = false;
                        return true;
                    }
                }
            }
        }
    }
}

static void enter_reader(void) {
    g_view = VIEW_READER; g_read_ts = time(NULL); g_font_panel = false;
    stats_record_open();
}

static void leave_reader_tick(int add_p) {
    time_t now = time(NULL);
    stats_add_read(add_p, (int)(now - g_read_ts));
    g_read_ts = now;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    srand((unsigned int)time(NULL));
    const char *fm = getenv("ZENOS_FAST");
    g_fast_mode = (fm && fm[0] == '1');
    if (g_fast_mode) set_lipc_int("com.lab126.powerd", "preventScreenSaver", 1);

    FBInkConfig init_cfg = {0}; g_fbfd = fbink_open(); if (g_fbfd < 0) return 1;
    fbink_init(g_fbfd, &init_cfg);
    FBInkState st = {0}; fbink_get_state(&init_cfg, &st);
    if (st.screen_width > 0) g_sw = st.screen_width;
    if (st.screen_height > 0) g_sh = st.screen_height;
    if (fbink_add_ot_font_v2("/mnt/us/my_os/Lora-Regular.ttf", FNT_REGULAR, &g_ot_serif) == 0) g_has_serif = true;
    if (fbink_add_ot_font_v2("/mnt/us/my_os/Roboto-Regular.ttf", FNT_REGULAR, &g_ot_sans) == 0) g_has_sans = true;

    g_fz = fz_new_context(NULL, NULL, 64 << 20);
    if (g_fz) fz_register_document_handlers(g_fz);

    g_brightness = get_lipc_int("com.lab126.powerd", "flIntensity", 10);
    g_warmth = get_lipc_int("com.lab126.powerd", "schedAmberLevel", 8);

    load_books(); hl_load();
    int sb = 0, sp = 0; stats_load(&sb, &sp);
    if (g_book_count > 0) { if (sb < 0 || sb >= g_book_count) { sb = 0; sp = 0; } open_book_idx(sb, sp); }
    load_tracks(); refresh_bt_info(); init_touch();
    render_ui(true);

    bool running = true;
    while (running) {
        int sx = 0, sy = 0, ex = 0, ey = 0;
        if (!wait_gesture(&sx, &sy, &ex, &ey)) { render_ui(false); continue; }
        if (sx == -999) { running = false; break; }
        int dx = ex - sx, dy = ey - sy, x = ex, y = ey;
        bool flash = false;

        if (g_curtain_open) {
            if (dy < -90 || y > 1150 || hit((HitBox){60, 1000, 220, 1135}, x, y)) { g_curtain_open = false; render_ui(true); continue; }
            if (y >= 40 && y <= 230) {
                if (x < 340) { g_dark_mode = !g_dark_mode; stats_save(); flash = true; }
                else if (x < 618) { g_curtain_open = false; refresh_bt_info(); g_view = VIEW_BT; flash = true; }
                else if (x < 894) { g_curtain_open = false; g_playlist_open = false; g_view = VIEW_MUSIC; flash = true; }
                else { running = false; break; }
            } else if (y >= 270 && y <= 375 && x >= 830 && g_track_count > 0) {
                if (x < 940) audio_play_idx((g_cur_track - 1 + g_track_count) % g_track_count);
                else if (x < 1040) { if (g_audio_running) audio_stop(); else audio_play_idx(g_cur_track); }
                else audio_play_idx((g_cur_track + 1) % g_track_count);
            } else if (y >= 410 && y <= 490) {
                if (x >= 265 && x <= 365 && g_volume > 0) g_volume = (g_volume >= 10) ? g_volume - 10 : 0;
                else if (x >= 1035 && x <= 1135 && g_volume < 100) g_volume = (g_volume <= 90) ? g_volume + 10 : 100;
                else if (x >= 380 && x <= 1020) g_volume = ((x - 380) * 10 / 640) * 10;
            } else if (y >= 620 && y <= 710) {
                if (x >= 95 && x <= 195 && g_brightness > 0) g_brightness = (g_brightness >= 2) ? g_brightness - 2 : 0;
                else if (x >= 1025 && x <= 1125 && g_brightness < 24) g_brightness = (g_brightness <= 22) ? g_brightness + 2 : 24;
                else if (x >= 212 && x <= 1008) g_brightness = (x - 212) * 24 / 796;
                set_lipc_int("com.lab126.powerd", "flIntensity", g_brightness);
            } else if (y >= 835 && y <= 925) {
                if (x >= 95 && x <= 195 && g_warmth > 0) g_warmth = (g_warmth >= 2) ? g_warmth - 2 : 0;
                else if (x >= 1025 && x <= 1125 && g_warmth < 24) g_warmth = (g_warmth <= 22) ? g_warmth + 2 : 24;
                else if (x >= 212 && x <= 1008) g_warmth = (x - 212) * 24 / 796;
                set_lipc_int("com.lab126.powerd", "schedAmberLevel", g_warmth);
            }
            render_ui(flash); continue;
        }

        /* Dynamic Island ở mọi màn hình */
        int px = ((int)g_sw - 500) / 2;
        if (g_audio_running && y <= 96 && x >= px && x <= px + 500) {
            if (x < px + 70) { if (g_view == VIEW_READER) leave_reader_tick(0); g_playlist_open = false; g_view = VIEW_MUSIC; flash = true; }
            else if (x >= px + 400 && g_track_count > 0) audio_play_idx((g_cur_track + 1) % g_track_count);
            else audio_stop();
            render_ui(flash); continue;
        }

        /* Nút thoát nhanh góc trên phải ở các view ngoài Reader */
        if (g_view != VIEW_READER && sy < 100 && x >= (int)g_sw - 120) { running = false; break; }

        /* Vuốt từ mép trên xuống -> Mở Quick Curtain */
        if ((sy < 140 && dy > 80) || (g_view != VIEW_READER && sy < 100 && abs(dy) < 40)) {
            refresh_bt_info(); g_curtain_open = true; render_ui(true); continue;
        }

        /* Vuốt thanh ngang dưới đáy lên -> Về Trang chủ */
        if ((sy > 1470 && dy < -70) || (sy >= 1575 && abs(dy) < 40 && x >= 360 && x <= 876)) {
            if (g_view == VIEW_READER) leave_reader_tick(0);
            if (g_view != VIEW_HOME) { g_playlist_open = false; g_font_panel = false; g_view = VIEW_HOME; render_ui(true); }
            continue;
        }

        if (g_view == VIEW_HOME) {
            if (y >= 134 && y <= 578) { enter_reader(); flash = true; }
            else if (y >= 635 && y <= 900) {
                int c = (x < 330) ? 0 : (x < 622 ? 1 : (x < 914 ? 2 : 3));
                if (c == 0) { g_view = VIEW_LIBRARY; flash = true; }
                else if (c == 1) { g_playlist_open = false; g_view = VIEW_MUSIC; flash = true; }
                else if (c == 2) { g_view = VIEW_SEARCH; flash = true; }
                else { g_prog_tab = 0; g_view = VIEW_PROGRESS; flash = true; }
            } else if (y >= 996 && y <= 1400) {
                g_prog_tab = (x < 618) ? 0 : 1; g_view = VIEW_PROGRESS; flash = true;
            }
        } else if (g_view == VIEW_PROGRESS) {
            if (y >= 130 && y <= 215) { g_prog_tab = (x < 618) ? 0 : 1; }
            else if (g_prog_tab == 0) {
                if (y >= 380 && y <= 455) {
                    if (x >= 100 && x <= 280 && g_year_goal > 1) { g_year_goal--; stats_save(); }
                    else if (x >= 290 && x <= 470) { g_year_goal++; stats_save(); }
                    else if (x >= 680 && g_book_count > 0) mark_book_done(g_books[g_cur_book].path);
                } else if (y >= 640 && y <= 710) {
                    if (x >= 100 && x <= 260 && g_day_goal > 5) { g_day_goal -= 5; stats_save(); }
                    else if (x >= 270 && x <= 430) { g_day_goal += 5; stats_save(); }
                } else if (y >= 816 && y <= 1460) {
                    int slot = (y - 816) / 136, hl_idx = g_hl_n - 1 - slot;
                    if (hl_idx >= 0 && hl_idx < g_hl_n) {
                        for (int b = 0; b < g_book_count; b++) {
                            if (strcmp(g_books[b].path, g_hls[hl_idx].path) == 0) {
                                open_book_idx(b, g_hls[hl_idx].page); enter_reader(); flash = true; break;
                            }
                        }
                    }
                }
            } else {
                if (y >= 440 && y <= 540 && x >= 800) { stats_recover_now(); }
            }
        } else if (g_view == VIEW_SEARCH) {
            if (y >= 130 && y <= 200) { if (x >= 640 && x <= 895) g_search_scope = 0; else if (x >= 910) g_search_scope = 1; }
            else if (y >= 230 && y <= 310 && x >= 940) { g_telex_on = !g_telex_on; }
            else if (y >= 340 && y <= 980) {
                int slot = (y - 340) / 110;
                if (g_search_scope == 0) {
                    int m = 0;
                    for (int i = 0; i < g_book_count; i++) {
                        if (g_search_q[0] && !strcasestr(g_books[i].title, g_search_q)) continue;
                        if (m == slot) { open_book_idx(i, 0); enter_reader(); flash = true; break; }
                        m++;
                    }
                } else if (slot >= 0 && slot < g_hit_n) {
                    g_cur_page = g_hits[slot].page; enter_reader(); flash = true;
                }
            } else if (y >= 1060 && y <= 1170) {
                int k = (x - 58) / 112; if (k >= 0 && k < 10) telex_type(g_search_q, sizeof(g_search_q), "qwertyuiop"[k], g_telex_on);
            } else if (y >= 1180 && y <= 1290) {
                int k = (x - 114) / 112; if (k >= 0 && k < 9) telex_type(g_search_q, sizeof(g_search_q), "asdfghjkl"[k], g_telex_on);
            } else if (y >= 1300 && y <= 1410) {
                if (x >= 840) utf8_pop(g_search_q);
                else { int k = (x - 58) / 112; if (k >= 0 && k < 7) telex_type(g_search_q, sizeof(g_search_q), "zxcvbnm"[k], g_telex_on); }
            } else if (y >= 1420 && y <= 1530) {
                if (x < 620) telex_type(g_search_q, sizeof(g_search_q), ' ', g_telex_on);
                else if (x < 890) { g_search_q[0] = '\0'; g_hit_n = 0; }
                else if (g_search_scope == 1) search_inside_book();
            }
        } else if (g_view == VIEW_LIBRARY) {
            if (y >= 320 && y <= 1450) {
                int idx = (y - 320) / 124;
                if (idx >= 0 && idx < g_book_count && idx < 9) { open_book_idx(idx, 0); enter_reader(); flash = true; }
            }
        } else if (g_view == VIEW_READER) {
            if (g_font_panel) {
                if (y > 410) { g_font_panel = false; }
                else if (y >= 135 && y <= 215) {
                    if (x >= 735 && x <= 915 && g_font_pt10 > 80) { g_font_pt10 -= 10; apply_mupdf_layout(true); stats_save(); }
                    else if (x >= 930 && x <= 1110 && g_font_pt10 < 180) { g_font_pt10 += 10; apply_mupdf_layout(true); stats_save(); }
                } else if (y >= 245 && y <= 330) {
                    if (x >= 440 && x <= 755 && g_font_family != 0) { g_font_family = 0; apply_mupdf_layout(true); stats_save(); }
                    else if (x >= 770 && x <= 1110 && g_font_family != 1) { g_font_family = 1; apply_mupdf_layout(true); stats_save(); }
                }
            } else if (sy <= 96 && x >= (int)g_sw - 345 && x <= (int)g_sw - 265) {
                g_font_panel = true;
            } else if (sy <= 96 && x >= (int)g_sw - 260 && x <= (int)g_sw - 175) {
                g_hl_mode = !g_hl_mode;
            } else if (sy <= 96) {
                refresh_bt_info(); g_curtain_open = true; flash = true;
            } else if (g_hl_mode && (abs(dx) > 30 || abs(dy) < 120)) {
                do_highlight_drag(sx, sy, ex, ey);
            } else if (abs(dx) > 100) {
                if (dx > 0) { if (g_cur_page > 0) g_cur_page--; }
                else { if (g_cur_page + 1 < g_page_count) { g_cur_page++; leave_reader_tick(1); } }
                if (g_page_count > 0 && g_cur_page == g_page_count - 1 && g_book_count > 0) mark_book_done(g_books[g_cur_book].path);
                stats_save();
            } else {
                if (x < (int)g_sw / 2) { if (g_cur_page > 0) g_cur_page--; }
                else { if (g_cur_page + 1 < g_page_count) { g_cur_page++; leave_reader_tick(1); } }
                if (g_page_count > 0 && g_cur_page == g_page_count - 1 && g_book_count > 0) mark_book_done(g_books[g_cur_book].path);
                stats_save();
            }
        } else if (g_view == VIEW_MUSIC) {
            if (g_playlist_open) {
                if (y >= 130 && y <= 220 && x >= (int)g_sw - 300) g_playlist_open = false;
                else if (y >= 266 && y <= 1400) {
                    int idx = (y - 266) / 124;
                    if (idx >= 0 && idx < g_track_count && idx < 9) {
                        if (x >= (int)g_sw - 170) { g_tracks[idx].fav = !g_tracks[idx].fav; save_favs(); }
                        else { audio_play_idx(idx); g_playlist_open = false; }
                    }
                }
            } else {
                if ((y >= 120 && y <= 200 && x >= (int)g_sw - 340) || (y >= 224 && y <= 864 && x >= 298 && x <= 938)) g_playlist_open = true;
                else if (y >= 900 && y <= 1010 && x >= 910 && g_track_count > 0) { g_tracks[g_cur_track].fav = !g_tracks[g_cur_track].fav; save_favs(); }
                else if (y >= 1030 && y <= 1090 && x >= 220 && x <= 1015 && g_audio_running) {
                    g_seek_req_pct = (x - 228) * 100 / 780; if (g_seek_req_pct < 0) g_seek_req_pct = 0; if (g_seek_req_pct > 99) g_seek_req_pct = 99;
                    g_track_pct = g_seek_req_pct;
                } else if (y >= 1105 && y <= 1235) {
                    if (x < 350) g_shuffle = !g_shuffle;
                    else if (x < 520 && g_track_count > 0) audio_play_idx((g_cur_track - 1 + g_track_count) % g_track_count);
                    else if (x < 710) { if (g_audio_running) audio_stop(); else audio_play_idx(g_cur_track); }
                    else if (x < 890 && g_track_count > 0) audio_play_idx((g_cur_track + 1) % g_track_count);
                    else g_repeat = !g_repeat;
                }
            }
        } else if (g_view == VIEW_BT) {
            if (y >= 310 && y <= 415) {
                if (x < 618) { system("lipc-set-prop -s com.lab126.btfd BTenable 1:1 >/dev/null 2>&1"); system("lipc-set-prop com.lab126.btfd ensureBTconnection 1 >/dev/null 2>&1"); sleep(2); refresh_bt_info(); }
                else { audio_stop(); system("lipc-set-prop -s com.lab126.btfd BTenable 0:1 >/dev/null 2>&1"); sleep(1); refresh_bt_info(); }
            } else if (y >= 524 && y <= 1350) {
                int idx = (y - 524) / 136;
                if (idx >= 0 && idx < g_bt_count) {
                    char cmd[128];
                    system("lipc-set-prop -s com.lab126.btfd BTenable 1:1 >/dev/null 2>&1");
                    snprintf(cmd, sizeof(cmd), "lipc-set-prop com.lab126.btfd Connect %s >/dev/null 2>&1", g_bt_devs[idx].mac);
                    system(cmd); sleep(3); refresh_bt_info();
                }
            }
        }
        render_ui(flash);
    }

    if (g_view == VIEW_READER) leave_reader_tick(0);
    stats_save(); audio_stop(); release_touch();
    if (g_fast_mode) {
        set_lipc_int("com.lab126.powerd", "preventScreenSaver", 0);
        system("lipc-set-prop com.lab126.appmgrd start app://com.lab126.booklet.home >/dev/null 2>&1");
    }
    free(g_cover_buf);
    if (g_doc && g_fz) fz_drop_document(g_fz, g_doc);
    if (g_fz) fz_drop_context(g_fz);
    if (g_has_serif) fbink_free_ot_fonts_v2(&g_ot_serif);
    if (g_has_sans) fbink_free_ot_fonts_v2(&g_ot_sans);
    fbink_close(g_fbfd);
    return 0;
}
