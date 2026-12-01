#define _GNU_SOURCE
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "mupdf/fitz.h"
#include "zenos.h"

static fz_context *g_fz = NULL;
static fz_document *g_doc = NULL;

BookItem g_books[MAX_BOOKS];
int g_book_count = 0, g_page_count = 0, g_cur_book = 0, g_cur_page = 0;
bool g_book_open_err = false;
uint8_t *g_cover_buf = NULL;
int g_cover_w = 0, g_cover_h = 0, g_last_ox = 48, g_last_oy = 112;
TocItem g_tocs[MAX_TOC];
int g_toc_n = 0;

char g_search_q[96] = "";
bool g_telex_on = true, g_kb_shift = false;
int g_search_scope = 0;
SearchHit g_hits[MAX_SEARCH_HITS];
int g_hit_n = 0;
static bool g_search_active = false, g_search_cancelled = false;
static int g_search_next_page = 0, g_search_total_pages = 0, g_search_book = -1;
static char g_search_term[sizeof(g_search_q)];

static fz_matrix g_last_ctm;

typedef struct {
    bool valid;
    int book, page, max_w, max_h;
    bool invert, apply_hl;
    int hl_ver;
    int w, h;
    fz_matrix ctm;
    uint8_t *data;
} PageCacheSlot;

static PageCacheSlot g_pcache[2] = {0};
static int g_pcache_next = 0;
static int g_hl_version = 1;

void reader_invalidate_cache(void) {
    g_hl_version++;
    g_pcache[0].valid = false;
    g_pcache[1].valid = false;
}

void reader_init(void) {
    g_fz = fz_new_context(NULL, NULL, 64 << 20);
    if (g_fz) fz_register_document_handlers(g_fz);
}

void reader_cleanup(void) {
    search_inside_book_cancel();
    reader_invalidate_cache();
    for (int i = 0; i < 2; i++) { free(g_pcache[i].data); g_pcache[i].data = NULL; }
    free(g_cover_buf); g_cover_buf = NULL;
    if (g_doc && g_fz) { fz_drop_document(g_fz, g_doc); g_doc = NULL; }
    if (g_fz) { fz_drop_context(g_fz); g_fz = NULL; }
}

bool reader_has_doc(void) { return (g_doc != NULL && g_page_count > 0); }

static bool book_path_exists(const char *path) {
    for (int i = 0; i < g_book_count; i++) {
        if (strcmp(g_books[i].path, path) == 0) return true;
    }
    return false;
}

static int cmp_book(const void *a, const void *b) {
    const BookItem *ba = (const BookItem *)a;
    const BookItem *bb = (const BookItem *)b;
    int title_cmp = strcasecmp(ba->title, bb->title);
    return title_cmp ? title_cmp : strcmp(ba->path, bb->path);
}

static void scan_book_dir(const char *dir) {
    DIR *dp = opendir(dir); if (!dp) return;
    struct dirent *ep;
    const char *exts[6] = {".epub", ".pdf", ".cbz", ".fb2", ".xps", ".txt"};
    const char *lbls[6] = {"EPUB", "PDF", "CBZ", "FB2", "XPS", "TXT"};
    while ((ep = readdir(dp)) && g_book_count < MAX_BOOKS) {
        if (ep->d_name[0] == '.') continue;
        char full[512];
        int full_len = snprintf(full, sizeof(full), "%s/%s", dir, ep->d_name);
        if (full_len < 0 || (size_t)full_len >= sizeof(full)) continue;
        struct stat st;
        if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (book_path_exists(full)) continue;

        size_t len = strlen(ep->d_name);
        for (int k = 0; k < 6; k++) {
            size_t el = strlen(exts[k]);
            if (len > el && strcasecmp(ep->d_name + len - el, exts[k]) == 0) {
                BookItem *b = &g_books[g_book_count++];
                char raw_title[128];
                snprintf(raw_title, sizeof(raw_title), "%.*s", (int)(len - el), ep->d_name);
                for (char *cp = raw_title; *cp; cp++) if (*cp == '_') *cp = ' ';
                utf8_copy_trunc(b->title, sizeof(b->title), raw_title);
                snprintf(b->path, sizeof(b->path), "%s", full);
                snprintf(b->ext, sizeof(b->ext), "%s", lbls[k]);
                break;
            }
        }
    }
    closedir(dp);
}

void load_books(void) {
    const char *bdir = getenv("ZENOS_BOOKS_DIR");
    const char *ddir = getenv("ZENOS_DOCS_DIR");
    if (!bdir || !bdir[0]) bdir = "/mnt/us/books";
    if (!ddir || !ddir[0]) ddir = "/mnt/us/documents";
    g_book_count = 0;
    scan_book_dir(bdir);
    scan_book_dir(ddir);
    if (g_book_count > 1) qsort(g_books, (size_t)g_book_count, sizeof(BookItem), cmp_book);
}

static void collect_toc(fz_outline *ol, int depth) {
    for (; ol && g_toc_n < MAX_TOC; ol = ol->next) {
        if (ol->title) {
            int p = -1;
            if (ol->page.chapter >= 0 && ol->page.page >= 0 && g_doc) {
                p = fz_page_number_from_location(g_fz, g_doc, ol->page);
            }
            if (p < 0 && ol->uri && g_doc) {
                fz_location loc = fz_resolve_link(g_fz, g_doc, ol->uri, NULL, NULL);
                if (loc.chapter >= 0) p = fz_page_number_from_location(g_fz, g_doc, loc);
            }
            if (p >= 0 && p < g_page_count) {
                TocItem *t = &g_tocs[g_toc_n++];
                int pad = (depth > 2) ? 4 : (depth * 2);
                char raw_toc[128];
                snprintf(raw_toc, sizeof(raw_toc), "%*s%s", pad, "", ol->title);
                utf8_copy_trunc(t->title, sizeof(t->title), raw_toc);
                t->page = p;
            }
        }
        if (ol->down) collect_toc(ol->down, depth + 1);
    }
}

void apply_mupdf_layout(bool preserve_pos) {
    if (!g_fz || !g_doc) return;
    search_inside_book_cancel();
    reader_invalidate_cache();
    int old_tot = g_page_count > 0 ? g_page_count : 1;
    fz_outline *ol = NULL;
    fz_var(ol);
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

static uint8_t *mupdf_render_box_raw(int pnum, int max_w, int max_h, int *out_w, int *out_h, bool invert, bool apply_hl, fz_matrix *out_ctm) {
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
            if (out_ctm) *out_ctm = ctm;
            pix = fz_new_pixmap_from_page(g_fz, page, ctm, fz_device_gray(g_fz), 0);
            if (pix && pix->w > 0 && pix->h > 0) {
                if (apply_hl && g_book_count > 0) {
                    for (int i = 0; i < g_hl_n; i++) {
                        if (g_hls[i].page != pnum || strcmp(g_hls[i].path, g_books[g_cur_book].path) != 0) continue;
                        int nr = g_hls[i].nrects > 0 ? g_hls[i].nrects : 1;
                        for (int r = 0; r < nr; r++) {
                            fz_rect hr = fz_transform_rect(fz_make_rect(g_hls[i].x0[r], g_hls[i].y0[r], g_hls[i].x1[r], g_hls[i].y1[r]), ctm);
                            if (!isfinite(hr.x0) || !isfinite(hr.y0) || !isfinite(hr.x1) || !isfinite(hr.y1)) continue;
                            if (hr.x0 < 0) hr.x0 = 0; if (hr.y0 < 0) hr.y0 = 0;
                            if (hr.x1 > pix->w) hr.x1 = (float)pix->w;
                            if (hr.y1 > pix->h) hr.y1 = (float)pix->h;
                            int x0 = (int)hr.x0, y0 = (int)hr.y0, x1 = (int)hr.x1, y1 = (int)hr.y1;
                            for (int ry = y0; ry < y1; ry++)
                                for (int rx = x0; rx < x1; rx++)
                                    pix->samples[ry * pix->stride + rx] = (uint8_t)((pix->samples[ry * pix->stride + rx] * 76) / 100);
                        }
                    }
                }
                if (invert) fz_invert_pixmap(g_fz, pix);
                int w = pix->w, h = pix->h, st = pix->stride;
                res = malloc((size_t)w * (size_t)h);
                if (res) {
                    for (int r = 0; r < h; r++) memcpy(res + (size_t)r * (size_t)w, pix->samples + (size_t)r * (size_t)st, (size_t)w);
                    *out_w = w; *out_h = h;
                }
            }
        }
    } fz_always(g_fz) { if (pix) fz_drop_pixmap(g_fz, pix); if (page) fz_drop_page(g_fz, page); }
    fz_catch(g_fz) { free(res); res = NULL; }
    return res;
}

const uint8_t *mupdf_render_box_cached(int pnum, int max_w, int max_h, int *out_w, int *out_h, bool invert, bool apply_hl) {
    if (!g_fz || !g_doc || pnum < 0 || pnum >= g_page_count) return NULL;
    for (int i = 0; i < 2; i++) {
        PageCacheSlot *s = &g_pcache[i];
        if (s->valid && s->data && s->book == g_cur_book && s->page == pnum &&
            s->max_w == max_w && s->max_h == max_h && s->invert == invert &&
            s->apply_hl == apply_hl && (!apply_hl || s->hl_ver == g_hl_version)) {
            *out_w = s->w;
            *out_h = s->h;
            if (apply_hl) g_last_ctm = s->ctm;
            return s->data;
        }
    }

    int w = 0, h = 0;
    fz_matrix ctm = fz_identity;
    uint8_t *raw = mupdf_render_box_raw(pnum, max_w, max_h, &w, &h, invert, apply_hl, &ctm);
    if (!raw) return NULL;

    PageCacheSlot *dst = &g_pcache[g_pcache_next];
    g_pcache_next = 1 - g_pcache_next;
    free(dst->data);
    dst->data = raw;
    dst->valid = true;
    dst->book = g_cur_book;
    dst->page = pnum;
    dst->max_w = max_w;
    dst->max_h = max_h;
    dst->invert = invert;
    dst->apply_hl = apply_hl;
    dst->hl_ver = g_hl_version;
    dst->w = w;
    dst->h = h;
    dst->ctm = ctm;

    *out_w = w;
    *out_h = h;
    if (apply_hl) g_last_ctm = ctm;
    return dst->data;
}

void open_book_idx(int idx, int resume_page) {
    if (idx < 0 || idx >= g_book_count || !g_fz) return;
    search_inside_book_cancel();
    reader_invalidate_cache();
    g_cur_book = idx; g_page_count = 0; g_cur_page = 0;
    g_book_open_err = false;
    g_bm_page = 0;
    free(g_cover_buf); g_cover_buf = NULL; g_cover_w = 0; g_cover_h = 0;
    if (g_doc) { fz_drop_document(g_fz, g_doc); g_doc = NULL; }
    fz_try(g_fz) { g_doc = fz_open_document(g_fz, g_books[idx].path); } fz_catch(g_fz) { g_doc = NULL; }
    if (!g_doc) {
        g_book_open_err = true;
        return;
    }
    apply_mupdf_layout(false);
    if (g_page_count <= 0) {
        g_book_open_err = true;
        return;
    }
    if (resume_page < 0) resume_page = book_pos_get(g_books[idx].path);
    if (resume_page >= 0 && resume_page < g_page_count) g_cur_page = resume_page;
    book_pos_set(g_books[idx].path, g_cur_page);
    stats_save();
    g_cover_buf = mupdf_render_box_raw(0, 372, 436, &g_cover_w, &g_cover_h, false, false, NULL);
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
        fz_quad quads[MAX_HL_RECTS];
        int nq = fz_highlight_selection(g_fz, st, pa, pb, quads, MAX_HL_RECTS);
        if (nq > MAX_HL_RECTS) nq = MAX_HL_RECTS;
        char *txt = fz_copy_selection(g_fz, st, pa, pb, 0);
        if (nq > 0 && txt && txt[0]) {
            float rx0[MAX_HL_RECTS], ry0[MAX_HL_RECTS], rx1[MAX_HL_RECTS], ry1[MAX_HL_RECTS];
            for (int k = 0; k < nq; k++) {
                fz_rect r = fz_rect_from_quad(quads[k]);
                rx0[k] = r.x0; ry0[k] = r.y0; rx1[k] = r.x1; ry1[k] = r.y1;
            }
            hl_add_rects(g_books[g_cur_book].path, g_books[g_cur_book].title, g_cur_page, nq, rx0, ry0, rx1, ry1, txt);
        }
        if (txt) fz_free(g_fz, txt);
    } fz_always(g_fz) { if (st) fz_drop_stext_page(g_fz, st); if (page) fz_drop_page(g_fz, page); }
    fz_catch(g_fz) {}
}

static void extract_line_snippet(fz_stext_page *st, fz_rect qr, char *out, size_t out_sz) {
    out[0] = '\0';
    for (fz_stext_block *blk = st->first_block; blk; blk = blk->next) {
        if (blk->type != FZ_STEXT_BLOCK_TEXT) continue;
        for (fz_stext_line *ln = blk->u.t.first_line; ln; ln = ln->next) {
            if (ln->bbox.y0 <= qr.y1 && ln->bbox.y1 >= qr.y0 &&
                ln->bbox.x0 <= qr.x1 && ln->bbox.x1 >= qr.x0) {
                size_t pos = 0;
                for (fz_stext_char *ch = ln->first_char; ch && pos + 8 < out_sz; ch = ch->next) {
                    char utf[8];
                    int n = fz_runetochar(utf, ch->c);
                    if (n > 0 && pos + (size_t)n < out_sz) {
                        memcpy(out + pos, utf, (size_t)n);
                        pos += (size_t)n;
                    }
                }
                out[pos] = '\0';
                return;
            }
        }
    }
}

void search_inside_book(void) {
    search_inside_book_cancel();
    g_hit_n = 0;
    g_search_cancelled = false;
    g_search_next_page = 0;
    g_search_total_pages = 0;
    g_search_book = g_cur_book;
    g_search_term[0] = '\0';
    if (!g_fz || !g_doc || !g_search_q[0] || g_page_count <= 0) return;
    snprintf(g_search_term, sizeof(g_search_term), "%s", g_search_q);
    g_search_total_pages = g_page_count;
    g_search_active = true;
}

bool search_inside_book_active(void) {
    return g_search_active;
}

void search_inside_book_cancel(void) {
    g_search_active = false;
    g_search_cancelled = false;
}

void search_inside_book_user_cancel(void) {
    g_search_cancelled = g_search_active;
    g_search_active = false;
}

bool search_inside_book_cancelled(void) {
    return g_search_cancelled;
}

void search_inside_book_progress(int *done, int *total) {
    if (done) *done = g_search_next_page;
    if (total) *total = g_search_total_pages;
}

/* --- Aliases: main.c / ui_views.c goi bang ten reader_search_* --- */
bool reader_search_active(void) { return search_inside_book_active(); }
bool reader_search_cancelled(void) { return search_inside_book_cancelled(); }
void reader_search_progress(int *done, int *total) { search_inside_book_progress(done, total); }

bool search_inside_book_step(void) {
    if (!g_search_active) return false;
    if (!g_fz || !g_doc || g_search_book != g_cur_book || g_page_count != g_search_total_pages) {
        search_inside_book_cancel();
        return true;
    }

    int p = g_search_next_page++;
    fz_page *page = NULL;
    fz_stext_page *st = NULL;
    fz_var(page);
    fz_var(st);
    fz_try(g_fz) {
        page = fz_load_page(g_fz, g_doc, p);
        st = fz_new_stext_page_from_page(g_fz, page, NULL);
        fz_quad q[4];
        if (fz_search_stext_page(g_fz, st, g_search_term, NULL, q, 4) > 0) {
            char line_buf[256];
            extract_line_snippet(st, fz_rect_from_quad(q[0]), line_buf, sizeof(line_buf));
            if (!line_buf[0] || !contains_case_insensitive(line_buf, g_search_term)) {
                line_buf[0] = '\0';
                char *match = fz_copy_selection(g_fz, st, q[0].ul, q[0].lr, 0);
                if (match) {
                    utf8_copy_trunc(line_buf, sizeof(line_buf), match);
                    fz_free(g_fz, match);
                }
            }
            if (line_buf[0]) {
                char raw[sizeof(line_buf) + 24];
                snprintf(raw, sizeof(raw), "Tr.%d: %s", p + 1, line_buf);
                g_hits[g_hit_n].page = p;
                utf8_copy_trunc(g_hits[g_hit_n].snippet, sizeof(g_hits[g_hit_n].snippet), raw);
                g_hit_n++;
            }
        }
    } fz_always(g_fz) {
        if (st) fz_drop_stext_page(g_fz, st);
        if (page) fz_drop_page(g_fz, page);
    }
    fz_catch(g_fz) {}

    if (g_search_next_page >= g_search_total_pages || g_hit_n >= MAX_SEARCH_HITS)
        g_search_active = false;
    return true;
}
