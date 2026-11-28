/*
 * goz_view_wl.h - goz_fb için yerel Wayland (wl_shm + xdg-shell) canlı pencere modülü.
 * 0x14 ekosisteminin gözü için olay güdümlü görselleştirme sağlar.
 */
#ifndef GOZ_VIEW_WL_H
#define GOZ_VIEW_WL_H

#include "goz_fb.h"
#include "xdg-shell-client-protocol.h"
#include <wayland-client.h>

typedef struct goz_wl_buf {
    struct wl_buffer *buf;
    uint32_t *px;
    size_t bytes;
    int32_t w, h;
    int busy;
} goz_wl_buf;

typedef struct goz_view_wl {
    struct wl_display *dpy;
    struct wl_registry *reg;
    struct wl_compositor *comp;
    struct wl_shm *shm;
    struct xdg_wm_base *wm;
    struct wl_seat *seat;
    struct wl_keyboard *kbd;
    struct wl_surface *surf;
    struct xdg_surface *xdg_surf;
    struct xdg_toplevel *top;

    int32_t fb_w, fb_h;
    int32_t win_w, win_h;
    int32_t pend_w, pend_h;
    int configured;
    int closed;
    int need_redraw;

    goz_wl_buf bufs[2];
    int cur_buf;
} goz_view_wl;

int goz_view_wl_init(goz_view_wl *v, int32_t fb_w, int32_t fb_h, const char *title);
int goz_view_wl_fd(const goz_view_wl *v);
int goz_view_wl_poll(goz_view_wl *v); /* 0 tamam, -1 pencere kapatildi veya hata */
void goz_view_wl_present(goz_view_wl *v, const goz_fb *fb);
void goz_view_wl_flush(goz_view_wl *v);
void goz_view_wl_free(goz_view_wl *v);

#endif /* GOZ_VIEW_WL_H */
