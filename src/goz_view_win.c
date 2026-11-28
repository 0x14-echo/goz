/*
 * goz_view_win.c - Windows yerel Win32 GDI canlı izleyici penceresi.
 * 0x14 ekosisteminin gözü için WDA_EXCLUDEFROMCAPTURE desteğiyle çalışır.
 */
#define WIN32_LEAN_AND_MEAN
#include "goz_view_win.h"

#include <stdio.h>
#include <string.h>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

static void resize_to(goz_view_win *v, int32_t cw, int32_t ch)
{
    RECT rc = {0, 0, cw, ch};
    DWORD style = (DWORD)GetWindowLongPtrW(v->hwnd, GWL_STYLE);
    DWORD ex_style = (DWORD)GetWindowLongPtrW(v->hwnd, GWL_EXSTYLE);
    AdjustWindowRectEx(&rc, style, FALSE, ex_style);
    SetWindowPos(v->hwnd, NULL, 0, 0, rc.right - rc.left, rc.bottom - rc.top,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

static LRESULT CALLBACK view_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    if (msg == WM_NCCREATE) {
        const CREATESTRUCTW *cs = (const CREATESTRUCTW *)lp;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)cs->lpCreateParams);
        return TRUE;
    }

    goz_view_win *v = (goz_view_win *)(uintptr_t)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (!v) return DefWindowProcW(hwnd, msg, wp, lp);

    switch (msg) {
    case WM_CLOSE:
        v->closed = 1;
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        v->closed = 1;
        return 0;
    case WM_SIZE:
        v->win_w = LOWORD(lp);
        v->win_h = HIWORD(lp);
        v->need_redraw = 1;
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        v->need_redraw = 1;
        return 0;
    }
    case WM_KEYDOWN:
        if (wp == VK_ESCAPE || wp == 'Q') {
            v->closed = 1;
            return 0;
        }
        if (wp == '1' && v->fb_w > 0 && v->fb_h > 0) {
            int32_t tw = v->fb_w, th = v->fb_h;
            if ((v->fb_w > 1280 || v->fb_h > 800) && v->win_w == v->fb_w && v->win_h == v->fb_h) {
                tw = v->fb_w > 1 ? v->fb_w / 2 : 1;
                th = v->fb_h > 1 ? v->fb_h / 2 : 1;
            }
            resize_to(v, tw, th);
            return 0;
        }
        break;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int goz_view_win_init(goz_view_win *v, int32_t fb_w, int32_t fb_h, const char *title)
{
    memset(v, 0, sizeof(*v));
    v->fb_w = fb_w;
    v->fb_h = fb_h;
    if (fb_w <= 1280 && fb_h <= 800) {
        v->win_w = fb_w;
        v->win_h = fb_h;
    } else {
        v->win_w = fb_w > 1 ? fb_w / 2 : 1;
        v->win_h = fb_h > 1 ? fb_h / 2 : 1;
    }

    HINSTANCE inst = GetModuleHandleW(NULL);
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = view_wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512)); /* IDC_ARROW */
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.lpszClassName = L"GozViewWindow";
    v->cls = RegisterClassExW(&wc);
    if (!v->cls && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        fprintf(stderr, "goz: Win32 pencere sınıfı kaydedilemedi\n");
        return -1;
    }

    WCHAR wtitle[128];
    if (!title || MultiByteToWideChar(CP_UTF8, 0, title, -1, wtitle, 128) <= 0)
        wcscpy(wtitle, L"g\x00f6z");

    DWORD style = WS_OVERLAPPEDWINDOW | WS_VISIBLE;
    RECT rc = {0, 0, v->win_w, v->win_h};
    AdjustWindowRectEx(&rc, style, FALSE, 0);

    v->hwnd = CreateWindowExW(0, L"GozViewWindow", wtitle, style, CW_USEDEFAULT, CW_USEDEFAULT,
                              rc.right - rc.left, rc.bottom - rc.top, NULL, NULL, inst, v);
    if (!v->hwnd) {
        fprintf(stderr, "goz: Win32 penceresi açılamadı\n");
        goz_view_win_free(v);
        return -1;
    }

    /* Kendi penceremizi DXGI masaüstü yakalamasından hariç tut (ayna döngüsü yok). */
    SetWindowDisplayAffinity(v->hwnd, WDA_EXCLUDEFROMCAPTURE);
    ShowWindow(v->hwnd, SW_SHOW);
    UpdateWindow(v->hwnd);
    v->need_redraw = 1;
    return 0;
}

int goz_view_win_poll(goz_view_win *v)
{
    if (!v || v->closed || !v->hwnd) return -1;
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            v->closed = 1;
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return v->closed ? -1 : 0;
}

void goz_view_win_present(goz_view_win *v, const goz_fb *fb)
{
    if (!v || v->closed || !v->hwnd || !fb || !fb->px || fb->w <= 0 || fb->h <= 0 ||
        v->win_w <= 0 || v->win_h <= 0)
        return;

    v->fb_w = fb->w;
    v->fb_h = fb->h;

    HDC hdc = GetDC(v->hwnd);
    if (!hdc) return;

    int32_t out_w, out_h;
    if ((int64_t)v->win_w * fb->h <= (int64_t)v->win_h * fb->w) {
        out_w = v->win_w;
        out_h = (int32_t)(((int64_t)v->win_w * fb->h) / fb->w);
    } else {
        out_h = v->win_h;
        out_w = (int32_t)(((int64_t)v->win_h * fb->w) / fb->h);
    }
    if (out_w < 1) out_w = 1;
    if (out_h < 1) out_h = 1;
    int32_t off_x = (v->win_w - out_w) / 2;
    int32_t off_y = (v->win_h - out_h) / 2;

    if (out_w < v->win_w || out_h < v->win_h) {
        HBRUSH black = (HBRUSH)GetStockObject(BLACK_BRUSH);
        RECT r = {0, 0, v->win_w, v->win_h};
        FillRect(hdc, &r, black);
    }

    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = fb->w;
    bmi.bmiHeader.biHeight = -fb->h; /* üstten alta */
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    SetStretchBltMode(hdc, HALFTONE);
    SetBrushOrgEx(hdc, 0, 0, NULL);
    StretchDIBits(hdc, off_x, off_y, out_w, out_h, 0, 0, fb->w, fb->h, fb->px, &bmi,
                  DIB_RGB_COLORS, SRCCOPY);
    ReleaseDC(v->hwnd, hdc);
    v->need_redraw = 0;
}

void goz_view_win_free(goz_view_win *v)
{
    if (!v) return;
    if (v->hwnd) {
        DestroyWindow(v->hwnd);
        v->hwnd = NULL;
    }
    if (v->cls) {
        UnregisterClassW(L"GozViewWindow", GetModuleHandleW(NULL));
        v->cls = 0;
    }
}
