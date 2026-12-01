#include <dirent.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "zenos.h"

#define MA_NO_DEVICE_IO
#define MINIAUDIO_IMPLEMENTATION
#include "miniaudio.h"

TrackItem g_tracks[MAX_TRACKS];
int g_track_count = 0;
volatile int g_seek_req_pct = -1, g_volume = 75;
volatile bool g_shuffle = false, g_repeat = false;

static pthread_mutex_t g_audio_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_t g_audio_tid;
static bool g_audio_thread_alive = false, g_audio_running = false;
static volatile bool g_audio_stop_req = false;
static int g_cur_track = 0, g_track_pct = 0, g_track_dur_sec = 0;
static pid_t g_gst_pid = -1;

static pthread_mutex_t g_bt_mtx = PTHREAD_MUTEX_INITIALIZER;
static BTDev g_bt_devs[MAX_BT_DEVS];
static int g_bt_count = 0;
static bool g_bt_is_conn = false, g_bt_busy = false;

static int cmp_track(const void *a, const void *b) {
    return strcasecmp(((const TrackItem *)a)->title, ((const TrackItem *)b)->title);
}

static FILE *popen_write_pid(const char *cmd, pid_t *out_pid) {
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
    *out_pid = pid; close(pfd[0]);
    return fdopen(pfd[1], "w");
}

void save_favs(void) {
    FILE *fp = fopen("/mnt/us/my_os/favs.txt", "w"); if (!fp) return;
    for (int i = 0; i < g_track_count; i++) if (g_tracks[i].fav) fprintf(fp, "%s\n", g_tracks[i].path);
    fclose(fp);
}

static void load_favs(void) {
    FILE *fp = fopen("/mnt/us/my_os/favs.txt", "r"); if (!fp) return;
    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        line[strcspn(line, "\r\n")] = '\0';
        for (int i = 0; i < g_track_count; i++) if (strcmp(g_tracks[i].path, line) == 0) g_tracks[i].fav = true;
    }
    fclose(fp);
}

void load_tracks(void) {
    g_track_count = 0; DIR *dp = opendir("/mnt/us/music"); if (!dp) return;
    struct dirent *ep;
    while ((ep = readdir(dp)) && g_track_count < MAX_TRACKS) {
        size_t len = strlen(ep->d_name);
        const char *ext = NULL;
        if (len > 4 && strcasecmp(ep->d_name + len - 4, ".mp3") == 0) ext = "MP3";
        else if (len > 4 && strcasecmp(ep->d_name + len - 4, ".wav") == 0) ext = "WAV";
        else if (len > 5 && strcasecmp(ep->d_name + len - 5, ".flac") == 0) ext = "FLAC";
        if (ext) {
            TrackItem *t = &g_tracks[g_track_count++];
            char *dot = strrchr(ep->d_name, '.'); int nlen = dot ? (int)(dot - ep->d_name) : (int)len;
            snprintf(t->title, sizeof(t->title), "%.*s", nlen, ep->d_name);
            for (char *p = t->title; *p; p++) if (*p == '_') *p = ' ';
            snprintf(t->path, sizeof(t->path), "/mnt/us/music/%s", ep->d_name);
            snprintf(t->ext, sizeof(t->ext), "%s", ext);
            t->fav = false;
        }
    }
    closedir(dp);
    if (g_track_count > 1) qsort(g_tracks, (size_t)g_track_count, sizeof(TrackItem), cmp_track);
    load_favs();
}

static void *audio_worker(void *arg) {
    (void)arg;
    const char *gst_cmd = (access("/usr/bin/gst-launch-1.0", X_OK) == 0)
        ? "gst-launch-1.0 -q fdsrc ! audio/x-raw,format=S16LE,layout=interleaved,rate=44100,channels=2 ! mixersink"
        : "gst-launch-0.10 -q fdsrc ! audio/x-raw-int,endianness=1234,signed=true,width=16,depth=16,rate=44100,channels=2 ! mixersink";
    pid_t pid = -1;
    FILE *gst_fp = popen_write_pid(gst_cmd, &pid);
    pthread_mutex_lock(&g_audio_mtx);
    g_gst_pid = pid;
    pthread_mutex_unlock(&g_audio_mtx);
    if (!gst_fp) { pthread_mutex_lock(&g_audio_mtx); g_audio_running = false; pthread_mutex_unlock(&g_audio_mtx); return NULL; }

    while (!g_audio_stop_req && g_track_count > 0) {
        pthread_mutex_lock(&g_audio_mtx);
        int idx = (g_cur_track >= 0 && g_cur_track < g_track_count) ? g_cur_track : 0;
        pthread_mutex_unlock(&g_audio_mtx);

        ma_decoder decoder; ma_decoder_config cfg = ma_decoder_config_init(ma_format_s16, 2, 44100);
        if (ma_decoder_init_file(g_tracks[idx].path, &cfg, &decoder) != MA_SUCCESS) break;
        ma_uint64 tot = 0, played = 0; ma_decoder_get_length_in_pcm_frames(&decoder, &tot);
        pthread_mutex_lock(&g_audio_mtx);
        g_track_dur_sec = (int)(tot / 44100); g_track_pct = 0;
        pthread_mutex_unlock(&g_audio_mtx);

        int16_t pcm[2048 * 2]; bool ended = false;
        while (!g_audio_stop_req) {
            int sk = g_seek_req_pct;
            if (sk >= 0 && tot > 0) {
                ma_uint64 tgt = (tot * (ma_uint64)sk) / 100;
                ma_decoder_seek_to_pcm_frame(&decoder, tgt); played = tgt;
                pthread_mutex_lock(&g_audio_mtx); g_track_pct = sk; pthread_mutex_unlock(&g_audio_mtx);
                g_seek_req_pct = -1;
            }
            ma_uint64 rd = 0; ma_result res = ma_decoder_read_pcm_frames(&decoder, pcm, 2048, &rd);
            if (rd == 0) { if (res == MA_AT_END) ended = true; break; }
            played += rd;
            if (tot > 0) {
                int np = (int)((played * 100) / tot);
                pthread_mutex_lock(&g_audio_mtx); g_track_pct = np; pthread_mutex_unlock(&g_audio_mtx);
            }
            int vol = g_volume;
            if (vol < 100) for (size_t i = 0; i < (size_t)rd * 2; i++) pcm[i] = (int16_t)(((int32_t)pcm[i] * vol) / 100);
            if (fwrite(pcm, sizeof(int16_t) * 2, (size_t)rd, gst_fp) == 0) break;
            fflush(gst_fp); if (res == MA_AT_END) { ended = true; break; }
        }
        ma_decoder_uninit(&decoder);
        if (!ended || g_audio_stop_req) break;
        if (!g_repeat) {
            int nxt = (g_shuffle && g_track_count > 1) ? (rand() % g_track_count) : ((idx + 1) % g_track_count);
            pthread_mutex_lock(&g_audio_mtx); g_cur_track = nxt; pthread_mutex_unlock(&g_audio_mtx);
        }
    }
    fclose(gst_fp);
    pthread_mutex_lock(&g_audio_mtx);
    pid_t kpid = g_gst_pid; g_gst_pid = -1; g_audio_running = false;
    pthread_mutex_unlock(&g_audio_mtx);
    if (kpid > 0) { kill(kpid, SIGTERM); waitpid(kpid, NULL, 0); }
    return NULL;
}

void audio_stop(void) {
    if (!g_audio_thread_alive) return;
    g_audio_stop_req = true;
    pthread_mutex_lock(&g_audio_mtx);
    pid_t kpid = g_gst_pid;
    pthread_mutex_unlock(&g_audio_mtx);
    if (kpid > 0) kill(kpid, SIGTERM);
    pthread_join(g_audio_tid, NULL);
    g_audio_thread_alive = false;
    g_audio_stop_req = false;
    pthread_mutex_lock(&g_audio_mtx); g_audio_running = false; pthread_mutex_unlock(&g_audio_mtx);
}

void audio_play_idx(int idx) {
    if (g_track_count <= 0) return;
    audio_stop();
    pthread_mutex_lock(&g_audio_mtx);
    g_cur_track = (idx >= 0 && idx < g_track_count) ? idx : 0;
    g_audio_running = true;
    pthread_mutex_unlock(&g_audio_mtx);
    g_seek_req_pct = -1; g_audio_stop_req = false;
    if (pthread_create(&g_audio_tid, NULL, audio_worker, NULL) == 0) g_audio_thread_alive = true;
    else { pthread_mutex_lock(&g_audio_mtx); g_audio_running = false; pthread_mutex_unlock(&g_audio_mtx); }
}

bool audio_get_state(int *cur_idx, int *pct, int *dur_sec, char *ext, size_t esz) {
    pthread_mutex_lock(&g_audio_mtx);
    bool r = g_audio_running;
    int ci = g_cur_track;
    if (cur_idx) *cur_idx = ci;
    if (pct) *pct = g_track_pct;
    if (dur_sec) *dur_sec = g_track_dur_sec;
    pthread_mutex_unlock(&g_audio_mtx);
    if (ext && esz > 0) {
        snprintf(ext, esz, "%s", (g_track_count > 0 && ci >= 0 && ci < g_track_count) ? g_tracks[ci].ext : "MP3");
    }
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
                    if (is_valid_mac(cur_mac)) {
                        snprintf(tmp[cnt].mac, 32, "%s", cur_mac);
                        snprintf(tmp[cnt].name, 128, "%s", *eq ? eq : cur_mac);
                        cnt++;
                    }
                    cur_mac[0] = '\0';
                }
            }
        }
        fclose(fp);
    }
    pthread_mutex_lock(&g_bt_mtx);
    g_bt_is_conn = conn; g_bt_count = cnt;
    if (cnt > 0) memcpy(g_bt_devs, tmp, (size_t)cnt * sizeof(BTDev));
    pthread_mutex_unlock(&g_bt_mtx);
}

typedef struct { int mode; char mac[32]; } BTJob;
static void *bt_worker(void *arg) {
    BTJob *job = (BTJob *)arg;
    if (job->mode == 0) { exec_lipc_safe("-s", "com.lab126.btfd", "BTenable", "0:1"); sleep(1); }
    else if (job->mode == 1) { exec_lipc_safe("-s", "com.lab126.btfd", "BTenable", "1:1"); exec_lipc_safe("com.lab126.btfd", "ensureBTconnection", "1", NULL); sleep(2); }
    else if (job->mode == 2 && is_valid_mac(job->mac)) { exec_lipc_safe("-s", "com.lab126.btfd", "BTenable", "1:1"); exec_lipc_safe("com.lab126.btfd", "Connect", job->mac, NULL); sleep(2); }
    free(job); refresh_bt_info();
    pthread_mutex_lock(&g_bt_mtx); g_bt_busy = false; pthread_mutex_unlock(&g_bt_mtx);
    return NULL;
}

void start_bt_async(int mode, const char *mac) {
    pthread_mutex_lock(&g_bt_mtx);
    if (g_bt_busy) { pthread_mutex_unlock(&g_bt_mtx); return; }
    g_bt_busy = true;
    pthread_mutex_unlock(&g_bt_mtx);

    BTJob *j = malloc(sizeof(BTJob));
    if (!j) { pthread_mutex_lock(&g_bt_mtx); g_bt_busy = false; pthread_mutex_unlock(&g_bt_mtx); return; }
    j->mode = mode; j->mac[0] = '\0';
    if (mac) snprintf(j->mac, sizeof(j->mac), "%s", mac);
    pthread_t th; pthread_attr_t attr; pthread_attr_init(&attr); pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &attr, bt_worker, j); pthread_attr_destroy(&attr);
}

void bt_get_snapshot(BTDev *out_devs, int *out_cnt, bool *out_conn, bool *out_busy) {
    pthread_mutex_lock(&g_bt_mtx);
    if (out_cnt) *out_cnt = g_bt_count;
    if (out_devs && g_bt_count > 0) memcpy(out_devs, g_bt_devs, (size_t)g_bt_count * sizeof(BTDev));
    if (out_conn) *out_conn = g_bt_is_conn;
    if (out_busy) *out_busy = g_bt_busy;
    pthread_mutex_unlock(&g_bt_mtx);
}