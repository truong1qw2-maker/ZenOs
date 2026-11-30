#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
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

#define MA_NO_DEVICE_IO
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

#define MAX_BOOKS 32
#define MAX_TRACKS 128
#define MAX_BT_DEVS 16

typedef enum { VIEW_HOME = 0, VIEW_LIBRARY, VIEW_READER, VIEW_MUSIC, VIEW_BT } ViewMode;

typedef struct { char title[128]; char path[512]; char ext[8]; } BookItem;
typedef struct { char title[128]; char path[512]; bool fav; } TrackItem;
typedef struct { char name[128]; char mac[32]; } BTDev;
typedef struct { int left, top, right, bottom; } HitBox;

static int g_fbfd = -1;
static uint32_t g_sw = 1236, g_sh = 1648;
static FBInkOTConfig g_ot_serif = {0}, g_ot_sans = {0};
static bool g_has_serif = false, g_has_sans = false;

static ViewMode g_view = VIEW_HOME;
static bool g_curtain_open = false, g_playlist_open = false, g_dark_mode = false;
static int g_brightness = 10, g_warmth = 8;

static fz_context *g_fz = NULL;
static fz_document *g_doc = NULL;
static BookItem g_books[MAX_BOOKS];
static int g_book_count = 0, g_cur_book = 0, g_page_count = 0, g_cur_page = 0;

static uint8_t *g_cover_buf = NULL;
static int g_cover_w = 0, g_cover_h = 0;

static TrackItem g_tracks[MAX_TRACKS];
static int g_track_count = 0;
static volatile int g_cur_track = 0, g_track_pct = 0, g_track_dur_sec = 0, g_seek_req_pct = -1;
static volatile bool g_shuffle = false, g_repeat = false;

static BTDev g_bt_devs[MAX_BT_DEVS];
static int g_bt_count = 0;
static char g_bt_connected[128] = "Chưa nối";
static bool g_bt_is_conn = false;

static pthread_t g_audio_tid;
static volatile bool g_audio_running = false, g_audio_stop_req = false;
static volatile int g_volume = 75;
static pid_t g_gst_pid = -1;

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
        dup2(pfd[0], STDIN_FILENO);
        close(pfd[0]); close(pfd[1]);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO); close(dn); }
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    *out_pid = pid; close(pfd[0]);
    return fdopen(pfd[1], "w");
}

static void utf8_trunc(const char *src, char *dst, size_t dst_sz, int max_chars) {
    size_t i = 0, o = 0;
    int chars = 0;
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

static void save_state(void) {
    if (g_book_count <= 0) return;
    FILE *fp = fopen("/mnt/us/my_os/state.txt", "w");
    if (fp) { fprintf(fp, "%d|%d|%d\n", g_cur_book, g_cur_page, g_dark_mode ? 1 : 0); fclose(fp); }
}

static void load_state(int *ob, int *op) {
    FILE *fp = fopen("/mnt/us/my_os/state.txt", "r");
    if (!fp) return;
    int b = 0, p = 0, d = 0;
    if (fscanf(fp, "%d|%d|%d", &b, &p, &d) >= 2) { *ob = b; *op = p; g_dark_mode = (d == 1); }
    fclose(fp);
}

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
        ma_decoder decoder;
        ma_decoder_config cfg = ma_decoder_config_init(ma_format_s16, 2, 44100);
        if (ma_decoder_init_file(g_tracks[idx].path, &cfg, &decoder) != MA_SUCCESS) break;

        ma_uint64 tot = 0, played = 0;
        ma_decoder_get_length_in_pcm_frames(&decoder, &tot);
        g_track_dur_sec = (int)(tot / 44100); g_track_pct = 0;

        int16_t pcm[2048 * 2];
        bool ended = false;
        while (!g_audio_stop_req) {
            if (g_seek_req_pct >= 0 && tot > 0) {
                ma_uint64 tgt = (tot * (ma_uint64)g_seek_req_pct) / 100;
                ma_decoder_seek_to_pcm_frame(&decoder, tgt);
                played = tgt; g_track_pct = g_seek_req_pct; g_seek_req_pct = -1;
            }
            ma_uint64 rd = 0;
            ma_result res = ma_decoder_read_pcm_frames(&decoder, pcm, 2048, &rd);
            if (rd == 0) { if (res == MA_AT_END) ended = true; break; }
            played += rd;
            if (tot > 0) g_track_pct = (int)((played * 100) / tot);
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
    g_audio_stop_req = true;
    if (g_gst_pid > 0) kill(g_gst_pid, SIGTERM);
    pthread_join(g_audio_tid, NULL);
    g_audio_stop_req = false; g_audio_running = false;
}

static void audio_play_idx(int idx) {
    if (g_track_count <= 0) return;
    audio_stop();
    g_cur_track = (idx >= 0 && idx < g_track_count) ? idx : 0;
    g_seek_req_pct = -1; g_audio_stop_req = false; g_audio_running = true;
    pthread_create(&g_audio_tid, NULL, audio_worker, NULL);
}

static void scan_book_dir(const char *dir) {
    DIR *dp = opendir(dir);
    if (!dp) return;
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

static void load_books(void) {
    g_book_count = 0;
    scan_book_dir("/mnt/us/books");
    if (g_book_count == 0) scan_book_dir("/mnt/us/documents");
}

static void load_tracks(void) {
    g_track_count = 0;
    DIR *dp = opendir("/mnt/us/music");
    if (!dp) return;
    struct dirent *ep;
    while ((ep = readdir(dp)) && g_track_count < MAX_TRACKS) {
        size_t len = strlen(ep->d_name);
        bool ok = (len > 4 && (!strcasecmp(ep->d_name + len - 4, ".mp3") || !strcasecmp(ep->d_name + len - 4, ".wav"))) ||
                  (len > 5 && !strcasecmp(ep->d_name + len - 5, ".flac"));
        if (ok) {
            TrackItem *t = &g_tracks[g_track_count++];
            char *dot = strrchr(ep->d_name, '.');
            int nlen = dot ? (int)(dot - ep->d_name) : (int)len;
            snprintf(t->title, sizeof(t->title), "%.*s", nlen, ep->d_name);
            for (char *p = t->title; *p; p++) if (*p == '_') *p = ' ';
            snprintf(t->path, sizeof(t->path), "/mnt/us/music/%s", ep->d_name);
            t->fav = false;
        }
    }
    closedir(dp);
    load_favs();
}

static void refresh_bt_info(void) {
    g_bt_count = 0;
    char buf[256];
    run_cmd_str("lipc-get-prop com.lab126.btfd BTconnectedDevName 2>/dev/null", buf, sizeof(buf));
    if (buf[0] && strcmp(buf, "none") != 0) { snprintf(g_bt_connected, sizeof(g_bt_connected), "%s", buf); g_bt_is_conn = true; }
    else { snprintf(g_bt_connected, sizeof(g_bt_connected), "Đang tắt"); g_bt_is_conn = false; }

    FILE *fp = fopen("/var/local/zbluetooth/bt_config.conf", "r");
    if (!fp) return;
    char line[256], cur_mac[32] = "";
    while (fgets(line, sizeof(line), fp) && g_bt_count < MAX_BT_DEVS) {
        line[strcspn(line, "\r\n")] = '\0';
        if (line[0] == '[' && strlen(line) >= 19 && line[3] == ':') snprintf(cur_mac, sizeof(cur_mac), "%.17s", line + 1);
        else if (cur_mac[0] && strncmp(line, "Name", 4) == 0) {
            char *eq = strchr(line, '=');
            if (eq) {
                eq++; while (*eq == ' ') eq++;
                BTDev *d = &g_bt_devs[g_bt_count++];
                snprintf(d->mac, sizeof(d->mac), "%s", cur_mac);
                snprintf(d->name, sizeof(d->name), "%s", *eq ? eq : cur_mac);
                cur_mac[0] = '\0';
            }
        }
    }
    fclose(fp);
}

/* --- MuPDF Render trang sách & ảnh bìa thật --- */
static uint8_t *mupdf_render_box(int pnum, int max_w, int max_h, int *out_w, int *out_h, bool invert) {
    if (!g_fz || !g_doc || pnum < 0 || pnum >= g_page_count) return NULL;
    fz_page *page = NULL;
    fz_pixmap *pix = NULL;
    uint8_t *res = NULL;

    fz_var(page); fz_var(pix); fz_var(res);
    fz_try(g_fz) {
        page = fz_load_page(g_fz, g_doc, pnum);
        fz_rect b = fz_bound_page(g_fz, page);
        float pw = b.x1 - b.x0, ph = b.y1 - b.y0;
        if (pw > 1.0f && ph > 1.0f) {
            float sx = (float)max_w / pw, sy = (float)max_h / ph;
            float sc = (sx < sy) ? sx : sy;
            fz_matrix ctm = fz_concat(fz_translate(-b.x0, -b.y0), fz_scale(sc, sc));
            pix = fz_new_pixmap_from_page(g_fz, page, ctm, fz_device_gray(g_fz), 0);
            if (pix && pix->w > 0 && pix->h > 0) {
                if (invert) fz_invert_pixmap(g_fz, pix);
                int w = pix->w, h = pix->h, st = pix->stride;
                res = malloc((size_t)w * h);
                if (res) {
                    for (int r = 0; r < h; r++) memcpy(res + (size_t)r * w, pix->samples + (size_t)r * st, (size_t)w);
                    *out_w = w; *out_h = h;
                }
            }
        }
    } fz_always(g_fz) {
        if (pix) fz_drop_pixmap(g_fz, pix);
        if (page) fz_drop_page(g_fz, page);
    } fz_catch(g_fz) {
        free(res); res = NULL;
    }
    return res;
}

static void open_book_idx(int idx, int resume_page) {
    if (idx < 0 || idx >= g_book_count || !g_fz) return;
    g_cur_book = idx;
    g_page_count = 0; g_cur_page = 0;
    free(g_cover_buf); g_cover_buf = NULL; g_cover_w = 0; g_cover_h = 0;
    if (g_doc) { fz_drop_document(g_fz, g_doc); g_doc = NULL; }

    fz_try(g_fz) {
        g_doc = fz_open_document(g_fz, g_books[idx].path);
        if (g_doc) {
            fz_layout_document(g_fz, g_doc, 273.6f, 338.4f, 10.5f);
            g_page_count = fz_count_pages(g_fz, g_doc);
        }
    } fz_catch(g_fz) {
        if (g_doc) { fz_drop_document(g_fz, g_doc); g_doc = NULL; }
        g_page_count = 0;
    }
    if (resume_page >= 0 && resume_page < g_page_count) g_cur_page = resume_page;
    if (g_page_count > 0) g_cover_buf = mupdf_render_box(0, 392, 466, &g_cover_w, &g_cover_h, false);
}

/* --- Đồ họa 300 DPI --- */
static void draw_rect(int x, int y, int w, int h, uint8_t gray) {
    if (x < 0) { w += x; x = 0; } if (y < 0) { h += y; y = 0; }
    if (x + w > (int)g_sw) w = (int)g_sw - x; if (y + h > (int)g_sh) h = (int)g_sh - y;
    if (w <= 0 || h <= 0) return;
    FBInkConfig c = {0}; c.no_refresh = true;
    FBInkRect r = { (uint16_t)x, (uint16_t)y, (uint16_t)w, (uint16_t)h };
    fbink_fill_rect_rgba(g_fbfd, &c, &r, false, gray, gray, gray, 0xFF);
}

static void draw_round_rect(int x, int y, int w, int h, int r, uint8_t gray) {
    if (r * 2 > w) r = w / 2; if (r * 2 > h) r = h / 2;
    if (r <= 0) { draw_rect(x, y, w, h, gray); return; }
    draw_rect(x, y + r, w, h - 2 * r, gray);
    for (int dy = 0; dy < r; dy++) {
        double d = (double)r - dy - 0.5;
        int ins = r - (int)sqrt((double)r * r - d * d);
        draw_rect(x + ins, y + dy, w - 2 * ins, 1, gray);
        draw_rect(x + ins, y + h - 1 - dy, w - 2 * ins, 1, gray);
    }
}

static void draw_round_border(int x, int y, int w, int h, int r, int t, uint8_t bc, uint8_t fc) {
    draw_round_rect(x, y, w, h, r, bc);
    draw_round_rect(x + t, y + t, w - 2 * t, h - 2 * t, (r > t ? r - t : 0), fc);
}

static void draw_circle(int cx, int cy, int r, uint8_t gray) {
    for (int dy = -r; dy <= r; dy++) {
        int dx = (int)sqrt((double)r * r - (double)dy * dy);
        if (dx > 0) draw_rect(cx - dx, cy + dy, dx * 2, 1, gray);
    }
}

static void draw_ring(int cx, int cy, int r, int t, uint8_t gray) {
    int ri = r - t;
    for (int dy = -r; dy <= r; dy++) {
        int dxo = (int)sqrt((double)r * r - (double)dy * dy);
        if (ri > 0 && abs(dy) < ri) {
            int dxi = (int)sqrt((double)ri * ri - (double)dy * dy);
            draw_rect(cx - dxo, cy + dy, dxo - dxi, 1, gray);
            draw_rect(cx + dxi, cy + dy, dxo - dxi, 1, gray);
        } else if (dxo > 0) draw_rect(cx - dxo, cy + dy, dxo * 2, 1, gray);
    }
}

static void draw_line(int x0, int y0, int x1, int y1, int t, uint8_t gray) {
    int dx = abs(x1 - x0), dy = abs(y1 - y0), st = (dx > dy) ? dx : dy;
    if (st == 0) { draw_rect(x0 - t / 2, y0 - t / 2, t, t, gray); return; }
    for (int i = 0; i <= st; i++) draw_rect(x0 + (x1 - x0) * i / st - t / 2, y0 + (y1 - y0) * i / st - t / 2, t, t, gray);
}

static void draw_tri_right(int cx, int cy, int hh, int w, uint8_t g) {
    for (int dy = -hh; dy <= hh; dy++) { int s = w * (hh - abs(dy)) / hh; if (s > 0) draw_rect(cx - w / 3, cy + dy, s, 1, g); }
}
static void draw_tri_left(int cx, int cy, int hh, int w, uint8_t g) {
    for (int dy = -hh; dy <= hh; dy++) { int s = w * (hh - abs(dy)) / hh; if (s > 0) draw_rect(cx + w / 3 - s, cy + dy, s, 1, g); }
}

static void draw_heart(int cx, int cy, int s, bool filled, uint8_t fg, uint8_t bg) {
    int r = s / 2 + 1;
    draw_circle(cx - s / 2, cy - s / 4, r, fg); draw_circle(cx + s / 2, cy - s / 4, r, fg);
    for (int dy = 0; dy <= s; dy++) { int hw = (s - dy) * (s + 2) / s; if (hw > 0) draw_rect(cx - hw, cy + dy, hw * 2, 1, fg); }
    if (!filled && s > 6) {
        int s2 = s - 6, r2 = s2 / 2 + 1;
        draw_circle(cx - s2 / 2, cy - s2 / 4 + 1, r2, bg); draw_circle(cx + s2 / 2, cy - s2 / 4 + 1, r2, bg);
        for (int dy = 0; dy <= s2; dy++) { int hw = (s2 - dy) * (s2 + 2) / s2; if (hw > 0) draw_rect(cx - hw, cy + dy + 1, hw * 2, 1, bg); }
    }
}

static void icon_bookshelf(int cx, int cy, uint8_t c, uint8_t bg) {
    draw_round_border(cx - 44, cy - 38, 24, 76, 4, 4, c, bg);
    draw_round_border(cx - 12, cy - 38, 24, 76, 4, 4, c, bg);
    draw_line(cx + 20, cy - 36, cx + 38, cy + 36, 4, c); draw_line(cx + 38, cy - 40, cx + 56, cy + 32, 4, c);
    draw_line(cx + 20, cy - 36, cx + 38, cy - 40, 4, c); draw_line(cx + 38, cy + 36, cx + 56, cy + 32, 4, c);
}
static void icon_music_note(int cx, int cy, int sc, uint8_t c, uint8_t bg) {
    int r = (sc > 1) ? 14 : 9, dx1 = (sc > 1) ? -22 : -14, dy1 = (sc > 1) ? 24 : 14;
    int dx2 = (sc > 1) ? 22 : 12, dy2 = (sc > 1) ? 16 : 10, ty = (sc > 1) ? -34 : -20;
    draw_ring(cx + dx1, cy + dy1, r, 4, c); draw_circle(cx + dx1, cy + dy1, r - 4, bg);
    draw_ring(cx + dx2, cy + dy2, r, 4, c); draw_circle(cx + dx2, cy + dy2, r - 4, bg);
    draw_line(cx + dx1 + r - 2, cy + dy1, cx + dx1 + r - 2, cy + ty, 4, c);
    draw_line(cx + dx2 + r - 2, cy + dy2, cx + dx2 + r - 2, cy + ty - 8, 4, c);
    draw_line(cx + dx1 + r - 2, cy + ty, cx + dx2 + r - 2, cy + ty - 8, 5, c);
}
static void icon_bt(int cx, int cy, int h, uint8_t c) {
    int hh = h / 2, hw = h / 3;
    draw_line(cx, cy - hh, cx, cy + hh, 4, c);
    draw_line(cx, cy - hh, cx + hw, cy - hh / 2, 4, c); draw_line(cx + hw, cy - hh / 2, cx - hw + 4, cy + hh / 2, 4, c);
    draw_line(cx, cy + hh, cx + hw, cy + hh / 2, 4, c); draw_line(cx + hw, cy + hh / 2, cx - hw + 4, cy - hh / 2, 4, c);
}
static void icon_moon(int cx, int cy, int r, uint8_t c, uint8_t bg) { draw_circle(cx, cy, r, c); draw_circle(cx + r / 2, cy - r / 4, r - 2, bg); }
static void icon_sliders(int cx, int cy, uint8_t c, uint8_t bg) {
    int xs[3] = {cx - 28, cx, cx + 28}, ys[3] = {cy - 14, cy + 16, cy - 22};
    for (int i = 0; i < 3; i++) { draw_line(xs[i], cy - 36, xs[i], cy + 36, 4, c); draw_circle(xs[i], ys[i], 10, bg); draw_ring(xs[i], ys[i], 10, 4, c); }
}
static void icon_power(int cx, int cy, int r, uint8_t c, uint8_t bg) {
    draw_ring(cx, cy + 4, r, 4, c); draw_rect(cx - 10, cy - r - 6, 20, 22, bg); draw_line(cx, cy - r - 6, cx, cy + 2, 5, c);
}
static void icon_sun(int cx, int cy, uint8_t c) {
    draw_ring(cx, cy, 10, 3, c);
    draw_line(cx, cy - 20, cx, cy - 15, 3, c); draw_line(cx, cy + 15, cx, cy + 20, 3, c);
    draw_line(cx - 20, cy, cx - 15, cy, 3, c); draw_line(cx + 15, cy, cx + 20, cy, 3, c);
    draw_line(cx - 14, cy - 14, cx - 10, cy - 10, 3, c); draw_line(cx + 10, cy + 10, cx + 14, cy + 14, 3, c);
    draw_line(cx + 14, cy - 14, cx + 10, cy - 10, 3, c); draw_line(cx - 10, cy + 10, cx - 14, cy + 14, 3, c);
}
static void icon_battery(int x, int y, int pct, uint8_t c, uint8_t bg) {
    draw_round_border(x, y, 42, 22, 4, 3, c, bg); draw_rect(x + 42, y + 6, 4, 10, c);
    int f = 32 * pct / 100; if (f > 0) draw_rect(x + 5, y + 5, f, 12, c);
}
static void icon_speaker(int cx, int cy, uint8_t c) {
    draw_rect(cx - 18, cy - 7, 10, 14, c);
    for (int i = 0; i <= 12; i++) draw_rect(cx - 8 + i, cy - 7 - i * 8 / 12, 1, 14 + i * 16 / 12, c);
    draw_line(cx + 11, cy - 8, cx + 14, cy, 3, c); draw_line(cx + 14, cy, cx + 11, cy + 8, 3, c);
    draw_line(cx + 19, cy - 13, cx + 23, cy, 3, c); draw_line(cx + 23, cy, cx + 19, cy + 13, 3, c);
}
static void icon_shuffle(int cx, int cy, uint8_t c) {
    draw_line(cx - 24, cy - 12, cx - 10, cy - 12, 4, c); draw_line(cx - 10, cy - 12, cx + 10, cy + 12, 4, c); draw_line(cx + 10, cy + 12, cx + 24, cy + 12, 4, c);
    draw_line(cx - 24, cy + 12, cx - 10, cy + 12, 4, c); draw_line(cx - 10, cy + 12, cx + 10, cy - 12, 4, c); draw_line(cx + 10, cy - 12, cx + 24, cy - 12, 4, c);
    draw_line(cx + 16, cy - 19, cx + 24, cy - 12, 4, c); draw_line(cx + 16, cy - 5, cx + 24, cy - 12, 4, c);
    draw_line(cx + 16, cy + 5, cx + 24, cy + 12, 4, c); draw_line(cx + 16, cy + 19, cx + 24, cy + 12, 4, c);
}
static void icon_repeat(int cx, int cy, uint8_t c, uint8_t bg) {
    draw_round_border(cx - 22, cy - 14, 44, 28, 10, 4, c, bg);
    draw_line(cx + 8, cy - 21, cx + 16, cy - 14, 4, c); draw_line(cx + 8, cy - 7, cx + 16, cy - 14, 4, c);
    draw_line(cx - 8, cy + 7, cx - 16, cy + 14, 4, c); draw_line(cx - 8, cy + 21, cx - 16, cy + 14, 4, c);
}
static void icon_chevron(int cx, int cy, bool right, uint8_t c) {
    int dx = right ? 12 : -12;
    draw_line(cx - dx / 2, cy - 16, cx + dx / 2, cy, 4, c); draw_line(cx + dx / 2, cy, cx - dx / 2, cy + 16, 4, c);
}
static void icon_minus(int cx, int cy, uint8_t c) { draw_rect(cx - 13, cy - 2, 26, 4, c); }
static void icon_plus(int cx, int cy, uint8_t c) { draw_rect(cx - 13, cy - 2, 26, 4, c); draw_rect(cx - 2, cy - 13, 4, 26, c); }

static int draw_text(bool serif, float pt, int top, int left, int right, uint8_t fg_gray, const char *txt) {
    FBInkConfig c = {0}; c.no_refresh = true;
    if (fg_gray >= 0xC8) c.is_overlay = true;
    else { c.is_bgless = true; fbink_set_fg_pen_gray(fg_gray, false, false); }
    FBInkOTConfig ot = serif ? g_ot_serif : g_ot_sans;
    if ((serif && g_has_serif) || (!serif && g_has_sans)) {
        ot.size_pt = pt; ot.margins.top = (short)top; ot.margins.left = (short)left; ot.margins.right = (short)right;
        FBInkOTFit fit = {0};
        fbink_print_ot(g_fbfd, txt, &ot, &c, &fit);
        return top + (fit.bbox.height > 0 ? (int)fit.bbox.height : 50);
    }
    fbink_print(g_fbfd, txt, &c);
    return top + 50;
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

    if (g_view != VIEW_READER) {
        draw_text(false, 9.2f, 34, 72, 80, fg, time_buf);
        if (g_audio_running && g_track_count > 0) {
            char st[64]; utf8_trunc(g_tracks[g_cur_track].title, st, sizeof(st), 20);
            draw_round_rect(220, 26, 420, 52, 26, 0x16);
            draw_text(false, 7.6f, 36, 248, (int)g_sw - 620, 0xF0, st);
        }
        char bstr[16]; snprintf(bstr, sizeof(bstr), "%d%%", batt);
        draw_text(false, 9.0f, 36, (int)g_sw - 220, 140, fg, bstr);
        icon_battery((int)g_sw - 120, 40, batt, fg, bg);
        draw_rect(72, 98, (int)g_sw - 144, 2, border);
    }

    if (g_view == VIEW_HOME) {
        draw_round_border(72, 142, (int)g_sw - 144, 480, 6, 3, border, card_bg);
        draw_rect(72, 145, 400, 474, cover_bg);

        const char *btitle = (g_book_count > 0) ? g_books[g_cur_book].title : "ZenOS";
        const char *btype = (g_book_count > 0) ? g_books[g_cur_book].ext : "TXT";

        if (g_cover_buf && g_cover_w > 0 && g_cover_h > 0) {
            FBInkConfig rc = {0}; rc.no_refresh = true; rc.ignore_alpha = true;
            int ox = 76 + (392 - g_cover_w) / 2, oy = 149 + (466 - g_cover_h) / 2;
            fbink_print_raw_data(g_fbfd, g_cover_buf, g_cover_w, g_cover_h, (size_t)g_cover_w * g_cover_h, (short)ox, (short)oy, &rc);
        } else {
            draw_text(true, 9.0f, 174, 96, (int)g_sw - 452, fg_mute, "KINDLE EDITION");
            draw_ring(272, 366, 86, 3, border); draw_ring(272, 366, 54, 2, border);
            draw_text(true, 10.5f, 478, 96, (int)g_sw - 452, fg, btitle);
        }
        draw_rect(472, 142, 3, 480, border);
        draw_round_border(72, 570, 114, 52, 2, 2, border, card_bg);
        draw_text(false, 7.8f, 580, 90, (int)g_sw - 170, fg, btype);

        draw_text(false, 8.8f, 174, 512, 96, fg_mute, "Tiếp tục đọc");
        draw_text(true, 17.5f, 232, 512, 100, fg, btitle);
        int pct = (g_page_count > 0) ? ((g_cur_page + 1) * 100 / g_page_count) : 0;
        char p_pct[24], p_cnt[48];
        snprintf(p_pct, sizeof(p_pct), "%d%%", pct);
        snprintf(p_cnt, sizeof(p_cnt), "%d / %d trang", g_page_count > 0 ? g_cur_page + 1 : 0, g_page_count);
        draw_text(false, 9.0f, 506, 512, 400, fg, p_pct);
        draw_text(false, 8.8f, 506, 840, 100, fg_mute, p_cnt);
        draw_round_border(512, 566, 616, 16, 2, 2, border, hair);
        int fw = (g_page_count > 0) ? (612 * (g_cur_page + 1) / g_page_count) : 0;
        if (fw > 0) draw_rect(514, 568, fw, 12, fg);

        int cols[3] = {126, 498, 870}, rows[2] = {712, 1076};
        const char *lbls[6] = {"Thư viện", "Âm nhạc", "Bluetooth", "Chế độ Đêm", "Điều khiển", "Về Kindle"};
        for (int i = 0; i < 6; i++) {
            int bx = cols[i % 3], by = rows[i / 3], cx = bx + 120, cy = by + 120;
            draw_round_border(bx, by, 240, 240, 36, 3, border, card_bg);
            if (i == 0) icon_bookshelf(cx, cy, fg, card_bg);
            else if (i == 1) icon_music_note(cx, cy, 2, fg, card_bg);
            else if (i == 2) icon_bt(cx, cy, 78, fg);
            else if (i == 3) icon_moon(cx, cy, 38, fg, card_bg);
            else if (i == 4) icon_sliders(cx, cy, fg, card_bg);
            else icon_power(cx, cy, 34, fg, card_bg);
            draw_text(false, 9.5f, by + 260, bx + 14, (int)g_sw - (bx + 240), fg, lbls[i]);
        }
    } else if (g_view == VIEW_LIBRARY) {
        draw_text(false, 7.8f, 138, 72, 80, fg_mute, "KHO SÁCH (EPUB / PDF / CBZ / TXT)");
        draw_text(true, 22.0f, 184, 72, 80, fg, "Thư viện sách");
        int ly = 330;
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
        char bshort[64];
        utf8_trunc((g_book_count > 0) ? g_books[g_cur_book].title : "ZenOS", bshort, sizeof(bshort), 15);
        draw_text(false, 7.6f, 36, 72, (int)g_sw - 340, fg_mute, bshort);

        /* Mini Dynamic Island căn chính giữa tuyệt đối ở mép trên */
        if (g_audio_running && g_track_count > 0) {
            int px = ((int)g_sw - 520) / 2;
            uint8_t pc = g_dark_mode ? 0x26 : 0x11;
            draw_round_rect(px, 18, 520, 62, 31, pc);
            draw_round_rect(px + 10, 27, 44, 44, 12, 0xEE);
            icon_music_note(px + 32, 49, 1, 0x16, 0xEE);
            char st[64]; utf8_trunc(g_tracks[g_cur_track].title, st, sizeof(st), 20);
            draw_text(false, 7.2f, 35, px + 68, (int)g_sw - (px + 410), 0xF0, st);
            for (int d = 0; d < 6; d++) draw_circle(px + 430 + d * 14, 49, 4, (d % 2 == 0) ? 0xDD : 0x88);
        }

        char pinfo[32]; snprintf(pinfo, sizeof(pinfo), "%d / %d", g_page_count > 0 ? g_cur_page + 1 : 0, g_page_count);
        draw_text(false, 7.6f, 36, (int)g_sw - 220, 72, fg_mute, pinfo);
        draw_rect(72, 98, (int)g_sw - 144, 2, hair);

        /* Vẽ trang sách bằng MuPDF vừa khít khung, không mất chữ */
        if (g_doc && g_page_count > 0) {
            int pw = 0, ph = 0;
            uint8_t *page_raw = mupdf_render_box(g_cur_page, 1140, 1410, &pw, &ph, g_dark_mode);
            if (page_raw) {
                FBInkConfig rc = {0}; rc.no_refresh = true; rc.ignore_alpha = true;
                int ox = 48 + (1140 - pw) / 2, oy = 112 + (1410 - ph) / 2;
                fbink_print_raw_data(g_fbfd, page_raw, pw, ph, (size_t)pw * ph, (short)ox, (short)oy, &rc);
                free(page_raw);
            }
        } else {
            draw_text(true, 13.5f, 300, 96, 96, fg_mute, "Hãy chép sách .epub, .pdf, .cbz hoặc .txt vào thư mục books/ trên Kindle.");
        }
        draw_text(false, 7.4f, 1546, 96, 700, fg_mute, "Chạm trái lùi");
        draw_text(false, 7.4f, 1546, (int)g_sw - 310, 96, fg_mute, "Chạm phải tiến");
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
            if (g_track_count == 0) draw_text(false, 9.2f, 320, 72, 80, fg_mute, "Thư mục /music đang trống. Hãy chép file .mp3 / .flac / .wav vào Kindle.");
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

            draw_rect(228, 1054, 780, 7, fg);
            draw_circle(228 + (780 * g_track_pct / 100), 1057, 15, fg);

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
        draw_rect(0, 0, (int)g_sw, 1140, c_bg);
        draw_rect(0, 1140, (int)g_sw, 4, border);

        int cx4[4] = {200, 478, 756, 1034};
        const char *q_lbls[4] = {"Chế độ Đêm", "Bluetooth", "Kho nhạc", "Thoát"};
        for (int i = 0; i < 4; i++) {
            bool on = (i == 0 && g_dark_mode) || (i == 1 && g_bt_is_conn) || (i == 2 && g_audio_running);
            uint8_t cc = on ? 0x16 : (g_dark_mode ? 0x33 : 0xD5), ic = on ? 0xF0 : fg;
            draw_circle(cx4[i], 110, 62, cc);
            if (i == 0) icon_moon(cx4[i], 110, 26, ic, cc);
            else if (i == 1) icon_bt(cx4[i], 110, 52, ic);
            else if (i == 2) icon_music_note(cx4[i], 110, 1, ic, cc);
            else { draw_ring(cx4[i], 114, 24, 4, ic); draw_rect(cx4[i] - 8, 84, 16, 16, cc); draw_line(cx4[i], 84, cx4[i], 110, 4, ic); }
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

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    srand((unsigned int)time(NULL));
    FBInkConfig init_cfg = {0};
    g_fbfd = fbink_open(); if (g_fbfd < 0) return 1;
    fbink_init(g_fbfd, &init_cfg);
    FBInkState st = {0}; fbink_get_state(&init_cfg, &st);
    if (st.screen_width > 0) g_sw = st.screen_width;
    if (st.screen_height > 0) g_sh = st.screen_height;
    if (fbink_add_ot_font_v2("/mnt/us/my_os/Lora-Regular.ttf", FNT_REGULAR, &g_ot_serif) == 0) g_has_serif = true;
    if (fbink_add_ot_font_v2("/mnt/us/my_os/Roboto-Regular.ttf", FNT_REGULAR, &g_ot_sans) == 0) g_has_sans = true;

    g_fz = fz_new_context(NULL, NULL, 64 << 20);
    if (g_fz) {
        fz_register_document_handlers(g_fz);
        fz_set_user_css(g_fz, "@page { margin: 8pt 10pt; } body { line-height: 1.45; }");
    }

    g_brightness = get_lipc_int("com.lab126.powerd", "flIntensity", 10);
    g_warmth = get_lipc_int("com.lab126.powerd", "schedAmberLevel", 8);
    load_books();
    int sb = 0, sp = 0; load_state(&sb, &sp);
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
            if (dy < -90 || y > 1150 || hit((HitBox){60, 1000, 220, 1135}, x, y)) {
                g_curtain_open = false; render_ui(true); continue;
            }
            if (y >= 40 && y <= 230) {
                if (x < 340) { g_dark_mode = !g_dark_mode; save_state(); flash = true; }
                else if (x < 618) {
                    if (g_bt_is_conn) { audio_stop(); system("lipc-set-prop -s com.lab126.btfd BTenable 0:1 >/dev/null 2>&1"); sleep(1); }
                    else { system("lipc-set-prop -s com.lab126.btfd BTenable 1:1 >/dev/null 2>&1"); system("lipc-set-prop com.lab126.btfd ensureBTconnection 1 >/dev/null 2>&1"); sleep(2); }
                    refresh_bt_info();
                } else if (x < 894) { g_curtain_open = false; g_playlist_open = false; g_view = VIEW_MUSIC; flash = true; }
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

        if ((sy < 150 && dy > 80) || (g_view != VIEW_READER && sy < 100 && abs(dy) < 40)) {
            refresh_bt_info(); g_curtain_open = true; render_ui(true); continue;
        }

        if ((sy > 1470 && dy < -70) || (sy >= 1575 && abs(dy) < 40 && x >= 360 && x <= 876)) {
            if (g_view != VIEW_HOME) { g_playlist_open = false; g_view = VIEW_HOME; render_ui(true); }
            continue;
        }

        if (g_view == VIEW_HOME) {
            if (y >= 142 && y <= 622) { g_view = VIEW_READER; flash = true; }
            else if (y >= 700 && y <= 1380) {
                int t = ((y < 1040) ? 0 : 1) * 3 + ((x < 420) ? 0 : (x < 810 ? 1 : 2));
                if (t == 0) { g_view = VIEW_LIBRARY; flash = true; }
                else if (t == 1) { g_playlist_open = false; g_view = VIEW_MUSIC; flash = true; }
                else if (t == 2) { refresh_bt_info(); g_view = VIEW_BT; flash = true; }
                else if (t == 3) { g_dark_mode = !g_dark_mode; save_state(); flash = true; }
                else if (t == 4) { refresh_bt_info(); g_curtain_open = true; flash = true; }
                else { running = false; break; }
            }
        } else if (g_view == VIEW_LIBRARY) {
            if (y >= 330 && y <= 1450) {
                int idx = (y - 330) / 124;
                if (idx >= 0 && idx < g_book_count && idx < 9) { open_book_idx(idx, 0); save_state(); g_view = VIEW_READER; flash = true; }
            }
        } else if (g_view == VIEW_READER) {
            int px = ((int)g_sw - 520) / 2;
            if (g_audio_running && y <= 96 && x >= px && x <= px + 520) {
                if (x < px + 70) { g_playlist_open = false; g_view = VIEW_MUSIC; flash = true; }
                else if (x >= px + 410 && g_track_count > 0) audio_play_idx((g_cur_track + 1) % g_track_count);
                else audio_stop();
            } else if (y < 100) {
                refresh_bt_info(); g_curtain_open = true; flash = true;
            } else if (abs(dx) > 100) {
                if (dx > 0) { if (g_cur_page > 0) g_cur_page--; } else { if (g_cur_page + 1 < g_page_count) g_cur_page++; }
                save_state();
            } else {
                if (x < (int)g_sw / 2) { if (g_cur_page > 0) g_cur_page--; } else { if (g_cur_page + 1 < g_page_count) g_cur_page++; }
                save_state();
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

    save_state(); audio_stop();
    free(g_cover_buf);
    if (g_doc && g_fz) fz_drop_document(g_fz, g_doc);
    if (g_fz) fz_drop_context(g_fz);
    if (g_has_serif) fbink_free_ot_fonts_v2(&g_ot_serif);
    if (g_has_sans) fbink_free_ot_fonts_v2(&g_ot_sans);
    fbink_close(g_fbfd);
    return 0;
}
