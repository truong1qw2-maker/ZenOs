#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "zenos.h"

typedef struct { uint8_t bg, card_bg, cover_bg, fg, fg_mute, border, hair; } Theme;

int g_bm_page = 0;
int g_search_page = 0;

static void draw_topbar(Theme th, const char *time_buf, int batt, bool audio_on, int cur_tr) {
    if (g_view == VIEW_READER) {
        char bshort[64]; utf8_trunc((g_book_count > 0) ? g_books[g_cur_book].title : "ZenOS", bshort, sizeof(bshort), 14);
        draw_text(false, 7.6f, 36, 72, (int)g_sw - 340, th.fg_mute, bshort);
    } else {
        draw_text(false, 9.0f, 36, 72, 240, th.fg, time_buf);
    }

    if (audio_on && g_track_count > 0 && cur_tr >= 0 && cur_tr < g_track_count) {
        int px = ((int)g_sw - 500) / 2;
        draw_round_rect(px, 18, 500, 62, 31, g_dark_mode ? 0x26 : 0x11);
        draw_round_rect(px + 10, 27, 44, 44, 12, 0xEE);
        icon_music_note(px + 32, 49, 1, 0x16, 0xEE);
        char st[64]; utf8_trunc(g_tracks[cur_tr].title, st, sizeof(st), 18);
        draw_text(false, 7.2f, 35, px + 66, (int)g_sw - (px + 400), 0xF0, st);
        for (int d = 0; d < 6; d++) draw_circle(px + 412 + d * 14, 49, 4, (d % 2 == 0) ? 0xDD : 0x88);
    }

    if (g_view == VIEW_READER) {
        bool bmed = (g_book_count > 0 && bm_find(g_books[g_cur_book].path, g_cur_page) >= 0);
        draw_round_border((int)g_sw - 340, 24, 72, 52, 16, 2, g_font_panel ? th.fg : th.border, g_font_panel ? th.fg : th.card_bg);
        draw_text(false, 7.5f, 36, (int)g_sw - 322, 270, g_font_panel ? th.bg : th.fg, "Aa");
        draw_round_border((int)g_sw - 256, 24, 76, 52, 16, 2, g_hl_mode ? th.fg : th.border, g_hl_mode ? th.fg : th.card_bg);
        draw_text(false, 7.2f, 36, (int)g_sw - 242, 186, g_hl_mode ? th.bg : th.fg, "HL");
        char pinfo[28]; snprintf(pinfo, sizeof(pinfo), "%s%d/%d", bmed ? "*" : "", g_page_count > 0 ? g_cur_page + 1 : 0, g_page_count);
        draw_text(false, 7.2f, 36, (int)g_sw - 170, 36, bmed ? th.fg : th.fg_mute, pinfo);
    } else {
        char bstr[16]; snprintf(bstr, sizeof(bstr), "%d%%", batt);
        draw_text(false, 8.8f, 36, (int)g_sw - 270, 190, th.fg, bstr);
        icon_battery((int)g_sw - 180, 40, batt, th.fg, th.bg);
        icon_power((int)g_sw - 92, 50, 16, th.fg, th.bg);
    }
    draw_rect(72, 98, (int)g_sw - 144, 2, th.border);
}

static void draw_home(Theme th, int ty, int tm, int td, int today_m) {
    draw_round_border(72, 134, (int)g_sw - 144, 444, 6, 3, th.border, th.card_bg);
    draw_rect(72, 137, 380, 438, th.cover_bg);
    const char *raw_title = (g_book_count > 0) ? g_books[g_cur_book].title : "ZenOS v7";
    const char *btype = (g_book_count > 0) ? g_books[g_cur_book].ext : "TXT";
    char btitle[96]; utf8_trunc(raw_title, btitle, sizeof(btitle), 44);
    if (g_cover_buf && g_cover_w > 0 && g_cover_h > 0) {
        int ox = 76 + (372 - g_cover_w) / 2, oy = 140 + (432 - g_cover_h) / 2;
        gfx_blit_gray(g_cover_buf, g_cover_w, g_cover_h, ox, oy);
    } else {
        char ctitle[64]; utf8_trunc(raw_title, ctitle, sizeof(ctitle), 24);
        draw_text(true, 10.5f, 310, 92, (int)g_sw - 432, th.fg, ctitle);
    }
    draw_rect(452, 134, 3, 444, th.border);
    draw_round_border(72, 528, 108, 50, 2, 2, th.border, th.card_bg);
    draw_text(false, 7.6f, 538, 88, (int)g_sw - 170, th.fg, btype);

    draw_text(false, 8.6f, 168, 492, 96, th.fg_mute, "Tiếp tục đọc");
    draw_text(true, 16.5f, 224, 492, 96, th.fg, btitle);
    int pct = (g_page_count > 0) ? ((g_cur_page + 1) * 100 / g_page_count) : 0;
    char p_pct[24], p_cnt[48]; snprintf(p_pct, sizeof(p_pct), "%d%%", pct);
    snprintf(p_cnt, sizeof(p_cnt), "%d / %d trang", g_page_count > 0 ? g_cur_page + 1 : 0, g_page_count);
    draw_text(false, 8.8f, 466, 492, 400, th.fg, p_pct);
    draw_text(false, 8.6f, 466, 830, 96, th.fg_mute, p_cnt);
    draw_round_border(492, 524, 636, 15, 2, 2, th.border, th.hair);
    int fw = (g_page_count > 0) ? (632 * (g_cur_page + 1) / g_page_count) : 0;
    if (fw > 0) draw_rect(494, 526, fw, 11, th.fg);

    int cols[4] = {72, 364, 656, 948};
    const char *lbls[4] = {"Thư viện", "Âm nhạc", "Tìm kiếm", "Tiến trình đọc"};
    for (int i = 0; i < 4; i++) {
        int bx = cols[i], by = 640, cx = bx + 108, cy = by + 108;
        draw_round_border(bx, by, 216, 216, 34, 3, th.border, th.card_bg);
        if (i == 0) icon_bookshelf(cx, cy, th.fg, th.card_bg);
        else if (i == 1) icon_music_note(cx, cy, 2, th.fg, th.card_bg);
        else if (i == 2) icon_search(cx, cy, th.fg, th.card_bg);
        else icon_chart(cx, cy, th.fg);
        draw_text(false, 8.5f, by + 234, bx + 4, (int)g_sw - (bx + 216), th.fg, lbls[i]);
    }

    draw_round_border(72, 996, 528, 396, 36, 3, th.border, th.card_bg);
    draw_text(false, 11.0f, 1036, 112, 700, th.fg_mute, "Hôm nay");
    icon_clock(538, 1058, 22, th.fg_mute, th.card_bg);
    char mstr[24]; snprintf(mstr, sizeof(mstr), "%dp", today_m);
    draw_text(false, 26.0f, 1136, 112, 700, th.fg, mstr);
    int done_this_year = count_books_done_this_year();
    int yp = (g_year_goal > 0) ? (done_this_year * 100 / g_year_goal) : 0; if (yp > 100) yp = 100;
    char gsub[64]; snprintf(gsub, sizeof(gsub), "Mục tiêu năm: %d/%d cuốn (%d%%)", done_this_year, g_year_goal, yp);
    draw_text(false, 8.4f, 1306, 112, 650, th.fg_mute, gsub);

    draw_round_border(636, 996, 528, 396, 36, 3, th.border, th.card_bg);
    draw_text(false, 11.0f, 1036, 676, 180, th.fg_mute, "Chuỗi");
    icon_flame_3layer(1100, 1062, 54, th.fg, th.fg_mute, th.card_bg);
    int stk = stats_calc_streak(); char sstr[32]; snprintf(sstr, sizeof(sstr), "%d ngày", stk);
    draw_text(false, 22.0f, 1142, 676, 120, th.fg, sstr);
    int today_dn = ymd_to_days(ty, tm, td);
    for (int k = 0; k < 7; k++) {
        int cy2, cm2, cd2; days_to_ymd(today_dn - (6 - k), &cy2, &cm2, &cd2);
        bool rec = false, ok = is_day_ok(cy2, cm2, cd2, &rec);
        draw_circle(698 + k * 66, 1326, 20, ok ? (rec ? th.fg_mute : th.fg) : th.hair);
    }
}

static void draw_progress(Theme th, int ty, int tm, int td, int today_p, int today_m) {
    draw_round_rect(72, 132, 528, 76, 38, g_prog_tab == 0 ? th.fg : th.hair);
    draw_text(false, 9.2f, 152, 240, 680, g_prog_tab == 0 ? th.bg : th.fg, "Mục tiêu");
    draw_round_rect(636, 132, 528, 76, 38, g_prog_tab == 1 ? th.fg : th.hair);
    draw_text(false, 9.2f, 152, 825, 100, g_prog_tab == 1 ? th.bg : th.fg, "Chuỗi");

    if (g_prog_tab == 0) {
        int done_this_year = count_books_done_this_year();
        int yp = (g_year_goal > 0) ? (done_this_year * 100 / g_year_goal) : 0; if (yp > 100) yp = 100;
        draw_round_border(72, 232, 1092, 226, 26, 3, th.border, th.card_bg);
        char yt[64], yps[16]; snprintf(yt, sizeof(yt), "Mục tiêu năm %d: %d / %d cuốn", ty, done_this_year, g_year_goal);
        snprintf(yps, sizeof(yps), "%d%%", yp);
        draw_text(false, 9.0f, 258, 106, 260, th.fg, yt); draw_text(false, 11.0f, 252, 1020, 96, th.fg, yps);
        draw_round_rect(106, 324, 1024, 16, 8, th.hair); if (yp > 0) draw_round_rect(106, 324, 1024 * yp / 100, 16, 8, th.fg);
        draw_round_border(106, 370, 170, 62, 31, 2, th.border, th.card_bg); draw_text(false, 8.2f, 386, 148, 900, th.fg, "- 1 cuốn");
        draw_round_rect(296, 370, 170, 62, 31, 0x16); draw_text(false, 8.2f, 386, 338, 740, 0xF0, "+ 1 cuốn");
        if (g_book_count > 0) {
            bool done = is_book_done(g_books[g_cur_book].path);
            draw_round_border(680, 370, 450, 62, 31, 2, th.border, done ? th.fg : th.card_bg);
            draw_text(false, 8.0f, 386, 725, 110, done ? th.bg : th.fg, done ? "Đã xong (bấm để bỏ)" : "Đánh dấu xong cuốn này");
        }

        int dp = (g_day_goal > 0) ? (today_p * 100 / g_day_goal) : 0; if (dp > 100) dp = 100;
        draw_round_border(72, 480, 1092, 214, 26, 3, th.border, th.card_bg);
        char dt[80], dps[16]; snprintf(dt, sizeof(dt), "Hôm nay: %d / %d trang  •  %dp đọc", today_p, g_day_goal, today_m);
        snprintf(dps, sizeof(dps), "%d%%", dp);
        draw_text(false, 9.0f, 506, 106, 260, th.fg, dt); draw_text(false, 11.0f, 500, 1020, 96, th.fg, dps);
        draw_round_rect(106, 572, 1024, 16, 8, th.hair); if (dp > 0) draw_round_rect(106, 572, 1024 * dp / 100, 16, 8, th.fg);
        draw_round_border(106, 616, 150, 58, 29, 2, th.border, th.card_bg); draw_text(false, 8.2f, 630, 152, 920, th.fg, "- 5");
        draw_round_rect(276, 616, 150, 58, 29, 0x16); draw_text(false, 8.2f, 630, 322, 760, 0xF0, "+ 5");

        draw_text(false, 7.8f, 724, 72, 80, th.fg_mute, "CÁC CÂU ĐÃ HIGHLIGHT");
        int start_hl = g_hl_n - 1 - g_hl_page * 5, hy = 772;
        for (int k = 0; k < 5 && (start_hl - k) >= 0; k++) {
            int idx = start_hl - k;
            draw_rect(72, hy, 1092, 2, th.hair);
            char bshort[48], meta[96], hshort[160];
            utf8_trunc(g_hls[idx].book, bshort, sizeof(bshort), 28);
            snprintf(meta, sizeof(meta), "%s  •  Trang %d", bshort, g_hls[idx].page + 1);
            draw_text(false, 7.4f, hy + 14, 72, 200, th.fg_mute, meta);
            draw_round_border(1070, hy + 10, 94, 40, 14, 2, th.border, th.card_bg);
            draw_text(false, 7.0f, hy + 18, 1094, 80, th.fg_mute, "Xóa");
            utf8_trunc(g_hls[idx].text, hshort, sizeof(hshort), 66);
            draw_text(true, 9.8f, hy + 56, 72, 96, th.fg, hshort);
            hy += 132;
        }
        if (g_hl_n == 0) draw_text(false, 9.0f, 800, 72, 96, th.fg_mute, "Chưa có câu Highlight nào.");
        draw_pager(g_hl_page, g_hl_n, 5, th.fg, th.border, th.card_bg);
    } else {
        int stk = stats_calc_streak(), today_dn = ymd_to_days(ty, tm, td), wk_days = 0, wk_secs = 0, wk_pages = 0;
        for (int k = 0; k < 7; k++) {
            int cy, cm, cd; days_to_ymd(today_dn - k, &cy, &cm, &cd);
            DayRec *r = find_or_add_day(cy, cm, cd, false);
            if (r && (r->active || r->recovered)) { wk_days++; wk_secs += r->secs; wk_pages += r->pages; }
        }
        draw_round_border(72, 238, 528, 166, 24, 3, th.border, th.card_bg);
        icon_flame_3layer(136, 320, 66, th.fg, th.fg_mute, th.card_bg);
        draw_text(false, 8.0f, 264, 200, 660, th.fg_mute, "Chuỗi hiện tại");
        char stks[32]; snprintf(stks, sizeof(stks), "%d ngày", stk); draw_text(false, 13.5f, 314, 200, 660, th.fg, stks);

        draw_round_border(636, 238, 528, 166, 24, 3, th.border, th.card_bg);
        draw_text(false, 8.0f, 264, 670, 96, th.fg_mute, "Tổng kết tuần này");
        char wks[48]; snprintf(wks, sizeof(wks), "%d/7 ngày • %dp • %d tr", wk_days, wk_secs / 60, wk_pages);
        draw_text(false, 9.5f, 322, 670, 96, th.fg, wks);

        int used = get_rec_used(ty, tm), left = 3 - used; if (left < 0) left = 0;
        int my, mm, md; bool has_miss = stats_find_missed(&my, &mm, &md);
        draw_round_border(72, 428, 1092, 128, 22, 2, th.border, th.hair);
        char rtitle[80], rsub[80];
        if (has_miss && left > 0) snprintf(rtitle, sizeof(rtitle), "Mất chuỗi ngày %02d/%02d", md, mm);
        else snprintf(rtitle, sizeof(rtitle), has_miss ? "Đã hết lượt khôi phục tháng" : "Chuỗi tự động đang nguyên vẹn");
        snprintf(rsub, sizeof(rsub), "Khôi phục tháng %02d: còn %d / 3 lượt", tm, left);
        draw_text(false, 8.6f, 448, 102, 420, th.fg, rtitle); draw_text(false, 7.6f, 496, 102, 420, th.fg_mute, rsub);
        if (has_miss && left > 0) { draw_round_rect(820, 456, 316, 72, 36, 0x16); draw_text(false, 8.4f, 474, 868, 120, 0xF0, "Khôi phục chuỗi"); }

        draw_round_border(72, 578, 1092, 636, 26, 3, th.border, th.card_bg);
        char mhdr[48]; snprintf(mhdr, sizeof(mhdr), "Tháng %02d / %d", tm, ty);
        draw_text(false, 9.5f, 606, 112, 400, th.fg, mhdr);
        draw_text(false, 7.4f, 612, 740, 100, th.fg_mute, "Tự động khi mở sách");
        int dm = days_in_month(ty, tm), cal_y = 682;
        for (int d = 1; d <= dm; d++) {
            int c = (d - 1) % 7, r = (d - 1) / 7, cx = 160 + c * 150, cy = cal_y + r * 98 + 44;
            bool rec = false, ok = is_day_ok(ty, tm, d, &rec);
            if (ok) { draw_circle(cx, cy, 34, rec ? th.fg_mute : th.fg); icon_flame_3layer(cx, cy, 42, th.bg, th.fg_mute, th.fg); }
            else { draw_circle(cx, cy, 34, th.hair); char ds[8]; snprintf(ds, sizeof(ds), "%d", d); draw_text(false, 7.5f, cy - 18, cx - 14, (int)g_sw - (cx + 22), th.fg_mute, ds); }
        }

        int pm = (tm == 1) ? 12 : (tm - 1), py = (tm == 1) ? (ty - 1) : ty;
        int cur_md = 0, cur_mp = 0, prev_md = 0, prev_mp = 0;
        for (int i = 0; i < g_day_n; i++) {
            if (g_days[i].y == ty && g_days[i].m == tm && (g_days[i].active || g_days[i].recovered)) { cur_md++; cur_mp += g_days[i].pages; }
            if (g_days[i].y == py && g_days[i].m == pm && (g_days[i].active || g_days[i].recovered)) { prev_md++; prev_mp += g_days[i].pages; }
        }
        draw_round_border(72, 1236, 1092, 224, 24, 2, th.border, th.card_bg);
        draw_text(false, 8.8f, 1262, 104, 100, th.fg, "Đánh giá & So sánh tháng");
        char cmp1[96], cmp2[96];
        snprintf(cmp1, sizeof(cmp1), "Tháng %02d: %d ngày (%d trang)  •  Tháng %02d: %d ngày (%d trang)", tm, cur_md, cur_mp, pm, prev_md, prev_mp);
        snprintf(cmp2, sizeof(cmp2), "%s", (cur_mp >= prev_mp) ? "Đánh giá: Tốt hơn hoặc bằng tháng trước!" : "Đánh giá: Ít hơn tháng trước, đọc thêm nhé!");
        draw_text(false, 8.0f, 1320, 104, 100, th.fg_mute, cmp1); draw_text(false, 8.2f, 1380, 104, 100, th.fg, cmp2);
    }
}

static void draw_search(Theme th) {
    draw_text(true, 18.0f, 126, 72, 560, th.fg, "Tìm kiếm");
    draw_round_border(650, 132, 240, 64, 32, 2, th.border, g_search_scope == 0 ? th.fg : th.card_bg);
    draw_text(false, 8.0f, 148, 695, 360, g_search_scope == 0 ? th.bg : th.fg, "Tên sách");
    draw_round_border(914, 132, 250, 64, 32, 2, th.border, g_search_scope == 1 ? th.fg : th.card_bg);
    draw_text(false, 8.0f, 148, 956, 90, g_search_scope == 1 ? th.bg : th.fg, "Trong sách");

    draw_round_border(72, 226, 1092, 88, 20, 3, th.border, th.card_bg);
    draw_text(false, 9.5f, 248, 100, 320, g_search_q[0] ? th.fg : th.fg_mute, g_search_q[0] ? g_search_q : "Gõ từ khóa Telex...");
    draw_round_rect(950, 240, 194, 60, 16, g_telex_on ? th.fg : th.hair);
    draw_text(false, 7.6f, 254, 976, 110, g_telex_on ? th.bg : th.fg, g_telex_on ? "Telex: BẬT" : "Telex: TẮT");

    int ry = 340, tot_res = 0;
    if (g_search_scope == 0) {
        int matched = 0, shown = 0;
        for (int i = 0; i < g_book_count; i++) {
            if (g_search_q[0] && !contains_case_insensitive(g_books[i].title, g_search_q)) continue;
            if (matched >= g_search_page * 5 && shown < 5) {
                char tshort[64]; utf8_trunc(g_books[i].title, tshort, sizeof(tshort), 38);
                draw_rect(72, ry, 1092, 2, th.hair);
                draw_text(true, 11.5f, ry + 28, 72, 220, th.fg, tshort);
                draw_text(false, 7.5f, ry + 36, (int)g_sw - 190, 90, th.fg_mute, g_books[i].ext);
                ry += 110; shown++;
            }
            matched++;
        }
        tot_res = matched;
        if (tot_res == 0) draw_text(false, 8.8f, 360, 72, 100, th.fg_mute, "Không tìm thấy sách phù hợp.");
    } else if (reader_search_active()) {
        int done = 0, total = 0;
        reader_search_progress(&done, &total);
        draw_text(false, 9.0f, 372, 112, 920, th.fg, "Đang tìm trong sách...");
        if (total > 0) {
            char progress[64];
            snprintf(progress, sizeof(progress), "%d / %d trang", done, total);
            draw_text(false, 8.0f, 422, 112, 920, th.fg_mute, progress);
            int fill = (int)((long long)1084 * done / total);
            draw_round_border(72, 466, 1092, 20, 10, 2, th.border, th.card_bg);
            if (fill > 0) draw_round_rect(76, 470, fill, 12, 6, th.fg);
        }
        draw_round_border(490, 540, 256, 64, 32, 2, th.border, th.card_bg);
        draw_text(false, 8.8f, 556, 570, 196, th.fg, "Hủy tìm kiếm");
    } else {
        tot_res = g_hit_n;
        if (reader_search_cancelled()) {
            int done = 0, total = 0;
            char status[96];
            reader_search_progress(&done, &total);
            snprintf(status, sizeof(status), "Đã dừng tại %d / %d trang; hiển thị kết quả đã tìm.", done, total);
            draw_text(false, 7.4f, 318, 72, 1092, th.fg_mute, status);
            ry = 354;
        }
        int st = g_search_page * 5;
        for (int k = 0; k < 5 && (st + k) < g_hit_n; k++) {
            draw_rect(72, ry, 1092, 2, th.hair);
            draw_text(false, 8.4f, ry + 32, 72, 100, th.fg, g_hits[st + k].snippet);
            ry += 110;
        }
        if (g_hit_n == 0) draw_text(false, 8.8f, 360, 72, 100, th.fg_mute, "Gõ từ khóa rồi bấm nút 'Tìm' ở góc phải bàn phím.");
    }

    int tot_sp = (tot_res + 4) / 5; if (tot_sp < 1) tot_sp = 1;
    if (!reader_search_active() && tot_sp > 1) {
        draw_round_border(72, 916, 180, 62, 31, 2, th.border, th.card_bg);
        draw_text(false, 8.2f, 931, 114, 960, th.fg, "‹ Trước");
        char sps[32]; snprintf(sps, sizeof(sps), "Trang %d / %d", g_search_page + 1, tot_sp);
        draw_text(false, 8.2f, 931, 520, 480, th.fg_mute, sps);
        draw_round_border(984, 916, 180, 62, 31, 2, th.border, th.card_bg);
        draw_text(false, 8.2f, 931, 1034, 90, th.fg, "Sau ›");
    }

    draw_round_rect(42, 1040, 1152, 520, 24, th.hair);
    const char *r1 = g_kb_shift ? "QWERTYUIOP" : "qwertyuiop", *r2 = g_kb_shift ? "ASDFGHJKL" : "asdfghjkl", *r3 = g_kb_shift ? "ZXCVBNM" : "zxcvbnm";
    for (int k = 0; k < 10; k++) { int kx = 58 + k * 112; char s[2] = {r1[k], 0}; draw_round_border(kx, 1064, 102, 100, 16, 2, th.border, th.card_bg); draw_text(false, 10.5f, 1092, kx + 34, (int)g_sw - (kx + 90), th.fg, s); }
    for (int k = 0; k < 9; k++)  { int kx = 114 + k * 112; char s[2] = {r2[k], 0}; draw_round_border(kx, 1184, 102, 100, 16, 2, th.border, th.card_bg); draw_text(false, 10.5f, 1212, kx + 34, (int)g_sw - (kx + 90), th.fg, s); }
    draw_round_border(58, 1304, 120, 100, 16, 2, th.border, g_kb_shift ? 0x16 : th.card_bg);
    draw_text(false, 8.8f, 1334, 80, (int)g_sw - 170, g_kb_shift ? 0xF0 : th.fg, "⇧ Hoa");
    for (int k = 0; k < 7; k++)  { int kx = 192 + k * 96; char s[2] = {r3[k], 0}; draw_round_border(kx, 1304, 88, 100, 16, 2, th.border, th.card_bg); draw_text(false, 10.0f, 1334, kx + 28, (int)g_sw - (kx + 80), th.fg, s); }
    draw_round_border(876, 1304, 300, 100, 16, 2, th.border, th.card_bg); draw_text(false, 9.2f, 1334, 954, 80, th.fg, "Xóa ⌫");
    draw_round_border(58, 1424, 560, 100, 16, 2, th.border, th.card_bg); draw_text(false, 9.2f, 1454, 270, 620, th.fg, "Cách");
    draw_round_border(634, 1424, 250, 100, 16, 2, th.border, th.card_bg); draw_text(false, 9.0f, 1454, 686, 360, th.fg, "Xóa hết");
    draw_round_rect(900, 1424, 276, 100, 16, 0x16); draw_text(false, 9.5f, 1454, 996, 80, 0xF0, "Tìm");
}

static void draw_reader(Theme th) {
    if (reader_has_doc()) {
        int pw = 0, ph = 0;
        const uint8_t *page_raw = mupdf_render_box_cached(g_cur_page, 1140, 1440, &pw, &ph, g_dark_mode, true);
        if (page_raw) {
            g_last_ox = 48 + (1140 - pw) / 2;
            g_last_oy = 112 + (1440 - ph) / 2;
            gfx_blit_gray(page_raw, pw, ph, g_last_ox, g_last_oy);
        }
    } else if (g_book_count > 0 && g_book_open_err) {
        draw_text(true, 13.5f, 300, 96, 96, th.fg_mute, "Không thể mở file sách này (định dạng lỗi hoặc có DRM).");
    } else {
        draw_text(true, 13.5f, 300, 96, 96, th.fg_mute, "Hãy chép sách vào thư mục books/ trên Kindle.");
    }

    if (g_font_panel) {
        draw_round_border(72, 112, 1092, 540, 26, 3, th.border, th.card_bg);
        char fsz[48]; snprintf(fsz, sizeof(fsz), "Cỡ chữ:  %.1f pt", (float)g_font_pt10 / 10.0f);
        draw_text(false, 8.8f, 148, 112, 520, th.fg, fsz);
        draw_round_border(740, 134, 170, 64, 32, 2, th.border, th.card_bg); draw_text(false, 9.0f, 148, 796, 360, th.fg, "A −");
        draw_round_rect(936, 134, 170, 64, 32, 0x16); draw_text(false, 9.0f, 148, 992, 120, 0xF0, "A +");

        draw_text(false, 8.8f, 246, 112, 680, th.fg, "Phông chữ:");
        draw_round_border(440, 232, 310, 66, 33, 2, th.border, g_font_family == 0 ? 0x16 : th.card_bg);
        draw_text(true, 8.8f, 248, 515, 520, g_font_family == 0 ? 0xF0 : th.fg, "Có chân");
        draw_round_border(776, 232, 330, 66, 33, 2, th.border, g_font_family == 1 ? 0x16 : th.card_bg);
        draw_text(false, 8.8f, 248, 838, 140, g_font_family == 1 ? 0xF0 : th.fg, "Không chân");

        draw_text(false, 8.8f, 344, 112, 680, th.fg, "Lề trang:");
        const char *ml[3] = {"Hẹp", "Vừa", "Rộng"}; int mv[3] = {4, 10, 18};
        for (int i = 0; i < 3; i++) {
            bool on = (g_margin_pt == mv[i]);
            draw_round_border(440 + i * 228, 330, 210, 64, 32, 2, th.border, on ? 0x16 : th.card_bg);
            draw_text(false, 8.4f, 346, 510 + i * 228, 120, on ? 0xF0 : th.fg, ml[i]);
        }

        draw_text(false, 8.8f, 442, 112, 680, th.fg, "Giãn dòng:");
        const char *ll[3] = {"Gọn", "Vừa", "Thoáng"}; int lv[3] = {12, 15, 18};
        for (int i = 0; i < 3; i++) {
            bool on = (g_line_h10 == lv[i]);
            draw_round_border(440 + i * 228, 428, 210, 64, 32, 2, th.border, on ? 0x16 : th.card_bg);
            draw_text(false, 8.4f, 444, 496 + i * 228, 120, on ? 0xF0 : th.fg, ll[i]);
        }

        draw_round_border(112, 540, 480, 74, 37, 2, th.border, th.card_bg);
        draw_text(false, 8.8f, 558, 224, 680, th.fg, "Mục lục & Ghim trang");
        bool bmed = (g_book_count > 0 && bm_find(g_books[g_cur_book].path, g_cur_page) >= 0);
        draw_round_border(630, 540, 476, 74, 37, 2, th.border, bmed ? 0x16 : th.card_bg);
        draw_text(false, 8.8f, 558, 725, 130, bmed ? 0xF0 : th.fg, bmed ? "Đã ghim trang này" : "Ghim trang này");
    } else if (g_toc_open) {
        draw_rect(0, 100, (int)g_sw, (int)g_sh - 160, th.bg);
        draw_round_rect(72, 126, 400, 68, 34, g_toc_tab == 0 ? th.fg : th.hair);
        draw_text(false, 8.6f, 142, 188, 800, g_toc_tab == 0 ? th.bg : th.fg, "Mục lục");
        draw_round_rect(496, 126, 400, 68, 34, g_toc_tab == 1 ? th.fg : th.hair);
        draw_text(false, 8.6f, 142, 588, 400, g_toc_tab == 1 ? th.bg : th.fg, "Trang đã ghim");
        draw_round_border(964, 126, 200, 68, 34, 2, th.border, th.card_bg);
        draw_text(false, 8.6f, 142, 1020, 90, th.fg, "Đóng");

        if (g_toc_tab == 0) {
            int st = g_toc_page * 9, ly = 236;
            for (int k = 0; k < 9 && (st + k) < g_toc_n; k++) {
                int idx = st + k;
                char tshort[72]; utf8_trunc(g_tocs[idx].title, tshort, sizeof(tshort), 40);
                draw_rect(72, ly, 1092, 2, th.hair);
                draw_text(true, 11.2f, ly + 30, 72, 220, th.fg, tshort);
                char ps[16]; snprintf(ps, sizeof(ps), "tr. %d", g_tocs[idx].page + 1);
                draw_text(false, 8.0f, ly + 40, (int)g_sw - 190, 80, th.fg_mute, ps);
                ly += 126;
            }
            if (g_toc_n == 0) draw_text(false, 9.2f, 300, 72, 96, th.fg_mute, "Sách này không có mục lục nhúng sẵn.");
            draw_pager(g_toc_page, g_toc_n, 9, th.fg, th.border, th.card_bg);
        } else {
            int ly = 236, matched = 0, shown = 0;
            for (int i = g_bm_n - 1; i >= 0; i--) {
                if (g_book_count > 0 && strcmp(g_bms[i].path, g_books[g_cur_book].path) != 0) continue;
                if (matched >= g_bm_page * 9 && shown < 9) {
                    char bshort[64], bms[96];
                    utf8_trunc(g_bms[i].book, bshort, sizeof(bshort), 32);
                    snprintf(bms, sizeof(bms), "%s  —  Trang %d", bshort, g_bms[i].page + 1);
                    draw_rect(72, ly, 1092, 2, th.hair);
                    draw_text(true, 11.5f, ly + 34, 72, 120, th.fg, bms);
                    ly += 126; shown++;
                }
                matched++;
            }
            if (matched == 0) draw_text(false, 9.2f, 300, 72, 96, th.fg_mute, "Chưa ghim trang nào trong cuốn này.");
            draw_pager(g_bm_page, matched, 9, th.fg, th.border, th.card_bg);
        }
    }
}

static void draw_music(Theme th, bool audio_on, int cur_tr, int tr_pct, int tr_dur) {
    if (g_playlist_open) {
        draw_text(true, 19.0f, 140, 72, 340, th.fg, "Nhạc trong máy");
        draw_round_border((int)g_sw - 270, 144, 198, 68, 34, 3, th.border, th.card_bg);
        draw_text(false, 8.8f, 160, (int)g_sw - 216, 80, th.fg, "Đóng");
        int st = g_music_page * 9, ly = 266;
        for (int k = 0; k < 9 && (st + k) < g_track_count; k++) {
            int i = st + k;
            draw_rect(72, ly, (int)g_sw - 144, 2, th.hair);
            bool ic = (audio_on && i == cur_tr);
            if (ic) draw_circle(92, ly + 62, 8, th.fg);
            char tshort[64]; utf8_trunc(g_tracks[i].title, tshort, sizeof(tshort), 36);
            draw_text(true, 12.2f, ly + 32, ic ? 120 : 72, 160, th.fg, tshort);
            draw_heart((int)g_sw - 104, ly + 62, 16, g_tracks[i].fav, th.fg, th.bg);
            ly += 124;
        }
        draw_rect(72, ly, (int)g_sw - 144, 2, th.hair);
        if (g_track_count == 0) draw_text(false, 9.2f, 320, 72, 80, th.fg_mute, "Thư mục /music đang trống.");
        draw_pager(g_music_page, g_track_count, 9, th.fg, th.border, th.card_bg);
        return;
    }
    draw_text(false, 8.0f, 144, 72, 400, th.fg_mute, "THƯ MỤC /MUSIC");
    draw_round_border((int)g_sw - 320, 128, 248, 64, 32, 2, th.border, th.card_bg);
    draw_text(false, 8.2f, 144, (int)g_sw - 278, 80, th.fg, "Danh sách");
    draw_round_border(298, 224, 640, 640, 86, 9, th.fg, th.card_bg);
    draw_ring(618, 520, 140, 4, th.border); draw_ring(618, 520, 36, 4, th.border); draw_ring(618, 520, 92, 2, th.fg_mute);
    char dur_str[48];
    if (g_track_count > 0 && tr_dur > 0 && cur_tr >= 0 && cur_tr < g_track_count) {
        const char *ext = g_tracks[cur_tr].ext[0] ? g_tracks[cur_tr].ext : "AUDIO";
        snprintf(dur_str, sizeof(dur_str), "%s • %02d:%02d", ext, tr_dur / 60, tr_dur % 60);
    } else {
        snprintf(dur_str, sizeof(dur_str), "%d BÀI HÁT", g_track_count);
    }
    draw_text(false, 7.8f, 796, 520, 360, th.fg_mute, dur_str);
    const char *tn = (g_track_count > 0 && cur_tr >= 0 && cur_tr < g_track_count) ? g_tracks[cur_tr].title : "Chưa có bài hát";
    char tn_short[64]; utf8_trunc(tn, tn_short, sizeof(tn_short), 28);
    draw_text(true, 15.0f, 906, 228, 320, th.fg, tn_short);
    draw_text(false, 9.0f, 974, 228, 320, th.fg_mute, audio_on ? "Đang phát qua Bluetooth" : "Chạm nút giữa để phát nhạc");
    draw_heart(974, 954, 24, (g_track_count > 0 && cur_tr >= 0 && cur_tr < g_track_count) ? g_tracks[cur_tr].fav : false, th.fg, th.bg);
    draw_rect(228, 1054, 780, 7, th.fg);
    if (tr_pct < 0) tr_pct = 0;
    if (tr_pct > 100) tr_pct = 100;
    draw_circle(228 + (780 * tr_pct / 100), 1057, 15, th.fg);
    int cy = 1168;
    icon_shuffle(266, cy, g_shuffle ? th.fg : th.fg_mute);
    draw_tri_left(414, cy, 18, 26, th.fg); draw_tri_left(444, cy, 18, 26, th.fg);
    draw_circle(618, cy, 56, th.fg);
    if (audio_on) { draw_rect(598, cy - 20, 12, 40, th.bg); draw_rect(626, cy - 20, 12, 40, th.bg); }
    else draw_tri_right(624, cy, 22, 30, th.bg);
    draw_tri_right(792, cy, 18, 26, th.fg); draw_tri_right(822, cy, 18, 26, th.fg);
    icon_repeat(970, cy, g_repeat ? th.fg : th.fg_mute, th.bg);
    static const int wh[27] = {46,84,60,118,96,42,74,108,54,88,124,62,78,104,48,92,126,64,82,110,50,86,102,58,90,114,48};
    for (int i = 0; i < 27; i++) draw_round_rect(228 + i * 29, 1368 - wh[i] / 2, 12, wh[i], 6, th.fg);
}

static void draw_curtain(Theme th, const char *time_buf, int batt, bool audio_on, int cur_tr, bool bt_conn) {
    uint8_t c_bg = g_dark_mode ? 0x1A : 0xF4, c_card = g_dark_mode ? 0x24 : 0xFF;
    draw_rect(0, 0, (int)g_sw, 1140, c_bg); draw_rect(0, 1140, (int)g_sw, 4, th.border);
    int cx4[4] = {200, 478, 756, 1034}; const char *q_lbls[4] = {"Chế độ Đêm", "Bluetooth", "Kho nhạc", "Thoát nhanh"};
    for (int i = 0; i < 4; i++) {
        bool on = (i == 0 && g_dark_mode) || (i == 1 && bt_conn) || (i == 2 && audio_on);
        uint8_t cc = on ? 0x16 : (g_dark_mode ? 0x33 : 0xD5), ic = on ? 0xF0 : th.fg;
        draw_circle(cx4[i], 110, 62, cc);
        if (i == 0) icon_moon(cx4[i], 110, 26, ic, cc); else if (i == 1) icon_bt(cx4[i], 110, 52, ic);
        else if (i == 2) icon_music_note(cx4[i], 110, 1, ic, cc); else icon_power(cx4[i], 110, 22, ic, cc);
        draw_text(false, 8.2f, 186, cx4[i] - 80, (int)g_sw - (cx4[i] + 95), th.fg, q_lbls[i]);
    }
    draw_round_rect(72, 252, (int)g_sw - 144, 254, 30, 0x16);
    const char *ns = (g_track_count > 0 && cur_tr >= 0 && cur_tr < g_track_count) ? g_tracks[cur_tr].title : "Chưa có nhạc";
    char ns_short[64]; utf8_trunc(ns, ns_short, sizeof(ns_short), 32);
    draw_text(false, 7.2f, 278, 108, 420, 0xAA, audio_on ? "ĐANG PHÁT QUA BLUETOOTH" : "ĐÃ TẠM DỪNG");
    draw_text(true, 11.5f, 316, 108, 420, 0xF0, ns_short);
    draw_round_border(850, 280, 76, 76, 38, 2, 0x66, 0x16); draw_rect(874, 304, 4, 28, 0xF4); draw_tri_left(894, 318, 14, 18, 0xF4);
    draw_circle(990, 318, 38, 0xF4);
    if (audio_on) { draw_rect(978, 304, 8, 28, 0x16); draw_rect(994, 304, 8, 28, 0x16); } else draw_tri_right(994, 318, 15, 22, 0x16);
    draw_round_border(1054, 280, 76, 76, 38, 2, 0x66, 0x16); draw_tri_right(1086, 318, 14, 18, 0xF4); draw_rect(1106, 304, 4, 28, 0xF4);
    draw_rect(108, 392, (int)g_sw - 216, 2, 0x33);
    icon_speaker(128, 448, 0xF4); char vstr[16]; snprintf(vstr, sizeof(vstr), "%d%%", g_volume);
    draw_text(false, 8.5f, 430, 174, 80, 0xF0, vstr);
    draw_round_border(280, 420, 72, 56, 28, 2, 0x66, 0x24); icon_minus(316, 448, 0xF4);
    draw_round_rect(380, 439, 640, 18, 9, 0x3A); draw_round_rect(380, 439, 640 * g_volume / 100, 18, 9, 0xF4);
    draw_round_border(1048, 420, 72, 56, 28, 2, 0x66, 0x24); icon_plus(1084, 448, 0xF4);

    draw_round_border(72, 534, (int)g_sw - 144, 190, 26, 2, th.hair, c_card); icon_sun(122, 578, th.fg);
    char lstr[32]; snprintf(lstr, sizeof(lstr), "Độ sáng: %d / 24", g_brightness); draw_text(false, 8.8f, 558, 162, 80, th.fg, lstr);
    draw_round_border(108, 634, 76, 58, 29, 3, th.border, c_card); icon_minus(146, 663, th.fg);
    draw_round_rect(212, 653, 796, 20, 10, th.hair); if (g_brightness > 0) draw_round_rect(212, 653, 796 * g_brightness / 24, 20, 10, th.fg);
    draw_round_rect(1036, 634, 76, 58, 29, 0x16); icon_plus(1074, 663, 0xF4);

    draw_round_border(72, 748, (int)g_sw - 144, 190, 26, 2, th.hair, c_card); icon_moon(122, 792, 16, th.fg, c_card);
    char wstr[36]; snprintf(wstr, sizeof(wstr), "Độ vàng (Đèn ấm): %d / 24", g_warmth); draw_text(false, 8.8f, 772, 162, 80, th.fg, wstr);
    draw_round_border(108, 848, 76, 58, 29, 3, th.border, c_card); icon_minus(146, 877, th.fg);
    draw_round_rect(212, 867, 796, 20, 10, th.hair); if (g_warmth > 0) draw_round_rect(212, 867, 796 * g_warmth / 24, 20, 10, th.fg);
    draw_round_rect(1036, 848, 76, 58, 29, 0x16); icon_plus(1074, 877, 0xF4);

    draw_rect(72, 982, (int)g_sw - 144, 2, th.hair);
    draw_line(92, 1068, 122, 1044, 5, th.fg); draw_line(122, 1044, 152, 1068, 5, th.fg);
    char fstr[64]; snprintf(fstr, sizeof(fstr), "%s  •  Pin %d%%", time_buf, batt);
    draw_text(false, 9.0f, 1042, (int)g_sw - 390, 72, th.fg_mute, fstr);
}

void render_ui(bool full_flash) {
    Theme th = {
        .bg = g_dark_mode ? (g_view == VIEW_READER ? 0x00 : 0x14) : (g_view == VIEW_READER ? 0xFF : 0xF4),
        .card_bg = g_dark_mode ? 0x1E : 0xF9, .cover_bg = g_dark_mode ? 0x26 : 0xEE,
        .fg = g_dark_mode ? 0xEE : 0x11, .fg_mute = g_dark_mode ? 0x99 : 0x55,
        .border = g_dark_mode ? 0x88 : 0x22, .hair = g_dark_mode ? 0x38 : 0xDF
    };

    gfx_begin_frame(th.bg);

    char time_buf[16]; time_t now = time(NULL); struct tm *tm_now = localtime(&now);
    snprintf(time_buf, sizeof(time_buf), "%02d:%02d", tm_now ? tm_now->tm_hour : 0, tm_now ? tm_now->tm_min : 0);
    int batt = read_battery_fast();
    int ty, tm, td; today_ymd(&ty, &tm, &td);
    DayRec *trec = find_or_add_day(ty, tm, td, false);
    int today_p = trec ? trec->pages : 0, today_m = trec ? (trec->secs / 60) : 0;

    bool audio_on = false; int cur_tr = 0, tr_pct = 0, tr_dur = 0;
    audio_get_state(&audio_on, &cur_tr, &tr_pct, &tr_dur);

    BTDev bt_devs[MAX_BT_DEVS];
    bool bt_conn = false, bt_busy = false;
    int bt_cnt = bt_get_snapshot(bt_devs, MAX_BT_DEVS, &bt_conn, &bt_busy);

    draw_topbar(th, time_buf, batt, audio_on, cur_tr);

    if (g_view == VIEW_HOME) draw_home(th, ty, tm, td, today_m);
    else if (g_view == VIEW_PROGRESS) draw_progress(th, ty, tm, td, today_p, today_m);
    else if (g_view == VIEW_SEARCH) draw_search(th);
    else if (g_view == VIEW_LIBRARY) {
        draw_text(false, 7.8f, 134, 72, 80, th.fg_mute, "KHO SÁCH (EPUB / PDF / CBZ / TXT)");
        draw_text(true, 21.0f, 180, 72, 80, th.fg, "Thư viện sách");
        int start = g_lib_page * 9, ly = 320;
        for (int k = 0; k < 9 && (start + k) < g_book_count; k++) {
            int i = start + k;
            char tshort[64]; utf8_trunc(g_books[i].title, tshort, sizeof(tshort), 38);
            draw_rect(72, ly, (int)g_sw - 144, 2, th.hair);
            draw_text(true, 12.2f, ly + 32, 72, 260, th.fg, tshort);
            draw_text(false, 7.5f, ly + 42, (int)g_sw - 210, 120, th.fg_mute, g_books[i].ext);
            icon_chevron((int)g_sw - 96, ly + 62, true, th.fg_mute);
            ly += 124;
        }
        draw_rect(72, ly, (int)g_sw - 144, 2, th.hair);
        if (g_book_count == 0) draw_text(false, 9.5f, 380, 72, 80, th.fg_mute, "Chưa có sách. Hãy chép file vào thư mục books/.");
        draw_pager(g_lib_page, g_book_count, 9, th.fg, th.border, th.card_bg);
    } else if (g_view == VIEW_READER) draw_reader(th);
    else if (g_view == VIEW_MUSIC) draw_music(th, audio_on, cur_tr, tr_pct, tr_dur);
    else if (g_view == VIEW_BT) {
        draw_text(false, 7.8f, 138, 72, 80, th.fg_mute, "BLUETOOTH (BTFD)");
        draw_text(true, 21.0f, 184, 72, 80, th.fg, bt_busy ? "Đang kết nối Bluetooth..." : "Tai nghe không dây");
        draw_round_rect(72, 316, 524, 88, 44, 0x16); draw_text(false, 9.5f, 340, 155, 80, 0xF0, "Bật & Kết nối lại");
        draw_round_border(640, 316, 524, 88, 44, 3, th.border, th.card_bg); draw_text(false, 9.5f, 340, 795, 80, th.fg, "Tắt Bluetooth");
        draw_text(false, 7.8f, 464, 72, 80, th.fg_mute, "THIẾT BỊ ĐÃ GHÉP ĐÔI (CHẠM ĐỂ KẾT NỐI)");
        int by = 524;
        for (int i = 0; i < bt_cnt && i < 6; i++) {
            char dshort[64]; utf8_trunc(bt_devs[i].name, dshort, sizeof(dshort), 38);
            draw_rect(72, by, (int)g_sw - 144, 2, th.hair);
            draw_text(true, 12.2f, by + 20, 72, 200, th.fg, dshort);
            draw_text(false, 7.5f, by + 84, 72, 200, th.fg_mute, bt_devs[i].mac);
            icon_chevron((int)g_sw - 96, by + 64, true, th.fg_mute); by += 136;
        }
        if (bt_cnt == 0) draw_text(false, 9.2f, 548, 72, 80, th.fg_mute, "Chưa thấy tai nghe đã lưu.");
    }

    draw_round_rect(428, 1608, 380, 12, 6, th.fg);
    if (g_curtain_open) draw_curtain(th, time_buf, batt, audio_on, cur_tr, bt_conn);

    gfx_flush_dirty();

    if (g_fbfd >= 0) {
        FBInkConfig ref_cfg = {0}; ref_cfg.is_flashing = full_flash;
        fbink_refresh(g_fbfd, 0, 0, g_sw, g_sh, &ref_cfg);
    }
}
