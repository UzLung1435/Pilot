/*
 * A7 C II (ILCE-7CM2 2.01) scope rendering.
 *
 * The A6700 backend draws the scope into a PilotPanel, which only exists on
 * that firmware (widget tree rebuilt from a layout array on every screen open).
 * A7 C II has no such panel, so this file keeps the drawing code but drops the
 * panel dependency: the host calls a7c2_scope_render() with its own canvas.
 *
 * Everything else -- the five views, the gradient fill curves, the graticule,
 * the false colour ladder -- is ported unchanged from canvas_scope_widget.c so
 * the two firmwares look the same on screen.
 */
#include <pthread.h>
#include <stdio.h>
#include <string.h>

#include "pilot_canvas.h"
#include "pilot_canvas_internal.h"

#define SCOPE_VIEW_PARADE 0
#define SCOPE_VIEW_LUMA   1
#define SCOPE_VIEW_RGBW   2
#define SCOPE_VIEW_HIST   3
#define SCOPE_VIEW_FC     4
#define SCOPE_VIEW_COUNT  5

#define FC_MODE_OFF  0
#define FC_MODE_KEYS 1
#define FC_MODE_ARRI 2

static const char *const k_view_titles[SCOPE_VIEW_COUNT] = {
    "RGB PARADE", "LUMA WAVE", "RGB WAVE", "RGB HIST", "FALSE COLOR"
};

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static PilotOpdFrame g_frame;
static int g_view = SCOPE_VIEW_RGBW;
static int g_gamma = SCOPE_GAMMA_REC709;
static int g_fc_mode = FC_MODE_KEYS;
static int g_wb_calib = 1;
static char g_hud[48];

/* Canvas scale as a Q8 factor: 256 = full size, 128 = half.  The canvas itself
   stays 600x300 so the drawing coordinates never move; only the visible widget
   size and the drawing area shrink, which keeps the layout arithmetic intact. */
static int g_scale_q8 = 256;

void a7c2_scope_set_scale(int q8)
{
    if (q8 < 128) q8 = 128;
    if (q8 > 256) q8 = 256;
    g_scale_q8 = q8;
}

int a7c2_scope_scale(void)
{
    return g_scale_q8;
}

/* Bottom-left status line drawn by the host (module name, drag offset, ...). */
void a7c2_scope_set_hud(const char *text)
{
    if (!text)
        g_hud[0] = '\0';
    else
        snprintf(g_hud, sizeof(g_hud), "%s", text);
}

/* ---- state accessors -------------------------------------------------- */
void a7c2_scope_set_frame(const PilotOpdFrame *f)
{
    if (!f)
        return;
    pthread_mutex_lock(&g_lock);
    g_frame = *f;
    pthread_mutex_unlock(&g_lock);
}

void a7c2_scope_invalidate(void)
{
    pthread_mutex_lock(&g_lock);
    g_frame.valid = 0;
    pthread_mutex_unlock(&g_lock);
}

int a7c2_scope_view(void)
{
    return g_view;
}

const char *a7c2_scope_view_title(void)
{
    return k_view_titles[g_view % SCOPE_VIEW_COUNT];
}

void a7c2_scope_cycle_view(void)
{
    g_view = (g_view + 1) % SCOPE_VIEW_COUNT;
}

int a7c2_scope_gamma(void)
{
    return g_gamma;
}

void a7c2_scope_cycle_gamma(void)
{
    g_gamma = (g_gamma + 1) % SCOPE_GAMMA_COUNT;
}

int a7c2_scope_wb_calib(void)
{
    return g_wb_calib;
}

void a7c2_scope_cycle_wb(void)
{
    g_wb_calib = !g_wb_calib;
}

void a7c2_scope_set_fc_mode(int mode)
{
    g_fc_mode = mode;
}

int a7c2_scope_fc_mode(void)
{
    return g_fc_mode;
}

/* "709 44x32" style tag shown in the header. */
void a7c2_scope_meta(char *buf, size_t cap)
{
    if (!buf || cap == 0u)
        return;
    PilotOpdFrame frame;
    pthread_mutex_lock(&g_lock);
    frame = g_frame;
    pthread_mutex_unlock(&g_lock);
    if (!frame.valid)
        snprintf(buf, cap, "%s n/a", g_gamma == SCOPE_GAMMA_SLOG3 ? "S3" : "709");
    else
        snprintf(buf, cap, "%s %ux%u", g_gamma == SCOPE_GAMMA_SLOG3 ? "S3" : "709",
                 (unsigned)frame.cols, (unsigned)frame.rows);
}

/* ---- drawing ---------------------------------------------------------- */
static void draw_chrome(PilotCanvas *c, const char *title, const char *meta,
                        int pad_l, int pad_t, int uw, int uh,
                        int v_divs, int show_ire_labels, int vw, int vh)
{
    pilot_canvas_fill_rect_v1(c, 0, 0, vw, vh,
                              0xB806080Au, PILOT_CANVAS_BLEND_NONE);
    pilot_canvas_fill_rect_v1(c, 0, 0, vw, 1, 0x70505860u, PILOT_CANVAS_BLEND_NONE);
    pilot_canvas_fill_rect_v1(c, 0, vh - 1, vw, 1, 0x70505860u, PILOT_CANVAS_BLEND_NONE);
    pilot_canvas_fill_rect_v1(c, 0, 0, 1, vh, 0x70505860u, PILOT_CANVAS_BLEND_NONE);
    pilot_canvas_fill_rect_v1(c, vw - 1, 0, 1, vh, 0x70505860u, PILOT_CANVAS_BLEND_NONE);

    pilot_canvas_draw_osd_text_v1(c, 8, 4, 2, 0xFFFFFFFFu, 0x00000000u, title);
    int meta_len = (int)strlen(meta);
    int meta_x = vw - 8 - meta_len * 12;
    if (meta_x < 92) meta_x = 92;
    pilot_canvas_draw_osd_text_v1(c, meta_x, 4, 2, 0xD8C0D0E0u, 0x00000000u, meta);
    pilot_canvas_fill_rect_v1(c, 8, 22, vw - 16, 1, 0x78606870u, PILOT_CANVAS_BLEND_NONE);

    for (int i = 0; i <= 4; ++i) {
        int y = pad_t + (uh * i) / 4;
        u32 clr = (i == 2) ? 0x90808890u : 0x58485058u;
        pilot_canvas_fill_rect_v1(c, pad_l, y, uw, 1, clr, PILOT_CANVAS_BLEND_NONE);
    }

    pilot_canvas_fill_rect_v1(c, pad_l, pad_t, 1, uh + 1, 0x78606870u, PILOT_CANVAS_BLEND_NONE);
    pilot_canvas_fill_rect_v1(c, pad_l + uw - 1, pad_t, 1, uh + 1, 0x78606870u, PILOT_CANVAS_BLEND_NONE);
    if (v_divs >= 2) {
        for (int g = 1; g < v_divs; ++g) {
            int gx = pad_l + (uw * g) / v_divs;
            pilot_canvas_fill_rect_v1(c, gx, pad_t, 1, uh, 0x80687078u, PILOT_CANVAS_BLEND_NONE);
        }
    } else {
        for (int g = 1; g < 6; ++g) {
            int gx = pad_l + (uw * g) / 6;
            pilot_canvas_fill_rect_v1(c, gx, pad_t, 1, uh, 0x40485058u, PILOT_CANVAS_BLEND_NONE);
        }
    }

    if (show_ire_labels) {
        pilot_canvas_draw_osd_text_v1(c, 4, pad_t - 4, 2, 0xD8C0C8D0u, 0x00000000u, "100");
        pilot_canvas_draw_osd_text_v1(c, 14, pad_t + uh / 2 - 7, 2, 0xD8C0C8D0u, 0x00000000u, "50");
        pilot_canvas_draw_osd_text_v1(c, 26, pad_t + uh - 12, 2, 0xD8C0C8D0u, 0x00000000u, "0");
    }
}

static void draw_filled_curve(PilotCanvas *c, const u32 *vals, int nvals,
                              u32 maxv, int ncols,
                              u32 fill_top, u32 fill_bot, u32 stroke,
                              int pad_l, int pad_t, int uw, int uh)
{
    if (nvals < 2 || nvals > (int)OPD_MAX_COLS || ncols < 2)
        return;
    if (maxv == 0u) maxv = 1u;

    u32 sm[OPD_MAX_COLS], tmp[OPD_MAX_COLS];
    for (int i = 0; i < nvals; ++i) {
        u32 l = (i > 0) ? vals[i - 1] : vals[i];
        u32 m = vals[i];
        u32 r = (i + 1 < nvals) ? vals[i + 1] : vals[i];
        tmp[i] = (l + 2u * m + r + 2u) >> 2;
    }
    for (int i = 0; i < nvals; ++i) {
        u32 l = (i > 0) ? tmp[i - 1] : tmp[i];
        u32 m = tmp[i];
        u32 r = (i + 1 < nvals) ? tmp[i + 1] : tmp[i];
        sm[i] = (l + 2u * m + r + 2u) >> 2;
    }

    int prev_y = -1;
    for (int s = 0; s < ncols; ++s) {
        int pos_q8 = (s * (nvals - 1) * 256) / (ncols - 1);
        int idx = pos_q8 >> 8;
        int frac = pos_q8 & 0xFF;
        u32 v0 = sm[idx];
        u32 v1 = (idx + 1 < nvals) ? sm[idx + 1] : v0;
        u32 val = v0 + (u32)(((int32_t)v1 - (int32_t)v0) * frac / 256);

        int h = (int)((u64)val * (u64)uh / (u64)maxv);
        if (h > uh) h = uh;
        int x0 = pad_l + (s * uw) / ncols;
        int x1 = pad_l + ((s + 1) * uw) / ncols;
        int w = (x1 > x0) ? (x1 - x0) : 1;
        int y = pad_t + uh - h;

        if (fill_top || fill_bot) {
            if (h >= 4) {
                int h_top = h / 2;
                int h_bot = h - h_top;
                pilot_canvas_fill_rect_v1(c, x0, y, w, h_top, fill_top, PILOT_CANVAS_BLEND_NONE);
                pilot_canvas_fill_rect_v1(c, x0, y + h_top, w, h_bot, fill_bot, PILOT_CANVAS_BLEND_NONE);
            } else if (h > 0) {
                pilot_canvas_fill_rect_v1(c, x0, y, w, h, fill_bot, PILOT_CANVAS_BLEND_NONE);
            }
        }

        if (stroke) {
            int sy = y;
            int sh = 2;
            if (prev_y >= 0) {
                int dy = y - prev_y;
                if (dy > 2) { sy = prev_y; sh = dy + 2; }
                else if (dy < -2) { sy = y; sh = -dy + 2; }
            }
            if (sy < pad_t) sy = pad_t;
            if (sy + sh > pad_t + uh) sh = pad_t + uh - sy;
            if (sh > 0)
                pilot_canvas_fill_rect_v1(c, x0, sy, w, sh, stroke, PILOT_CANVAS_BLEND_NONE);
        }
        prev_y = y;
    }
}

static void col_peak_profile(const u8 src[OPD_MAX_ROWS][OPD_MAX_COLS],
                             u32 rows, u32 cols, u32 out[OPD_MAX_COLS])
{
    for (u32 col = 0; col < cols; ++col) {
        u32 t0 = 0u, t1 = 0u, t2 = 0u, t3 = 0u;
        for (u32 row = 0; row < rows; ++row) {
            u32 v = src[row][col];
            if (v >= t0) {
                t3 = t2; t2 = t1; t1 = t0; t0 = v;
            } else if (v >= t1) {
                t3 = t2; t2 = t1; t1 = v;
            } else if (v >= t2) {
                t3 = t2; t2 = v;
            } else if (v > t3) {
                t3 = v;
            }
        }
        out[col] = (t0 + t1 + t2 + t3 + 2u) >> 2;
    }
}

static u32 fc_color_for_y(u8 y, int fc_mode)
{
    if (y <= 8u)   return 0x8C9020E8u;
    if (y <= 26u)  return 0x741868F0u;
    if (y >= 242u) return 0x9CFF2020u;
    if (y >= 214u) return 0x84FFD820u;
    if (y >= 97u && y <= 112u) return 0x7C20D840u;
    if (y >= 133u && y <= 148u) return 0x7CFF68B0u;

    if (fc_mode != FC_MODE_ARRI)
        return 0u;

    if (y <= 51u)  return 0x6C20A8E0u;
    if (y < 97u)   return 0x54404850u;
    if (y < 133u)  return 0x50788088u;
    return 0x50B0B8C0u;
}

static void render_fc(PilotCanvas *c, const PilotOpdFrame *f, int vw, int vh)
{
    if (g_fc_mode == FC_MODE_OFF || !f->valid)
        return;

    u32 fcols = (f->cols >= 2u && f->cols <= OPD_MAX_COLS) ? f->cols : 44u;
    u32 frows = (f->rows >= 2u && f->rows <= OPD_MAX_ROWS) ? f->rows : 26u;

    /* Scale the letterbox inset from the 640x480 A6700 layout to this canvas. */
    int oy = (fcols >= 48u) ? (vh * 38) / 480 : 0;
    int oh = (fcols >= 48u) ? (vh * 404) / 480 : vh;
    int ow = vw;

    for (u32 r = 0u; r < frows; ++r) {
        int ry0 = oy + (int)((r * (u32)oh) / frows);
        int ry1 = oy + (int)(((r + 1u) * (u32)oh) / frows);
        int rh = ry1 - ry0;
        if (rh < 1) rh = 1;

        u32 col_idx = 0u;
        while (col_idx < fcols) {
            u32 clr = fc_color_for_y(f->y[r][fcols - 1u - col_idx], g_fc_mode);
            u32 run_end = col_idx + 1u;
            while (run_end < fcols &&
                   fc_color_for_y(f->y[r][fcols - 1u - run_end], g_fc_mode) == clr)
                ++run_end;
            if (clr != 0u) {
                int rx0 = (int)((col_idx * (u32)ow) / fcols);
                int rx1 = (int)((run_end * (u32)ow) / fcols);
                int rw = rx1 - rx0;
                if (rw < 1) rw = 1;
                pilot_canvas_fill_rect_v1(c, rx0, ry0, rw, rh, clr, PILOT_CANVAS_BLEND_NONE);
            }
            col_idx = run_end;
        }
    }
}

void a7c2_scope_render(PilotCanvas *c)
{
    int vw, vh;

    if (!c)
        return;
    vw = (int)c->w * g_scale_q8 / 256;
    vh = (int)c->h * g_scale_q8 / 256;
    if (vw < 64) vw = 64;
    if (vh < 48) vh = 48;

    PilotOpdFrame frame;
    int view, gamma;
    pthread_mutex_lock(&g_lock);
    frame = g_frame;
    view = g_view;
    gamma = g_gamma;
    pthread_mutex_unlock(&g_lock);

    pilot_canvas_begin_batch_v1(c);

    if (view == SCOPE_VIEW_FC) {
        pilot_canvas_fill_rect_v1(c, 0, 0, vw, vh,
                                  0xB806080Au, PILOT_CANVAS_BLEND_NONE);
        render_fc(c, &frame, vw, vh);
        if (!frame.valid) {
            pilot_canvas_draw_osd_text_v1(c, 8, 4, 2, 0xFFFFFFFFu, 0x00000000u, "FALSE COLOR");
            pilot_canvas_draw_osd_text_v1(c, 8, vh / 2, 2, 0xC8808890u, 0x00000000u, "NO OPD");
        }
        if (g_hud[0] != '\0')
            pilot_canvas_draw_osd_text_v1(c, 4, vh - 14, 1, 0xFFC0D0E0u,
                                          0x00000000u, g_hud);
        pilot_canvas_end_batch_v1(c);
        return;
    }

    int show_ire = (view != SCOPE_VIEW_HIST) || 1;
    int pad_l = 44;
    int pad_t = 28;
    int pad_r = 8;
    int pad_b = 8;
    int uw = vw - pad_l - pad_r;
    int uh = vh - pad_t - pad_b;

    char meta[32];
    if (!frame.valid)
        snprintf(meta, sizeof(meta), "%s n/a", gamma == SCOPE_GAMMA_SLOG3 ? "S3" : "709");
    else
        snprintf(meta, sizeof(meta), "%s %ux%u", gamma == SCOPE_GAMMA_SLOG3 ? "S3" : "709",
                 (unsigned)frame.cols, (unsigned)frame.rows);

    int v_divs = (view == SCOPE_VIEW_PARADE) ? 3 : 0;
    draw_chrome(c, k_view_titles[view % SCOPE_VIEW_COUNT], meta,
                pad_l, pad_t, uw, uh, v_divs, show_ire, vw, vh);

    if (!frame.valid) {
        pilot_canvas_draw_osd_text_v1(c, pad_l + uw / 2 - 40, pad_t + uh / 2, 2,
                                      0xC8808890u, 0x00000000u, "NO OPD");
        pilot_canvas_end_batch_v1(c);
        return;
    }

    u32 fcols = (frame.cols >= 2u && frame.cols <= OPD_MAX_COLS) ? frame.cols : 44u;
    u32 frows = (frame.rows >= 2u && frame.rows <= OPD_MAX_ROWS) ? frame.rows : 26u;

    if (view == SCOPE_VIEW_PARADE) {
        u32 pr[OPD_MAX_COLS], pg[OPD_MAX_COLS], pb[OPD_MAX_COLS];
        col_peak_profile(frame.r, frows, fcols, pr);
        col_peak_profile(frame.g, frows, fcols, pg);
        col_peak_profile(frame.b, frows, fcols, pb);

        const u32 *ch_vals[3] = { pr, pg, pb };
        const u32 f_top[3] = { 0x70E02838u, 0x7028D858u, 0x702078F0u };
        const u32 f_bot[3] = { 0x24781018u, 0x24107028u, 0x24103888u };
        const u32 strk[3]  = { 0xFFFF4050u, 0xFF38FF68u, 0xFF38A0FFu };
        for (int ch = 0; ch < 3; ++ch) {
            int sx0 = pad_l + (uw * ch) / 3 + 2;
            int sx1 = pad_l + (uw * (ch + 1)) / 3 - 2;
            int sw = sx1 - sx0;
            if (sw < 12) sw = 12;
            draw_filled_curve(c, ch_vals[ch], (int)fcols, 255u, 22,
                              f_top[ch], f_bot[ch], strk[ch],
                              sx0, pad_t, sw, uh);
        }
    } else if (view == SCOPE_VIEW_LUMA) {
        u32 py[OPD_MAX_COLS];
        col_peak_profile(frame.y, frows, fcols, py);
        draw_filled_curve(c, py, (int)fcols, 255u, 56,
                          0x78E0E8F0u, 0x28788088u, 0xFFFFFFFFu,
                          pad_l, pad_t, uw, uh);
    } else if (view == SCOPE_VIEW_RGBW) {
        u32 pr[OPD_MAX_COLS], pg[OPD_MAX_COLS], pb[OPD_MAX_COLS];
        col_peak_profile(frame.r, frows, fcols, pr);
        col_peak_profile(frame.g, frows, fcols, pg);
        col_peak_profile(frame.b, frows, fcols, pb);
        draw_filled_curve(c, pb, (int)fcols, 255u, 56,
                          0x482078F0u, 0x18103888u, 0xFF38A0FFu, pad_l, pad_t, uw, uh);
        draw_filled_curve(c, pg, (int)fcols, 255u, 56,
                          0x4428C858u, 0x18106828u, 0xFF38FF68u, pad_l, pad_t, uw, uh);
        draw_filled_curve(c, pr, (int)fcols, 255u, 56,
                          0x44D82838u, 0x18701018u, 0xFFFF4050u, pad_l, pad_t, uw, uh);
    } else {
        u32 hr[32], hg[32], hb[32];
        memset(hr, 0, sizeof(hr));
        memset(hg, 0, sizeof(hg));
        memset(hb, 0, sizeof(hb));
        for (u32 row = 0; row < frows; ++row) {
            for (u32 col = 0; col < fcols; ++col) {
                hr[frame.r[row][col] >> 3]++;
                hg[frame.g[row][col] >> 3]++;
                hb[frame.b[row][col] >> 3]++;
            }
        }
        u32 maxv = 1u;
        const u32 *raws[3] = { hr, hg, hb };
        for (int ch = 0; ch < 3; ++ch) {
            u32 t1[32], t2[32];
            for (int i = 0; i < 32; ++i) {
                u32 l = (i > 0) ? raws[ch][i - 1] : raws[ch][i];
                u32 m = raws[ch][i];
                u32 r = (i < 31) ? raws[ch][i + 1] : raws[ch][i];
                t1[i] = (l + 2u * m + r + 2u) >> 2;
            }
            for (int i = 0; i < 32; ++i) {
                u32 l = (i > 0) ? t1[i - 1] : t1[i];
                u32 m = t1[i];
                u32 r = (i < 31) ? t1[i + 1] : t1[i];
                t2[i] = (l + 2u * m + r + 2u) >> 2;
                if (t2[i] > maxv) maxv = t2[i];
            }
        }
        draw_filled_curve(c, hb, 32, maxv, 56, 0x482078F0u, 0x18103888u, 0xFF38A0FFu,
                          pad_l, pad_t, uw, uh);
        draw_filled_curve(c, hg, 32, maxv, 56, 0x4428C858u, 0x18106828u, 0xFF38FF68u,
                          pad_l, pad_t, uw, uh);
        draw_filled_curve(c, hr, 32, maxv, 56, 0x44D82838u, 0x18701018u, 0xFFFF4050u,
                          pad_l, pad_t, uw, uh);

        pilot_canvas_draw_osd_text_v1(c, pad_l, pad_t + uh + 3, 2, 0xC8B0B8C0u, 0x00000000u, "0");
        pilot_canvas_draw_osd_text_v1(c, pad_l + uw / 2 - 11, pad_t + uh + 3, 2, 0xC8B0B8C0u, 0x00000000u, "50");
        pilot_canvas_draw_osd_text_v1(c, pad_l + uw - 34, pad_t + uh + 3, 2, 0xC8B0B8C0u, 0x00000000u, "100");
    }

    if (g_hud[0] != '\0')
        pilot_canvas_draw_osd_text_v1(c, 4, vh - 14, 1, 0xFFC0D0E0u,
                                      0x00000000u, g_hud);

    pilot_canvas_end_batch_v1(c);
}
