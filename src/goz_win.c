/*
 * goz_win.c - Windows DXGI Masaüstü Çoğaltma arka ucu + giriş noktası.
 * 0x14 ekosisteminin gözü için düşük gecikmeli Windows yakalama motoru.
 *
 * IDXGIOutputDuplication::AcquireNextFrame() yalnızca masaüstü veya imleç
 * değiştiğinde uyanır; ekran sabitken %0 CPU tüketir. Her karedeki kirli/taşınan
 * dikdörtgenler küçük bir staging dokusuna şeritler halinde okunup çekirdeğe
 * iletilir; --view ve --record modlarında dahili Win32 pencere ve Media
 * Foundation MP4 kaydı doğrudan bu süreç içinde yürütülür.
 */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#define INITGUID
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <d3d11.h>
#include <dxgi1_2.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "goz_core.h"
#include "goz_fb.h"
#include "goz_record_win.h"
#include "goz_view_win.h"

#define GOZ_CAP_MIN_PX ((size_t)1 << 19)

static volatile LONG g_quit = 0;
static int g_graceful_ctrl = 0;

static BOOL WINAPI on_ctrl(DWORD type)
{
    (void)type;
    InterlockedExchange(&g_quit, 1);
    return g_graceful_ctrl ? TRUE : FALSE;
}

/* ================================================================ çıktı */

typedef struct out_target {
    HANDLE h;
    SOCKET s;
    int close_handle;
} out_target;

static int win_write(void *ctx, const char *data, size_t len)
{
    out_target *t = (out_target *)ctx;
    while (len > 0) {
        const int chunk = len > (1u << 30) ? (1 << 30) : (int)len;
        if (t->s != INVALID_SOCKET) {
            int k = send(t->s, data, chunk, 0);
            if (k <= 0) return -1;
            data += k;
            len -= (size_t)k;
        } else {
            DWORD k = 0;
            if (!WriteFile(t->h, data, (DWORD)chunk, &k, NULL) || k == 0) return -1;
            data += k;
            len -= k;
        }
    }
    return 0;
}

static int open_output(const char *spec, out_target *t)
{
    t->h = GetStdHandle(STD_OUTPUT_HANDLE);
    t->s = INVALID_SOCKET;
    t->close_handle = 0;
    if (!spec || strcmp(spec, "-") == 0) return 0;
    if (strncmp(spec, "tcp:", 4) != 0) {
        if (!strchr(spec, ':') || (spec[1] == ':' && (spec[2] == '\\' || spec[2] == '/'))) {
            t->h = CreateFileA(spec, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, NULL);
            if (t->h == INVALID_HANDLE_VALUE) {
                fprintf(stderr, "goz: çıktı dosyası açılamadı: %s\n", spec);
                return -1;
            }
            t->close_handle = 1;
            return 0;
        }
        fprintf(stderr, "goz: Windows'ta çıktı -, dosya yolu veya tcp:host:port olmalıdır\n");
        return -1;
    }
    char host[256];
    const char *hp = spec + 4, *colon = strrchr(hp, ':');
    if (!colon || colon == hp || (size_t)(colon - hp) >= sizeof(host) || !colon[1]) {
        fprintf(stderr, "goz: tcp:host:port biçimi bekleniyordu\n");
        return -1;
    }
    memcpy(host, hp, (size_t)(colon - hp));
    host[colon - hp] = '\0';
    char *h = host;
    size_t hl = strlen(h);
    if (hl >= 2 && h[0] == '[' && h[hl - 1] == ']') {
        h[hl - 1] = '\0';
        h++;
    }
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return -1;
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(h, colon + 1, &hints, &res) != 0) {
        fprintf(stderr, "goz: adres çözümlenemedi: %s\n", hp);
        return -1;
    }
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        SOCKET s = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (s == INVALID_SOCKET) continue;
        if (connect(s, a->ai_addr, (int)a->ai_addrlen) == 0) {
            t->s = s;
            break;
        }
        closesocket(s);
    }
    freeaddrinfo(res);
    if (t->s == INVALID_SOCKET) {
        fprintf(stderr, "goz: %s adresine bağlanılamadı\n", hp);
        return -1;
    }
    return 0;
}

/* ================================================================= DXGI */

typedef struct win {
    const goz_opts *o;
    goz_out *out;

    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    IDXGIOutput1 *output;
    IDXGIOutputDuplication *dup;
    ID3D11Texture2D *staging;
    int32_t st_rows;

    int32_t w, h;
    goz_pixfmt fmt;
    goz_grid grid;
    goz_cursor cur;
    goz_rect cur_drawn;
    goz_rects rects;
    int ptr_visible;

    int want_fb;
    goz_fb fb;
    int view_active;
    goz_view_win view;
    goz_record_win *rec;
    ULONGLONG rec_last_ms;

    BYTE *meta;
    UINT meta_cap;
    BYTE *shape;
    UINT shape_cap;
    uint32_t *argb;
    size_t argb_cap;

    unsigned long long frames;
} win;

static void release_dup(win *w)
{
    if (w->staging) ID3D11Texture2D_Release(w->staging);
    if (w->dup) IDXGIOutputDuplication_Release(w->dup);
    w->staging = NULL;
    w->dup = NULL;
}

static void release_all(win *w)
{
    if (w->rec) {
        goz_record_win_close(w->rec, &w->fb, GetTickCount64());
        w->rec = NULL;
    }
    if (w->view_active) {
        goz_view_win_free(&w->view);
        w->view_active = 0;
    }
    goz_fb_free(&w->fb);

    release_dup(w);
    if (w->output) IDXGIOutput1_Release(w->output);
    if (w->ctx) ID3D11DeviceContext_Release(w->ctx);
    if (w->dev) ID3D11Device_Release(w->dev);
    w->output = NULL;
    w->ctx = NULL;
    w->dev = NULL;
}

/* Monitör #index sahibini D3D11 aygıtı olarak aç. */
static int open_device(win *w, int index)
{
    IDXGIFactory1 *f = NULL;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&f))) return -1;
    IDXGIAdapter1 *ad = NULL;
    IDXGIOutput *op = NULL;
    int n = 0, found = 0;
    for (UINT a = 0; !found && IDXGIFactory1_EnumAdapters1(f, a, &ad) != DXGI_ERROR_NOT_FOUND; a++) {
        for (UINT i = 0; IDXGIAdapter1_EnumOutputs(ad, i, &op) != DXGI_ERROR_NOT_FOUND; i++) {
            if (n++ == index) {
                found = 1;
                break;
            }
            IDXGIOutput_Release(op);
            op = NULL;
        }
        if (!found) {
            IDXGIAdapter1_Release(ad);
            ad = NULL;
        }
    }
    IDXGIFactory1_Release(f);
    if (!found) {
        fprintf(stderr, "goz: monitör %d bulunamadı (%d mevcut)\n", index, n);
        return -1;
    }
    HRESULT hr = D3D11CreateDevice((IDXGIAdapter *)ad, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0, D3D11_SDK_VERSION,
                                   &w->dev, NULL, &w->ctx);
    if (SUCCEEDED(hr)) hr = IDXGIOutput_QueryInterface(op, &IID_IDXGIOutput1, (void **)&w->output);
    IDXGIOutput_Release(op);
    IDXGIAdapter1_Release(ad);
    if (FAILED(hr)) {
        fprintf(stderr, "goz: D3D11 / IDXGIOutput1 kullanılamıyor (0x%08lx)\n", (unsigned long)hr);
        return -1;
    }
    return 0;
}

static int setup_geometry(win *w, int32_t width, int32_t height)
{
    goz_grid_free(&w->grid);
    if (w->staging) ID3D11Texture2D_Release(w->staging);
    w->staging = NULL;
    w->w = width;
    w->h = height;
    int32_t cell = goz_pick_cell(width, height, w->o->cell, w->o->budget);
    if (cell != w->o->cell)
        fprintf(stderr, "goz: %ldx%ld ve hücre %ld için bütçe aşıldı; hücre %ld kullanılıyor\n",
                (long)width, (long)height, (long)w->o->cell, (long)cell);
    if (goz_grid_init(&w->grid, width, height, cell, w->o->threshold, w->fmt) != 0) return -1;

    if (w->want_fb) {
        goz_fb_free(&w->fb);
        if (goz_fb_init(&w->fb, width, height) != 0) return -1;
    }

    size_t cap = (size_t)width * (size_t)cell;
    if (cap < GOZ_CAP_MIN_PX) cap = GOZ_CAP_MIN_PX;
    w->st_rows = goz_strip_rows(cap, width, cell);
    if (w->st_rows > height) w->st_rows = height;

    D3D11_TEXTURE2D_DESC d;
    memset(&d, 0, sizeof(d));
    d.Width = (UINT)width;
    d.Height = (UINT)w->st_rows;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateTexture2D(w->dev, &d, NULL, &w->staging))) return -1;
    if (w->o->verbose)
        fprintf(stderr, "goz: ekran %ldx%ld hücre %ld durum %zu KiB staging %zu KiB\n",
                (long)width, (long)height, (long)cell, goz_grid_bytes(width, height, cell) / 1024,
                (size_t)width * (size_t)w->st_rows * 4 / 1024);
    return 0;
}

static int open_dup(win *w)
{
    release_dup(w);
    for (int tries = 0; tries < 200; tries++) {
        HRESULT hr = IDXGIOutput1_DuplicateOutput(w->output, (IUnknown *)w->dev, &w->dup);
        if (SUCCEEDED(hr)) break;
        if (hr != E_ACCESSDENIED && hr != DXGI_ERROR_SESSION_DISCONNECTED && hr != DXGI_ERROR_UNSUPPORTED &&
            hr != DXGI_ERROR_NOT_CURRENTLY_AVAILABLE) {
            fprintf(stderr, "goz: DuplicateOutput başarısız (0x%08lx)\n", (unsigned long)hr);
            return -1;
        }
        Sleep(250);
    }
    if (!w->dup) return -1;
    DXGI_OUTDUPL_DESC dd;
    IDXGIOutputDuplication_GetDesc(w->dup, &dd);
    if (dd.ModeDesc.Format != DXGI_FORMAT_B8G8R8A8_UNORM && dd.ModeDesc.Format != DXGI_FORMAT_UNKNOWN) {
        fprintf(stderr, "goz: desteklenmeyen masaüstü biçimi %d\n", (int)dd.ModeDesc.Format);
        return -1;
    }
    if (dd.Rotation != DXGI_MODE_ROTATION_IDENTITY && dd.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED)
        fprintf(stderr, "goz: uyarı: döndürülmüş ekran, koordinatlar ham uzaydadır\n");
    return setup_geometry(w, (int32_t)dd.ModeDesc.Width, (int32_t)dd.ModeDesc.Height);
}

static void *grow(void *p, size_t *cap, size_t need, size_t elem)
{
    if (need <= *cap) return p;
    void *q = realloc(p, need * elem);
    if (!q) return NULL;
    *cap = need;
    return q;
}

static void update_shape(win *w, UINT size)
{
    size_t cap = w->shape_cap;
    BYTE *buf = (BYTE *)grow(w->shape, &cap, size, 1);
    if (!buf) return;
    w->shape = buf;
    w->shape_cap = (UINT)cap;
    UINT used = 0;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO si;
    if (FAILED(IDXGIOutputDuplication_GetFramePointerShape(w->dup, size, buf, &used, &si))) return;

    const int32_t sw = (int32_t)si.Width;
    const int32_t sh = si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME ? (int32_t)si.Height / 2 : (int32_t)si.Height;
    if (sw <= 0 || sh <= 0 || sw > 1024 || sh > 1024) return;
    uint32_t *argb = (uint32_t *)grow(w->argb, &w->argb_cap, (size_t)sw * (size_t)sh, sizeof(uint32_t));
    if (!argb) return;
    w->argb = argb;

    for (int32_t y = 0; y < sh; y++) {
        for (int32_t x = 0; x < sw; x++) {
            uint32_t out = 0;
            if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
                const BYTE *andm = buf + (size_t)y * si.Pitch, *xorm = buf + (size_t)(y + sh) * si.Pitch;
                const int a = (andm[x / 8] >> (7 - x % 8)) & 1, xo = (xorm[x / 8] >> (7 - x % 8)) & 1;
                if (!a) out = xo ? 0xffffffffu : 0xff000000u;
                else if (xo) out = 0xff000000u;
            } else {
                const uint32_t p = ((const uint32_t *)(buf + (size_t)y * si.Pitch))[x];
                const uint32_t a = p >> 24, r = (p >> 16) & 0xffu, g = (p >> 8) & 0xffu, b = p & 0xffu;
                if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR) {
                    out = (a << 24) | (((r * a + 127u) / 255u) << 16) | (((g * a + 127u) / 255u) << 8) |
                          ((b * a + 127u) / 255u);
                } else {
                    out = (a == 0 || (p & 0xffffffu) != 0) ? (0xff000000u | (p & 0xffffffu)) : 0u;
                }
            }
            argb[(size_t)y * (size_t)sw + (size_t)x] = out;
        }
    }
    goz_cursor_set_image(&w->cur, sw, sh, 0, 0, argb);
}

static void process_rect(win *w, ID3D11Texture2D *desk, goz_rect r, goz_mode mode)
{
    for (int32_t y = r.y; y < r.y + r.h && !w->out->failed; y += w->st_rows) {
        goz_rect s = {r.x, y, r.w, (r.y + r.h - y) < w->st_rows ? (r.y + r.h - y) : w->st_rows};
        D3D11_BOX b = {(UINT)s.x, (UINT)s.y, 0, (UINT)(s.x + s.w), (UINT)(s.y + s.h), 1};
        ID3D11DeviceContext_CopySubresourceRegion(w->ctx, (ID3D11Resource *)w->staging, 0, 0, 0, 0,
                                                  (ID3D11Resource *)desk, 0, &b);
        D3D11_MAPPED_SUBRESOURCE m;
        if (FAILED(ID3D11DeviceContext_Map(w->ctx, (ID3D11Resource *)w->staging, 0, D3D11_MAP_READ_WRITE, 0, &m)))
            continue;
        uint32_t *px = (uint32_t *)m.pData;
        const size_t stride = m.RowPitch / 4u;
        if (w->o->cursor) goz_cursor_blend(&w->cur, px, stride, s, w->fmt);
        goz_grid_process(&w->grid, px, stride, s, w->out, mode);
        if (w->want_fb && w->fb.px) goz_fb_sync_rect(&w->fb, &w->grid, s);
        ID3D11DeviceContext_Unmap(w->ctx, (ID3D11Resource *)w->staging, 0);
    }
}

static void add_metadata_rects(win *w, const DXGI_OUTDUPL_FRAME_INFO *fi)
{
    if (fi->TotalMetadataBufferSize == 0) return;
    size_t cap = w->meta_cap;
    BYTE *m = (BYTE *)grow(w->meta, &cap, fi->TotalMetadataBufferSize, 1);
    if (!m) {
        goz_rect all = {0, 0, w->w, w->h};
        goz_rects_add(&w->rects, all, &w->grid);
        return;
    }
    w->meta = m;
    w->meta_cap = (UINT)cap;
    UINT used = 0, used2 = 0;
    if (SUCCEEDED(IDXGIOutputDuplication_GetFrameMoveRects(w->dup, w->meta_cap, (DXGI_OUTDUPL_MOVE_RECT *)m, &used))) {
        const DXGI_OUTDUPL_MOVE_RECT *mv = (const DXGI_OUTDUPL_MOVE_RECT *)m;
        for (UINT i = 0; i < used / sizeof(*mv); i++) {
            const RECT *d = &mv[i].DestinationRect;
            goz_rect r = {d->left, d->top, d->right - d->left, d->bottom - d->top};
            goz_rects_add(&w->rects, r, &w->grid);
        }
    }
    if (SUCCEEDED(IDXGIOutputDuplication_GetFrameDirtyRects(w->dup, w->meta_cap - used, (RECT *)(m + used), &used2))) {
        const RECT *dr = (const RECT *)(m + used);
        for (UINT i = 0; i < used2 / sizeof(RECT); i++) {
            goz_rect r = {dr[i].left, dr[i].top, dr[i].right - dr[i].left, dr[i].bottom - dr[i].top};
            goz_rects_add(&w->rects, r, &w->grid);
        }
    }
}

static int run(win *w)
{
    const LONGLONG interval_ms = w->o->fps > 0 ? 1000 / w->o->fps : 0;
    int need_seed = 1;

    while (!g_quit && !w->out->failed) {
        if (w->view_active) {
            if (goz_view_win_poll(&w->view) != 0) break;
            if (w->view.need_redraw && w->fb.px) goz_view_win_present(&w->view, &w->fb);
        }

        UINT acq_ms = INFINITE;
        if (w->view_active) acq_ms = 16;
        else if (w->rec) acq_ms = 1000;

        DXGI_OUTDUPL_FRAME_INFO fi;
        IDXGIResource *res = NULL;
        HRESULT hr = IDXGIOutputDuplication_AcquireNextFrame(w->dup, acq_ms, &fi, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            if (w->rec && w->fb.px) {
                ULONGLONG now = GetTickCount64();
                if (now - w->rec_last_ms >= 1000ULL) {
                    if (goz_record_win_frame(w->rec, &w->fb, now) != 0) return -1;
                    w->rec_last_ms = now;
                }
            }
            continue;
        }
        if (hr == DXGI_ERROR_ACCESS_LOST) {
            if (open_dup(w) != 0) return -1;
            need_seed = 1;
            continue;
        }
        if (FAILED(hr)) {
            fprintf(stderr, "goz: AcquireNextFrame başarısız (0x%08lx)\n", (unsigned long)hr);
            return -1;
        }

        const ULONGLONG t0 = GetTickCount64();
        w->frames++;
        goz_rects_clear(&w->rects);

        if (w->o->cursor && fi.LastMouseUpdateTime.QuadPart != 0) {
            w->ptr_visible = fi.PointerPosition.Visible;
            w->cur.px = fi.PointerPosition.Position.x;
            w->cur.py = fi.PointerPosition.Position.y;
            if (fi.PointerShapeBufferSize) update_shape(w, fi.PointerShapeBufferSize);
        }
        if (w->o->cursor) w->cur.visible = w->ptr_visible && w->cur.w > 0;

        int updated = 0;
        ID3D11Texture2D *desk = NULL;
        if (SUCCEEDED(IDXGIResource_QueryInterface(res, &IID_ID3D11Texture2D, (void **)&desk))) {
            if (need_seed) {
                goz_rect all = {0, 0, w->w, w->h};
                process_rect(w, desk, all, w->o->initial ? GOZ_SEED_EMIT : GOZ_SEED);
                w->cur_drawn = goz_cursor_rect(&w->cur);
                need_seed = 0;
                updated = 1;
            } else {
                if (fi.LastPresentTime.QuadPart != 0) add_metadata_rects(w, &fi);
                goz_rect now = goz_cursor_rect(&w->cur);
                if (w->o->cursor && fi.LastMouseUpdateTime.QuadPart != 0) {
                    goz_rects_add(&w->rects, w->cur_drawn, &w->grid);
                    goz_rects_add(&w->rects, now, &w->grid);
                    w->cur_drawn = now;
                }
                for (int32_t i = 0; i < w->rects.n; i++) {
                    process_rect(w, desk, w->rects.r[i], GOZ_DIFF);
                    updated = 1;
                }
            }
            ID3D11Texture2D_Release(desk);
        }
        IDXGIResource_Release(res);
        IDXGIOutputDuplication_ReleaseFrame(w->dup);
        goz_out_flush(w->out);

        if (w->o->view && !w->view_active) {
            char title[96];
            snprintf(title, sizeof(title), "g\xC3\xB6z (%ldx%ld, h\xC3\xBC" "cre %ld)",
                     (long)w->w, (long)w->h, (long)w->grid.cell);
            if (goz_view_win_init(&w->view, w->w, w->h, title) != 0) return -1;
            w->view_active = 1;
            goz_view_win_present(&w->view, &w->fb);
        } else if (updated && w->view_active) {
            goz_view_win_present(&w->view, &w->fb);
        }

        if (w->o->record && !w->rec) {
            int32_t rec_fps = w->o->fps > 0 ? w->o->fps : 30;
            w->rec = goz_record_win_open(w->o->record, w->w, w->h, rec_fps, w->o->verbose);
            if (!w->rec) return -1;
            w->rec_last_ms = t0;
            if (goz_record_win_frame(w->rec, &w->fb, t0) != 0) return -1;
        } else if (updated && w->rec) {
            if (goz_record_win_frame(w->rec, &w->fb, t0) != 0) return -1;
            w->rec_last_ms = t0;
        }

        const ULONGLONG spent = GetTickCount64() - t0;
        if ((LONGLONG)spent < interval_ms) Sleep((DWORD)(interval_ms - (LONGLONG)spent));
    }
    return 0;
}

int main(int argc, char **argv)
{
    goz_opts o;
    int pr = goz_parse_args(argc, argv, &o);
    if (pr != 0) return pr > 0 ? 0 : 2;
    g_graceful_ctrl = (o.view || o.record != NULL);
    SetConsoleCtrlHandler(on_ctrl, TRUE);

    const int emit_text = (!o.view && !o.record) || (o.output != NULL);
    out_target t;
    memset(&t, 0, sizeof(t));
    t.s = INVALID_SOCKET;
    if (emit_text && open_output(o.output, &t) != 0) return 1;

    static goz_out out;
    goz_out_init(&out, emit_text ? win_write : NULL, emit_text ? &t : NULL);

    static win w;
    memset(&w, 0, sizeof(w));
    w.o = &o;
    w.out = &out;
    w.want_fb = (o.view || o.record != NULL);
    w.fmt = goz_pixfmt_make(16, 8, 0); /* B8G8R8A8 = 0xAARRGGBB */

    int rc = 1;
    if (open_device(&w, o.monitor) == 0 && open_dup(&w) == 0) rc = run(&w) == 0 ? 0 : 1;

    goz_out_flush(&out);
    if (o.verbose) {
        if (w.rec)
            fprintf(stderr, "goz: kare %llu nokta %llu kayit_kare %llu\n", w.frames,
                    (unsigned long long)out.points,
                    (unsigned long long)goz_record_win_frames(w.rec));
        else
            fprintf(stderr, "goz: kare %llu nokta %llu\n", w.frames,
                    (unsigned long long)out.points);
    }
    release_all(&w);
    goz_grid_free(&w.grid);
    goz_cursor_free(&w.cur);
    free(w.meta);
    free(w.shape);
    free(w.argb);
    if (t.close_handle) CloseHandle(t.h);
    if (t.s != INVALID_SOCKET) {
        closesocket(t.s);
        WSACleanup();
    }
    return rc;
}
