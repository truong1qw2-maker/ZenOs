#define _GNU_SOURCE
#include <linux/input.h>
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
static int g_unsaved_pages = 0;
typedef struct { int fd; bool is_pwr; int min_x, max_x, min_y, max_y; } TouchDev;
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
            if (g_fast_mode) ioctl(td->fd, EVIOCGRAB, 1);
            if (!td->is_pwr) {
                struct input_absinfo ax = {0}, ay = {0};
                if (ioctl(td->fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) != 0 || ax.maximum <= ax.minimum)
                    ioctl(td->fd, EVIOCGABS(ABS_X), &ax);
                if (ioctl(td->fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) != 0 || ay.maximum <= ay.minimum)
                    ioctl(td->fd, EVIOCGABS(ABS_Y), &ay);
                td->min_x = ax.minimum;
                td->max_x = (ax.maximum > ax.minimum) ? ax.maximum : (int)g_sw - 1;
                td->min_y = ay.minimum;
                td->max_y = (ay.maximum > ay.minimum) ? ay.maximum : (int)g_sh - 1;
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

static int calc_poll_timeout_ms(void) {
    if (g_bt_busy) return 500;
    if (g_audio_running) return (g_view == VIEW_MUSIC) ? 1000 : 5000;
    if (g_view == VIEW_READER) return -1;
    return 30000;
}

static bool wait_gesture(int *sx, int *sy, int *ex, int *ey) {
    if (g_touch_n == 0) { sleep(2); return false; }
    struct pollfd pfds[8];
    for (int i = 0; i < g_touch_n; i++) { pfds[i].fd = g_touch[i].fd; pfds[i].events = POLLIN; }
    static int cur_x = 0, cur_y = 0, down_x = 0, down_y = 0;
    static bool touching = false, has_start = false;
    bool released = false;
    while (1) {
        int pr = poll(pfds, (nfds_t)g_touch_n, calc_poll_timeout_ms());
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
    g_view = VIEW_READER;
    g_read_ts = time(NULL);
    g_font_panel = false;
    g_toc_open = false;
    stats_record_open();
}

static void leave_reader_tick(int add_p, bool force_save) {
    time_t now = time(NULL);
    int dt = (int)(now - g_read_ts);
    g_read_ts = now;
    if (add_p > 0) g_unsaved_pages += add_p;
    bool should_save = force_save || (g_unsaved_pages >= 5);
    stats_add_read(add_p, dt, should_save);
    if (should_save) g_unsaved_pages = 0;
}

static void step_reader_page(int delta) {
    if (g_page_count <= 0) return;
    int old_p = g_cur_page;
    if (delta < 0) {
        if (g_cur_page > 0) {
            g_cur_page--;
            leave_reader_tick(0, false);
        }
    } else if (delta > 0) {
        if (g_cur_page + 1 < g_page_count) {
            g_cur_page++;
            leave_reader_tick(1, false);
        }
    }
    if (g_cur_page != old_p && g_book_count > 0) {
        book_pos_set(g_books[g_cur_book].path, g_cur_page);
        if (g_cur_page == g_page_count - 1) {
            mark_book_done(g_books[g_cur_book].path);
        }
    }
}

static void prefetch_next_page(void) {
    if (g_view == VIEW_READER && !g_curtain_open && !g_toc_open && reader_has_doc()) {
        if (g_cur_page + 1 < g_page_count) {
            int pw = 0, ph = 0;
            mupdf_render_box_cached(g_cur_page + 1, 1140, 1440, &pw, &ph, g_dark_mode, true);
        }
    }
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    srand((unsigned int)time(NULL));
    const char *fm = getenv("ZENOS_FAST");
    g_fast_mode = (fm && fm[0] == '1');
    if (g_fast_mode) exec_lipc_safe("com.lab126.powerd", "preventScreenSaver", "1", NULL);

    FBInkConfig init_cfg = {0};
    g_fbfd = fbink_open();
    if (g_fbfd < 0) return 1;
    fbink_init(g_fbfd, &init_cfg);
    FBInkState st = {0};
    fbink_get_state(&init_cfg, &st);
    if (st.screen_width > 0) g_sw = st.screen_width;
    if (st.screen_height > 0) g_sh = st.screen_height;
    gfx_init();

    if (fbink_add_ot_font_v2("/mnt/us/my_os/Lora-Regular.ttf", FNT_REGULAR, &g_ot_serif) == 0) g_has_serif = true;
    if (fbink_add_ot_font_v2("/mnt/us/my_os/Roboto-Regular.ttf", FNT_REGULAR, &g_ot_sans) == 0) g_has_sans = true;

    reader_init();
    g_brightness = get_lipc_int("com.lab126.powerd", "flIntensity", 10);
    g_warmth = get_lipc_int("com.lab126.powerd", "schedAmberLevel", 8);

    load_books();
    hl_load();
    bm_load();
    int sb = 0, sp = 0;
    stats_load(&sb, &sp);
    if (g_book_count > 0) {
        if (sb < 0 || sb >= g_book_count) { sb = 0; sp = 0; }
        int saved_p = book_pos_get(g_books[sb].path);
        open_book_idx(sb, saved_p > 0 ? saved_p : sp);
    }
    load_tracks();
    refresh_bt_info();
    init_touch();
    render_ui(true);
    prefetch_next_page();

    bool running = true;
    while (running) {
        int sx = 0, sy = 0, ex = 0, ey = 0;
        if (!wait_gesture(&sx, &sy, &ex, &ey)) {
            bool bt_done = bt_consume_dirty();
            if (g_view != VIEW_READER || g_audio_running || bt_done) {
                render_ui(false);
            }
            continue;
        }
        if (sx == -999) { running = false; break; }
        int dx = ex - sx, dy = ey - sy, x = ex, y = ey;
        bool flash = false;

        if (g_curtain_open) {
            if (dy < -90 || y > 1150 || hit((HitBox){60, 1000, 220, 1135}, x, y)) {
                g_curtain_open = false;
                render_ui(true);
                prefetch_next_page();
                continue;
            }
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
                else if (x >= 380 && x <= 1020) g_volume = (((x - 380) * 10 + 320) / 640) * 10;
            } else if (y >= 620 && y <= 710) {
                if (x >= 95 && x <= 195 && g_brightness > 0) g_brightness = (g_brightness >= 2) ? g_brightness - 2 : 0;
                else if (x >= 1025 && x <= 1125 && g_brightness < 24) g_brightness = (g_brightness <= 22) ? g_brightness + 2 : 24;
                else if (x >= 212 && x <= 1008) g_brightness = ((x - 212) * 24 + 398) / 796;
                char vb[8]; snprintf(vb, sizeof(vb), "%d", g_brightness);
                exec_lipc_safe("com.lab126.powerd", "flIntensity", vb, NULL);
            } else if (y >= 835 && y <= 925) {
                if (x >= 95 && x <= 195 && g_warmth > 0) g_warmth = (g_warmth >= 2) ? g_warmth - 2 : 0;
                else if (x >= 1025 && x <= 1125 && g_warmth < 24) g_warmth = (g_warmth <= 22) ? g_warmth + 2 : 24;
                else if (x >= 212 && x <= 1008) g_warmth = ((x - 212) * 24 + 398) / 796;
                char vb[8]; snprintf(vb, sizeof(vb), "%d", g_warmth);
                exec_lipc_safe("com.lab126.powerd", "schedAmberLevel", vb, NULL);
            }
            render_ui(flash);
            continue;
        }

        /* Ưu tiên bắt vuốt xuống mở rèm trước các nút trên topbar */
        if (sy < 140 && dy > 80) {
            if (g_view == VIEW_READER) leave_reader_tick(0, true);
            refresh_bt_info();
            g_curtain_open = true;
            render_ui(true);
            continue;
        }

        int px = ((int)g_sw - 500) / 2;
        if (g_audio_running && sy <= 96 && abs(dy) < 40 && x >= px && x <= px + 500) {
            if (x < px + 70) {
                if (g_view == VIEW_READER) leave_reader_tick(0, true);
                g_playlist_open = false;
                g_view = VIEW_MUSIC;
                flash = true;
            } else if (x >= px + 400 && g_track_count > 0) {
                audio_play_idx((g_cur_track + 1) % g_track_count);
            } else {
                audio_stop();
            }
            render_ui(flash);
            continue;
        }

        if (g_view != VIEW_READER && sy < 100 && abs(dy) < 40 && x >= (int)g_sw - 120) {
            running = false;
            break;
        }
        if (g_view != VIEW_READER && sy < 100 && abs(dy) < 40) {
            refresh_bt_info();
            g_curtain_open = true;
            render_ui(true);
            continue;
        }
        if ((sy > 1470 && dy < -70) || (sy >= 1575 && abs(dy) < 40 && x >= 360 && x <= 876)) {
            if (g_view == VIEW_READER) leave_reader_tick(0, true);
            if (g_view != VIEW_HOME) {
                g_playlist_open = false;
                g_font_panel = false;
                g_toc_open = false;
                g_view = VIEW_HOME;
                render_ui(true);
            }
            continue;
        }

        if (g_view == VIEW_HOME) {
            if (y >= 134 && y <= 578) { enter_reader(); flash = true; }
            else if (y >= 635 && y <= 900) {
                int c = (x < 330) ? 0 : (x < 622 ? 1 : (x < 914 ? 2 : 3));
                if (c == 0) { g_view = VIEW_LIBRARY; flash = true; }
                else if (c == 1) { g_playlist_open = false; g_view = VIEW_MUSIC; flash = true; }
                else if (c == 2) { g_search_page = 0; g_view = VIEW_SEARCH; flash = true; }
                else { g_prog_tab = 0; g_view = VIEW_PROGRESS; flash = true; }
            } else if (y >= 996 && y <= 1400) {
                g_prog_tab = (x < 618) ? 0 : 1;
                g_view = VIEW_PROGRESS;
                flash = true;
            }
        } else if (g_view == VIEW_PROGRESS) {
            if (y >= 130 && y <= 215) g_prog_tab = (x < 618) ? 0 : 1;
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
                    if (x < 320 && g_hl_page > 0) g_hl_page--;
                    else if (x > 920 && g_hl_page + 1 < tot_p) g_hl_page++;
                } else if (y >= 772 && y < 1432) {
                    int slot = (y - 772) / 132;
                    int hl_idx = g_hl_n - 1 - g_hl_page * 5 - slot;
                    if (hl_idx >= 0 && hl_idx < g_hl_n) {
                        if (x >= 1060) {
                            hl_delete(hl_idx);
                            int tot_p = (g_hl_n + 4) / 5;
                            if (g_hl_page > 0 && g_hl_page >= tot_p) g_hl_page = tot_p > 0 ? tot_p - 1 : 0;
                        } else {
                            for (int b = 0; b < g_book_count; b++) {
                                if (strcmp(g_books[b].path, g_hls[hl_idx].path) == 0) {
                                    open_book_idx(b, g_hls[hl_idx].page);
                                    enter_reader();
                                    flash = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            } else if (y >= 440 && y <= 540 && x >= 800) {
                stats_recover_now();
            }
        } else if (g_view == VIEW_SEARCH) {
            if (y >= 130 && y <= 200) {
                if (x >= 640 && x <= 895) { g_search_scope = 0; g_search_page = 0; }
                else if (x >= 910) { g_search_scope = 1; g_search_page = 0; }
            } else if (y >= 230 && y <= 310 && x >= 940) {
                g_telex_on = !g_telex_on;
            } else if (y >= 340 && y < 890) {
                int slot = (y - 340) / 110;
                if (g_search_scope == 0) {
                    int m = 0, target = g_search_page * 5 + slot;
                    for (int i = 0; i < g_book_count; i++) {
                        if (g_search_q[0] && !strcasestr(g_books[i].title, g_search_q)) continue;
                        if (m == target) {
                            open_book_idx(i, book_pos_get(g_books[i].path));
                            enter_reader();
                            flash = true;
                            break;
                        }
                        m++;
                    }
                } else {
                    int idx = g_search_page * 5 + slot;
                    if (idx >= 0 && idx < g_hit_n) {
                        g_cur_page = g_hits[idx].page;
                        if (g_book_count > 0) book_pos_set(g_books[g_cur_book].path, g_cur_page);
                        enter_reader();
                        flash = true;
                    }
                }
            } else if (y >= 910 && y <= 985) {
                int tot_res = 0;
                if (g_search_scope == 0) {
                    for (int i = 0; i < g_book_count; i++) {
                        if (!g_search_q[0] || strcasestr(g_books[i].title, g_search_q)) tot_res++;
                    }
                } else {
                    tot_res = g_hit_n;
                }
                int tot_sp = (tot_res + 4) / 5;
                if (x < 280 && g_search_page > 0) g_search_page--;
                else if (x > 960 && g_search_page + 1 < tot_sp) g_search_page++;
            } else if (y >= 1060 && y <= 1170) {
                if (x >= 58 && x < 58 + 10 * 112) {
                    int k = (x - 58) / 112;
                    telex_type(g_search_q, sizeof(g_search_q), "qwertyuiop"[k], g_telex_on, g_kb_shift);
                    g_kb_shift = false;
                    g_search_page = 0;
                }
            } else if (y >= 1180 && y <= 1290) {
                if (x >= 114 && x < 114 + 9 * 112) {
                    int k = (x - 114) / 112;
                    telex_type(g_search_q, sizeof(g_search_q), "asdfghjkl"[k], g_telex_on, g_kb_shift);
                    g_kb_shift = false;
                    g_search_page = 0;
                }
            } else if (y >= 1300 && y <= 1410) {
                if (x >= 58 && x < 184) {
                    g_kb_shift = !g_kb_shift;
                } else if (x >= 870 && x <= 1176) {
                    utf8_pop(g_search_q);
                    g_search_page = 0;
                } else if (x >= 192 && x < 192 + 7 * 96) {
                    int k = (x - 192) / 96;
                    telex_type(g_search_q, sizeof(g_search_q), "zxcvbnm"[k], g_telex_on, g_kb_shift);
                    g_kb_shift = false;
                    g_search_page = 0;
                }
            } else if (y >= 1420 && y <= 1530) {
                if (x >= 58 && x < 620) {
                    telex_type(g_search_q, sizeof(g_search_q), ' ', g_telex_on, false);
                    g_search_page = 0;
                } else if (x >= 634 && x < 890) {
                    g_search_q[0] = '\0';
                    g_hit_n = 0;
                    g_search_page = 0;
                } else if (x >= 900 && g_search_scope == 1) {
                    g_search_page = 0;
                    search_inside_book();
                }
            }
        } else if (g_view == VIEW_LIBRARY) {
            if (y >= 1450 && y <= 1535) {
                int tot_p = (g_book_count + 8) / 9;
                if (x < 320 && g_lib_page > 0) g_lib_page--;
                else if (x > 920 && g_lib_page + 1 < tot_p) g_lib_page++;
            } else if (y >= 320 && y < 1436) {
                int idx = g_lib_page * 9 + (y - 320) / 124;
                if (idx >= 0 && idx < g_book_count) {
                    open_book_idx(idx, book_pos_get(g_books[idx].path));
                    enter_reader();
                    flash = true;
                }
            }
        } else if (g_view == VIEW_READER) {
            if (g_toc_open) {
                if (y >= 120 && y <= 200) {
                    if (x < 480) g_toc_tab = 0;
                    else if (x < 910) g_toc_tab = 1;
                    else { g_toc_open = false; flash = true; }
                } else if (g_toc_tab == 0) {
                    if (y >= 1450 && y <= 1535) {
                        int tot_p = (g_toc_n + 8) / 9;
                        if (x < 320 && g_toc_page > 0) g_toc_page--;
                        else if (x > 920 && g_toc_page + 1 < tot_p) g_toc_page++;
                    } else if (y >= 236 && y < 1370) {
                        int idx = g_toc_page * 9 + (y - 236) / 126;
                        if (idx >= 0 && idx < g_toc_n) {
                            g_cur_page = g_tocs[idx].page;
                            if (g_book_count > 0) book_pos_set(g_books[g_cur_book].path, g_cur_page);
                            g_toc_open = false;
                            flash = true;
                            stats_save();
                        }
                    }
                } else {
                    int matched = 0;
                    for (int i = 0; i < g_bm_n; i++) {
                        if (g_book_count > 0 && strcmp(g_bms[i].path, g_books[g_cur_book].path) == 0) matched++;
                    }
                    if (y >= 1450 && y <= 1535) {
                        int tot_p = (matched + 8) / 9;
                        if (x < 320 && g_bm_page > 0) g_bm_page--;
                        else if (x > 920 && g_bm_page + 1 < tot_p) g_bm_page++;
                    } else if (y >= 236 && y < 1370) {
                        int slot = (y - 236) / 126, sh = 0, target = g_bm_page * 9 + slot;
                        for (int i = g_bm_n - 1; i >= 0; i--) {
                            if (g_book_count > 0 && strcmp(g_bms[i].path, g_books[g_cur_book].path) != 0) continue;
                            if (sh == target) {
                                g_cur_page = g_bms[i].page;
                                if (g_book_count > 0) book_pos_set(g_books[g_cur_book].path, g_cur_page);
                                g_toc_open = false;
                                flash = true;
                                stats_save();
                                break;
                            }
                            sh++;
                        }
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
                    for (int i = 0; i < 3; i++) {
                        if (x >= 440 + i * 228 && x <= 650 + i * 228) { g_margin_pt = mv[i]; apply_mupdf_layout(true); stats_save(); }
                    }
                } else if (y >= 425 && y <= 500) {
                    int lv[3] = {12, 15, 18};
                    for (int i = 0; i < 3; i++) {
                        if (x >= 440 + i * 228 && x <= 650 + i * 228) { g_line_h10 = lv[i]; apply_mupdf_layout(true); stats_save(); }
                    }
                } else if (y >= 535 && y <= 620) {
                    if (x < 600) { g_font_panel = false; g_toc_open = true; flash = true; }
                    else if (g_book_count > 0) bm_toggle(g_books[g_cur_book].path, g_books[g_cur_book].title, g_cur_page);
                }
            } else if (sy <= 96 && x >= (int)g_sw - 345 && x <= (int)g_sw - 265) {
                g_font_panel = true;
            } else if (sy <= 96 && x >= (int)g_sw - 260 && x <= (int)g_sw - 175) {
                g_hl_mode = !g_hl_mode;
            } else if (sy <= 96) {
                leave_reader_tick(0, true);
                refresh_bt_info();
                g_curtain_open = true;
                flash = true;
            } else if (g_hl_mode && (abs(dx) > 35 || abs(dy) > 35)) {
                do_highlight_drag(sx, sy, ex, ey);
            } else if (abs(dx) > 100) {
                step_reader_page(dx > 0 ? -1 : 1);
            } else {
                step_reader_page((x < (int)g_sw / 2) ? -1 : 1);
            }
        } else if (g_view == VIEW_MUSIC) {
            if (g_playlist_open) {
                if (y >= 130 && y <= 220 && x >= (int)g_sw - 300) g_playlist_open = false;
                else if (y >= 1450 && y <= 1535) {
                    int tot_p = (g_track_count + 8) / 9;
                    if (x < 320 && g_music_page > 0) g_music_page--;
                    else if (x > 920 && g_music_page + 1 < tot_p) g_music_page++;
                } else if (y >= 266 && y < 1382) {
                    int idx = g_music_page * 9 + (y - 266) / 124;
                    if (idx >= 0 && idx < g_track_count) {
                        if (x >= (int)g_sw - 170) { g_tracks[idx].fav = !g_tracks[idx].fav; save_favs(); }
                        else { audio_play_idx(idx); g_playlist_open = false; }
                    }
                }
            } else {
                if ((y >= 120 && y <= 200 && x >= (int)g_sw - 340) || (y >= 224 && y <= 864 && x >= 298 && x <= 938)) {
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
        } else if (g_view == VIEW_BT) {
            if (y >= 310 && y <= 415) {
                if (x < 618) start_bt_async(1, NULL);
                else { audio_stop(); start_bt_async(0, NULL); }
            } else if (y >= 524 && y < 1340) {
                int idx = (y - 524) / 136;
                if (idx >= 0 && idx < g_bt_count) start_bt_async(2, g_bt_devs[idx].mac);
            }
        }
        render_ui(flash);
        prefetch_next_page();
    }

    if (g_view == VIEW_READER) leave_reader_tick(0, true);
    stats_save();
    audio_bt_cleanup();
    release_touch();
    if (g_fast_mode) {
        exec_lipc_safe("com.lab126.powerd", "preventScreenSaver", "0", NULL);
        exec_lipc_safe("com.lab126.appmgrd", "start", "app://com.lab126.booklet.home", NULL);
    }
    reader_cleanup();
    features_cleanup();
    gfx_cleanup();
    if (g_has_serif) fbink_free_ot_fonts_v2(&g_ot_serif);
    if (g_has_sans) fbink_free_ot_fonts_v2(&g_ot_sans);
    fbink_close(g_fbfd);
    return 0;
}
