#include "core.h"
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#define CACHE 4
struct Doc {
    fz_context *ctx; fz_document *doc; int pages;
    pthread_mutex_t mu;                      /* one context, one user at a time */
    fz_stext_page *st[CACHE]; int st_no[CACHE], next;
};

void pp_close(Doc *d) {
    if (!d) return;
    for (int k = 0; k < CACHE; k++) fz_drop_stext_page(d->ctx, d->st[k]);
    fz_drop_document(d->ctx, d->doc);
    fz_drop_context(d->ctx);
    pthread_mutex_destroy(&d->mu);
    free(d);
}

Doc *pp_open(const char *path) {
    Doc *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->ctx = fz_new_context(NULL, NULL, 32 << 20);
    if (!d->ctx) { free(d); return NULL; }
    pthread_mutex_init(&d->mu, NULL);
    fz_context *ctx = d->ctx;
    fz_try(ctx) {
        fz_register_document_handlers(ctx);
        d->doc = fz_open_document(ctx, path);
        if (!fz_needs_password(ctx, d->doc)) d->pages = fz_count_pages(ctx, d->doc);
    } fz_catch(ctx) d->pages = 0;
    if (d->pages <= 0) { pp_close(d); return NULL; }
    return d;
}

int pp_pages(Doc *d) { return d->pages; }

void pp_size(Doc *d, int i, float wh[2]) {
    wh[0] = 612; wh[1] = 792;
    if (i < 0 || i >= d->pages) return;
    fz_context *ctx = d->ctx; fz_page *pg = NULL; fz_rect r = fz_empty_rect;
    fz_var(pg); fz_var(r);
    pthread_mutex_lock(&d->mu);
    fz_try(ctx) { pg = fz_load_page(ctx, d->doc, i); r = fz_bound_page(ctx, pg); }
    fz_always(ctx) fz_drop_page(ctx, pg);
    fz_catch(ctx) r = fz_empty_rect;
    pthread_mutex_unlock(&d->mu);
    float w = r.x1 - r.x0, h = r.y1 - r.y0;
    if (isfinite(w) && isfinite(h) && w >= 1 && h >= 1 && w < 1e6f && h < 1e6f) { wh[0] = w; wh[1] = h; }
}

/* invert lightness, keep hue; white becomes #121212 */
static void darken(uint8_t *p) {
    int hi = p[0] > p[1] ? p[0] : p[1], lo = p[0] < p[1] ? p[0] : p[1];
    if (p[2] > hi) hi = p[2];
    if (p[2] < lo) lo = p[2];
    for (int c = 0; c < 3; c++) p[c] = 18 + (255 - hi - lo + p[c]) * 210 / 255;
}

int pp_render(Doc *d, int i, uint8_t *px, int w, int h, int stride, int dark) {
    if (i < 0 || i >= d->pages || !px || w <= 0 || h <= 0 || stride < w * 4) return 0;
    fz_context *ctx = d->ctx;
    fz_page *pg = NULL; fz_pixmap *pm = NULL; fz_device *dev = NULL; fz_stext_page *st = NULL; uint8_t *keep = NULL;
    int ok = 1;
    fz_var(pg); fz_var(pm); fz_var(dev); fz_var(st); fz_var(keep); fz_var(ok);
    pthread_mutex_lock(&d->mu);
    fz_try(ctx) {
        pg = fz_load_page(ctx, d->doc, i);
        fz_rect r = fz_bound_page(ctx, pg);
        if (!(r.x1 - r.x0 >= 1 && r.y1 - r.y0 >= 1)) fz_throw(ctx, FZ_ERROR_GENERIC, "empty page");
        fz_matrix m = fz_pre_translate(fz_scale(w / (r.x1 - r.x0), h / (r.y1 - r.y0)), -r.x0, -r.y0);
        pm = fz_new_pixmap_with_data(ctx, fz_device_rgb(ctx), w, h, NULL, 1, stride, px);
        fz_clear_pixmap_with_value(ctx, pm, 255);
        dev = fz_new_draw_device(ctx, fz_identity, pm);
        fz_run_page(ctx, pg, dev, m, NULL);
        fz_close_device(ctx, dev);
        if (dark) {
            fz_stext_options op = { .flags = FZ_STEXT_PRESERVE_IMAGES };
            st = fz_new_stext_page_from_page(ctx, pg, &op);
            keep = fz_calloc(ctx, (size_t)w * h, 1);        /* 1 = picture pixel, leave as is */
            for (fz_stext_block *b = st->first_block; b; b = b->next) {
                if (b->type != FZ_STEXT_BLOCK_IMAGE) continue;
                /* full-page images are scans or watermarks: those do get darkened */
                if (b->bbox.x1 - b->bbox.x0 > .85f * (r.x1 - r.x0) && b->bbox.y1 - b->bbox.y0 > .85f * (r.y1 - r.y0)) continue;
                fz_irect q = fz_intersect_irect(fz_round_rect(fz_transform_rect(b->bbox, m)), fz_make_irect(0, 0, w, h));
                if (q.x1 <= q.x0) continue;
                for (int y = q.y0; y < q.y1; y++) memset(keep + (size_t)y * w + q.x0, 1, q.x1 - q.x0);
            }
            for (int y = 0; y < h; y++)
                for (int x = 0; x < w; x++)
                    if (!keep[(size_t)y * w + x]) darken(px + (size_t)y * stride + (size_t)x * 4);
        }
    } fz_always(ctx) {
        fz_free(ctx, keep); fz_drop_stext_page(ctx, st); fz_drop_device(ctx, dev);
        fz_drop_pixmap(ctx, pm); fz_drop_page(ctx, pg);
    } fz_catch(ctx) ok = 0;
    pthread_mutex_unlock(&d->mu);
    return ok;
}

/* caller holds the lock; parsed text is cached so dragging a handle stays cheap */
static fz_stext_page *text_page(Doc *d, int i) {
    for (int k = 0; k < CACHE; k++) if (d->st[k] && d->st_no[k] == i) return d->st[k];
    fz_stext_page *st = fz_new_stext_page_from_page_number(d->ctx, d->doc, i, NULL);
    int k = d->next; d->next = (k + 1) % CACHE;
    fz_drop_stext_page(d->ctx, d->st[k]);
    d->st[k] = st; d->st_no[k] = i;
    return st;
}

int pp_select(Doc *d, int i, float p[4], int word, fz_quad *q, int max) {
    if (i < 0 || i >= d->pages) return 0;
    fz_context *ctx = d->ctx; int n = 0; fz_var(n);
    pthread_mutex_lock(&d->mu);
    fz_try(ctx) {
        fz_stext_page *st = text_page(d, i);
        fz_point a = {p[0], p[1]}, b = {p[2], p[3]};
        if (word) { fz_snap_selection(ctx, st, &a, &b, FZ_SELECT_WORDS); p[0] = a.x; p[1] = a.y; p[2] = b.x; p[3] = b.y; }
        n = fz_highlight_selection(ctx, st, a, b, q, max);
    } fz_catch(ctx) n = 0;
    pthread_mutex_unlock(&d->mu);
    return n;
}

char *pp_text(Doc *d, int i, const float p[4]) {
    if (i < 0 || i >= d->pages) return NULL;
    fz_context *ctx = d->ctx; char *s = NULL; fz_var(s);
    pthread_mutex_lock(&d->mu);
    fz_try(ctx) {
        fz_point a = {p[0], p[1]}, b = {p[2], p[3]};
        s = fz_copy_selection(ctx, text_page(d, i), a, b, 0);
    } fz_catch(ctx) s = NULL;
    pthread_mutex_unlock(&d->mu);
    return s;
}

void pp_free(Doc *d, char *s) {
    pthread_mutex_lock(&d->mu); fz_free(d->ctx, s); pthread_mutex_unlock(&d->mu);
}
