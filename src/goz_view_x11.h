/*
 * goz_view_x11.h - goz_fb için yerel XCB + MIT-SHM canlı pencere modülü.
 */
#ifndef GOZ_VIEW_X11_H
#define GOZ_VIEW_X11_H

#include "goz_fb.h"
#include <xcb/shm.h>
#include <xcb/xcb.h>

typedef struct goz_view_x11 {
    xcb_connection_t *c;
    xcb_window_t root;
    xcb_window_t win;
    xcb_gcontext_t gc;
    xcb_atom_t atom_wm_protocols;
    xcb_atom_t atom_wm_delete;
    xcb_get_keyboard_mapping_reply_t *keymap;
    uint8_t min_keycode;
    uint8_t max_keycode;
    uint8_t depth;
    goz_pixfmt fmt;
    int native_bgrx;

    int32_t fb_w, fb_h;
    int32_t win_w, win_h;
    int mapped;
    int closed;
    int need_redraw;

    int use_shm;
    xcb_shm_seg_t seg;
    uint32_t *disp_px;
    int32_t disp_w, disp_h;
    int disp_is_shm;
} goz_view_x11;

int goz_view_x11_init(goz_view_x11 *v, int32_t fb_w, int32_t fb_h, const char *title);
int goz_view_x11_fd(const goz_view_x11 *v);
xcb_window_t goz_view_x11_window(const goz_view_x11 *v);
int goz_view_x11_poll(goz_view_x11 *v); /* 0 tamam, -1 kapatildi veya hata */
void goz_view_x11_present(goz_view_x11 *v, const goz_fb *fb);
void goz_view_x11_flush(goz_view_x11 *v);
void goz_view_x11_free(goz_view_x11 *v);

#endif /* GOZ_VIEW_X11_H */
