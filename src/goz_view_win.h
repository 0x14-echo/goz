/*
 * goz_view_win.h - Windows DXGI için yerel Win32 GDI canlı izleyici penceresi.
 * 0x14 ekosisteminin gözü için WDA_EXCLUDEFROMCAPTURE desteğiyle çalışır.
 */
#ifndef GOZ_VIEW_WIN_H
#define GOZ_VIEW_WIN_H

#include "goz_fb.h"
#include <windows.h>

typedef struct goz_view_win {
    HWND hwnd;
    ATOM cls;
    int32_t fb_w, fb_h;
    int32_t win_w, win_h;
    int closed;
    int need_redraw;
} goz_view_win;

int goz_view_win_init(goz_view_win *v, int32_t fb_w, int32_t fb_h, const char *title);
int goz_view_win_poll(goz_view_win *v); /* 0 tamam, -1 pencere kapatildi */
void goz_view_win_present(goz_view_win *v, const goz_fb *fb);
void goz_view_win_free(goz_view_win *v);

#endif /* GOZ_VIEW_WIN_H */
