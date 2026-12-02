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
volatile int g_cur_track = 0, g_track_pct = 0, g_track_dur_sec = 0, g_seek_req_pct = -1, g_volume = 75;
volatile bool g_shuffle = false, g_repeat = false, g_audio_running = false;

BTDev g_bt_devs[MAX_BT_DEVS];
int g_bt_count = 0;
volatile bool g_bt_is_conn = false, g_bt_busy = false;

static pthread_t g_audio_tid;
static pthread_mutex_t g_audio_mtx = PTHREAD_MUTEX_INITIALIZER;
static volatile bool g_audio_stop_req = false;
static pid_t g_gst_pid = -1;

static FILE *popen_write_pid(const char *cmd, pid_t *out_pid) {
    int pfd[2];
    if (pipe(pfd) != 0) return NULL;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return NULL;
    }
    if (pid == 0) {
        dup2(pfd[0], STDIN_FILENO);
        close(pfd[0]);
        close(pfd[1]);
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, STDOUT_FILENO);
            dup2(dn, STDERR_FILENO);
            close(dn);
        }
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    *out_pid = pid;
    close(pfd[0]);
    return fdopen(pfd[1], "w");
}

void save_favs(void) {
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

void load_tracks(void) {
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
            for (char *p = t->title; *p; p++) {
                if (*p == '_') *p = ' ';
            }
            snprintf(t->path, sizeof(t->path), "/mnt/us/music/%s", ep->d_name);
            t->fav = false;
        }
    }
    closedir(dp);
    load_favs();
}

/* Xu ly mau PCM theo phong cach Fixed-Point Q12 (4096 = 1.0x)
 * Tich hop Soft-Limiter nhe o nguong > 28000 de chong vo tieng tren Bluetooth SBC */
static inline int16_t process_sample_q12(int32_t sample, int32_t gain_q12) {
    int32_t s = (int32_t)(((int64_t)sample * gain_q12) >> 12);
    const int32_t THRESH = 28000;
    if (s > THRESH) {
        s = THRESH + ((s - THRESH) >> 2);
        if (s > 32767) s = 32767;
    } else if (s < -THRESH) {
        s = -THRESH + ((s + THRESH) >> 2);
        if (s < -32768) s = -32768;
    }
    return (int16_t)s;
}

static void *audio_worker(void *arg) {
    (void)arg;
    const char *gst_cmd = (access("/usr/bin/gst-launch-1.0", X_OK) == 0)
        ? "gst-launch-1.0 -q fdsrc blocksize=16384 ! audio/x-raw,format=S16LE,layout=interleaved,rate=44100,channels=2 ! mixersink"
        : "gst-launch-0.10 -q fdsrc blocksize=16384 ! audio/x-raw-int,endianness=1234,signed=true,width=16,depth=16,rate=44100,channels=2 ! mixersink";

    pid_t pid = -1;
    FILE *gst_fp = popen_write_pid(gst_cmd, &pid);
    if (!gst_fp) {
        g_audio_running = false;
        return NULL;
    }
    setvbuf(gst_fp, NULL, _IOFBF, 65536);

    pthread_mutex_lock(&g_audio_mtx);
    g_gst_pid = pid;
    pthread_mutex_unlock(&g_audio_mtx);

    const size_t CHUNK_FRAMES = 4096;
    int16_t pcm[CHUNK_FRAMES * 2];

    while (!g_audio_stop_req && g_track_count > 0) {
        int idx = (g_cur_track >= 0 && g_cur_track < g_track_count) ? g_cur_track : 0;

        ma_decoder decoder;
        ma_decoder_config cfg = ma_decoder_config_init(ma_format_s16, 2, 44100);
        cfg.resampling.linear.lpfOrder = 8;
        if (ma_decoder_init_file(g_tracks[idx].path, &cfg, &decoder) != MA_SUCCESS) break;

        ma_uint64 tot = 0, played = 0;
        ma_decoder_get_length_in_pcm_frames(&decoder, &tot);
        g_track_dur_sec = (int)(tot / 44100);
        g_track_pct = 0;

        bool ended = false;
        int fade_in_frames = 256;

        while (!g_audio_stop_req) {
            int sk = g_seek_req_pct;
            if (sk >= 0 && tot > 0) {
                ma_uint64 tgt = (tot * (ma_uint64)sk) / 100;
                ma_decoder_seek_to_pcm_frame(&decoder, tgt);
                played = tgt;
                fade_in_frames = 256;
                g_track_pct = sk;
                g_seek_req_pct = -1;
            }

            ma_uint64 rd = 0;
            ma_result res = ma_decoder_read_pcm_frames(&decoder, pcm, CHUNK_FRAMES, &rd);
            if (rd == 0) {
                if (res == MA_AT_END) ended = true;
                break;
            }

            played += rd;
            if (tot > 0) g_track_pct = (int)((played * 100) / tot);

            int vol = g_volume;
            if (vol < 0) vol = 0;
            if (vol > 100) vol = 100;
            int32_t base_gain_q12 = (vol * 3195) / 100; /* ~0.78x (-2.1 dB headroom) */

            for (size_t f = 0; f < (size_t)rd; ++f) {
                int32_t g = base_gain_q12;
                if (fade_in_frames > 0) {
                    g = (base_gain_q12 * (256 - fade_in_frames)) >> 8;
                    fade_in_frames--;
                }
                pcm[f * 2]     = process_sample_q12(pcm[f * 2], g);
                pcm[f * 2 + 1] = process_sample_q12(pcm[f * 2 + 1], g);
            }

            if (fwrite(pcm, sizeof(int16_t) * 2, (size_t)rd, gst_fp) == 0) break;
            if (res == MA_AT_END) {
                ended = true;
                break;
            }
        }

        fflush(gst_fp);
        ma_decoder_uninit(&decoder);

        if (!ended || g_audio_stop_req) break;
        if (!g_repeat) {
            g_cur_track = (g_shuffle && g_track_count > 1)
                ? (rand() % g_track_count)
                : ((idx + 1) % g_track_count);
        }
    }

    fclose(gst_fp);

    pthread_mutex_lock(&g_audio_mtx);
    pid_t kpid = g_gst_pid;
    g_gst_pid = -1;
    pthread_mutex_unlock(&g_audio_mtx);

    if (kpid > 0) {
        kill(kpid, SIGTERM);
        waitpid(kpid, NULL, 0);
    }
    g_audio_running = false;
    return NULL;
}

void audio_stop(void) {
    if (!g_audio_running) return;
    g_audio_stop_req = true;

    pthread_mutex_lock(&g_audio_mtx);
    pid_t kpid = g_gst_pid;
    pthread_mutex_unlock(&g_audio_mtx);

    if (kpid > 0) kill(kpid, SIGTERM);
    pthread_join(g_audio_tid, NULL);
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
    if (pthread_create(&g_audio_tid, NULL, audio_worker, NULL) != 0) {
        g_audio_running = false;
    }
}

void refresh_bt_info(void) {
    g_bt_count = 0;
    char buf[256] = "";
    FILE *pf = popen("lipc-get-prop com.lab126.btfd BTconnectedDevName 2>/dev/null", "r");
    if (pf) {
        if (fgets(buf, sizeof(buf), pf)) buf[strcspn(buf, "\r\n")] = '\0';
        pclose(pf);
    }
    g_bt_is_conn = (buf[0] && strcmp(buf, "none") != 0);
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
                if (is_valid_mac(cur_mac)) {
                    BTDev *d = &g_bt_devs[g_bt_count++];
                    snprintf(d->mac, sizeof(d->mac), "%s", cur_mac);
                    snprintf(d->name, sizeof(d->name), "%s", *eq ? eq : cur_mac);
                }
                cur_mac[0] = '\0';
            }
        }
    }
    fclose(fp);
}

typedef struct {
    int mode;
    char mac[32];
} BTJob;

static void *bt_worker(void *arg) {
    BTJob *job = (BTJob *)arg;
    if (job->mode == 0) {
        exec_lipc_safe("-s", "com.lab126.btfd", "BTenable", "0:1");
        sleep(1);
    } else if (job->mode == 1) {
        exec_lipc_safe("-s", "com.lab126.btfd", "BTenable", "1:1");
        exec_lipc_safe("com.lab126.btfd", "ensureBTconnection", "1", NULL);
        sleep(2);
    } else if (job->mode == 2 && is_valid_mac(job->mac)) {
        exec_lipc_safe("-s", "com.lab126.btfd", "BTenable", "1:1");
        exec_lipc_safe("com.lab126.btfd", "Connect", job->mac, NULL);
        sleep(2);
    }
    free(job);
    refresh_bt_info();
    g_bt_busy = false;
    return NULL;
}

void start_bt_async(int mode, const char *mac) {
    if (g_bt_busy) return;
    BTJob *j = (BTJob *)malloc(sizeof(BTJob));
    if (!j) return;
    j->mode = mode;
    j->mac[0] = '\0';
    if (mac) snprintf(j->mac, sizeof(j->mac), "%s", mac);
    g_bt_busy = true;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_create(&th, &attr, bt_worker, j);
    pthread_attr_destroy(&attr);
}
