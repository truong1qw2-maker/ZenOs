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

#define MA_NO_DEVICE_IO
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

#define MAX_BOOKS 32
#define MAX_TRACKS 64
#define MAX_BT_DEVS 16
#define MAX_PAGES 512

typedef enum {
    VIEW_HOME = 0,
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
    char source[512];
    bool is_online;
} TrackItem;

typedef struct {
    char name[128];
    char mac[32];
} BTDev;

typedef struct {
    int left, top, right, bottom;
} HitBox;

/* --- Trạng thái toàn cục --- */
static int g_fbfd = -1;
static uint32_t g_sw = 1236, g_sh = 1648;
static FBInkOTConfig g_ot_serif = {0};
static FBInkOTConfig g_ot_sans = {0};
static bool g_has_serif = false, g_has_sans = false;

static ViewMode g_view = VIEW_HOME;
static int g_brightness = 12; /* 0..24 trên PW5 */

static BookItem g_books[MAX_BOOKS];
static int g_book_count = 0, g_cur_book = 0;
static char *g_book_buf = NULL;
static size_t g_page_offsets[MAX_PAGES];
static int g_page_count = 0, g_cur_page = 0;

static TrackItem g_tracks[MAX_TRACKS];
static int g_track_count = 0, g_cur_track = 0;
static int g_music_tab_online = 1; /* 1: Trực tuyến, 0: Trong máy */

static BTDev g_bt_devs[MAX_BT_DEVS];
static int g_bt_count = 0;
static char g_bt_connected[128] = "Chưa nối tai nghe";

/* --- Audio thread --- */
static pthread_t g_audio_tid;
static volatile bool g_audio_running = false;
static volatile bool g_audio_stop_req = false;
static volatile int g_volume = 75; /* 0..100 */
static pid_t g_curl_pid = -1, g_gst_pid = -1;

/* --- Tiện ích hệ thống & LIPC --- */
static void run_cmd_str(const char *cmd, char *out, size_t out_sz) {
    if (out && out_sz > 0) out[0] = '\0';
    FILE *fp = popen(cmd, "r");
    if (!fp) return;
    if (out && out_sz > 0) {
        if (fgets(out, (int)out_sz, fp)) {
            out[strcspn(out, "\r\n")] = '\0';
        }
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

static FILE *popen_with_pid(const char *cmd, const char *mode, pid_t *out_pid) {
    int pfd[2];
    if (pipe(pfd) != 0) return NULL;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return NULL;
    }
    if (pid == 0) {
        if (mode[0] == 'r') {
            dup2(pfd[1], STDOUT_FILENO);
        } else {
            dup2(pfd[0], STDIN_FILENO);
        }
        close(pfd[0]);
        close(pfd[1]);
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            if (mode[0] == 'r') dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    *out_pid = pid;
    if (mode[0] == 'r') {
        close(pfd[1]);
        return fdopen(pfd[0], "r");
    } else {
        close(pfd[0]);
        return fdopen(pfd[1], "w");
    }
}

/* --- Audio worker (miniaudio -> gst-launch mixersink) --- */
static ma_result stream_on_read(ma_decoder *pDec, void *pOut, size_t bytesToRead, size_t *pBytesRead) {
    FILE *fp = (FILE *)pDec->pUserData;
    if (!fp || g_audio_stop_req) return MA_ERROR;
    size_t n = fread(pOut, 1, bytesToRead, fp);
    if (pBytesRead) *pBytesRead = n;
    return (n == 0) ? MA_AT_END : MA_SUCCESS;
}

static ma_result stream_on_seek(ma_decoder *pDec, ma_int64 offset, ma_seek_origin origin) {
    (void)pDec; (void)offset; (void)origin;
    return MA_NOT_IMPLEMENTED;
}

static void *audio_worker(void *arg) {
    TrackItem tr = *(TrackItem *)arg;
    free(arg);

    const char *gst_cmd = (access("/usr/bin/gst-launch-1.0", X_OK) == 0)
        ? "gst-launch-1.0 -q fdsrc ! audio/x-raw,format=S16LE,layout=interleaved,rate=44100,channels=2 ! mixersink"
        : "gst-launch-0.10 -q fdsrc ! audio/x-raw-int,endianness=1234,signed=true,width=16,depth=16,rate=44100,channels=2 ! mixersink";

    FILE *curl_fp = NULL;
    ma_decoder decoder;
    bool dec_ok = false;

    if (tr.is_online) {
        system("lipc-set-prop com.lab126.wifid enable 1 >/dev/null 2>&1");
        set_lipc_int("com.lab126.powerd", "preventScreenSaver", 1);

        char curl_cmd[640];
        const char *curl_bin = (access("/var/tmp/curl", X_OK) == 0) ? "/var/tmp/curl" : "curl";
        snprintf(curl_cmd, sizeof(curl_cmd), "%s -sLk --connect-timeout 10 \"%s\"", curl_bin, tr.source);
        curl_fp = popen_with_pid(curl_cmd, "r", &g_curl_pid);
        if (curl_fp) {
            ma_decoder_config cfg = ma_decoder_config_init(ma_format_s16, 2, 44100);
            cfg.encodingFormat = ma_encoding_format_mp3;
            if (ma_decoder_init(stream_on_read, stream_on_seek, curl_fp, &cfg, &decoder) == MA_SUCCESS) {
                dec_ok = true;
            }
        }
    } else {
        ma_decoder_config cfg = ma_decoder_config_init(ma_format_s16, 2, 44100);
        if (ma_decoder_init_file(tr.source, &cfg, &decoder) == MA_SUCCESS) {
            dec_ok = true;
        }
    }

    FILE *gst_fp = NULL;
    if (dec_ok && !g_audio_stop_req) {
        gst_fp = popen_with_pid(gst_cmd, "w", &g_gst_pid);
    }

    if (dec_ok && gst_fp) {
        int16_t pcm[2048 * 2];
        while (!g_audio_stop_req) {
            ma_uint64 frames_read = 0;
            ma_result res = ma_decoder_read_pcm_frames(&decoder, pcm, 2048, &frames_read);
            if (frames_read == 0 || (res != MA_SUCCESS && res != MA_AT_END)) break;

            int vol = g_volume;
            if (vol < 100) {
                size_t samples = (size_t)frames_read * 2;
                for (size_t i = 0; i < samples; i++) {
                    pcm[i] = (int16_t)(((int32_t)pcm[i] * vol) / 100);
                }
            }
            if (fwrite(pcm, sizeof(int16_t) * 2, (size_t)frames_read, gst_fp) == 0) break;
            fflush(gst_fp);
            if (res == MA_AT_END) break;
        }
    }

    if (gst_fp) fclose(gst_fp);
    if (g_gst_pid > 0) { kill(g_gst_pid, SIGTERM); waitpid(g_gst_pid, NULL, 0); g_gst_pid = -1; }
    if (dec_ok) ma_decoder_uninit(&decoder);
    if (curl_fp) fclose(curl_fp);
    if (g_curl_pid > 0) { kill(g_curl_pid, SIGTERM); waitpid(g_curl_pid, NULL, 0); g_curl_pid = -1; }

    if (tr.is_online) set_lipc_int("com.lab126.powerd", "preventScreenSaver", 0);
    g_audio_running = false;
    return NULL;
}

static void audio_stop(void) {
    if (!g_audio_running) return;
    g_audio_stop_req = true;
    if (g_curl_pid > 0) kill(g_curl_pid, SIGTERM);
    if (g_gst_pid > 0) kill(g_gst_pid, SIGTERM);
    pthread_join(g_audio_tid, NULL);
    g_audio_stop_req = false;
    g_audio_running = false;
}

static void audio_play_idx(int idx) {
    if (idx < 0 || idx >= g_track_count) return;
    audio_stop();
    g_cur_track = idx;
    TrackItem *copy = malloc(sizeof(TrackItem));
    *copy = g_tracks[idx];
    g_audio_stop_req = false;
    g_audio_running = true;
    pthread_create(&g_audio_tid, NULL, audio_worker, copy);
}

/* --- Quét Sách, Nhạc, Radio & Bluetooth --- */
static void load_books(void) {
    g_book_count = 0;
    const char *dirs[] = {"/mnt/us/books", "/mnt/us/documents"};
    for (int d = 0; d < 2 && g_book_count < MAX_BOOKS; d++) {
        DIR *dp = opendir(dirs[d]);
        if (!dp) continue;
        struct dirent *ep;
        while ((ep = readdir(dp)) && g_book_count < MAX_BOOKS) {
            size_t len = strlen(ep->d_name);
            if (len > 4 && strcasecmp(ep->d_name + len - 4, ".txt") == 0) {
                BookItem *b = &g_books[g_book_count++];
                snprintf(b->title, sizeof(b->title), "%.*s", (int)(len - 4), ep->d_name);
                for (char *p = b->title; *p; p++) if (*p == '_') *p = ' ';
                snprintf(b->path, sizeof(b->path), "%s/%s", dirs[d], ep->d_name);
            }
        }
        closedir(dp);
    }
}

static void load_tracks(void) {
    g_track_count = 0;
    /* 1. Đọc danh sách Radio trực tuyến từ /mnt/us/my_os/radio.txt */
    FILE *fp = fopen("/mnt/us/my_os/radio.txt", "r");
    if (fp) {
        char line[640];
        while (fgets(line, sizeof(line), fp) && g_track_count < MAX_TRACKS) {
            line[strcspn(line, "\r\n")] = '\0';
            if (line[0] == '#' || !line[0]) continue;
            char *sep = strchr(line, '|');
            if (sep) {
                *sep = '\0';
                TrackItem *t = &g_tracks[g_track_count++];
                snprintf(t->title, sizeof(t->title), "%s", line);
                snprintf(t->source, sizeof(t->source), "%s", sep + 1);
                t->is_online = true;
            }
        }
        fclose(fp);
    }
    if (g_track_count == 0) {
        TrackItem defaults[] = {
            {"SomaFM Groove Salad (Chill)", "http://ice1.somafm.com/groovesalad-128-mp3", true},
            {"SomaFM Drone Zone (Tập trung)", "http://ice1.somafm.com/dronezone-128-mp3", true},
            {"Nightwave Plaza (Lo-Fi)", "https://radio.plaza.one/mp3", true},
            {"Radio Paradise (Nhạc nhẹ)", "https://stream.radioparadise.com/mp3-192", true}
        };
        for (int i = 0; i < 4; i++) g_tracks[g_track_count++] = defaults[i];
    }

    /* 2. Quét nhạc offline trong /mnt/us/music */
    DIR *dp = opendir("/mnt/us/music");
    if (dp) {
        struct dirent *ep;
        while ((ep = readdir(dp)) && g_track_count < MAX_TRACKS) {
            size_t len = strlen(ep->d_name);
            if (len > 4 && (strcasecmp(ep->d_name + len - 4, ".mp3") == 0 ||
                            strcasecmp(ep->d_name + len - 4, ".wav") == 0 ||
                            strcasecmp(ep->d_name + len - 5, ".flac") == 0)) {
                TrackItem *t = &g_tracks[g_track_count++];
                snprintf(t->title, sizeof(t->title), "%s", ep->d_name);
                snprintf(t->source, sizeof(t->source), "/mnt/us/music/%s", ep->d_name);
                t->is_online = false;
            }
        }
        closedir(dp);
    }
}

static void refresh_bt_info(void) {
    g_bt_count = 0;
    char buf[256];
    run_cmd_str("lipc-get-prop com.lab126.btfd BTconnectedDevName 2>/dev/null", buf, sizeof(buf));
    if (buf[0] && strcmp(buf, "none") != 0) {
        snprintf(g_bt_connected, sizeof(g_bt_connected), "🎧 %s", buf);
    } else {
        snprintf(g_bt_connected, sizeof(g_bt_connected), "BT: Chưa nối tai nghe");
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
                eq++;
                while (*eq == ' ') eq++;
                BTDev *d = &g_bt_devs[g_bt_count++];
                snprintf(d->mac, sizeof(d->mac), "%s", cur_mac);
                snprintf(d->name, sizeof(d->name), "%s", *eq ? eq : cur_mac);
                cur_mac[0] = '\0';
            }
        }
    }
    fclose(fp);
}

/* --- Phân trang sách UTF-8 --- */
static void open_book_idx(int idx) {
    if (idx < 0 || idx >= g_book_count) return;
    g_cur_book = idx;
    free(g_book_buf);
    g_book_buf = NULL;
    g_page_count = 0;
    g_cur_page = 0;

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

    /* Chia trang an toàn không cắt giữa ký tự UTF-8 (~850 byte / trang) */
    size_t pos = 0;
    while (pos < n && g_page_count < MAX_PAGES) {
        g_page_offsets[g_page_count++] = pos;
        size_t next = pos + 850;
        if (next >= n) { pos = n; break; }
        while (next > pos && ((unsigned char)g_book_buf[next] & 0xC0) == 0x80) next--;
        size_t back = next;
        while (back > pos + 500 && g_book_buf[back] != ' ' && g_book_buf[back] != '\n') back--;
        pos = (back > pos + 500) ? (back + 1) : next;
    }
}

/* --- Hàm vẽ đồ họa tối giản --- */
static void draw_rect(int x, int y, int w, int h, uint8_t gray) {
    if (x < 0) x = 0;
    if (y < 0) y = 0;
    if (x + w > (int)g_sw) w = (int)g_sw - x;
    if (y + h > (int)g_sh) h = (int)g_sh - y;
    if (w <= 0 || h <= 0) return;
    FBInkConfig c = {0};
    c.no_refresh = true;
    FBInkRect r = { .left = (uint16_t)x, .top = (uint16_t)y, .width = (uint16_t)w, .height = (uint16_t)h };
    fbink_fill_rect_rgba(g_fbfd, &c, &r, false, gray, gray, gray, 0xFF);
}

static int draw_text(bool serif, float pt, int top, int left, int right, uint8_t fg, const char *txt) {
    FBInkConfig c = {0};
    c.no_refresh = true;
    c.is_bgless = true;
    c.fg_color = fg;

    FBInkOTConfig ot = serif ? g_ot_serif : g_ot_sans;
    if ((serif && g_has_serif) || (!serif && g_has_sans)) {
        ot.size_pt = pt;
        ot.margins.top = (short)top;
        ot.margins.left = (short)left;
        ot.margins.right = (short)right;
        return fbink_print_ot(g_fbfd, txt, &ot, &c, NULL);
    } else {
        c.is_centered = false;
        fbink_print(g_fbfd, txt, &c);
        return top + 40;
    }
}

static bool hit(HitBox b, int x, int y) {
    return (x >= b.left && x <= b.right && y >= b.top && y <= b.bottom);
}

/* --- Vẽ từng màn hình --- */
static void render_ui(bool full_flash) {
    FBInkConfig cls_cfg = {0};
    cls_cfg.no_refresh = true;
    fbink_cls(g_fbfd, &cls_cfg, NULL, false);

    char time_buf[16];
    time_t now = time(NULL);
    struct tm *tm_now = localtime(&now);
    snprintf(time_buf, sizeof(time_buf), "%02d:%02d", tm_now ? tm_now->tm_hour : 0, tm_now ? tm_now->tm_min : 0);
    int batt = get_lipc_int("com.lab126.powerd", "battLevel", 80);

    if (g_view != VIEW_READER) {
        char st_right[192];
        snprintf(st_right, sizeof(st_right), "%s   •   Đèn %d/24   •   Pin %d%%", g_bt_connected, g_brightness, batt);
        draw_text(false, 8.5f, 44, 80, 80, FG_GRAY5, time_buf);
        draw_text(false, 8.5f, 44, 340, 80, FG_GRAY3, st_right);
        draw_rect(80, 108, (int)g_sw - 160, 2, 0xD2);
    }

    if (g_view == VIEW_HOME) {
        draw_text(false, 7.5f, 150, 80, 80, FG_GRAY6, "ĐANG ĐỌC DỞ");
        const char *hero_title = (g_book_count > 0) ? g_books[g_cur_book].title : "Chưa có sách (.txt)";
        int y = draw_text(true, 26.0f, 200, 80, 80, FG_BLACK, hero_title);
        if (y <= 200) y = 380;

        char page_meta[96];
        snprintf(page_meta, sizeof(page_meta), "Trang %d / %d  •  Chạm nút bên dưới để đọc",
                 g_page_count > 0 ? g_cur_page + 1 : 0, g_page_count);
        draw_text(false, 8.5f, y + 12, 80, 80, FG_GRAY5, page_meta);

        /* Thanh tiến độ siêu mảnh */
        int bar_y = y + 72;
        draw_rect(80, bar_y, (int)g_sw - 160, 6, 0xD4);
        int fill_w = (g_page_count > 0) ? (((int)g_sw - 160) * (g_cur_page + 1) / g_page_count) : 0;
        if (fill_w > 0) draw_rect(80, bar_y, fill_w, 6, 0x11);

        /* Nút Tiếp tục đọc */
        int btn_y = bar_y + 44;
        draw_rect(80, btn_y, 440, 96, 0x16);
        draw_text(false, 10.5f, btn_y + 24, 125, 80, FG_WHITE, "Tiếp tục đọc  →");

        /* Danh sách sách gần đây */
        int list_y = btn_y + 160;
        draw_text(false, 7.5f, list_y, 80, 80, FG_GRAY6, "THƯ VIỆN SÁCH (.TXT)");
        list_y += 56;
        for (int i = 0; i < g_book_count && i < 4; i++) {
            draw_rect(80, list_y, (int)g_sw - 160, 2, 0xD8);
            draw_text(true, 12.5f, list_y + 24, 80, 120, FG_BLACK, g_books[i].title);
            list_y += 116;
        }
        draw_rect(80, list_y, (int)g_sw - 160, 2, 0xD8);

        /* Thanh chỉnh đèn gọn ở trên dock */
        draw_rect(80, 1340, (int)g_sw - 160, 92, 0xE6);
        char ltxt[64];
        snprintf(ltxt, sizeof(ltxt), "Đèn nền: %d / 24", g_brightness);
        draw_text(false, 9.0f, 1364, 120, 80, FG_BLACK, ltxt);
        draw_rect(760, 1354, 130, 64, 0x16);
        draw_text(false, 11.0f, 1360, 812, 80, FG_WHITE, "−");
        draw_rect(930, 1354, 130, 64, 0x16);
        draw_text(false, 11.0f, 1360, 982, 80, FG_WHITE, "+");
    }
    else if (g_view == VIEW_READER) {
        const char *bname = (g_book_count > 0) ? g_books[g_cur_book].title : "ZenOS";
        draw_text(false, 8.0f, 44, 96, 260, FG_GRAY6, bname);
        char pinfo[32];
        snprintf(pinfo, sizeof(pinfo), "%d / %d", g_cur_page + 1, g_page_count > 0 ? g_page_count : 1);
        draw_text(false, 8.0f, 44, (int)g_sw - 220, 96, FG_GRAY6, pinfo);
        draw_rect(96, 102, (int)g_sw - 192, 2, 0xDE);

        if (g_book_buf && g_page_count > 0) {
            size_t start = g_page_offsets[g_cur_page];
            size_t end = (g_cur_page + 1 < g_page_count) ? g_page_offsets[g_cur_page + 1] : strlen(g_book_buf);
            size_t len = end - start;
            char chunk[1200];
            if (len >= sizeof(chunk)) len = sizeof(chunk) - 1;
            memcpy(chunk, g_book_buf + start, len);
            chunk[len] = '\0';
            draw_text(true, 13.5f, 150, 96, 96, FG_BLACK, chunk);
        } else {
            draw_text(true, 13.5f, 300, 96, 96, FG_GRAY4,
                      "Hãy chép file sách .txt (mã hóa UTF-8) vào thư mục books/ trên Kindle để đọc tại đây.");
        }

        /* Mini-Player khi đang phát nhạc */
        if (g_audio_running) {
            draw_rect(80, 1360, (int)g_sw - 160, 100, 0x16);
            char mtxt[160];
            snprintf(mtxt, sizeof(mtxt), "♫  %s", g_tracks[g_cur_track].title);
            draw_text(false, 8.8f, 1388, 115, 380, FG_WHITE, mtxt);
            draw_text(false, 9.5f, 1385, 890, 80, FG_WHITE, "[ Dừng ]   [ ⏭ ]");
        }

        draw_rect(80, 1490, (int)g_sw - 160, 2, 0xD2);
        draw_text(false, 9.5f, 1525, 80, 80, FG_BLACK, "← Trang chủ");
        draw_text(false, 9.5f, 1525, 500, 80, FG_BLACK, "♫ Âm nhạc");
        draw_text(false, 9.5f, 1525, 920, 80, FG_GRAY5, "◀  Lật  ▶");
    }
    else if (g_view == VIEW_MUSIC) {
        draw_text(false, 7.5f, 146, 80, 80, FG_GRAY6, "TRÌNH PHÁT NHẠC NỀN (BLUETOOTH)");
        const char *tname = (g_track_count > 0) ? g_tracks[g_cur_track].title : "Không có bài hát";
        int y = draw_text(true, 21.0f, 196, 80, 80, FG_BLACK, tname);
        if (y <= 196) y = 340;
        draw_text(false, 8.8f, y + 10, 80, 80, FG_GRAY5,
                  g_audio_running ? "● Đang phát ra tai nghe Bluetooth" : "○ Đã tạm dừng");

        /* Nút điều khiển phát nhạc */
        int cy = 430;
        draw_rect(80, cy, 220, 96, 0xE2);
        draw_text(false, 10.5f, cy + 24, 155, 80, FG_BLACK, "⏮");
        draw_rect(340, cy, 340, 96, 0x16);
        draw_text(false, 10.5f, cy + 24, 415, 80, FG_WHITE, g_audio_running ? "❚❚ Dừng" : "▶ Phát");
        draw_rect(720, cy, 220, 96, 0xE2);
        draw_text(false, 10.5f, cy + 24, 795, 80, FG_BLACK, "⏭");

        /* Âm lượng */
        char vtxt[48];
        snprintf(vtxt, sizeof(vtxt), "Âm lượng: %d%%", g_volume);
        draw_text(false, 9.0f, 575, 80, 80, FG_BLACK, vtxt);
        draw_rect(640, 558, 160, 70, 0x16);
        draw_text(false, 11.0f, 566, 706, 80, FG_WHITE, "−");
        draw_rect(840, 558, 160, 70, 0x16);
        draw_text(false, 11.0f, 566, 906, 80, FG_WHITE, "+");

        /* Tab Trực tuyến / Trong máy */
        draw_rect(80, 668, 460, 72, g_music_tab_online ? 0x16 : 0xE2);
        draw_text(false, 9.0f, 684, 175, 80, g_music_tab_online ? FG_WHITE : FG_BLACK, "Trực tuyến (Radio)");
        draw_rect(570, 668, 460, 72, !g_music_tab_online ? 0x16 : 0xE2);
        draw_text(false, 9.0f, 684, 680, 80, !g_music_tab_online ? FG_WHITE : FG_BLACK, "Trong máy (/music)");

        int ly = 780, shown = 0;
        for (int i = 0; i < g_track_count && shown < 5; i++) {
            if (g_tracks[i].is_online != (bool)g_music_tab_online) continue;
            draw_rect(80, ly, (int)g_sw - 160, 2, 0xD8);
            draw_text(true, 11.5f, ly + 22, 80, 120,
                      (i == g_cur_track && g_audio_running) ? FG_BLACK : FG_GRAY3, g_tracks[i].title);
            ly += 110;
            shown++;
        }
        if (shown == 0) {
            draw_text(false, 9.5f, 820, 80, 80, FG_GRAY5,
                      "Chưa có bài hát nào. Hãy chép file .mp3 vào thư mục music/ trên Kindle.");
        }
    }
    else if (g_view == VIEW_BT) {
        draw_text(false, 7.5f, 146, 80, 80, FG_GRAY6, "QUẢN LÝ BLUETOOTH (BTFD)");
        draw_text(true, 20.0f, 196, 80, 80, FG_BLACK, "Tai nghe không dây");

        draw_rect(80, 320, 480, 88, 0x16);
        draw_text(false, 9.5f, 342, 130, 80, FG_WHITE, "Bật & Quét Bluetooth");
        draw_rect(600, 320, 420, 88, 0xE2);
        draw_text(false, 9.5f, 342, 665, 80, FG_BLACK, "Tắt Bluetooth");

        draw_text(false, 8.0f, 460, 80, 80, FG_GRAY6, "THIẾT BỊ ĐÃ LƯU (CHẠM ĐỂ KẾT NỐI)");
        int by = 520;
        for (int i = 0; i < g_bt_count && i < 6; i++) {
            draw_rect(80, by, (int)g_sw - 160, 2, 0xD8);
            draw_text(true, 12.0f, by + 20, 80, 200, FG_BLACK, g_bt_devs[i].name);
            draw_text(false, 7.5f, by + 84, 80, 200, FG_GRAY6, g_bt_devs[i].mac);
            by += 136;
        }
        if (g_bt_count == 0) {
            draw_text(false, 9.0f, 540, 80, 80, FG_GRAY5,
                      "Chưa thấy tai nghe đã ghép đôi. Nếu là tai nghe mới, hãy ghép đôi 1 lần trước.");
        }
    }

    /* Thanh điều hướng dưới đáy (trừ màn hình đọc sách) */
    if (g_view != VIEW_READER) {
        draw_rect(80, 1490, (int)g_sw - 160, 2, 0xD2);
        const char *tabs[4] = {"Trang chủ", "Âm nhạc", "Bluetooth", "Về Amazon"};
        int xs[4] = {80, 360, 640, 930};
        for (int i = 0; i < 4; i++) {
            bool active = (i == 0 && g_view == VIEW_HOME) ||
                          (i == 1 && g_view == VIEW_MUSIC) ||
                          (i == 2 && g_view == VIEW_BT);
            if (active) draw_rect(xs[i], 1516, 230, 84, 0x16);
            draw_text(false, 9.0f, 1538, xs[i] + 28, 40, active ? FG_WHITE : FG_BLACK, tabs[i]);
        }
    }

    FBInkConfig ref_cfg = {0};
    ref_cfg.is_flashing = full_flash;
    fbink_refresh(g_fbfd, 0, 0, g_sw, g_sh, &ref_cfg);
}

/* --- Xử lý chạm màn hình (Touchscreen) --- */
typedef struct {
    int fd;
    int min_x, max_x, min_y, max_y;
} TouchDev;

static TouchDev g_touch[4];
static int g_touch_n = 0;

static void init_touch(void) {
    size_t cnt = 0;
    FBInkInputDevice *devs = fbink_input_scan(INPUT_TOUCHSCREEN, 0, 0, &cnt);
    if (devs) {
        for (size_t i = 0; i < cnt && g_touch_n < 4; i++) {
            if (!devs[i].matched || devs[i].fd < 0) continue;
            TouchDev *td = &g_touch[g_touch_n++];
            td->fd = devs[i].fd;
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
        free(devs);
    }
}

static bool wait_tap(int *out_x, int *out_y) {
    if (g_touch_n == 0) { sleep(1); return false; }
    struct pollfd pfds[4];
    for (int i = 0; i < g_touch_n; i++) {
        pfds[i].fd = g_touch[i].fd;
        pfds[i].events = POLLIN;
    }
    int cur_x = 0, cur_y = 0;
    bool released = false;
    while (1) {
        int pr = poll(pfds, (nfds_t)g_touch_n, 15000);
        if (pr <= 0) return false;
        for (int i = 0; i < g_touch_n; i++) {
            if (!(pfds[i].revents & POLLIN)) continue;
            struct input_event ev;
            while (read(g_touch[i].fd, &ev, sizeof(ev)) == sizeof(ev)) {
                if (ev.type == EV_ABS) {
                    if (ev.code == ABS_MT_POSITION_X || ev.code == ABS_X) cur_x = ev.value;
                    else if (ev.code == ABS_MT_POSITION_Y || ev.code == ABS_Y) cur_y = ev.value;
                    else if (ev.code == ABS_MT_TRACKING_ID && ev.value == -1) released = true;
                } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH && ev.value == 0) {
                    released = true;
                } else if (ev.type == EV_SYN && ev.code == SYN_REPORT && released) {
                    TouchDev *td = &g_touch[i];
                    *out_x = (cur_x - td->min_x) * (int)g_sw / (td->max_x - td->min_x + 1);
                    *out_y = (cur_y - td->min_y) * (int)g_sh / (td->max_y - td->min_y + 1);
                    return true;
                }
            }
        }
    }
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);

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

    g_brightness = get_lipc_int("com.lab126.powerd", "flIntensity", 12);
    load_books();
    if (g_book_count > 0) open_book_idx(0);
    load_tracks();
    refresh_bt_info();
    init_touch();

    render_ui(true);

    bool running = true;
    while (running) {
        int x = 0, y = 0;
        if (!wait_tap(&x, &y)) {
            render_ui(false);
            continue;
        }

        bool flash = false;

        /* Xử lý thanh đáy chung (Home / Music / BT) */
        if (g_view != VIEW_READER && y >= 1490) {
            if (x < 340) { g_view = VIEW_HOME; flash = true; }
            else if (x < 620) { g_view = VIEW_MUSIC; flash = true; }
            else if (x < 900) { refresh_bt_info(); g_view = VIEW_BT; flash = true; }
            else { running = false; break; }
            render_ui(flash);
            continue;
        }

        if (g_view == VIEW_HOME) {
            /* Chỉnh đèn nền */
            if (hit((HitBox){750, 1340, 900, 1440}, x, y)) {
                g_brightness = (g_brightness >= 2) ? g_brightness - 2 : 0;
                set_lipc_int("com.lab126.powerd", "flIntensity", g_brightness);
            } else if (hit((HitBox){920, 1340, 1080, 1440}, x, y)) {
                g_brightness = (g_brightness <= 22) ? g_brightness + 2 : 24;
                set_lipc_int("com.lab126.powerd", "flIntensity", g_brightness);
            } else if (y >= 420 && y <= 580 && x <= 540) {
                g_view = VIEW_READER;
                flash = true;
            } else if (y >= 680 && y <= 1160) {
                int idx = (y - 680) / 116;
                if (idx >= 0 && idx < g_book_count && idx < 4) {
                    open_book_idx(idx);
                    g_view = VIEW_READER;
                    flash = true;
                }
            }
        }
        else if (g_view == VIEW_READER) {
            if (g_audio_running && y >= 1350 && y <= 1470) {
                if (x >= 1030) {
                    int next = (g_cur_track + 1) % (g_track_count > 0 ? g_track_count : 1);
                    audio_play_idx(next);
                } else if (x >= 870) {
                    audio_stop();
                }
            } else if (y >= 1480) {
                if (x < 450) { g_view = VIEW_HOME; flash = true; }
                else if (x < 850) { g_view = VIEW_MUSIC; flash = true; }
            } else {
                if (x < (int)g_sw / 2) {
                    if (g_cur_page > 0) g_cur_page--;
                } else {
                    if (g_cur_page + 1 < g_page_count) g_cur_page++;
                }
            }
        }
        else if (g_view == VIEW_MUSIC) {
            if (y >= 420 && y <= 535) {
                if (x < 310) audio_play_idx((g_cur_track - 1 + g_track_count) % g_track_count);
                else if (x < 700) {
                    if (g_audio_running) audio_stop();
                    else audio_play_idx(g_cur_track);
                } else {
                    audio_play_idx((g_cur_track + 1) % g_track_count);
                }
            } else if (y >= 550 && y <= 635) {
                if (x >= 630 && x <= 810 && g_volume > 10) g_volume -= 10;
                else if (x >= 830 && x <= 1020 && g_volume < 100) g_volume += 10;
            } else if (y >= 660 && y <= 745) {
                g_music_tab_online = (x < 555) ? 1 : 0;
            } else if (y >= 780 && y <= 1340) {
                int slot = (y - 780) / 110;
                int shown = 0;
                for (int i = 0; i < g_track_count; i++) {
                    if (g_tracks[i].is_online != (bool)g_music_tab_online) continue;
                    if (shown == slot) { audio_play_idx(i); break; }
                    shown++;
                }
            }
        }
        else if (g_view == VIEW_BT) {
            if (y >= 310 && y <= 415) {
                if (x < 580) {
                    system("lipc-set-prop -s com.lab126.btfd BTenable 1:1 >/dev/null 2>&1");
                    system("lipc-set-prop com.lab126.btfd ensureBTconnection 1 >/dev/null 2>&1");
                    sleep(2);
                    refresh_bt_info();
                } else {
                    audio_stop();
                    system("lipc-set-prop -s com.lab126.btfd BTenable 0:1 >/dev/null 2>&1");
                    sleep(1);
                    refresh_bt_info();
                }
            } else if (y >= 520 && y <= 1350) {
                int idx = (y - 520) / 136;
                if (idx >= 0 && idx < g_bt_count) {
                    char cmd[128];
                    system("lipc-set-prop -s com.lab126.btfd BTenable 1:1 >/dev/null 2>&1");
                    snprintf(cmd, sizeof(cmd), "lipc-set-prop com.lab126.btfd Connect %s >/dev/null 2>&1", g_bt_devs[idx].mac);
                    system(cmd);
                    sleep(3);
                    refresh_bt_info();
                }
            }
        }

        render_ui(flash);
    }

    audio_stop();
    if (g_has_serif) fbink_free_ot_fonts_v2(&g_ot_serif);
    if (g_has_sans) fbink_free_ot_fonts_v2(&g_ot_sans);
    free(g_book_buf);
    fbink_close(g_fbfd);
    return 0;
}
