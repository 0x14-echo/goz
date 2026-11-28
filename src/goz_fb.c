/*
 * goz_fb.c - goz_grid durumunu aynalayan tam ekran 32-bit piksel kare tamponu.
 */
#include "goz_fb.h"

#include <stdlib.h>
#include <string.h>

int goz_fb_init(goz_fb *fb, int32_t w, int32_t h)
{
    memset(fb, 0, sizeof(*fb));
    if (w <= 0 || h <= 0) return -1;
    size_t n = (size_t)w * (size_t)h;
    fb->px = (uint32_t *)calloc(n, sizeof(uint32_t));
    if (!fb->px) return -1;
    fb->w = w;
    fb->h = h;
    return 0;
}

void goz_fb_free(goz_fb *fb)
{
    free(fb->px);
    fb->px = NULL;
    fb->w = 0;
    fb->h = 0;
}

void goz_fb_sync_rect(goz_fb *fb, const goz_grid *g, goz_rect r)
{
    if (!fb || !fb->px || !g || !g->rgb) return;

    int32_t max_w = fb->w < g->width ? fb->w : g->width;
    int32_t max_h = fb->h < g->height ? fb->h : g->height;
    int32_t x0 = r.x < 0 ? 0 : r.x;
    int32_t y0 = r.y < 0 ? 0 : r.y;
    int32_t x1 = r.x + r.w > max_w ? max_w : r.x + r.w;
    int32_t y1 = r.y + r.h > max_h ? max_h : r.y + r.h;
    if (x1 <= x0 || y1 <= y0) return;

    const int32_t c = g->cell;
    if (c == 1) {
        for (int32_t y = y0; y < y1; y++) {
            const uint8_t *src = g->rgb + ((size_t)y * (size_t)g->gw + (size_t)x0) * 3u;
            uint32_t *dst = fb->px + (size_t)y * (size_t)fb->w + (size_t)x0;
            for (int32_t x = 0; x < x1 - x0; x++, src += 3)
                dst[x] = 0xff000000u | ((uint32_t)src[0] << 16) | ((uint32_t)src[1] << 8) |
                         (uint32_t)src[2];
        }
        return;
    }

    int32_t cx0 = x0 / c;
    int32_t cy0 = y0 / c;
    int32_t cx1 = (x1 - 1) / c;
    int32_t cy1 = (y1 - 1) / c;

    for (int32_t cy = cy0; cy <= cy1; cy++) {
        int32_t py0 = cy * c;
        int32_t py1 = py0 + c;
        if (py0 < y0) py0 = y0;
        if (py1 > y1) py1 = y1;
        const uint8_t *row_rgb = g->rgb + ((size_t)cy * (size_t)g->gw + (size_t)cx0) * 3u;

        for (int32_t cx = cx0; cx <= cx1; cx++, row_rgb += 3) {
            int32_t px0 = cx * c;
            int32_t px1 = px0 + c;
            if (px0 < x0) px0 = x0;
            if (px1 > x1) px1 = x1;
            const uint32_t col = 0xff000000u | ((uint32_t)row_rgb[0] << 16) |
                                 ((uint32_t)row_rgb[1] << 8) | (uint32_t)row_rgb[2];
            for (int32_t y = py0; y < py1; y++) {
                uint32_t *dst = fb->px + (size_t)y * (size_t)fb->w;
                for (int32_t x = px0; x < px1; x++) dst[x] = col;
            }
        }
    }
}
