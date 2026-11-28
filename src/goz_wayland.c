/*
 * goz_wayland.c - Wayland arka ucu (wlr-screencopy v2/v3 + wl_shm + xdg-shell).
 * 0x14 ekosisteminin gözü için olay güdümlü Wayland yakalama katmanı.
 *
 * Ekran sabitken %0 CPU tüketimi nasıl sağlanır:
 *   İlk kare copy() ile alındıktan sonra her karede copy_with_damage()
 *   kullanılır. Bileştirici, gerçekten hasar oluşana dek kareyi bekletir ve
 *   uygulama ppoll() içinde uyur. Hasar oluşunca yalnızca değişen ızgara
 *   hücreleri işlenir, tam kare tamponu ve canlı pencere/MP4 güncellenir.
 */
#define _GNU_SOURCE
#include "goz_fb.h"
#include "goz_posix.h"
#include "goz_record.h"
#include "goz_view_wl.h"
#include "wlr-screencopy-client-protocol.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>

#define GOZ_WL_MAX_OUTPUTS 64

typedef struct wl_ctx {
    const goz_opts *o;
    goz_out *out;

    struct wl_display *dpy;
    struct wl_registry *reg;
    struct wl_shm *shm;
    struct zwlr_screencopy_manager_v1 *mgr;
    uint32_t mgr_ver;

    struct wl_output *outputs[GOZ_WL_MAX_OUTPUTS];
    int n_outputs;
    struct wl_output *target;

    /* paylaşılan yakalama tamponu */
    struct wl_buffer *buf;
    uint32_t *shm_px;
    size_t shm_bytes;
    uint32_t shm_fmt;
    int32_t w, h;
    uint32_t stride_bytes;
    size_t stride_px;
    goz_pixfmt fmt;

    /* cell > 1 ve y_invert için geçici şerit tamponu */
    uint32_t *inv_band;
    size_t inv_band_cap;

    goz_grid grid;
    goz_rects rects;
    int need_seed;

    /* dahili tam ekran kare tamponu, canlı pencere ve MP4 kaydı */
    int want_fb;
    goz_fb fb;
    int view_active;
    goz_view_wl view;
    goz_record *rec;
    int64_t rec_last_ns;

    /* kare başına protokol durumu */
    struct zwlr_screencopy_frame_v1 *frame;
    int f_has_shm, f_buf_done, f_ready, f_failed, f_y_invert;
    uint32_t f_fmt, f_w, f_h, f_stride;

    uint64_t frames, pixels;
} wl_ctx;

/* ------------------------------------------------------------ piksel biçimi */

static int shm_fmt_to_pixfmt(uint32_t wl_fmt, goz_pixfmt *out)
{
    uint8_t rs, gs, bs;
    switch (wl_fmt) {
    case WL_SHM_FORMAT_ARGB8888:
    case WL_SHM_FORMAT_XRGB8888:
        rs = 16; gs = 8; bs = 0;
        break;
    case WL_SHM_FORMAT_ABGR8888:
    case WL_SHM_FORMAT_XBGR8888:
        rs = 0; gs = 8; bs = 16;
        break;
    case WL_SHM_FORMAT_RGBA8888:
    case WL_SHM_FORMAT_RGBX8888:
        rs = 24; gs = 16; bs = 8;
        break;
    case WL_SHM_FORMAT_BGRA8888:
    case WL_SHM_FORMAT_BGRX8888:
        rs = 8; gs = 16; bs = 24;
        break;
    default:
        return -1;
    }
    const uint16_t one = 1;
    const int host_lsb = *(const uint8_t *)&one == 1;
    if (!host_lsb) {
        rs = (uint8_t)(24 - rs);
        gs = (uint8_t)(24 - gs);
        bs = (uint8_t)(24 - bs);
    }
    *out = goz_pixfmt_make(rs, gs, bs);
    return 0;
}

static int is_preferred_fmt(uint32_t wl_fmt)
{
    return wl_fmt == WL_SHM_FORMAT_XRGB8888 || wl_fmt == WL_SHM_FORMAT_ARGB8888;
}

/* ---------------------------------------------------------------- registry */

static void on_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface,
                      uint32_t ver)
{
    wl_ctx *w = (wl_ctx *)data;
    if (strcmp(iface, wl_shm_interface.name) == 0 && !w->shm) {
        w->shm = (struct wl_shm *)wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, zwlr_screencopy_manager_v1_interface.name) == 0 && !w->mgr) {
        uint32_t bind_ver = ver < 3 ? ver : 3;
        if (bind_ver >= 2) {
            w->mgr = (struct zwlr_screencopy_manager_v1 *)wl_registry_bind(
                reg, name, &zwlr_screencopy_manager_v1_interface, bind_ver);
            w->mgr_ver = bind_ver;
        }
    } else if (strcmp(iface, wl_output_interface.name) == 0 && w->n_outputs < GOZ_WL_MAX_OUTPUTS) {
        w->outputs[w->n_outputs++] =
            (struct wl_output *)wl_registry_bind(reg, name, &wl_output_interface, 1);
    }
}

static void on_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)data;
    (void)reg;
    (void)name;
}

static const struct wl_registry_listener reg_listener = {
    .global = on_global,
    .global_remove = on_global_remove,
};

/* ----------------------------------------------------- screencopy çağrıları */

static void on_frame_buffer(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t format,
                            uint32_t width, uint32_t height, uint32_t stride)
{
    (void)frame;
    wl_ctx *w = (wl_ctx *)data;
    goz_pixfmt pf;
    if (shm_fmt_to_pixfmt(format, &pf) != 0) return;
    if (!w->f_has_shm || (!is_preferred_fmt(w->f_fmt) && is_preferred_fmt(format))) {
        w->f_fmt = format;
        w->f_w = width;
        w->f_h = height;
        w->f_stride = stride;
        w->f_has_shm = 1;
    }
}

static void on_frame_flags(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t flags)
{
    (void)frame;
    wl_ctx *w = (wl_ctx *)data;
    w->f_y_invert = (flags & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT) != 0;
}

static void on_frame_ready(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t tv_sec_hi,
                           uint32_t tv_sec_lo, uint32_t tv_nsec)
{
    (void)frame;
    (void)tv_sec_hi;
    (void)tv_sec_lo;
    (void)tv_nsec;
    wl_ctx *w = (wl_ctx *)data;
    w->f_ready = 1;
}

static void on_frame_failed(void *data, struct zwlr_screencopy_frame_v1 *frame)
{
    (void)frame;
    wl_ctx *w = (wl_ctx *)data;
    w->f_failed = 1;
}

static void on_frame_damage(void *data, struct zwlr_screencopy_frame_v1 *frame, uint32_t x,
                            uint32_t y, uint32_t width, uint32_t height)
{
    (void)frame;
    wl_ctx *w = (wl_ctx *)data;
    if (w->grid.rgb && width > 0 && height > 0 && x < (uint32_t)w->w && y < (uint32_t)w->h) {
        uint32_t cw = width > (uint32_t)w->w - x ? (uint32_t)w->w - x : width;
        uint32_t ch = height > (uint32_t)w->h - y ? (uint32_t)w->h - y : height;
        goz_rect r = {(int32_t)x, (int32_t)y, (int32_t)cw, (int32_t)ch};
        goz_rects_add(&w->rects, r, &w->grid);
    }
}

static void on_frame_linux_dmabuf(void *data, struct zwlr_screencopy_frame_v1 *frame,
                                  uint32_t format, uint32_t width, uint32_t height)
{
    (void)data;
    (void)frame;
    (void)format;
    (void)width;
    (void)height;
}

static void on_frame_buffer_done(void *data, struct zwlr_screencopy_frame_v1 *frame)
{
    (void)frame;
    wl_ctx *w = (wl_ctx *)data;
    w->f_buf_done = 1;
}

static const struct zwlr_screencopy_frame_v1_listener frame_listener = {
    .buffer = on_frame_buffer,
    .flags = on_frame_flags,
    .ready = on_frame_ready,
    .failed = on_frame_failed,
    .damage = on_frame_damage,
    .linux_dmabuf = on_frame_linux_dmabuf,
    .buffer_done = on_frame_buffer_done,
};

/* ----------------------------------------------------------- shm + geometri */

static void release_shm(wl_ctx *w)
{
    if (w->buf) {
        wl_buffer_destroy(w->buf);
        w->buf = NULL;
    }
    if (w->shm_px) {
        munmap(w->shm_px, w->shm_bytes);
        w->shm_px = NULL;
        w->shm_bytes = 0;
    }
}

static int setup_buffer(wl_ctx *w, uint32_t width, uint32_t height, uint32_t stride, uint32_t fmt)
{
    if (width == 0 || height == 0 || width > 32768 || height > 32768 || (stride % 4u) != 0 ||
        stride < width * 4u) {
        fprintf(stderr, "goz: geçersiz wl_shm tampon geometrisi %ux%u adım %u\n", width, height,
                stride);
        return -1;
    }
    if (w->buf && w->w == (int32_t)width && w->h == (int32_t)height && w->stride_bytes == stride &&
        w->shm_fmt == fmt)
        return 0;

    goz_pixfmt pf;
    if (shm_fmt_to_pixfmt(fmt, &pf) != 0) return -1;

    release_shm(w);
    goz_grid_free(&w->grid);

    size_t bytes = (size_t)stride * (size_t)height;
    int fd = memfd_create("goz-wl-shm", MFD_CLOEXEC);
    if (fd < 0) return -1;
    if (ftruncate(fd, (off_t)bytes) != 0) {
        close(fd);
        return -1;
    }
    void *map = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return -1;
    }
    struct wl_shm_pool *pool = wl_shm_create_pool(w->shm, fd, (int32_t)bytes);
    close(fd);
    if (!pool) {
        munmap(map, bytes);
        return -1;
    }
    struct wl_buffer *buf =
        wl_shm_pool_create_buffer(pool, 0, (int32_t)width, (int32_t)height, (int32_t)stride, fmt);
    wl_shm_pool_destroy(pool);
    if (!buf) {
        munmap(map, bytes);
        return -1;
    }

    w->buf = buf;
    w->shm_px = (uint32_t *)map;
    w->shm_bytes = bytes;
    w->shm_fmt = fmt;
    w->w = (int32_t)width;
    w->h = (int32_t)height;
    w->stride_bytes = stride;
    w->stride_px = stride / 4u;
    w->fmt = pf;

    int32_t cell = goz_pick_cell(w->w, w->h, w->o->cell, w->o->budget);
    if (cell != w->o->cell)
        fprintf(stderr, "goz: %dx%d ve hücre %d için %zu KiB > bütçe; hücre %d kullanılıyor\n",
                w->w, w->h, w->o->cell, goz_grid_bytes(w->w, w->h, w->o->cell) / 1024, cell);
    if (goz_grid_init(&w->grid, w->w, w->h, cell, w->o->threshold, w->fmt) != 0) {
        fprintf(stderr, "goz: ızgara belleği yetersiz\n");
        release_shm(w);
        return -1;
    }
    if (w->want_fb) {
        goz_fb_free(&w->fb);
        if (goz_fb_init(&w->fb, w->w, w->h) != 0) {
            fprintf(stderr, "goz: kare tamponu belleği yetersiz\n");
            release_shm(w);
            return -1;
        }
    }
    w->need_seed = 1;

    if (w->o->verbose)
        fprintf(stderr, "goz: wayland %dx%d hücre %d ızgara %dx%d durum %zu KiB shm %zu KiB\n",
                w->w, w->h, cell, w->grid.gw, w->grid.gh, goz_grid_bytes(w->w, w->h, cell) / 1024,
                bytes / 1024);
    return 0;
}

static void process_wl_rect(wl_ctx *w, goz_rect r, goz_mode mode)
{
    w->pixels += (uint64_t)r.w * (uint64_t)r.h;
    if (!w->f_y_invert) {
        const uint32_t *px = w->shm_px + (size_t)r.y * w->stride_px + (size_t)r.x;
        goz_grid_process(&w->grid, px, w->stride_px, r, w->out, mode);
        if (w->want_fb && w->fb.px) goz_fb_sync_rect(&w->fb, &w->grid, r);
        return;
    }

    const int32_t c = w->grid.cell;
    if (c == 1) {
        for (int32_t y = r.y; y < r.y + r.h && !w->out->failed; y++) {
            const uint32_t *row = w->shm_px + (size_t)(w->h - 1 - y) * w->stride_px + (size_t)r.x;
            goz_rect rr = {r.x, y, r.w, 1};
            goz_grid_process(&w->grid, row, w->stride_px, rr, w->out, mode);
            if (w->want_fb && w->fb.px) goz_fb_sync_rect(&w->fb, &w->grid, rr);
        }
        return;
    }

    size_t need = (size_t)w->w * (size_t)c;
    if (need > w->inv_band_cap) {
        uint32_t *p = (uint32_t *)realloc(w->inv_band, need * sizeof(uint32_t));
        if (!p) return;
        w->inv_band = p;
        w->inv_band_cap = need;
    }
    for (int32_t y0 = r.y; y0 < r.y + r.h && !w->out->failed; y0 += c) {
        const int32_t ny = (r.y + r.h - y0) < c ? (r.y + r.h - y0) : c;
        for (int32_t k = 0; k < ny; k++) {
            const uint32_t *src =
                w->shm_px + (size_t)(w->h - 1 - (y0 + k)) * w->stride_px + (size_t)r.x;
            memcpy(w->inv_band + (size_t)k * (size_t)r.w, src, (size_t)r.w * 4u);
        }
        goz_rect band = {r.x, y0, r.w, ny};
        goz_grid_process(&w->grid, w->inv_band, (size_t)r.w, band, w->out, mode);
        if (w->want_fb && w->fb.px) goz_fb_sync_rect(&w->fb, &w->grid, band);
    }
}

/* ----------------------------------------------------------- olay döngüsü */

typedef int (*wl_done_fn)(const wl_ctx *w);

static int buf_info_ready(const wl_ctx *w)
{
    return w->mgr_ver >= 3 ? w->f_buf_done : w->f_has_shm;
}

static int frame_finished(const wl_ctx *w) { return w->f_ready; }

static int pump_view_and_rec(wl_ctx *w)
{
    if (w->view_active) {
        if (goz_view_wl_poll(&w->view) != 0) return -1;
        if (w->view.need_redraw && w->fb.px) goz_view_wl_present(&w->view, &w->fb);
    }
    if (w->rec && w->fb.px) {
        int64_t now = goz_posix_now_ns();
        if (now - w->rec_last_ns >= 1000000000LL) {
            if (goz_record_frame(w->rec, &w->fb, now) != 0) return -2;
            w->rec_last_ns = now;
        }
    }
    return 0;
}

static int wait_until(wl_ctx *w, wl_done_fn done)
{
    const int fd = wl_display_get_fd(w->dpy);
    while (!done(w) && !w->f_failed && !goz_quit && !w->out->failed) {
        int pv = pump_view_and_rec(w);
        if (pv == -1) return 0; /* izleyici penceresi kapatildi */
        if (pv == -2) return -1;

        while (wl_display_prepare_read(w->dpy) != 0) {
            if (wl_display_dispatch_pending(w->dpy) < 0) return -1;
            if (done(w) || w->f_failed) return 0;
        }
        if (done(w) || w->f_failed) {
            wl_display_cancel_read(w->dpy);
            return 0;
        }
        if (wl_display_flush(w->dpy) < 0 && errno != EAGAIN) {
            wl_display_cancel_read(w->dpy);
            return -1;
        }
        if (w->view_active) goz_view_wl_flush(&w->view);

        struct timespec ts, *tsp = NULL;
        if (w->rec && w->fb.px) {
            int64_t now = goz_posix_now_ns();
            int64_t wake = w->rec_last_ns + 1000000000LL;
            int64_t rem = wake > now ? wake - now : 0;
            ts.tv_sec = (time_t)(rem / 1000000000LL);
            ts.tv_nsec = (long)(rem % 1000000000LL);
            tsp = &ts;
        }

        struct pollfd pfds[2];
        size_t nfds = 1;
        pfds[0].fd = fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        if (w->view_active) {
            pfds[1].fd = goz_view_wl_fd(&w->view);
            pfds[1].events = POLLIN;
            pfds[1].revents = 0;
            nfds = 2;
        }

        int pr = goz_posix_ppoll_fds(pfds, nfds, tsp);
        if (pr > 0 && (pfds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (wl_display_read_events(w->dpy) < 0) return -1;
            if (wl_display_dispatch_pending(w->dpy) < 0) return -1;
        } else {
            wl_display_cancel_read(w->dpy);
            if (pr < 0 && errno != EINTR) return -1;
        }

        if (w->view_active && pr > 0 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            if (goz_view_wl_poll(&w->view) != 0) return 0;
            if (w->view.need_redraw && w->fb.px) goz_view_wl_present(&w->view, &w->fb);
        }
    }
    return 0;
}

static void sleep_cap(wl_ctx *w, int64_t next_ok)
{
    const int fd = wl_display_get_fd(w->dpy);
    while (!goz_quit && !w->out->failed) {
        if (w->view_active) {
            if (goz_view_wl_poll(&w->view) != 0) return;
            if (w->view.need_redraw && w->fb.px) goz_view_wl_present(&w->view, &w->fb);
            goz_view_wl_flush(&w->view);
        }
        int64_t now = goz_posix_now_ns();
        if (now >= next_ok) break;
        int64_t wake = next_ok;
        if (w->rec && w->fb.px) {
            int64_t rwake = w->rec_last_ns + 1000000000LL;
            if (rwake < wake) wake = rwake;
        }
        int64_t rem = wake > now ? wake - now : 0;
        struct timespec ts;
        ts.tv_sec = (time_t)(rem / 1000000000LL);
        ts.tv_nsec = (long)(rem % 1000000000LL);

        struct pollfd pfds[2];
        size_t nfds = 1;
        pfds[0].fd = fd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        if (w->view_active) {
            pfds[1].fd = goz_view_wl_fd(&w->view);
            pfds[1].events = POLLIN;
            pfds[1].revents = 0;
            nfds = 2;
        }

        int pr = goz_posix_ppoll_fds(pfds, nfds, &ts);
        if (pr > 0) {
            if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
                if (wl_display_dispatch(w->dpy) < 0) break;
            }
            if (w->view_active && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
                if (goz_view_wl_poll(&w->view) != 0) break;
                if (w->view.need_redraw && w->fb.px) goz_view_wl_present(&w->view, &w->fb);
            }
        } else if (pr == 0) {
            if (w->rec && w->fb.px) {
                int64_t tnow = goz_posix_now_ns();
                if (tnow - w->rec_last_ns >= 1000000000LL) {
                    if (goz_record_frame(w->rec, &w->fb, tnow) != 0) break;
                    w->rec_last_ns = tnow;
                }
            }
            if (goz_posix_now_ns() >= next_ok) break;
        } else {
            break;
        }
    }
}

static int init_wl(wl_ctx *w, int quiet_probe)
{
    w->dpy = wl_display_connect(NULL);
    if (!w->dpy) {
        if (!quiet_probe) fprintf(stderr, "goz: Wayland ekranına bağlanılamadı\n");
        return GOZ_RUN_UNAVAILABLE;
    }
    w->reg = wl_display_get_registry(w->dpy);
    if (!w->reg) return GOZ_RUN_ERR;
    wl_registry_add_listener(w->reg, &reg_listener, w);
    if (wl_display_roundtrip(w->dpy) < 0) {
        fprintf(stderr, "goz: Wayland el sıkışması başarısız\n");
        return GOZ_RUN_ERR;
    }
    if (!w->shm || !w->mgr) {
        if (!quiet_probe)
            fprintf(stderr, "goz: bileştirici wl_shm veya zwlr_screencopy_manager_v1 v2+ sunmuyor\n");
        return GOZ_RUN_UNAVAILABLE;
    }
    if (w->n_outputs == 0) {
        fprintf(stderr, "goz: bileştirici hiç wl_output bildirmedi\n");
        return GOZ_RUN_ERR;
    }
    if (w->o->monitor < 0 || w->o->monitor >= w->n_outputs) {
        fprintf(stderr, "goz: monitör %d bulunamadı (%d Wayland çıkışı mevcut)\n",
                w->o->monitor, w->n_outputs);
        return GOZ_RUN_ERR;
    }
    w->target = w->outputs[w->o->monitor];
    w->need_seed = 1;
    return GOZ_RUN_OK;
}

static void cleanup_wl(wl_ctx *w)
{
    if (w->rec) {
        goz_record_close(w->rec, &w->fb, goz_posix_now_ns());
        w->rec = NULL;
    }
    if (w->view_active) {
        goz_view_wl_free(&w->view);
        w->view_active = 0;
    }
    goz_fb_free(&w->fb);

    if (w->frame) {
        zwlr_screencopy_frame_v1_destroy(w->frame);
        w->frame = NULL;
    }
    release_shm(w);
    free(w->inv_band);
    w->inv_band = NULL;
    w->inv_band_cap = 0;
    goz_grid_free(&w->grid);

    for (int i = 0; i < w->n_outputs; i++) {
        if (w->outputs[i]) wl_output_destroy(w->outputs[i]);
    }
    if (w->mgr) zwlr_screencopy_manager_v1_destroy(w->mgr);
    if (w->shm) wl_shm_destroy(w->shm);
    if (w->reg) wl_registry_destroy(w->reg);
    if (w->dpy) {
        wl_display_flush(w->dpy);
        wl_display_disconnect(w->dpy);
        w->dpy = NULL;
    }
}

static int run_wl(wl_ctx *w)
{
    const int64_t interval = w->o->fps > 0 ? 1000000000LL / w->o->fps : 0;
    int64_t next_ok = 0;
    int fails = 0;

    while (!goz_quit && !w->out->failed && !(w->view_active && w->view.closed)) {
        if (interval > 0 && !w->need_seed && next_ok > 0) {
            sleep_cap(w, next_ok);
            if (goz_quit || w->out->failed || (w->view_active && w->view.closed)) break;
        }

        w->f_has_shm = w->f_buf_done = w->f_ready = w->f_failed = w->f_y_invert = 0;
        goz_rects_clear(&w->rects);

        w->frame = zwlr_screencopy_manager_v1_capture_output(w->mgr, w->o->cursor ? 1 : 0, w->target);
        if (!w->frame) return GOZ_RUN_ERR;
        zwlr_screencopy_frame_v1_add_listener(w->frame, &frame_listener, w);

        if (wait_until(w, buf_info_ready) != 0) {
            if (!goz_quit) fprintf(stderr, "goz: Wayland bağlantı hatası\n");
            return GOZ_RUN_ERR;
        }
        if (goz_quit || w->out->failed || (w->view_active && w->view.closed)) break;

        if (w->f_failed || !w->f_has_shm) {
            zwlr_screencopy_frame_v1_destroy(w->frame);
            w->frame = NULL;
            if (!w->f_has_shm && !w->f_failed) {
                fprintf(stderr, "goz: bileştirici desteklenen 32-bit wl_shm biçimi sunmadı\n");
                return GOZ_RUN_ERR;
            }
            if (++fails > 20) {
                fprintf(stderr, "goz: screencopy art arda başarısız oldu\n");
                return GOZ_RUN_ERR;
            }
            sleep_cap(w, goz_posix_now_ns() + 50000000LL);
            continue;
        }

        if (setup_buffer(w, w->f_w, w->f_h, w->f_stride, w->f_fmt) != 0) return GOZ_RUN_ERR;

        if (w->need_seed)
            zwlr_screencopy_frame_v1_copy(w->frame, w->buf);
        else
            zwlr_screencopy_frame_v1_copy_with_damage(w->frame, w->buf);

        if (wait_until(w, frame_finished) != 0) {
            if (!goz_quit) fprintf(stderr, "goz: Wayland bağlantı hatası\n");
            return GOZ_RUN_ERR;
        }
        zwlr_screencopy_frame_v1_destroy(w->frame);
        w->frame = NULL;

        if (goz_quit || w->out->failed || (w->view_active && w->view.closed)) break;
        if (w->f_failed) {
            if (++fails > 20) {
                fprintf(stderr, "goz: screencopy kopyalama art arda başarısız oldu\n");
                return GOZ_RUN_ERR;
            }
            w->need_seed = 1;
            sleep_cap(w, goz_posix_now_ns() + 50000000LL);
            continue;
        }

        fails = 0;
        w->frames++;
        int updated = 0;
        if (w->need_seed) {
            goz_rect all = {0, 0, w->w, w->h};
            process_wl_rect(w, all, w->o->initial ? GOZ_SEED_EMIT : GOZ_SEED);
            w->need_seed = 0;
            updated = 1;
        } else {
            for (int32_t i = 0; i < w->rects.n && !w->out->failed; i++) {
                process_wl_rect(w, w->rects.r[i], GOZ_DIFF);
                updated = 1;
            }
        }
        goz_out_flush(w->out);

        if (w->o->view && !w->view_active) {
            char title[96];
            snprintf(title, sizeof(title), "göz (%dx%d, hücre %d)", w->w, w->h, w->grid.cell);
            if (goz_view_wl_init(&w->view, w->w, w->h, title) != 0) return GOZ_RUN_ERR;
            w->view_active = 1;
            goz_view_wl_present(&w->view, &w->fb);
        } else if (updated && w->view_active) {
            goz_view_wl_present(&w->view, &w->fb);
        }

        if (w->o->record && !w->rec) {
            int32_t rec_fps = w->o->fps > 0 ? w->o->fps : 30;
            w->rec = goz_record_open(w->o->record, w->w, w->h, rec_fps, w->o->verbose);
            if (!w->rec) return GOZ_RUN_ERR;
            w->rec_last_ns = goz_posix_now_ns();
            if (goz_record_frame(w->rec, &w->fb, w->rec_last_ns) != 0) return GOZ_RUN_ERR;
        } else if (updated && w->rec) {
            int64_t now = goz_posix_now_ns();
            if (goz_record_frame(w->rec, &w->fb, now) != 0) return GOZ_RUN_ERR;
            w->rec_last_ns = now;
        }

        if (interval > 0) next_ok = goz_posix_now_ns() + interval;
    }
    return GOZ_RUN_OK;
}

int goz_run_wayland(const goz_opts *o, goz_out *out, int quiet_probe)
{
    wl_ctx w;
    memset(&w, 0, sizeof(w));
    w.o = o;
    w.out = out;
    w.want_fb = (o->view || o->record != NULL);

    int rc = init_wl(&w, quiet_probe);
    if (rc == GOZ_RUN_OK) rc = run_wl(&w);
    if (o->verbose && rc == GOZ_RUN_OK) {
        if (w.rec)
            fprintf(stderr, "goz: kare %llu piksel %llu nokta %llu kayit_kare %llu\n",
                    (unsigned long long)w.frames, (unsigned long long)w.pixels,
                    (unsigned long long)out->points,
                    (unsigned long long)goz_record_frames(w.rec));
        else
            fprintf(stderr, "goz: kare %llu piksel %llu nokta %llu\n",
                    (unsigned long long)w.frames, (unsigned long long)w.pixels,
                    (unsigned long long)out->points);
    }
    cleanup_wl(&w);
    return rc;
}
