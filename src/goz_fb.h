/*
 * goz_fb.h - goz_grid durumunu aynalayan tam ekran 32-bit piksel kare tamponu.
 * 0x14 ekosisteminin gözü için yerel görüntü ve MP4 kaydı ortak yüzeyidir.
 *
 * Piksel yerleşimi 0xffRRGGBB biçimindedir (küçük endian bellekte B,G,R,X);
 * 24-bit TrueColor X11 ZPixmap, Wayland WL_SHM_FORMAT_XRGB8888, Win32 DIB/MF_RGB32
 * ve FFmpeg AV_PIX_FMT_BGR0 ile doğrudan uyumludur.
 */
#ifndef GOZ_FB_H
#define GOZ_FB_H

#include "goz_core.h"

typedef struct goz_fb {
    int32_t w, h;
    uint32_t *px; /* w * h piksel: 0xff000000u | (R<<16) | (G<<8) | B */
} goz_fb;

int goz_fb_init(goz_fb *fb, int32_t w, int32_t h);
void goz_fb_free(goz_fb *fb);
void goz_fb_sync_rect(goz_fb *fb, const goz_grid *g, goz_rect r);

#endif /* GOZ_FB_H */
