#define _GNU_SOURCE
#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef _WIN32
#include <sys/wait.h>
#endif
#include "zenos.h"

#ifndef NO_MINIAUDIO
#define MA_NO_DEVICE_IO
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"
#endif

TrackItem g_tracks[MAX_TRACKS];
int g_track_count = 0;
atomic_int g_cur_track = ATOMIC_VAR_INIT(0), g_track_pct = ATOMIC_VAR_INIT(0);
atomic_int g_track_dur_sec = ATOMIC_VAR_INIT(0), g_seek_req_pct = ATOMIC_VAR_INIT(-1);
atomic_int g_volume = ATOMIC_VAR_INIT(75);
atomic_bool g_shuffle = ATOMIC_VAR_INIT(false), g_repeat = ATOMIC_VAR_INIT(false);
atomic_bool g_audio_running = ATOMIC_VAR_INIT(false);

BTDev g_bt_devs[MAX_BT_DEVS];
int g_bt_count = 0;
volatile bool g_bt_is_conn = false, g_bt_busy = false;

static pthread_mutex_t g_audio_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_audio_tid;
static bool g_audio_tid_valid = false;
static atomic_bool g_audio_stop_req = ATOMIC_VAR_INIT(false);
static pid_t g_gst_pid = -1;

static pthread_mutex_t g_bt_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_bt_tid;
static bool g_bt_tid_valid = false;
static volatile bool g_bt_dirty = false;

static void make_data_path(char *out, size_t out_sz, const char *name) {
    const char *dir = getenv("ZENOS_DATA_DIR");
    if (!dir || !dir[0]) dir = "/mnt/us/my_os";
    snprintf(out, out_sz, "%s/%s", dir, name);
}

static int cmp_track(const void *a, const void *b) {
    const TrackItem *ta = (const TrackItem *)a;
    const TrackItem *tb = (const TrackItem *)b;
    int title_cmp = strcasecmp(ta->title, tb->title);
    return title_cmp ? title_cmp : strcmp(ta->path, tb->path);
}

static FILE *popen_write_pid(const char *cmd, pid_t *out_pid) {
#ifdef _WIN32
    (void)cmd; (void)out_pid;
    return NULL;
#else
    int pfd[2]; if (pipe(pfd) != 0) return NULL;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return NULL; }
    if (pid == 0) {
        dup2(pfd[0], STDIN_FILENO); close(pfd[0]); close(pfd[1]);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO); close(dn); }
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    pthread_mutex_lock(&g_audio_mtx);
    *out_pid = pid;
    pthread_mutex_unlock(&g_audio_mtx);
    close(pfd[0]);
    return fdopen(pfd[1], "w");
#endif
}

void save_favs(void) {
    char p[512]; make_data_path(p, sizeof(p), "favs.txt");
    FILE *fp = fopen(p, "w"); if (!fp) return;
    for (int i = 0; i < g_track_count; i++) if (g_tracks[i].fav) fprintf(fp, "%s\n", g_tracks[i].path);
    fclose(fp);
}

static void load_favs(void) {
    char p[512]; make_data_path(p, sizeof(p), "favs.txt");
    FILE *fp = fopen(p, "r"); if (!fp) return;
    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\r\n")] = '\0';
        for (int i = 0; i < g_track_count; i++) if (strcmp(g_tracks[i].path, line) == 0) g_tracks[i].fav = true;
    }
    fclose(fp);
}

void load_tracks(void) {
    const char *mdir = getenv("ZENOS_MUSIC_DIR");
    if (!mdir || !mdir[0]) mdir = "/mnt/us/music";
    g_track_count = 0;
    DIR *dp = opendir(mdir); if (!dp) return;
    struct dirent *ep;
    while ((ep = readdir(dp)) && g_track_count < MAX_TRACKS) {
        if (ep->d_name[0] == '.') continue;
        char full[512];
        int full_len = snprintf(full, sizeof(full), "%s/%s", mdir, ep->d_name);
        if (full_len < 0 || (size_t)full_len >= sizeof(full)) continue;
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;

        size_t len = strlen(ep->d_name);
        const char *ext_lbl = NULL;
        if (len > 4 && !strcasecmp(ep->d_name + len - 4, ".mp3")) ext_lbl = "MP3";
        else if (len > 4 && !strcasecmp(ep->d_name + len - 4, ".wav")) ext_lbl = "WAV";
        else if (len > 5 && !strcasecmp(ep->d_name + len - 5, ".flac")) ext_lbl = "FLAC";
        if (ext_lbl) {
            TrackItem *t = &g_tracks[g_track_count++];
            char *dot = strrchr(ep->d_name, '.');
            int nlen = dot ? (int)(dot - ep->d_name) : (int)len;
            char raw_title[128];
            snprintf(raw_title, sizeof(raw_title), "%.*s", nlen, ep->d_name);
            for (char *cp = raw_title; *cp; cp++) if (*cp == '_') *cp = ' ';
            utf8_copy_trunc(t->title, sizeof(t->title), raw_title);
            snprintf(t->path, sizeof(t->path), "%s", full);
            snprintf(t->ext, sizeof(t->ext), "%s", ext_lbl);
            t->fav = false;
        }
    }
    closedir(dp);
    if (g_track_count > 1) qsort(g_tracks, (size_t)g_track_count, sizeof(TrackItem), cmp_track);
    load_favs();
}

static void *audio_worker(void *arg) {
    (void)arg;
#ifdef NO_MINIAUDIO
    g_audio_running = false;
    return NULL;
#else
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
            int seek_req = g_seek_req_pct;
            if (seek_req >= 0 && tot > 0) {
                ma_uint64 tgt = (tot * (ma_uint64)seek_req) / 100;
                ma_decoder_seek_to_pcm_frame(&decoder, tgt);
                played = tgt;
                g_track_pct = seek_req;
                g_seek_req_pct = -1;
            }
            ma_uint64 rd = 0; ma_result res = ma_decoder_read_pcm_frames(&decoder, pcm, 2048, &rd);
            if (rd == 0) { if (res == MA_AT_END) ended = true; break; }
            played += rd;
            if (tot > 0 && g_seek_req_pct < 0) g_track_pct = (int)((played * 100) / tot);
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
#ifndef _WIN32
    pthread_mutex_lock(&g_audio_mtx);
    pid_t pid = g_gst_pid;
    g_gst_pid = -1;
    pthread_mutex_unlock(&g_audio_mtx);
    if (pid > 0) { kill(pid, SIGTERM); waitpid(pid, NULL, 0); }
#endif
    g_audio_running = false;
    return NULL;
#endif
}

void audio_stop(void) {
    g_audio_stop_req = true;
#ifndef _WIN32
    pthread_mutex_lock(&g_audio_mtx);
    pid_t pid = g_gst_pid;
    pthread_mutex_unlock(&g_audio_mtx);
    if (pid > 0) kill(pid, SIGTERM);
#endif
    if (g_audio_tid_valid) {
        pthread_join(g_audio_tid, NULL);
        g_audio_tid_valid = false;
    }
    g_audio_stop_req = false;
    g_audio_running = false;
}

void audio_play_idx(int idx) {
    if (g_track_count <= 0) return;
    audio_stop();
    g_cur_track = (idx >= 0 && idx < g_track_count) ? idx : 0;
    g_seek_req_pct = -1;
    g_audio_stop_req = false;
    g_audio_running = true;
    if (pthread_create(&g_audio_tid, NULL, audio_worker, NULL) == 0) {
        g_audio_tid_valid = true;
    } else {
        g_audio_running = false;
        g_audio_tid_valid = false;
    }
}

void audio_get_state(bool *running, int *cur_track, int *pct, int *dur_sec) {
    if (running) *running = g_audio_running;
    if (cur_track) *cur_track = g_cur_track;
    if (pct) *pct = g_track_pct;
    if (dur_sec) *dur_sec = g_track_dur_sec;
}

void refresh_bt_info(void) {
    BTDev tmp[MAX_BT_DEVS];
    int cnt = 0;
    bool conn = false;
#ifndef _WIN32
    char buf[256] = "";
    FILE *pf = popen("lipc-get-prop com.lab126.btfd BTconnectedDevName 2>/dev/null", "r");
    if (pf) { if (fgets(buf, sizeof(buf), pf)) buf[strcspn(buf, "\r\n")] = '\0'; pclose(pf); }
    conn = (buf[0] && strcmp(buf, "none") != 0);
    const char *bt_cfg = getenv("ZENOS_BT_CONF");
    if (!bt_cfg || !bt_cfg[0]) bt_cfg = "/var/local/zbluetooth/bt_config.conf";
    FILE *fp = fopen(bt_cfg, "r");
    if (fp) {
        char line[256], cur_mac[32] = "";
        while (fgets(line, sizeof(line), fp) && cnt < MAX_BT_DEVS) {
            line[strcspn(line, "\r\n")] = '\0';
            if (line[0] == '[' && strlen(line) >= 19 && line[3] == ':') snprintf(cur_mac, sizeof(cur_mac), "%.17s", line + 1);
            else if (cur_mac[0] && strncmp(line, "Name", 4) == 0) {
                char *eq = strchr(line, '=');
                if (eq) {
                    eq++; while (*eq == ' ') eq++;
                    if (is_valid_mac(cur_mac)) {
                        BTDev *d = &tmp[cnt++];
                        snprintf(d->mac, sizeof(d->mac), "%s", cur_mac);
                        utf8_copy_trunc(d->name, sizeof(d->name), *eq ? eq : cur_mac);
                    }
                    cur_mac[0] = '\0';
                }
            }
        }
        fclose(fp);
    }
#endif
    pthread_mutex_lock(&g_bt_mtx);
    g_bt_is_conn = conn;
    g_bt_count = cnt;
    if (cnt > 0) memcpy(g_bt_devs, tmp, (size_t)cnt * sizeof(BTDev));
    pthread_mutex_unlock(&g_bt_mtx);
}

typedef struct { int mode; char mac[32]; } BTJob;
static void *bt_worker(void *arg) {
    BTJob *job = (BTJob *)arg;
    if (job->mode == 0) { exec_lipc_safe("-s", "com.lab126.btfd", "BTenable", "0:1"); sleep(1); }
    else if (job->mode == 1) { exec_lipc_safe("-s", "com.lab126.btfd", "BTenable", "1:1"); exec_lipc_safe("com.lab126.btfd", "ensureBTconnection", "1", NULL); sleep(2); }
    else if (job->mode == 2 && is_valid_mac(job->mac)) { exec_lipc_safe("-s", "com.lab126.btfd", "BTenable", "1:1"); exec_lipc_safe("com.lab126.btfd", "Connect", job->mac, NULL); sleep(2); }
    free(job);
    refresh_bt_info();
    pthread_mutex_lock(&g_bt_mtx);
    g_bt_busy = false;
    g_bt_dirty = true;
    pthread_mutex_unlock(&g_bt_mtx);
    return NULL;
}

void start_bt_async(int mode, const char *mac) {
    pthread_mutex_lock(&g_bt_mtx);
    if (g_bt_busy) {
        pthread_mutex_unlock(&g_bt_mtx);
        return;
    }
    if (g_bt_tid_valid) {
        pthread_mutex_unlock(&g_bt_mtx);
        pthread_join(g_bt_tid, NULL);
        pthread_mutex_lock(&g_bt_mtx);
        g_bt_tid_valid = false;
    }
    BTJob *j = malloc(sizeof(BTJob));
    if (!j) { pthread_mutex_unlock(&g_bt_mtx); return; }
    j->mode = mode; j->mac[0] = '\0';
    if (mac) snprintf(j->mac, sizeof(j->mac), "%s", mac);
    g_bt_busy = true;
    if (pthread_create(&g_bt_tid, NULL, bt_worker, j) == 0) {
        g_bt_tid_valid = true;
    } else {
        free(j);
        g_bt_busy = false;
    }
    pthread_mutex_unlock(&g_bt_mtx);
}

int bt_get_snapshot(BTDev *out, int max_n, bool *is_conn, bool *busy) {
    pthread_mutex_lock(&g_bt_mtx);
    int n = g_bt_count;
    if (n > max_n) n = max_n;
    if (out && n > 0) memcpy(out, g_bt_devs, (size_t)n * sizeof(BTDev));
    if (is_conn) *is_conn = g_bt_is_conn;
    if (busy) *busy = g_bt_busy;
    pthread_mutex_unlock(&g_bt_mtx);
    return n;
}

bool bt_consume_dirty(void) {
    pthread_mutex_lock(&g_bt_mtx);
    bool d = g_bt_dirty;
    g_bt_dirty = false;
    pthread_mutex_unlock(&g_bt_mtx);
    return d;
}

void audio_bt_cleanup(void) {
    audio_stop();
    pthread_mutex_lock(&g_bt_mtx);
    bool join_bt = g_bt_tid_valid;
    g_bt_tid_valid = false;
    pthread_mutex_unlock(&g_bt_mtx);
    if (join_bt) pthread_join(g_bt_tid, NULL);
}
