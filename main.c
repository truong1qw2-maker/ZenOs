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

#define MA_NO_DEVICE_IO
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

#define MAX_BOOKS 32
#define MAX_TRACKS 128
#define MAX_BT_DEVS 16
#define MAX_PAGES 1024

typedef enum {
    VIEW_HOME = 0,
    VIEW_LIBRARY,
    VIEW_READER,
    VIEW_MUSIC,
    VIEW_BT
} ViewMode;

typedef struct {
    char title[128];
    char path[512];
} BookItem;

typedef struct {
    char title[128];
    char path[512];
    bool fav;
} TrackItem;

typedef struct {
    char name[128];
    char mac[32];
} BTDev;

typedef struct {
    int left, top, right, bottom;
} HitBox;

static int g_fbfd = -1;
static uint32_t g_sw = 1236, g_sh = 1648;
static FBInkOTConfig g_ot_serif = {0};
static FBInkOTConfig g_ot_sans = {0};
static bool g_has_serif = false, g_has_sans = false;

static ViewMode g_view = VIEW_HOME;
static bool g_curtain_open = false;
static bool g_playlist_open = false;
static bool g_dark_mode = false;
static int g_brightness = 10;
static int g_warmth = 8;

static BookItem g_books[MAX_BOOKS];
static int g_book_count = 0, g_cur_book = 0;
static char *g_book_buf = NULL;
static size_t g_page_offsets[MAX_PAGES];
static int g_page_count = 0, g_cur_page = 0;

static TrackItem g_tracks[MAX_TRACKS];
static int g_track_count = 0;
static volatile int g_cur_track = 0;
static volatile bool g_shuffle = false;
static volatile bool g_repeat = false;
static volatile int g_track_pct = 0;
static volatile int g_track_dur_sec = 0;
static volatile int g_seek_req_pct = -1;

static BTDev g_bt_devs[MAX_BT_DEVS];
static int g_bt_count = 0;
static char g_bt_connected[128] = "Chưa nối";
static bool g_bt_is_conn = false;

static pthread_t g_audio_tid;
static volatile bool g_audio_running = false;
static volatile bool g_audio_stop_req = false;
static volatile int g_volume = 75;
static pid_t g_gst_pid = -1;

/* --- LIPC & Hệ thống --- */
static void run_cmd_str(const char *cmd, char *out, size_t out_sz) {
    if (out && out_sz > 0) out[0] = '\0';
    FILE *fp = popen(cmd, "r");
    if (!fp) return;
    if (out && out_sz > 0) {
        if (fgets(out, (int)out_sz, fp)) out[strcspn(out, "\r\n")] = '\0';
    }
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
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    *out_pid = pid;
    close(pfd[0]);
    return fdopen(pfd[1], "w");
}

/* --- Lưu/Đọc trạng thái đọc sách & bài hát yêu thích --- */
static void save_state(void) {
    if (g_book_count <= 0) return;
    FILE *fp = fopen("/mnt/us/my_os/state.txt", "w");
    if (!fp) return;
    fprintf(fp, "%d|%d|%d\n", g_cur_book, g_cur_page, g_dark_mode ? 1 : 0);
    fclose(fp);
}

static void load_state(int *out_book, int *out_page) {
    FILE *fp = fopen("/mnt/us/my_os/state.txt", "r");
    if (!fp) return;
    int b = 0, p = 0, d = 0;
    if (fscanf(fp, "%d|%d|%d", &b, &p, &d) >= 2) {
        *out_book = b;
        *out_page = p;
        g_dark_mode = (d == 1);
    }
    fclose(fp);
}

static void save_favs(void) {
    FILE *fp = fopen("/mnt/us/my_os/favs.txt", "w");
    if (!fp) return;
    for (int i = 0; i < g_track_count; i++) {
        if (g_tracks[i].fav) fprintf(fp, "%s\n", g_tracks[i].path);
    }
    fclose(fp);
}

static void load_favs(void) {
    FILE *fp = fopen("/mnt/us/my_os/favs.txt", "r");
    if (!fp) return;
    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\r\n")] = '\0';
        for (int i = 0; i < g_track_count; i++) {
            if (strcmp(g_tracks[i].path, line) == 0) g_tracks[i].fav = true;
        }
    }
    fclose(fp);
}

/* --- Audio Engine Offline (miniaudio -> gst mixersink) --- */
static void *audio_worker(void *arg) {
    (void)arg;
    const char *gst_cmd = (access("/usr/bin/gst-launch-1.0", X_OK) == 0)
        ? "gst-launch-1.0 -q fdsrc ! audio/x-raw,format=S16LE,layout=interleaved,rate=44100,channels=2 ! mixersink"
        : "gst-launch-0.10 -q fdsrc ! audio/x-raw-int,endianness=1234,signed=true,width=16,depth=16,rate=44100,channels=2 ! mixersink";

    FILE *gst_fp = popen_write_pid(gst_cmd, &g_gst_pid);
    if (!gst_fp) { g_audio_running = false; return NULL; }

    while (!g_audio_stop_req && g_track_count > 0) {
        int idx = g_cur_track;
        if (idx < 0 || idx >= g_track_count) idx = 0;

        ma_decoder decoder;
        ma_decoder_config cfg = ma_decoder_config_init(ma_format_s16, 2, 44100);
        if (ma_decoder_init_file(g_tracks[idx].path, &cfg, &decoder) != MA_SUCCESS) {
            break;
        }

        ma_uint64 total_frames = 0;
        ma_decoder_get_length_in_pcm_frames(&decoder, &total_frames);
        g_track_dur_sec = (int)(total_frames / 44100);
        ma_uint64 played_frames = 0;
        g_track_pct = 0;

        if (g_seek_req_pct >= 0 && total_frames > 0) {
            ma_uint64 tgt = (total_frames * (ma_uint64)g_seek_req_pct) / 100;
            ma_decoder_seek_to_pcm_frame(&decoder, tgt);
            played_frames = tgt;
            g_track_pct = g_seek_req_pct;
            g_seek_req_pct = -1;
        }

        int16_t pcm[2048 * 2];
        bool finished_naturally = false;
        while (!g_audio_stop_req) {
            if (g_seek_req_pct >= 0 && total_frames > 0) {
                ma_uint64 tgt = (total_frames * (ma_uint64)g_seek_req_pct) / 100;
                ma_decoder_seek_to_pcm_frame(&decoder, tgt);
                played_frames = tgt;
                g_track_pct = g_seek_req_pct;
                g_seek_req_pct = -1;
            }

            ma_uint64 frames_read = 0;
            ma_result res = ma_decoder_read_pcm_frames(&decoder, pcm, 2048, &frames_read);
            if (frames_read == 0) {
                if (res == MA_AT_END) finished_naturally = true;
                break;
            }
            played_frames += frames_read;
            if (total_frames > 0) {
                g_track_pct = (int)((played_frames * 100) / total_frames);
            }

            int vol = g_volume;
            if (vol < 100) {
                size_t samples = (size_t)frames_read * 2;
                for (size_t i = 0; i < samples; i++) {
                    pcm[i] = (int16_t)(((int32_t)pcm[i] * vol) / 100);
                }
            }
            if (fwrite(pcm, sizeof(int16_t) * 2, (size_t)frames_read, gst_fp) == 0) break;
            fflush(gst_fp);
            if (res == MA_AT_END) { finished_naturally = true; break; }
        }

        ma_decoder_uninit(&decoder);

        if (!finished_naturally || g_audio_stop_req) break;
        if (!g_repeat) {
            if (g_shuffle && g_track_count > 1) {
                g_cur_track = rand() % g_track_count;
            } else {
                g_cur_track = (idx + 1) % g_track_count;
            }
        }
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
    g_audio_stop_req = false;
    g_audio_running = false;
}

static void audio_play_idx(int idx) {
    if (g_track_count <= 0) return;
    if (idx < 0 || idx >= g_track_count) idx = 0;
    audio_stop();
    g_cur_track = idx;
    g_seek_req_pct = -1;
    g_audio_stop_req = false;
    g_audio_running = true;
    pthread_create(&g_audio_tid, NULL, audio_worker, NULL);
}

/* --- Quét Sách, Nhạc offline & Bluetooth --- */
static void scan_book_dir(const char *dir) {
    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *ep;
    while ((ep = readdir(dp)) && g_book_count < MAX_BOOKS) {
        size_t len = strlen(ep->d_name);
        if (len > 4 && strcasecmp(ep->d_name + len - 4, ".txt") == 0) {
            BookItem *b = &g_books[g_book_count++];
            snprintf(b->title, sizeof(b->title), "%.*s", (int)(len - 4), ep->d_name);
            for (char *p = b->title; *p; p++) if (*p == '_') *p = ' ';
            snprintf(b->path, sizeof(b->path), "%s/%s", dir, ep->d_name);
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
        bool ok = (len > 4 && (strcasecmp(ep->d_name + len - 4, ".mp3") == 0 ||
                               strcasecmp(ep->d_name + len - 4, ".wav") == 0)) ||
                  (len > 5 && strcasecmp(ep->d_name + len - 5, ".flac") == 0);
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
    if (buf[0] && strcmp(buf, "none") != 0) {
        snprintf(g_bt_connected, sizeof(g_bt_connected), "%s", buf);
        g_bt_is_conn = true;
    } else {
        snprintf(g_bt_connected, sizeof(g_bt_connected), "Đang tắt");
        g_bt_is_conn = false;
    }

    FILE *fp = fopen("/var/local/zbluetooth/bt_config.conf", "r");
    if (!fp) return;
    char line[256], cur_mac[32] = "";
    while (fgets(line, sizeof(line), fp) && g_bt_count < MAX_BT_DEVS) {
        line[strcspn(line, "\r\n")] = '\0';
        if (line[0] == '[' && strlen(line) >= 19 && line[3] == ':') {
            snprintf(cur_mac, sizeof(cur_mac), "%.17s", line + 1);
        } else if (cur_mac[0] && strncmp(line, "Name", 4) == 0) {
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

static void open_book_idx(int idx, int resume_page) {
    if (idx < 0 || idx >= g_book_count) return;
    g_cur_book = idx;
    free(g_book_buf); g_book_buf = NULL;
    g_page_count = 0; g_cur_page = 0;

    FILE *fp = fopen(g_books[idx].path, "rb");
    if (!fp) return;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz <= 0) { fclose(fp); return; }
    if (sz > 2 * 1024 * 1024) sz = 2 * 1024 * 1024;
    g_book_buf = malloc((size_t)sz + 1);
    size_t n = fread(g_book_buf, 1, (size_t)sz, fp);
    g_book_buf[n] = '\0';
    fclose(fp);

    size_t pos = 0;
    while (pos < n && g_page_count < MAX_PAGES) {
        g_page_offsets[g_page_count++] = pos;
        size_t next = pos + 900;
        if (next >= n) { pos = n; break; }
        while (next > pos && ((unsigned char)g_book_buf[next] & 0xC0) == 0x80) next--;
        size_t back = next;
        while (back > pos + 520 && g_book_buf[back] != ' ' && g_book_buf[back] != '\n') back--;
        pos = (back > pos + 520) ? (back + 1) : next;
    }
    if (resume_page >= 0 && resume_page < g_page_count) g_cur_page = resume_page;
}

/* --- Thư viện đồ họa & Icon Vector 300 DPI --- */
static void draw_rect(int x, int y, int w, int h, uint8_t gray) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > (int)g_sw) w = (int)g_sw - x;
    if (y + h > (int)g_sh) h = (int)g_sh - y;
    if (w <= 0 || h <= 0) return;
    FBInkConfig c = {0};
    c.no_refresh = true;
    FBInkRect r = { .left = (uint16_t)x, .top = (uint16_t)y, .width = (uint16_t)w, .height = (uint16_t)h };
    fbink_fill_rect_rgba(g_fbfd, &c, &r, false, gray, gray, gray, 0xFF);
}

static void draw_round_rect(int x, int y, int w, int h, int r, uint8_t gray) {
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    if (r <= 0) { draw_rect(x, y, w, h, gray); return; }
    draw_rect(x, y + r, w, h - 2 * r, gray);
    for (int dy = 0; dy < r; dy++) {
        double d = (double)r - dy - 0.5;
        int dx = (int)sqrt((double)r * r - d * d);
        int inset = r - dx;
        draw_rect(x + inset, y + dy, w - 2 * inset, 1, gray);
        draw_rect(x + inset, y + h - 1 - dy, w - 2 * inset, 1, gray);
    }
}

static void draw_round_border(int x, int y, int w, int h, int r, int thick, uint8_t border_gray, uint8_t fill_gray) {
    draw_round_rect(x, y, w, h, r, border_gray);
    draw_round_rect(x + thick, y + thick, w - 2 * thick, h - 2 * thick, (r > thick ? r - thick : 0), fill_gray);
}

static void draw_circle(int cx, int cy, int r, uint8_t gray) {
    for (int dy = -r; dy <= r; dy++) {
        int dx = (int)sqrt((double)r * r - (double)dy * dy);
        if (dx > 0) draw_rect(cx - dx, cy + dy, dx * 2, 1, gray);
    }
}

static void draw_ring(int cx, int cy, int r, int thick, uint8_t gray) {
    int r_in = r - thick;
    for (int dy = -r; dy <= r; dy++) {
        int dx_out = (int)sqrt((double)r * r - (double)dy * dy);
        if (r_in > 0 && abs(dy) < r_in) {
            int dx_in = (int)sqrt((double)r_in * r_in - (double)dy * dy);
            draw_rect(cx - dx_out, cy + dy, dx_out - dx_in, 1, gray);
            draw_rect(cx + dx_in, cy + dy, dx_out - dx_in, 1, gray);
        } else if (dx_out > 0) {
            draw_rect(cx - dx_out, cy + dy, dx_out * 2, 1, gray);
        }
    }
}

static void draw_line(int x0, int y0, int x1, int y1, int thick, uint8_t gray) {
    int dx = abs(x1 - x0), dy = abs(y1 - y0);
    int steps = (dx > dy) ? dx : dy;
    if (steps == 0) { draw_rect(x0 - thick / 2, y0 - thick / 2, thick, thick, gray); return; }
    for (int i = 0; i <= steps; i++) {
        int px = x0 + (x1 - x0) * i / steps;
        int py = y0 + (y1 - y0) * i / steps;
        draw_rect(px - thick / 2, py - thick / 2, thick, thick, gray);
    }
}

static void draw_tri_right(int cx, int cy, int half_h, int w, uint8_t gray) {
    for (int dy = -half_h; dy <= half_h; dy++) {
        int span = w * (half_h - abs(dy)) / half_h;
        if (span > 0) draw_rect(cx - w / 3, cy + dy, span, 1, gray);
    }
}

static void draw_tri_left(int cx, int cy, int half_h, int w, uint8_t gray) {
    for (int dy = -half_h; dy <= half_h; dy++) {
        int span = w * (half_h - abs(dy)) / half_h;
        if (span > 0) draw_rect(cx + w / 3 - span, cy + dy, span, 1, gray);
    }
}

static void draw_heart_shape(int cx, int cy, int s, uint8_t gray) {
    int r = s / 2 + 1;
    draw_circle(cx - s / 2, cy - s / 4, r, gray);
    draw_circle(cx + s / 2, cy - s / 4, r, gray);
    for (int dy = 0; dy <= s; dy++) {
        int half_w = (s - dy) * (s + 2) / s;
        if (half_w > 0) draw_rect(cx - half_w, cy + dy, half_w * 2, 1, gray);
    }
}

static void draw_heart(int cx, int cy, int s, bool filled, uint8_t fg, uint8_t bg) {
    draw_heart_shape(cx, cy, s, fg);
    if (!filled && s > 6) draw_heart_shape(cx, cy + 1, s - 6, bg);
}

/* --- Bộ Icon Nét Mảnh --- */
static void icon_bookshelf(int cx, int cy, uint8_t c, uint8_t bg) {
    draw_round_border(cx - 44, cy - 38, 24, 76, 4, 4, c, bg);
    draw_round_border(cx - 12, cy - 38, 24, 76, 4, 4, c, bg);
    draw_line(cx + 20, cy - 36, cx + 38, cy + 36, 4, c);
    draw_line(cx + 38, cy - 40, cx + 56, cy + 32, 4, c);
    draw_line(cx + 20, cy - 36, cx + 38, cy - 40, 4, c);
    draw_line(cx + 38, cy + 36, cx + 56, cy + 32, 4, c);
}

static void icon_music_note(int cx, int cy, int scale, uint8_t c, uint8_t bg) {
    int r = (scale > 1) ? 14 : 9;
    int dx1 = (scale > 1) ? -22 : -14, dy1 = (scale > 1) ? 24 : 14;
    int dx2 = (scale > 1) ? 22 : 12,  dy2 = (scale > 1) ? 16 : 10;
    int top_y = (scale > 1) ? -34 : -20;
    draw_ring(cx + dx1, cy + dy1, r, 4, c);
    draw_circle(cx + dx1, cy + dy1, r - 4, bg);
    draw_ring(cx + dx2, cy + dy2, r, 4, c);
    draw_circle(cx + dx2, cy + dy2, r - 4, bg);
    draw_line(cx + dx1 + r - 2, cy + dy1, cx + dx1 + r - 2, cy + top_y, 4, c);
    draw_line(cx + dx2 + r - 2, cy + dy2, cx + dx2 + r - 2, cy + top_y - 8, 4, c);
    draw_line(cx + dx1 + r - 2, cy + top_y, cx + dx2 + r - 2, cy + top_y - 8, 5, c);
}

static void icon_bt(int cx, int cy, int h, uint8_t c) {
    int hh = h / 2, hw = h / 3;
    draw_line(cx, cy - hh, cx, cy + hh, 4, c);
    draw_line(cx, cy - hh, cx + hw, cy - hh / 2, 4, c);
    draw_line(cx + hw, cy - hh / 2, cx - hw + 4, cy + hh / 2, 4, c);
    draw_line(cx, cy + hh, cx + hw, cy + hh / 2, 4, c);
    draw_line(cx + hw, cy + hh / 2, cx - hw + 4, cy - hh / 2, 4, c);
}

static void icon_moon(int cx, int cy, int r, uint8_t c, uint8_t bg) {
    draw_circle(cx, cy, r, c);
    draw_circle(cx + r / 2, cy - r / 4, r - 2, bg);
}

static void icon_sliders(int cx, int cy, uint8_t c, uint8_t bg) {
    int xs[3] = {cx - 28, cx, cx + 28};
    int ys[3] = {cy - 14, cy + 16, cy - 22};
    for (int i = 0; i < 3; i++) {
        draw_line(xs[i], cy - 36, xs[i], cy + 36, 4, c);
        draw_circle(xs[i], ys[i], 10, bg);
        draw_ring(xs[i], ys[i], 10, 4, c);
    }
}

static void icon_power(int cx, int cy, int r, uint8_t c) {
    draw_ring(cx, cy + 4, r, 4, c);
    draw_rect(cx - 10, cy - r - 6, 20, 22, g_dark_mode ? 0x1E : 0xF9);
    draw_line(cx, cy - r - 6, cx, cy + 2, 5, c);
}

static void icon_sun(int cx, int cy, uint8_t c) {
    draw_ring(cx, cy, 10, 3, c);
    draw_line(cx, cy - 20, cx, cy - 15, 3, c);
    draw_line(cx, cy + 15, cx, cy + 20, 3, c);
    draw_line(cx - 20, cy, cx - 15, cy, 3, c);
    draw_line(cx + 15, cy, cx + 20, cy, 3, c);
    draw_line(cx - 14, cy - 14, cx - 10, cy - 10, 3, c);
    draw_line(cx + 10, cy + 10, cx + 14, cy + 14, 3, c);
    draw_line(cx + 14, cy - 14, cx + 10, cy - 10, 3, c);
    draw_line(cx - 10, cy + 10, cx - 14, cy + 14, 3, c);
}

static void icon_battery(int x, int y, int pct, uint8_t c, uint8_t bg) {
    draw_round_border(x, y, 42, 22, 4, 3, c, bg);
    draw_rect(x + 42, y + 6, 4, 10, c);
    int fill = 32 * pct / 100;
    if (fill > 0) draw_rect(x + 5, y + 5, fill, 12, c);
}

static void icon_speaker(int cx, int cy, uint8_t c) {
    draw_rect(cx - 18, cy - 7, 10, 14, c);
    for (int i = 0; i <= 12; i++) {
        draw_rect(cx - 8 + i, cy - 7 - i * 8 / 12, 1, 14 + i * 16 / 12, c);
    }
    draw_line(cx + 11, cy - 8, cx + 14, cy, 3, c);
    draw_line(cx + 14, cy, cx + 11, cy + 8, 3, c);
    draw_line(cx + 19, cy - 13, cx + 23, cy, 3, c);
    draw_line(cx + 23, cy, cx + 19, cy + 13, 3, c);
}

static void icon_shuffle(int cx, int cy, uint8_t c) {
    draw_line(cx - 24, cy - 12, cx - 10, cy - 12, 4, c);
    draw_line(cx - 10, cy - 12, cx + 10, cy + 12, 4, c);
    draw_line(cx + 10, cy + 12, cx + 24, cy + 12, 4, c);
    draw_line(cx - 24, cy + 12, cx - 10, cy + 12, 4, c);
    draw_line(cx - 10, cy + 12, cx + 10, cy - 12, 4, c);
    draw_line(cx + 10, cy - 12, cx + 24, cy - 12, 4, c);
    draw_line(cx + 16, cy - 19, cx + 24, cy - 12, 4, c);
    draw_line(cx + 16, cy - 5,  cx + 24, cy - 12, 4, c);
    draw_line(cx + 16, cy + 5,  cx + 24, cy + 12, 4, c);
    draw_line(cx + 16, cy + 19, cx + 24, cy + 12, 4, c);
}

static void icon_repeat(int cx, int cy, uint8_t c, uint8_t bg) {
    draw_round_border(cx - 22, cy - 14, 44, 28, 10, 4, c, bg);
    draw_line(cx + 8, cy - 21, cx + 16, cy - 14, 4, c);
    draw_line(cx + 8, cy - 7,  cx + 16, cy - 14, 4, c);
    draw_line(cx - 8, cy + 7,  cx - 16, cy + 14, 4, c);
    draw_line(cx - 8, cy + 21, cx - 16, cy + 14, 4, c);
}

static void icon_chevron(int cx, int cy, bool right, uint8_t c) {
    int dx = right ? 12 : -12;
    draw_line(cx - dx / 2, cy - 16, cx + dx / 2, cy, 4, c);
    draw_line(cx + dx / 2, cy, cx - dx / 2, cy + 16, 4, c);
}

static void icon_minus(int cx, int cy, uint8_t c) { draw_rect(cx - 13, cy - 2, 26, 4, c); }
static void icon_plus(int cx, int cy, uint8_t c) {
    draw_rect(cx - 13, cy - 2, 26, 4, c);
    draw_rect(cx - 2, cy - 13, 4, 26, c);
}

/* --- Vẽ chữ chuẩn 8-bit grayscale --- */
static int draw_text(bool serif, float pt, int top, int left, int right, uint8_t fg_gray, const char *txt) {
    FBInkConfig c = {0};
    c.no_refresh = true;
    c.is_bgless = true;
    fbink_set_fg_pen_gray(fg_gray, false, false);

    FBInkOTConfig ot = serif ? g_ot_serif : g_ot_sans;
    if ((serif && g_has_serif) || (!serif && g_has_sans)) {
        ot.size_pt = pt;
        ot.margins.top = (short)top;
        ot.margins.left = (short)left;
        ot.margins.right = (short)right;
        FBInkOTFit fit = {0};
        fbink_print_ot(g_fbfd, txt, &ot, &c, &fit);
        return top + (fit.bbox.height > 0 ? (int)fit.bbox.height : 50);
    } else {
        fbink_print(g_fbfd, txt, &c);
        return top + 50;
    }
}

static bool hit(HitBox b, int x, int y) {
    return (x >= b.left && x <= b.right && y >= b.top && y <= b.bottom);
}

/* --- Vẽ toàn bộ giao diện ZenOS v3.2 --- */
static void render_ui(bool full_flash) {
    uint8_t bg       = g_dark_mode ? 0x14 : 0xF4;
    uint8_t card_bg  = g_dark_mode ? 0x1E : 0xF9;
    uint8_t cover_bg = g_dark_mode ? 0x26 : 0xEE;
    uint8_t fg       = g_dark_mode ? 0xEE : 0x11;
    uint8_t fg_mute  = g_dark_mode ? 0x99 : 0x55;
    uint8_t border   = g_dark_mode ? 0x88 : 0x22;
    uint8_t hair     = g_dark_mode ? 0x38 : 0xDF;

    FBInkConfig cls_cfg = {0};
    cls_cfg.no_refresh = true;
    fbink_cls(g_fbfd, &cls_cfg, NULL, false);
    draw_rect(0, 0, (int)g_sw, (int)g_sh, bg);

    char time_buf[16];
    time_t now = time(NULL);
    struct tm *tm_now = localtime(&now);
    snprintf(time_buf, sizeof(time_buf), "%02d:%02d", tm_now ? tm_now->tm_hour : 0, tm_now ? tm_now->tm_min : 0);
    int batt = get_lipc_int("com.lab126.powerd", "battLevel", 80);

    /* Thanh trạng thái trên cùng */
    if (g_view != VIEW_READER) {
        draw_text(false, 9.2f, 34, 72, 80, fg, time_buf);
        if (g_audio_running && g_track_count > 0) {
            draw_round_rect(220, 26, 420, 52, 26, fg);
            draw_text(false, 7.6f, 36, 248, 620, bg, g_tracks[g_cur_track].title);
        }
        char bstr[16];
        snprintf(bstr, sizeof(bstr), "%d%%", batt);
        draw_text(false, 9.0f, 36, (int)g_sw - 220, 140, fg, bstr);
        icon_battery((int)g_sw - 120, 40, batt, fg, bg);
        draw_rect(72, 98, (int)g_sw - 144, 2, border);
    }

    if (g_view == VIEW_HOME) {
        /* Thẻ Tiếp tục đọc chia đôi (giống ảnh mẫu) */
        draw_round_border(72, 142, (int)g_sw - 144, 480, 6, 3, border, card_bg);
        draw_rect(72, 145, 400, 474, cover_bg);
        draw_rect(472, 142, 3, 480, border);

        /* Bìa sách tối giản bên trái */
        const char *btitle = (g_book_count > 0) ? g_books[g_cur_book].title : "ZenOS";
        draw_text(true, 9.0f, 174, 96, (int)g_sw - 452, fg_mute, "KINDLE EDITION");
        draw_ring(272, 366, 86, 3, border);
        draw_ring(272, 366, 54, 2, border);
        draw_line(272, 272, 272, 460, 2, border);
        draw_line(178, 366, 366, 366, 2, border);
        draw_text(true, 10.5f, 478, 96, (int)g_sw - 452, fg, btitle);
        draw_round_border(72, 570, 96, 52, 2, 2, border, card_bg);
        draw_text(false, 7.8f, 580, 92, (int)g_sw - 160, fg, "TXT");

        /* Thông tin sách bên phải */
        draw_text(false, 8.8f, 174, 512, 96, fg_mute, "Tiếp tục đọc");
        draw_text(true, 17.5f, 232, 512, 100, fg, btitle);

        int pct = (g_page_count > 0) ? ((g_cur_page + 1) * 100 / g_page_count) : 0;
        char p_pct[24], p_cnt[48];
        snprintf(p_pct, sizeof(p_pct), "%d%%", pct);
        snprintf(p_cnt, sizeof(p_cnt), "%d / %d trang", g_page_count > 0 ? g_cur_page + 1 : 0, g_page_count);
        draw_text(false, 9.0f, 506, 512, 400, fg, p_pct);
        draw_text(false, 8.8f, 506, 840, 100, fg_mute, p_cnt);

        draw_round_border(512, 566, 616, 16, 2, 2, border, hair);
        int fill_w = (g_page_count > 0) ? (612 * (g_cur_page + 1) / g_page_count) : 0;
        if (fill_w > 0) draw_rect(514, 568, fill_w, 12, fg);

        /* Lưới 6 ô vuông bo góc (2 hàng x 3 cột) */
        int cols[3] = {126, 498, 870};
        int rows[2] = {712, 1076};
        const char *lbls[6] = {"Thư viện", "Âm nhạc", "Bluetooth", "Chế độ Đêm", "Điều khiển", "Về Kindle"};
        for (int idx = 0; idx < 6; idx++) {
            int r = idx / 3, c = idx % 3;
            int bx = cols[c], by = rows[r];
            int cx = bx + 120, cy = by + 120;
            draw_round_border(bx, by, 240, 240, 36, 3, border, card_bg);
            if (idx == 0) icon_bookshelf(cx, cy, fg, card_bg);
            else if (idx == 1) icon_music_note(cx, cy, 2, fg, card_bg);
            else if (idx == 2) icon_bt(cx, cy, 78, fg);
            else if (idx == 3) icon_moon(cx, cy, 38, fg, card_bg);
            else if (idx == 4) icon_sliders(cx, cy, fg, card_bg);
            else icon_power(cx, cy, 34, fg);
            draw_text(false, 9.5f, by + 260, bx + 14, (int)g_sw - (bx + 240), fg, lbls[idx]);
        }
    }
    else if (g_view == VIEW_LIBRARY) {
        draw_text(false, 7.8f, 138, 72, 80, fg_mute, "KHO SÁCH (/BOOKS)");
        draw_text(true, 22.0f, 184, 72, 80, fg, "Thư viện sách");
        int ly = 330;
        for (int i = 0; i < g_book_count && i < 9; i++) {
            draw_rect(72, ly, (int)g_sw - 144, 2, hair);
            draw_text(true, 12.8f, ly + 32, 72, 140, fg, g_books[i].title);
            icon_chevron((int)g_sw - 96, ly + 62, true, fg_mute);
            ly += 124;
        }
        draw_rect(72, ly, (int)g_sw - 144, 2, hair);
        if (g_book_count == 0) {
            draw_text(false, 9.5f, 380, 72, 80, fg_mute,
                      "Chưa có sách. Hãy chép file .txt (UTF-8) vào thư mục books/ trên Kindle.");
        }
    }
    else if (g_view == VIEW_READER) {
        const char *bname = (g_book_count > 0) ? g_books[g_cur_book].title : "ZenOS";
        draw_text(false, 8.2f, 40, 96, 260, fg_mute, bname);
        char pinfo[32];
        snprintf(pinfo, sizeof(pinfo), "%d / %d", g_cur_page + 1, g_page_count > 0 ? g_page_count : 1);
        draw_text(false, 8.2f, 40, (int)g_sw - 220, 96, fg_mute, pinfo);
        draw_rect(96, 98, (int)g_sw - 192, 2, hair);

        if (g_book_buf && g_page_count > 0) {
            size_t start = g_page_offsets[g_cur_page];
            size_t end = (g_cur_page + 1 < g_page_count) ? g_page_offsets[g_cur_page + 1] : strlen(g_book_buf);
            size_t len = end - start;
            char chunk[1200];
            if (len >= sizeof(chunk)) len = sizeof(chunk) - 1;
            memcpy(chunk, g_book_buf + start, len);
            chunk[len] = '\0';
            draw_text(true, 13.5f, 146, 96, 96, fg, chunk);
        } else {
            draw_text(true, 13.5f, 300, 96, 96, fg_mute,
                      "Hãy chép file sách .txt (mã hóa UTF-8) vào thư mục books/ trên Kindle để đọc.");
        }

        if (g_audio_running && g_track_count > 0) {
            draw_round_rect(80, 1420, (int)g_sw - 160, 96, 26, fg);
            draw_text(false, 8.6f, 1446, 118, 340, bg, g_tracks[g_cur_track].title);
            draw_round_border(930, 1438, 76, 60, 18, 2, fg_mute, fg);
            draw_rect(957, 1457, 22, 22, bg);
            draw_round_border(1028, 1438, 86, 60, 18, 2, fg_mute, fg);
            draw_tri_right(1062, 1468, 12, 17, bg);
            draw_rect(1080, 1455, 4, 26, bg);
        }
        draw_text(false, 7.6f, 1546, 96, 700, fg_mute, "‹ Chạm trái lùi");
        draw_text(false, 7.6f, 1546, (int)g_sw - 340, 96, fg_mute, "Chạm phải tiến ›");
    }
    else if (g_view == VIEW_MUSIC) {
        if (g_playlist_open) {
            draw_text(true, 19.0f, 140, 72, 340, fg, "Nhạc trong máy");
            draw_round_border((int)g_sw - 270, 144, 198, 68, 34, 3, border, card_bg);
            draw_text(false, 8.8f, 160, (int)g_sw - 216, 80, fg, "Đóng");

            int ly = 266;
            for (int i = 0; i < g_track_count && i < 9; i++) {
                draw_rect(72, ly, (int)g_sw - 144, 2, hair);
                bool is_cur = (g_audio_running && i == g_cur_track);
                if (is_cur) draw_circle(92, ly + 62, 8, fg);
                draw_text(true, 12.2f, ly + 32, is_cur ? 120 : 72, 160, fg, g_tracks[i].title);
                draw_heart((int)g_sw - 104, ly + 62, 16, g_tracks[i].fav, fg, bg);
                ly += 124;
            }
            draw_rect(72, ly, (int)g_sw - 144, 2, hair);
            if (g_track_count == 0) {
                draw_text(false, 9.2f, 320, 72, 80, fg_mute,
                          "Thư mục /music đang trống. Hãy chép file .mp3 / .flac / .wav vào Kindle.");
            }
        } else {
            /* Giao diện Phát nhạc Wireframe theo ảnh mẫu */
            draw_text(false, 8.0f, 144, 72, 400, fg_mute, "THƯ MỤC /MUSIC");
            draw_round_border((int)g_sw - 320, 128, 248, 64, 32, 2, border, card_bg);
            draw_text(false, 8.2f, 144, (int)g_sw - 278, 80, fg, "Danh sách");

            /* Khung vuông bo góc Album */
            draw_round_border(298, 224, 640, 640, 86, 9, fg, card_bg);
            draw_ring(618, 520, 140, 4, border);
            draw_ring(618, 520, 36, 4, border);
            draw_ring(618, 520, 92, 2, fg_mute);

            char dur_str[48];
            if (g_track_count > 0 && g_track_dur_sec > 0) {
                snprintf(dur_str, sizeof(dur_str), "MP3 • %02d:%02d", g_track_dur_sec / 60, g_track_dur_sec % 60);
            } else {
                snprintf(dur_str, sizeof(dur_str), "%d BÀI HÁT", g_track_count);
            }
            draw_text(false, 7.8f, 796, 520, 360, fg_mute, dur_str);

            /* Tên bài + Trạng thái + Trái tim */
            const char *tname = (g_track_count > 0) ? g_tracks[g_cur_track].title : "Chưa có bài hát";
            draw_text(true, 15.0f, 906, 228, 320, fg, tname);
            draw_text(false, 9.0f, 974, 228, 320, fg_mute,
                      g_audio_running ? "Đang phát qua Bluetooth" : "Chạm ▶ để phát nhạc");
            bool fav = (g_track_count > 0) ? g_tracks[g_cur_track].fav : false;
            draw_heart(974, 954, 24, fav, fg, bg);

            /* Thanh tiến độ có chấm tròn */
            draw_rect(228, 1054, 780, 7, fg);
            int knob_x = 228 + (780 * g_track_pct / 100);
            draw_circle(knob_x, 1057, 15, fg);

            /* 5 Nút điều khiển: Shuffle, Prev, Play, Next, Repeat */
            int cy = 1168;
            icon_shuffle(266, cy, g_shuffle ? fg : fg_mute);

            draw_tri_left(414, cy, 18, 26, fg);
            draw_tri_left(444, cy, 18, 26, fg);

            draw_circle(618, cy, 56, fg);
            if (g_audio_running) {
                draw_rect(598, cy - 20, 12, 40, bg);
                draw_rect(626, cy - 20, 12, 40, bg);
            } else {
                draw_tri_right(624, cy, 22, 30, bg);
            }

            draw_tri_right(792, cy, 18, 26, fg);
            draw_tri_right(822, cy, 18, 26, fg);

            icon_repeat(970, cy, g_repeat ? fg : fg_mute, bg);

            /* Dải sóng âm thanh Waveform ở đáy */
            static const int wh[27] = {46,84,60,118,96,42,74,108,54,88,124,62,78,104,48,92,126,64,82,110,50,86,102,58,90,114,48};
            int wx = 228;
            for (int i = 0; i < 27; i++) {
                int h = wh[i];
                draw_round_rect(wx, 1368 - h / 2, 12, h, 6, fg);
                wx += 29;
            }
        }
    }
    else if (g_view == VIEW_BT) {
        draw_text(false, 7.8f, 138, 72, 80, fg_mute, "BLUETOOTH (BTFD)");
        draw_text(true, 21.0f, 184, 72, 80, fg, "Tai nghe không dây");

        draw_round_rect(72, 316, 524, 88, 44, fg);
        draw_text(false, 9.5f, 340, 155, 80, bg, "Bật & Kết nối lại");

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
        if (g_bt_count == 0) {
            draw_text(false, 9.2f, 548, 72, 80, fg_mute,
                      "Chưa thấy tai nghe đã lưu. Với tai nghe mới, hãy ghép đôi 1 lần ngoài Kindle gốc.");
        }
    }

    /* Thanh ngang Home Indicator dưới đáy */
    draw_round_rect(428, 1608, 380, 12, 6, fg);

    /* BẢNG KÉO TỪ TRÊN XUỐNG (QUICK CURTAIN) */
    if (g_curtain_open) {
        uint8_t c_bg = g_dark_mode ? 0x1A : 0xF4;
        uint8_t c_card = g_dark_mode ? 0x24 : 0xFF;
        draw_rect(0, 0, (int)g_sw, 1140, c_bg);
        draw_rect(0, 1140, (int)g_sw, 4, border);

        /* 4 Nút tròn trên cùng: Chế độ Đêm | Bluetooth | Kho nhạc | Thoát */
        int cx4[4] = {200, 478, 756, 1034};
        const char *q_lbls[4] = {"Chế độ Đêm", "Bluetooth", "Kho nhạc", "Thoát"};
        for (int i = 0; i < 4; i++) {
            bool on = (i == 0 && g_dark_mode) || (i == 1 && g_bt_is_conn) || (i == 2 && g_audio_running);
            uint8_t cc = on ? fg : (g_dark_mode ? 0x33 : 0xD5);
            uint8_t ic = on ? bg : fg;
            draw_circle(cx4[i], 110, 62, cc);
            if (i == 0) icon_moon(cx4[i], 110, 26, ic, cc);
            else if (i == 1) icon_bt(cx4[i], 110, 52, ic);
            else if (i == 2) icon_music_note(cx4[i], 110, 1, ic, cc);
            else {
                draw_ring(cx4[i], 114, 24, 4, ic);
                draw_rect(cx4[i] - 8, 84, 16, 16, cc);
                draw_line(cx4[i], 84, cx4[i], 110, 4, ic);
            }
            draw_text(false, 8.2f, 186, cx4[i] - 80, (int)g_sw - (cx4[i] + 95), fg, q_lbls[i]);
        }

        /* Thẻ thông báo Đang phát + Âm lượng */
        draw_round_rect(72, 252, (int)g_sw - 144, 254, 30, 0x16);
        const char *nsong = (g_track_count > 0) ? g_tracks[g_cur_track].title : "Chưa có nhạc";
        draw_text(false, 7.2f, 278, 108, 420, 0xAA,
                  g_audio_running ? "♫ ĐANG PHÁT QUA BLUETOOTH" : "♫ ĐÃ TẠM DỪNG");
        draw_text(true, 11.5f, 316, 108, 420, 0xFF, nsong);

        /* Nút ⏮ ▶/❚❚ ⏭ */
        draw_round_border(850, 280, 76, 76, 38, 2, 0x66, 0x16);
        draw_rect(874, 304, 4, 28, 0xFF);
        draw_tri_left(894, 318, 14, 18, 0xFF);

        draw_circle(990, 318, 38, 0xFF);
        if (g_audio_running) {
            draw_rect(978, 304, 8, 28, 0x16);
            draw_rect(994, 304, 8, 28, 0x16);
        } else {
            draw_tri_right(994, 318, 15, 22, 0x16);
        }

        draw_round_border(1054, 280, 76, 76, 38, 2, 0x66, 0x16);
        draw_tri_right(1086, 318, 14, 18, 0xFF);
        draw_rect(1106, 304, 4, 28, 0xFF);

        draw_rect(108, 392, (int)g_sw - 216, 2, 0x33);

        /* Thanh chỉnh Âm lượng */
        icon_speaker(128, 448, 0xFF);
        char vstr[16];
        snprintf(vstr, sizeof(vstr), "%d%%", g_volume);
        draw_text(false, 8.5f, 430, 174, 80, 0xFF, vstr);
        draw_round_border(280, 420, 72, 56, 28, 2, 0x66, 0x24);
        icon_minus(316, 448, 0xFF);
        draw_round_rect(380, 439, 640, 18, 9, 0x3A);
        draw_round_rect(380, 439, 640 * g_volume / 100, 18, 9, 0xFF);
        draw_round_border(1048, 420, 72, 56, 28, 2, 0x66, 0x24);
        icon_plus(1084, 448, 0xFF);

        /* Thanh chỉnh Độ sáng */
        draw_round_border(72, 534, (int)g_sw - 144, 190, 26, 2, hair, c_card);
        icon_sun(122, 578, fg);
        char lstr[32];
        snprintf(lstr, sizeof(lstr), "Độ sáng: %d / 24", g_brightness);
        draw_text(false, 8.8f, 558, 162, 80, fg, lstr);
        draw_round_border(108, 634, 76, 58, 29, 3, border, c_card);
        icon_minus(146, 663, fg);
        draw_round_rect(212, 653, 796, 20, 10, hair);
        if (g_brightness > 0) draw_round_rect(212, 653, 796 * g_brightness / 24, 20, 10, fg);
        draw_round_rect(1036, 634, 76, 58, 29, fg);
        icon_plus(1074, 663, bg);

        /* Thanh chỉnh Độ vàng (schedAmberLevel) */
        draw_round_border(72, 748, (int)g_sw - 144, 190, 26, 2, hair, c_card);
        icon_moon(122, 792, 16, fg, c_card);
        char wstr[36];
        snprintf(wstr, sizeof(wstr), "Độ vàng (Đèn ấm): %d / 24", g_warmth);
        draw_text(false, 8.8f, 772, 162, 80, fg, wstr);
        draw_round_border(108, 848, 76, 58, 29, 3, border, c_card);
        icon_minus(146, 877, fg);
        draw_round_rect(212, 867, 796, 20, 10, hair);
        if (g_warmth > 0) draw_round_rect(212, 867, 796 * g_warmth / 24, 20, 10, fg);
        draw_round_rect(1036, 848, 76, 58, 29, fg);
        icon_plus(1074, 877, bg);

        /* Chân bảng kéo */
        draw_rect(72, 982, (int)g_sw - 144, 2, hair);
        draw_line(92, 1068, 122, 1044, 5, fg);
        draw_line(122, 1044, 152, 1068, 5, fg);
        char fstr[64];
        snprintf(fstr, sizeof(fstr), "%s  •  Pin %d%%", time_buf, batt);
        draw_text(false, 9.0f, 1042, (int)g_sw - 390, 72, fg_mute, fstr);
    }

    FBInkConfig ref_cfg = {0};
    ref_cfg.is_flashing = full_flash;
    fbink_refresh(g_fbfd, 0, 0, g_sw, g_sh, &ref_cfg);
}

/* --- Cảm ứng: Phân biệt chính xác Chạm & Vuốt + Nút nguồn --- */
typedef struct {
    int fd;
    bool is_pwr;
    int min_x, max_x, min_y, max_y;
} TouchDev;

static TouchDev g_touch[8];
static int g_touch_n = 0;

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
                if (ioctl(td->fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) != 0 || ax.maximum <= ax.minimum) {
                    ioctl(td->fd, EVIOCGABS(ABS_X), &ax);
                }
                if (ioctl(td->fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) != 0 || ay.maximum <= ay.minimum) {
                    ioctl(td->fd, EVIOCGABS(ABS_Y), &ay);
                }
                td->min_x = ax.minimum;
                td->max_x = (ax.maximum > ax.minimum) ? ax.maximum : (int)g_sw - 1;
                td->min_y = ay.minimum;
                td->max_y = (ay.maximum > ay.minimum) ? ay.maximum : (int)g_sh - 1;
            }
        }
        free(devs);
    }
}

static bool wait_gesture(int *sx, int *sy, int *ex, int *ey) {
    if (g_touch_n == 0) { sleep(2); return false; }
    struct pollfd pfds[8];
    for (int i = 0; i < g_touch_n; i++) {
        pfds[i].fd = g_touch[i].fd;
        pfds[i].events = POLLIN;
    }
    static int cur_x = 0, cur_y = 0, down_x = 0, down_y = 0;
    static bool touching = false, has_start = false;
    bool released = false;

    while (1) {
        int pr = poll(pfds, (nfds_t)g_touch_n, 30000);
        if (pr <= 0) return false;
        for (int i = 0; i < g_touch_n; i++) {
            if (!(pfds[i].revents & POLLIN)) continue;
            struct input_event ev;
            while (read(g_touch[i].fd, &ev, sizeof(ev)) == sizeof(ev)) {
                if (g_touch[i].is_pwr) {
                    if (ev.type == EV_KEY && ev.code == KEY_POWER && ev.value == 1) {
                        *sx = *sy = *ex = *ey = -999;
                        return true;
                    }
                    continue;
                }
                if (ev.type == EV_ABS) {
                    if (ev.code == ABS_MT_POSITION_X || ev.code == ABS_X) cur_x = ev.value;
                    else if (ev.code == ABS_MT_POSITION_Y || ev.code == ABS_Y) cur_y = ev.value;
                    else if (ev.code == ABS_MT_TRACKING_ID) {
                        if (ev.value >= 0) touching = true;
                        else released = true;
                    }
                } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                    if (ev.value == 1) touching = true;
                    else if (ev.value == 0) released = true;
                } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                    if (touching && !has_start) {
                        down_x = cur_x; down_y = cur_y;
                        has_start = true;
                    }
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
    g_fbfd = fbink_open();
    if (g_fbfd < 0) return 1;
    fbink_init(g_fbfd, &init_cfg);

    FBInkState st = {0};
    fbink_get_state(&init_cfg, &st);
    if (st.screen_width > 0) g_sw = st.screen_width;
    if (st.screen_height > 0) g_sh = st.screen_height;

    if (fbink_add_ot_font_v2("/mnt/us/my_os/Lora-Regular.ttf", FNT_REGULAR, &g_ot_serif) == 0) g_has_serif = true;
    if (fbink_add_ot_font_v2("/mnt/us/my_os/Roboto-Regular.ttf", FNT_REGULAR, &g_ot_sans) == 0) g_has_sans = true;

    g_brightness = get_lipc_int("com.lab126.powerd", "flIntensity", 10);
    g_warmth = get_lipc_int("com.lab126.powerd", "schedAmberLevel", 8);

    load_books();
    int saved_b = 0, saved_p = 0;
    load_state(&saved_b, &saved_p);
    if (g_book_count > 0) {
        if (saved_b < 0 || saved_b >= g_book_count) { saved_b = 0; saved_p = 0; }
        open_book_idx(saved_b, saved_p);
    }

    load_tracks();
    refresh_bt_info();
    init_touch();

    render_ui(true);

    bool running = true;
    while (running) {
        int sx = 0, sy = 0, ex = 0, ey = 0;
        if (!wait_gesture(&sx, &sy, &ex, &ey)) { render_ui(false); continue; }
        if (sx == -999) { running = false; break; }

        int dx = ex - sx, dy = ey - sy;
        int x = ex, y = ey;
        bool flash = false;

        /* 1. Xử lý khi Bảng kéo trên đang mở */
        if (g_curtain_open) {
            if (dy < -90 || y > 1150 || hit((HitBox){60, 1000, 220, 1135}, x, y)) {
                g_curtain_open = false;
                render_ui(false);
                continue;
            }
            if (y >= 40 && y <= 230) {
                if (x < 340) { g_dark_mode = !g_dark_mode; save_state(); flash = true; }
                else if (x < 618) {
                    if (g_bt_is_conn) {
                        audio_stop();
                        system("lipc-set-prop -s com.lab126.btfd BTenable 0:1 >/dev/null 2>&1");
                        sleep(1);
                    } else {
                        system("lipc-set-prop -s com.lab126.btfd BTenable 1:1 >/dev/null 2>&1");
                        system("lipc-set-prop com.lab126.btfd ensureBTconnection 1 >/dev/null 2>&1");
                        sleep(2);
                    }
                    refresh_bt_info();
                } else if (x < 894) {
                    g_curtain_open = false;
                    g_playlist_open = false;
                    g_view = VIEW_MUSIC;
                    flash = true;
                } else {
                    running = false; break;
                }
            } else if (y >= 270 && y <= 375 && x >= 830) {
                if (x < 940) audio_play_idx((g_cur_track - 1 + g_track_count) % (g_track_count > 0 ? g_track_count : 1));
                else if (x < 1040) { if (g_audio_running) audio_stop(); else audio_play_idx(g_cur_track); }
                else audio_play_idx((g_cur_track + 1) % (g_track_count > 0 ? g_track_count : 1));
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
            render_ui(flash);
            continue;
        }

        /* 2. Cử chỉ vuốt từ mép trên xuống -> Mở Bảng điều khiển */
        if ((sy < 150 && dy > 80) || (g_view != VIEW_READER && sy < 100 && abs(dy) < 40)) {
            refresh_bt_info();
            g_curtain_open = true;
            render_ui(false);
            continue;
        }

        /* 3. Cử chỉ vuốt từ thanh ngang dưới đáy lên (hoặc chạm thanh ngang) -> Về Trang chủ */
        if ((sy > 1470 && dy < -70) || (sy >= 1575 && abs(dy) < 40 && x >= 360 && x <= 876)) {
            if (g_view != VIEW_HOME) {
                g_playlist_open = false;
                g_view = VIEW_HOME;
                render_ui(true);
            }
            continue;
        }

        /* 4. Xử lý chạm trên từng màn hình */
        if (g_view == VIEW_HOME) {
            if (y >= 142 && y <= 622) {
                g_view = VIEW_READER;
                flash = true;
            } else if (y >= 700 && y <= 1380) {
                int r = (y < 1040) ? 0 : 1;
                int c = (x < 420) ? 0 : (x < 810 ? 1 : 2);
                int tile = r * 3 + c;
                if (tile == 0) { g_view = VIEW_LIBRARY; flash = true; }
                else if (tile == 1) { g_playlist_open = false; g_view = VIEW_MUSIC; flash = true; }
                else if (tile == 2) { refresh_bt_info(); g_view = VIEW_BT; flash = true; }
                else if (tile == 3) { g_dark_mode = !g_dark_mode; save_state(); flash = true; }
                else if (tile == 4) { refresh_bt_info(); g_curtain_open = true; }
                else { running = false; break; }
            }
        }
        else if (g_view == VIEW_LIBRARY) {
            if (y >= 330 && y <= 1450) {
                int idx = (y - 330) / 124;
                if (idx >= 0 && idx < g_book_count && idx < 9) {
                    open_book_idx(idx, 0);
                    save_state();
                    g_view = VIEW_READER;
                    flash = true;
                }
            }
        }
        else if (g_view == VIEW_READER) {
            if (g_audio_running && y >= 1415 && y <= 1525) {
                if (x >= 1020 && g_track_count > 0) audio_play_idx((g_cur_track + 1) % g_track_count);
                else if (x >= 910) audio_stop();
            } else if (y < 100) {
                refresh_bt_info();
                g_curtain_open = true;
            } else if (abs(dx) > 100) {
                if (dx > 0) { if (g_cur_page > 0) g_cur_page--; }
                else { if (g_cur_page + 1 < g_page_count) g_cur_page++; }
                save_state();
            } else {
                if (x < (int)g_sw / 2) { if (g_cur_page > 0) g_cur_page--; }
                else { if (g_cur_page + 1 < g_page_count) g_cur_page++; }
                save_state();
            }
        }
        else if (g_view == VIEW_MUSIC) {
            if (g_playlist_open) {
                if (y >= 130 && y <= 220 && x >= (int)g_sw - 300) {
                    g_playlist_open = false;
                } else if (y >= 266 && y <= 1400) {
                    int idx = (y - 266) / 124;
                    if (idx >= 0 && idx < g_track_count && idx < 9) {
                        if (x >= (int)g_sw - 170) {
                            g_tracks[idx].fav = !g_tracks[idx].fav;
                            save_favs();
                        } else {
                            audio_play_idx(idx);
                            g_playlist_open = false;
                        }
                    }
                }
            } else {
                if (y >= 120 && y <= 200 && x >= (int)g_sw - 340) {
                    g_playlist_open = true;
                } else if (y >= 224 && y <= 864 && x >= 298 && x <= 938) {
                    g_playlist_open = true;
                } else if (y >= 900 && y <= 1010 && x >= 910 && g_track_count > 0) {
                    g_tracks[g_cur_track].fav = !g_tracks[g_cur_track].fav;
                    save_favs();
                } else if (y >= 1030 && y <= 1090 && x >= 220 && x <= 1015 && g_audio_running) {
                    g_seek_req_pct = (x - 228) * 100 / 780;
                    if (g_seek_req_pct < 0) g_seek_req_pct = 0;
                    if (g_seek_req_pct > 99) g_seek_req_pct = 99;
                    g_track_pct = g_seek_req_pct;
                } else if (y >= 1105 && y <= 1235) {
                    if (x < 350) g_shuffle = !g_shuffle;
                    else if (x < 520 && g_track_count > 0) audio_play_idx((g_cur_track - 1 + g_track_count) % g_track_count);
                    else if (x < 710) { if (g_audio_running) audio_stop(); else audio_play_idx(g_cur_track); }
                    else if (x < 890 && g_track_count > 0) audio_play_idx((g_cur_track + 1) % g_track_count);
                    else g_repeat = !g_repeat;
                }
            }
        }
        else if (g_view == VIEW_BT) {
            if (y >= 310 && y <= 415) {
                if (x < 618) {
                    system("lipc-set-prop -s com.lab126.btfd BTenable 1:1 >/dev/null 2>&1");
                    system("lipc-set-prop com.lab126.btfd ensureBTconnection 1 >/dev/null 2>&1");
                    sleep(2); refresh_bt_info();
                } else {
                    audio_stop();
                    system("lipc-set-prop -s com.lab126.btfd BTenable 0:1 >/dev/null 2>&1");
                    sleep(1); refresh_bt_info();
                }
            } else if (y >= 524 && y <= 1350) {
                int idx = (y - 524) / 136;
                if (idx >= 0 && idx < g_bt_count) {
                    char cmd[128];
                    system("lipc-set-prop -s com.lab126.btfd BTenable 1:1 >/dev/null 2>&1");
                    snprintf(cmd, sizeof(cmd), "lipc-set-prop com.lab126.btfd Connect %s >/dev/null 2>&1", g_bt_devs[idx].mac);
                    system(cmd);
                    sleep(3); refresh_bt_info();
                }
            }
        }

        render_ui(flash);
    }

    save_state();
    audio_stop();
    if (g_has_serif) fbink_free_ot_fonts_v2(&g_ot_serif);
    if (g_has_sans) fbink_free_ot_fonts_v2(&g_ot_sans);
    free(g_book_buf);
    fbink_close(g_fbfd);
    return 0;
}
