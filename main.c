#define _GNU_SOURCE
#include <linux/input.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>
#include "zenos.h"

int g_fbfd = -1;
uint32_t g_sw = SW_PW5, g_sh = SH_PW5;
FBInkOTConfig g_ot_serif = {0}, g_ot_sans = {0};
bool g_has_serif = false, g_has_sans = false, g_dark_mode = false;

ViewMode g_view = VIEW_HOME;
bool g_curtain_open = false, g_playlist_open = false, g_font_panel = false, g_hl_mode = false, g_toc_open = false;
int g_prog_tab = 0, g_toc_tab = 0, g_lib_page = 0, g_music_page = 0, g_hl_page = 0, g_toc_page = 0;
int g_brightness = 10, g_warmth = 8;

static bool g_fast_mode = false;
static time_t g_read_ts = 0;
static time_t g_stats_flush_ts = 0;
static time_t g_search_render_ts = 0;
static time_t g_bt_refresh_ts = 0;
static time_t g_reader_ui_ts = 0;
static bool g_audio_state_seen = false, g_audio_state_running = false;
static int g_audio_state_track = -1, g_audio_state_pct = -1, g_audio_state_dur = -1;
typedef struct { int fd; bool is_pwr; int min_x, max_x, min_y, max_y; } TouchDev;
static TouchDev g_touch[8]; static int g_touch_n = 0;

static void init_touch(void) {
    size_t cnt = 0; FBInkInputDevice *devs = fbink_input_scan(INPUT_TOUCHSCREEN | INPUT_POWER_BUTTON, 0, 0, &cnt);
    if (devs) {
        for (size_t i = 0; i < cnt && g_touch_n < 8; i++) {
            if (!devs[i].matched || devs[i].fd < 0) continue;
            TouchDev *td = &g_touch[g_touch_n++]; td->fd = devs[i].fd;
            int fd_flags = fcntl(td->fd, F_GETFL);
            if (fd_flags >= 0) fcntl(td->fd, F_SETFL, fd_flags | O_NONBLOCK);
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
        if (g_touch[i].fd < 0) continue;
        if (g_fast_mode) ioctl(g_touch[i].fd, EVIOCGRAB, 0);
        close(g_touch[i].fd);
    }
}

static int next_poll_timeout_ms(void) {
    if (reader_search_active()) return 100;
    if (g_view == VIEW_BT) return 500;
    if (g_view == VIEW_MUSIC || g_audio_running || g_audio_state_running) return 2000;
    return 30000;
}

static bool audio_ui_state_changed(void) {
    bool running = false;
    int track = 0, pct = 0, dur = 0;
    audio_get_state(&running, &track, &pct, &dur);
    bool changed = !g_audio_state_seen || running != g_audio_state_running ||
                   track != g_audio_state_track || pct != g_audio_state_pct || dur != g_audio_state_dur;
    g_audio_state_seen = true;
    g_audio_state_running = running;
    g_audio_state_track = track;
    g_audio_state_pct = pct;
    g_audio_state_dur = dur;
    return changed;
}

static bool wait_gesture(int *sx, int *sy, int *ex, int *ey, int timeout_ms) {
    if (g_touch_n == 0) { usleep((useconds_t)timeout_ms * 1000U); return false; }
    struct pollfd pfds[8]; for (int i = 0; i < g_touch_n; i++) { pfds[i].fd = g_touch[i].fd; pfds[i].events = POLLIN; }
    static int cur_x = 0, cur_y = 0, down_x = 0, down_y = 0;
    static bool touching = false, has_start = false; bool released = false;
    while (1) {
        if (poll(pfds, (nfds_t)g_touch_n, timeout_ms) <= 0) {
            touching = false;
            has_start = false;
            released = false;
            return false;
        }
        for (int i = 0; i < g_touch_n; i++) {
            if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                if (g_fast_mode) ioctl(g_touch[i].fd, EVIOCGRAB, 0);
                close(g_touch[i].fd);
                g_touch[i].fd = -1;
                pfds[i].fd = -1;
                continue;
            }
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
                        if (*sx < 0) *sx = 0;
                        if (*sx >= (int)g_sw) *sx = (int)g_sw - 1;
                        if (*ex < 0) *ex = 0;
                        if (*ex >= (int)g_sw) *ex = (int)g_sw - 1;
                        if (*sy < 0) *sy = 0;
                        if (*sy >= (int)g_sh) *sy = (int)g_sh - 1;
                        if (*ey < 0) *ey = 0;
                        if (*ey >= (int)g_sh) *ey = (int)g_sh - 1;
                        touching = false; has_start = false; released = false; return true;
                    }
                }
            }
        }
    }
}

static void enter_reader(void) {
    g_view = VIEW_READER;
    g_read_ts = time(NULL);
    g_reader_ui_ts = g_read_ts;
    g_font_panel = false;
    g_toc_open = false;
    stats_record_open();
    stats_save();
}
static void leave_reader_tick(int add_p) {
    time_t now = time(NULL);
    stats_add_read(add_p, (int)(now - g_read_ts), false);
    g_read_ts = now;
}
static void reset_search_results(void) {
    search_inside_book_cancel();
    g_search_page = 0;
    g_hit_n = 0;
}

int main(void) {
    signal(SIGPIPE, SIG_IGN); srand((unsigned int)time(NULL));
    g_stats_flush_ts = time(NULL);
    const char *fm = getenv("ZENOS_FAST"); g_fast_mode = (fm && fm[0] == '1');
    if (g_fast_mode) exec_lipc_safe("com.lab126.powerd", "preventScreenSaver", "1", NULL);

    FBInkConfig init_cfg = {0}; g_fbfd = fbink_open(); if (g_fbfd < 0) return 1;
    fbink_init(g_fbfd, &init_cfg);
    FBInkState st = {0}; fbink_get_state(&init_cfg, &st);
    if (st.screen_width > 0) g_sw = st.screen_width; if (st.screen_height > 0) g_sh = st.screen_height;
    if (fbink_add_ot_font_v2("/mnt/us/my_os/Lora-Regular.ttf", FNT_REGULAR, &g_ot_serif) == 0) g_has_serif = true;
    if (fbink_add_ot_font_v2("/mnt/us/my_os/Roboto-Regular.ttf", FNT_REGULAR, &g_ot_sans) == 0) g_has_sans = true;

    reader_init();
    g_brightness = get_lipc_int("com.lab126.powerd", "flIntensity", 10);
    g_warmth = get_lipc_int("com.lab126.powerd", "schedAmberLevel", 8);

    load_books(); hl_load(); bm_load();
    int sb = 0, sp = 0; stats_load(&sb, &sp);
    if (g_book_count > 0) {
        bool has_current_book = false;
        for (int i = 0; i < g_book_count; i++) {
            if (g_last_book_path[0] && strcmp(g_books[i].path, g_last_book_path) == 0) {
                sb = i;
                has_current_book = true;
                break;
            }
        }
        if (sb < 0 || sb >= g_book_count) { sb = 0; sp = 0; }
        open_book_idx(sb, has_current_book ? -1 : sp);
    }
    load_tracks(); refresh_bt_info(); g_bt_refresh_ts = time(NULL); init_touch();
    render_ui(true);

    bool running = true;
    while (running) {
        int sx = 0, sy = 0, ex = 0, ey = 0;
        if (reader_search_active() && g_view != VIEW_SEARCH) reset_search_results();
        if (!wait_gesture(&sx, &sy, &ex, &ey, next_poll_timeout_ms())) {
            if (reader_search_active()) {
                search_inside_book_step();
                time_t now = time(NULL);
                if (now - g_search_render_ts >= 1 || !reader_search_active()) {
                    render_ui(false);
                    g_search_render_ts = now;
                }
            } else {
                bool redraw = false;
                time_t now = time(NULL);
                if (g_view == VIEW_READER) {
                    leave_reader_tick(0);
                    if (now - g_stats_flush_ts >= 60) {
                        stats_save();
                        g_stats_flush_ts = now;
                    }
                    if (now - g_reader_ui_ts >= 60) {
                        redraw = true;
                        g_reader_ui_ts = now;
                    }
                }
                if (g_view == VIEW_MUSIC || g_audio_running || g_audio_state_running)
                    redraw = audio_ui_state_changed() || redraw;
                if (g_view == VIEW_BT) {
                    bool refresh = now - g_bt_refresh_ts >= 5;
                    if (refresh) { refresh_bt_info(); g_bt_refresh_ts = now; }
                    redraw = refresh || bt_consume_dirty() || redraw;
                } else if (g_curtain_open) {
                    redraw = bt_consume_dirty() || redraw;
                }
                if (redraw || (g_view != VIEW_READER && g_view != VIEW_MUSIC && g_view != VIEW_BT))
                    render_ui(false);
            }
            continue;
        }
        if (sx == -999) { running = false; break; }
        int dx = ex - sx, dy = ey - sy, x = ex, y = ey; bool flash = false;

        if (g_curtain_open) {
            if (dy < -90 || y > 1150 || hit((HitBox){60, 1000, 220, 1135}, x, y)) { g_curtain_open = false; render_ui(true); continue; }
            if (y >= 40 && y <= 230) {
                if (x < 340) { g_dark_mode = !g_dark_mode; stats_save(); flash = true; }
                else if (x < 618) { g_curtain_open = false; refresh_bt_info(); g_bt_refresh_ts = time(NULL); g_view = VIEW_BT; flash = true; }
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
                char vb[8]; snprintf(vb, sizeof(vb), "%d", g_brightness);
                exec_lipc_safe("com.lab126.powerd", "flIntensity", vb, NULL);
            } else if (y >= 835 && y <= 925) {
                if (x >= 95 && x <= 195 && g_warmth > 0) g_warmth = (g_warmth >= 2) ? g_warmth - 2 : 0;
                else if (x >= 1025 && x <= 1125 && g_warmth < 24) g_warmth = (g_warmth <= 22) ? g_warmth + 2 : 24;
                else if (x >= 212 && x <= 1008) g_warmth = (x - 212) * 24 / 796;
                char vb[8]; snprintf(vb, sizeof(vb), "%d", g_warmth);
                exec_lipc_safe("com.lab126.powerd", "schedAmberLevel", vb, NULL);
            }
            render_ui(flash); continue;
        }

        int px = ((int)g_sw - 500) / 2;
        if (g_audio_running && sy <= 96 && x >= px && x <= px + 500) {
            if (x < px + 70) {
                if (g_view == VIEW_READER) { leave_reader_tick(0); stats_save(); }
                g_playlist_open = false; g_view = VIEW_MUSIC; flash = true;
            }
            else if (x >= px + 400 && g_track_count > 0) audio_play_idx((g_cur_track + 1) % g_track_count);
            else audio_stop();
            render_ui(flash); continue;
        }

        if (g_view != VIEW_READER && sy < 100 && x >= (int)g_sw - 120) { running = false; break; }
        if ((sy < 140 && dy > 80) || (g_view != VIEW_READER && sy < 100 && abs(dy) < 40)) {
            refresh_bt_info(); g_curtain_open = true; render_ui(true); continue;
        }
        if ((sy > 1470 && dy < -70) || (sy >= 1575 && abs(dy) < 40 && x >= 360 && x <= 876)) {
            if (g_view == VIEW_READER) { leave_reader_tick(0); stats_save(); }
            if (g_view != VIEW_HOME) { g_playlist_open = false; g_font_panel = false; g_toc_open = false; g_view = VIEW_HOME; render_ui(true); }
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
            } else if (y >= 996 && y <= 1400) { g_prog_tab = (x < 618) ? 0 : 1; g_view = VIEW_PROGRESS; flash = true; }
        } else if (g_view == VIEW_PROGRESS) {
            if (y >= 130 && y <= 215) {
                if (x >= 72 && x <= 600) g_prog_tab = 0;
                else if (x >= 636 && x <= 1164) g_prog_tab = 1;
            }
            else if (g_prog_tab == 0) {
                if (y >= 365 && y <= 440) {
                    if (x >= 100 && x <= 280 && g_year_goal > 1) { g_year_goal--; stats_save(); }
                    else if (x >= 290 && x <= 470) { g_year_goal++; stats_save(); }
                    else if (x >= 680 && g_book_count > 0) toggle_book_done(g_books[g_cur_book].path);
                } else if (y >= 610 && y <= 680) {
                    if (x >= 100 && x <= 260 && g_day_goal > 5) { g_day_goal -= 5; stats_save(); }
                    else if (x >= 270 && x <= 430) { g_day_goal += 5; stats_save(); }
                } else if (y >= 1450 && y <= 1535) {
                    int tot_p = (g_hl_n + 4) / 5;
                    if (hit((HitBox){72, 1456, 292, 1530}, x, y) && g_hl_page > 0) g_hl_page--;
                    else if (hit((HitBox){944, 1456, 1164, 1530}, x, y) && g_hl_page + 1 < tot_p) g_hl_page++;
                } else if (y >= 772 && y < 1432) {
                    int slot = (y - 772) / 132, hl_idx = g_hl_n - 1 - g_hl_page * 5 - slot;
                    if (slot < 5 && hl_idx >= 0 && hl_idx < g_hl_n) {
                        if (x >= 1070 && x <= 1164 && slot < 5) {
                            hl_delete(hl_idx);
                            if (g_hl_page * 5 >= g_hl_n && g_hl_page > 0) g_hl_page--;
                        } else {
                            for (int b = 0; b < g_book_count; b++) if (strcmp(g_books[b].path, g_hls[hl_idx].path) == 0) {
                                open_book_idx(b, g_hls[hl_idx].page); enter_reader(); flash = true; break;
                            }
                        }
                    }
                }
            } else if (y >= 440 && y <= 540 && x >= 800) stats_recover_now();
        } else if (g_view == VIEW_SEARCH) {
            if (y >= 130 && y <= 200) {
                if (x >= 640 && x <= 895 && g_search_scope != 0) { g_search_scope = 0; reset_search_results(); }
                else if (x >= 910 && g_search_scope != 1) { g_search_scope = 1; reset_search_results(); }
            }
            else if (y >= 230 && y <= 310 && x >= 940) g_telex_on = !g_telex_on;
            else if (y >= 916 && y <= 980) {
                int tot_res = (g_search_scope == 0) ? g_book_count : g_hit_n;
                if (g_search_scope == 0 && g_search_q[0]) {
                    tot_res = 0;
                    for (int i = 0; i < g_book_count; i++)
                        if (contains_case_insensitive(g_books[i].title, g_search_q)) tot_res++;
                }
                int tot_p = (tot_res + 4) / 5;
                if (hit((HitBox){72, 916, 252, 978}, x, y) && g_search_page > 0) g_search_page--;
                else if (hit((HitBox){984, 916, 1164, 978}, x, y) && g_search_page + 1 < tot_p) g_search_page++;
            } else if (y >= 340 && y < 890) {
                if (g_search_scope == 1 && reader_search_active()) {
                    if (hit((HitBox){490, 540, 746, 604}, x, y)) search_inside_book_user_cancel();
                } else {
                    int slot = (y - 340) / 110;
                    if (g_search_scope == 0) {
                        int m = 0;
                        for (int i = 0; i < g_book_count; i++) {
                            if (g_search_q[0] && !contains_case_insensitive(g_books[i].title, g_search_q)) continue;
                            if (m == g_search_page * 5 + slot) { open_book_idx(i, -1); enter_reader(); flash = true; break; }
                            m++;
                        }
                    } else {
                        int hit_idx = g_search_page * 5 + slot;
                        if (slot >= 0 && slot < 5 && hit_idx < g_hit_n) {
                            g_cur_page = g_hits[hit_idx].page;
                            if (g_book_count > 0) book_pos_set(g_books[g_cur_book].path, g_cur_page);
                            enter_reader(); flash = true;
                        }
                    }
                }
            } else if (y >= 1060 && y <= 1170) {
                int k = (x - 58) / 112; if (k >= 0 && k < 10) { telex_type(g_search_q, sizeof(g_search_q), "qwertyuiop"[k], g_telex_on, g_kb_shift); g_kb_shift = false; reset_search_results(); }
            } else if (y >= 1180 && y <= 1290) {
                int k = (x - 114) / 112; if (k >= 0 && k < 9) { telex_type(g_search_q, sizeof(g_search_q), "asdfghjkl"[k], g_telex_on, g_kb_shift); g_kb_shift = false; reset_search_results(); }
            } else if (y >= 1300 && y <= 1410) {
                if (x < 184) g_kb_shift = !g_kb_shift;
                else if (x >= 870) { utf8_pop(g_search_q); reset_search_results(); }
                else { int k = (x - 192) / 96; if (k >= 0 && k < 7) { telex_type(g_search_q, sizeof(g_search_q), "zxcvbnm"[k], g_telex_on, g_kb_shift); g_kb_shift = false; reset_search_results(); } }
            } else if (y >= 1420 && y <= 1530) {
                if (x < 620) { telex_type(g_search_q, sizeof(g_search_q), ' ', g_telex_on, false); reset_search_results(); }
                else if (x < 890) { g_search_q[0] = '\0'; reset_search_results(); }
                else if (g_search_scope == 1) {
                    search_inside_book();
                    g_search_page = 0;
                    g_search_render_ts = time(NULL);
                }
            }
        } else if (g_view == VIEW_LIBRARY) {
            if (y >= 1450 && y <= 1535) {
                int tot_p = (g_book_count + 8) / 9;
                if (hit((HitBox){72, 1456, 292, 1530}, x, y) && g_lib_page > 0) g_lib_page--;
                else if (hit((HitBox){944, 1456, 1164, 1530}, x, y) && g_lib_page + 1 < tot_p) g_lib_page++;
            } else if (y >= 320 && y < 1436) {
                int idx = g_lib_page * 9 + (y - 320) / 124;
                if (idx >= 0 && idx < g_book_count) { open_book_idx(idx, -1); enter_reader(); flash = true; }
            }
        } else if (g_view == VIEW_READER) {
            if (g_toc_open) {
                if (y >= 120 && y <= 200) {
                    if (x >= 72 && x <= 472) g_toc_tab = 0;
                    else if (x >= 496 && x <= 896) g_toc_tab = 1;
                    else if (x >= 964 && x <= 1164) { g_toc_open = false; flash = true; }
                } else if (g_toc_tab == 0) {
                    if (y >= 1450 && y <= 1535) {
                        int tot_p = (g_toc_n + 8) / 9;
                        if (hit((HitBox){72, 1456, 292, 1530}, x, y) && g_toc_page > 0) g_toc_page--;
                        else if (hit((HitBox){944, 1456, 1164, 1530}, x, y) && g_toc_page + 1 < tot_p) g_toc_page++;
                    } else if (y >= 236 && y < 1370) {
                        int idx = g_toc_page * 9 + (y - 236) / 126;
                        if (idx >= 0 && idx < g_toc_n && idx / 9 == g_toc_page) { g_cur_page = g_tocs[idx].page; g_toc_open = false; flash = true; stats_save(); }
                    }
                } else if (y >= 1450 && y <= 1535) {
                    int matched = 0;
                    for (int i = 0; i < g_bm_n; i++)
                        if (g_book_count == 0 || strcmp(g_bms[i].path, g_books[g_cur_book].path) == 0) matched++;
                    int tot_p = (matched + 8) / 9;
                    if (hit((HitBox){72, 1456, 292, 1530}, x, y) && g_bm_page > 0) g_bm_page--;
                    else if (hit((HitBox){944, 1456, 1164, 1530}, x, y) && g_bm_page + 1 < tot_p) g_bm_page++;
                } else if (y >= 236 && y < 1370) {
                    int slot = (y - 236) / 126, sh = 0, target = g_bm_page * 9 + slot;
                    for (int i = g_bm_n - 1; i >= 0; i--) {
                        if (g_book_count > 0 && strcmp(g_bms[i].path, g_books[g_cur_book].path) != 0) continue;
                        if (sh == target && slot < 9) { g_cur_page = g_bms[i].page; g_toc_open = false; flash = true; stats_save(); break; }
                        sh++;
                    }
                }
            } else if (g_font_panel) {
                if (y > 655) g_font_panel = false;
                else if (y >= 130 && y <= 205) {
                    if (x >= 735 && x <= 915 && g_font_pt10 > 80) { g_font_pt10 -= 10; apply_mupdf_layout(true); stats_save(); }
                    else if (x >= 930 && x <= 1110 && g_font_pt10 < 180) { g_font_pt10 += 10; apply_mupdf_layout(true); stats_save(); }
                } else if (y >= 230 && y <= 300) {
                    if (x >= 440 && x <= 755 && g_font_family != 0) { g_font_family = 0; apply_mupdf_layout(true); stats_save(); }
                    else if (x >= 770 && x <= 1110 && g_font_family != 1) { g_font_family = 1; apply_mupdf_layout(true); stats_save(); }
                } else if (y >= 325 && y <= 400) {
                    int mv[3] = {4, 10, 18};
                    for (int i = 0; i < 3; i++) if (x >= 440 + i * 228 && x <= 650 + i * 228) { g_margin_pt = mv[i]; apply_mupdf_layout(true); stats_save(); }
                } else if (y >= 425 && y <= 500) {
                    int lv[3] = {12, 15, 18};
                    for (int i = 0; i < 3; i++) if (x >= 440 + i * 228 && x <= 650 + i * 228) { g_line_h10 = lv[i]; apply_mupdf_layout(true); stats_save(); }
                } else if (y >= 535 && y <= 620) {
                    if (x < 600) { g_font_panel = false; g_toc_open = true; flash = true; }
                    else if (g_book_count > 0) bm_toggle(g_books[g_cur_book].path, g_books[g_cur_book].title, g_cur_page);
                }
            } else if (sy <= 96 && x >= (int)g_sw - 345 && x <= (int)g_sw - 265) g_font_panel = true;
            else if (sy <= 96 && x >= (int)g_sw - 260 && x <= (int)g_sw - 175) g_hl_mode = !g_hl_mode;
            else if (sy <= 96) { refresh_bt_info(); g_curtain_open = true; flash = true; }
            else if (g_hl_mode && (abs(dx) > 35 || abs(dy) > 35)) do_highlight_drag(sx, sy, ex, ey);
            else if (abs(dx) > 100) {
                if (dx > 0) { if (g_cur_page > 0) g_cur_page--; } else if (g_cur_page + 1 < g_page_count) { g_cur_page++; leave_reader_tick(1); }
                if (g_page_count > 0 && g_cur_page == g_page_count - 1 && g_book_count > 0) mark_book_done(g_books[g_cur_book].path);
                stats_save();
            } else {
                if (x < (int)g_sw / 2) { if (g_cur_page > 0) g_cur_page--; } else if (g_cur_page + 1 < g_page_count) { g_cur_page++; leave_reader_tick(1); }
                if (g_page_count > 0 && g_cur_page == g_page_count - 1 && g_book_count > 0) mark_book_done(g_books[g_cur_book].path);
                stats_save();
            }
        } else if (g_view == VIEW_MUSIC) {
            if (g_playlist_open) {
                if (y >= 130 && y <= 220 && x >= (int)g_sw - 300) g_playlist_open = false;
                else if (y >= 1450 && y <= 1535) {
                    int tot_p = (g_track_count + 8) / 9;
                    if (hit((HitBox){72, 1456, 292, 1530}, x, y) && g_music_page > 0) g_music_page--;
                    else if (hit((HitBox){944, 1456, 1164, 1530}, x, y) && g_music_page + 1 < tot_p) g_music_page++;
                } else if (y >= 266 && y < 1382) {
                    int idx = g_music_page * 9 + (y - 266) / 124;
                    if (idx >= 0 && idx < g_track_count && idx / 9 == g_music_page) {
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
                if (x < 618) start_bt_async(1, NULL); else { audio_stop(); start_bt_async(0, NULL); }
            } else if (y >= 524 && y <= 1350) {
                int idx = (y - 524) / 136;
                BTDev devices[MAX_BT_DEVS];
                int count = bt_get_snapshot(devices, MAX_BT_DEVS, NULL, NULL);
                if (idx >= 0 && idx < count && idx < 6) start_bt_async(2, devices[idx].mac);
            }
        }
        if (g_view == VIEW_READER) g_reader_ui_ts = time(NULL);
        render_ui(flash);
    }

    if (g_view == VIEW_READER) leave_reader_tick(0);
    stats_save(); audio_stop(); release_touch();
    if (g_fast_mode) {
        exec_lipc_safe("com.lab126.powerd", "preventScreenSaver", "0", NULL);
        exec_lipc_safe("com.lab126.appmgrd", "start", "app://com.lab126.booklet.home", NULL);
    }
    reader_cleanup(); features_cleanup();
    if (g_has_serif) fbink_free_ot_fonts_v2(&g_ot_serif);
    if (g_has_sans) fbink_free_ot_fonts_v2(&g_ot_sans);
    fbink_close(g_fbfd);
    return 0;
}
