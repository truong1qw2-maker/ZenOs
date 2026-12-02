#define _GNU_SOURCE
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "mupdf/fitz.h"
#include "zenos.h"

static fz_context *g_fz = NULL;
static fz_document *g_doc = NULL;

BookItem g_books[MAX_BOOKS];
int g_book_count = 0, g_page_count = 0, g_cur_book = 0, g_cur_page = 0;
uint8_t *g_cover_buf = NULL;
int g_cover_w = 0, g_cover_h = 0, g_last_ox = 48, g_last_oy = 112;
TocItem g_tocs[MAX_TOC];
int g_toc_n = 0;

char g_search_q[96] = "";
bool g_telex_on = true, g_kb_shift = false;
int g_search_scope = 0;
SearchHit g_hits[MAX_SEARCH_HITS];
int g_hit_n = 0;

static fz_matrix g_last_ctm;

void reader_init(void) {
    g_fz = fz_new_context(NULL, NULL, 64 << 20);
    if (g_fz) fz_register_document_handlers(g_fz);
}

void reader_cleanup(void) {
    free(g_cover_buf); g_cover_buf = NULL;
    if (g_doc && g_fz) { fz_drop_document(g_fz, g_doc); g_doc = NULL; }
    if (g_fz) { fz_drop_context(g_fz); g_fz = NULL; }
}

bool reader_has_doc(void) { return (g_doc != NULL && g_page_count > 0); }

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

void load_books(void) {
    g_book_count = 0;
    scan_book_dir("/mnt/us/books");
    if (g_book_count == 0) scan_book_dir("/mnt/us/documents");
}

static void collect_toc(fz_outline *ol, int depth) {
    for (; ol && g_toc_n < MAX_TOC; ol = ol->next) {
        if (ol->title) {
            int p = ol->page.page;
            if (p < 0 && ol->uri && g_doc) {
                fz_location loc = fz_resolve_link(g_fz, g_doc, ol->uri, NULL, NULL);
                if (loc.chapter >= 0) p = fz_page_number_from_location(g_fz, g_doc, loc);
            }
            if (p >= 0 && p < g_page_count) {
                TocItem *t = &g_tocs[g_toc_n++];
                int pad = (depth > 2) ? 4 : (depth * 2);
                snprintf(t->title, sizeof(t->title), "%*s%s", pad, "", ol->title);
                t->page = p;
            }
        }
        if (ol->down) collect_toc(ol->down, depth + 1);
    }
}

void apply_mupdf_layout(bool preserve_pos) {
    if (!g_fz || !g_doc) return;
    int old_tot = g_page_count > 0 ? g_page_count : 1;
    fz_outline *ol = NULL;
    fz_try(g_fz) {
        char css[256];
        snprintf(css, sizeof(css), "@page{margin:6pt %dpt;} body,p,div,span{font-family:%s !important;line-height:%.2f;}",
                 g_margin_pt, (g_font_family == 0) ? "serif" : "sans-serif", (float)g_line_h10 / 10.0f);
        fz_set_user_css(g_fz, css);
        fz_layout_document(g_fz, g_doc, 273.6f, 338.4f, (float)g_font_pt10 / 10.0f);
        g_page_count = fz_count_pages(g_fz, g_doc);
        g_toc_n = 0; g_toc_page = 0;
        ol = fz_load_outline(g_fz, g_doc);
        if (ol) collect_toc(ol, 0);
    } fz_always(g_fz) { if (ol) fz_drop_outline(g_fz, ol); }
    fz_catch(g_fz) { g_page_count = 0; }
    if (preserve_pos && g_page_count > 0) g_cur_page = g_cur_page * g_page_count / old_tot;
    if (g_cur_page >= g_page_count) g_cur_page = g_page_count > 0 ? g_page_count - 1 : 0;
}

uint8_t *mupdf_render_box(int pnum, int max_w, int max_h, int *out_w, int *out_h, bool invert, bool apply_hl) {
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
                        if (x0 < 0) x0 = 0; if (y0 < 0) y0 = 0; if (x1 > pix->w) x1 = pix->w; if (y1 > pix->h) y1 = pix->h;
                        for (int ry = y0; ry < y1; ry++)
                            for (int rx = x0; rx < x1; rx++)
                                pix->samples[ry * pix->stride + rx] = (uint8_t)((pix->samples[ry * pix->stride + rx] * 76) / 100);
                    }
                }
                if (invert) fz_invert_pixmap(g_fz, pix);
                int w = pix->w, h = pix->h, st = pix->stride;
                res = malloc((size_t)w * h);
                if (res) { for (int r = 0; r < h; r++) memcpy(res + (size_t)r * w, pix->samples + (size_t)r * st, (size_t)w); *out_w = w; *out_h = h; }
            }
        }
    } fz_always(g_fz) { if (pix) fz_drop_pixmap(g_fz, pix); if (page) fz_drop_page(g_fz, page); }
    fz_catch(g_fz) { free(res); res = NULL; }
    return res;
}

void open_book_idx(int idx, int resume_page) {
    if (idx < 0 || idx >= g_book_count || !g_fz) return;
    g_cur_book = idx; g_page_count = 0; g_cur_page = 0;
    free(g_cover_buf); g_cover_buf = NULL; g_cover_w = 0; g_cover_h = 0;
    if (g_doc) { fz_drop_document(g_fz, g_doc); g_doc = NULL; }
    fz_try(g_fz) { g_doc = fz_open_document(g_fz, g_books[idx].path); } fz_catch(g_fz) { g_doc = NULL; }
    apply_mupdf_layout(false);
    if (resume_page >= 0 && resume_page < g_page_count) g_cur_page = resume_page;
    if (g_page_count > 0) g_cover_buf = mupdf_render_box(0, 372, 436, &g_cover_w, &g_cover_h, false, false);
}

void do_highlight_drag(int sx, int sy, int ex, int ey) {
    if (!g_fz || !g_doc || g_book_count <= 0) return;
    fz_page *page = NULL; fz_stext_page *st = NULL; fz_var(page); fz_var(st);
    fz_try(g_fz) {
        page = fz_load_page(g_fz, g_doc, g_cur_page);
        st = fz_new_stext_page_from_page(g_fz, page, NULL);
        fz_matrix inv = fz_invert_matrix(g_last_ctm);
        fz_point pa = fz_transform_point(fz_make_point((float)(sx - g_last_ox), (float)(sy - g_last_oy)), inv);
        fz_point pb = fz_transform_point(fz_make_point((float)(ex - g_last_ox), (float)(ey - g_last_oy)), inv);
        fz_snap_selection(g_fz, st, &pa, &pb, FZ_SELECT_WORDS);
        fz_quad quads[16]; int nq = fz_highlight_selection(g_fz, st, pa, pb, quads, 16);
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

void search_inside_book(void) {
    g_hit_n = 0; if (!g_fz || !g_doc || !g_search_q[0]) return;
    for (int p = 0; p < g_page_count && g_hit_n < MAX_SEARCH_HITS; p++) {
        fz_page *page = NULL; fz_stext_page *st = NULL; fz_var(page); fz_var(st);
        fz_try(g_fz) {
            page = fz_load_page(g_fz, g_doc, p); st = fz_new_stext_page_from_page(g_fz, page, NULL);
            fz_quad q[4];
            if (fz_search_stext_page(g_fz, st, g_search_q, NULL, q, 4) > 0) {
                g_hits[g_hit_n].page = p; snprintf(g_hits[g_hit_n].snippet, 96, "Trang %d: Tìm thấy \"%s\"", p + 1, g_search_q);
                g_hit_n++;
            }
        } fz_always(g_fz) { if (st) fz_drop_stext_page(g_fz, st); if (page) fz_drop_page(g_fz, page); }
        fz_catch(g_fz) {}
    }
}
