/*
 * goz_view_wl.c - goz_fb için yerel Wayland (wl_shm + xdg-shell) canlı pencere.
 * 0x14 ekosisteminin gözü için düşük ek yüklü pencere katmanı.
 *
 * Kök yakalama bağlantısından ayrı bir wl_display kullanır; böylece
 * wlr-screencopy olayları ile pencere olayları karışmadan tek ppoll() içinde uyur.
 */
#define _GNU_SOURCE
#include "goz_view_wl.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static void release_buf(goz_wl_buf *b)
{
    if (b->buf) {
        wl_buffer_destroy(b->buf);
        b->buf = NULL;
    }
    if (b->px) {
        munmap(b->px, b->bytes);
        b->px = NULL;
        b->bytes = 0;
    }
    b->w = 0;
    b->h = 0;
    b->busy = 0;
}

static void on_buf_release(void *data, struct wl_buffer *buf)
{
    (void)buf;
    goz_wl_buf *b = (goz_wl_buf *)data;
    b->busy = 0;
}

static const struct wl_buffer_listener buf_listener = {
    .release = on_buf_release,
};

static int ensure_buf(goz_view_wl *v, goz_wl_buf *b, int32_t w, int32_t h)
{
    if (b->buf && b->w == w && b->h == h) return 0;
    release_buf(b);
    if (w <= 0 || h <= 0 || !v->shm) return -1;

    size_t bytes = (size_t)w * (size_t)h * 4u;
    int fd = memfd_create("goz-wl-view", MFD_CLOEXEC);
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
    struct wl_shm_pool *pool = wl_shm_create_pool(v->shm, fd, (int32_t)bytes);
    close(fd);
    if (!pool) {
        munmap(map, bytes);
        return -1;
    }
    struct wl_buffer *buf =
        wl_shm_pool_create_buffer(pool, 0, w, h, w * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    if (!buf) {
        munmap(map, bytes);
        return -1;
    }
    wl_buffer_add_listener(buf, &buf_listener, b);
    b->buf = buf;
    b->px = (uint32_t *)map;
    b->bytes = bytes;
    b->w = w;
    b->h = h;
    b->busy = 0;
    return 0;
}

static void blit_fb_wl(uint32_t *dst, int32_t dw, int32_t dh, const goz_fb *fb)
{
    const int32_t sw = fb->w;
    const int32_t sh = fb->h;
    const uint32_t *src = fb->px;

    if (dw == sw && dh == sh) {
        memcpy(dst, src, (size_t)dw * (size_t)dh * 4u);
        return;
    }

    if (dw * 2 == sw && dh * 2 == sh) {
        for (int32_t dy = 0; dy < dh; dy++) {
            const uint32_t *r0 = src + (size_t)(dy * 2) * (size_t)sw;
            const uint32_t *r1 = r0 + sw;
            uint32_t *drow = dst + (size_t)dy * (size_t)dw;
            for (int32_t dx = 0; dx < dw; dx++) {
                uint32_t p0 = (r0[dx * 2] & 0x00fcfcfcu) >> 2;
                uint32_t p1 = (r0[dx * 2 + 1] & 0x00fcfcfcu) >> 2;
                uint32_t p2 = (r1[dx * 2] & 0x00fcfcfcu) >> 2;
                uint32_t p3 = (r1[dx * 2 + 1] & 0x00fcfcfcu) >> 2;
                drow[dx] = 0xff000000u | (p0 + p1 + p2 + p3);
            }
        }
        return;
    }

    int32_t out_w, out_h;
    if ((int64_t)dw * sh <= (int64_t)dh * sw) {
        out_w = dw;
        out_h = (int32_t)(((int64_t)dw * sh) / sw);
    } else {
        out_h = dh;
        out_w = (int32_t)(((int64_t)dh * sw) / sh);
    }
    if (out_w < 1) out_w = 1;
    if (out_h < 1) out_h = 1;
    const int32_t off_x = (dw - out_w) / 2;
    const int32_t off_y = (dh - out_h) / 2;
    if (out_w < dw || out_h < dh) memset(dst, 0, (size_t)dw * (size_t)dh * 4u);

    for (int32_t dy = 0; dy < out_h; dy++) {
        uint64_t sy_fp =
            (out_h > 1 && sh > 1)
                ? (((uint64_t)dy * (uint64_t)(sh - 1)) << 16) / (uint64_t)(out_h - 1)
                : 0;
        int32_t sy0 = (int32_t)(sy_fp >> 16);
        int32_t sy1 = sy0 + 1 < sh ? sy0 + 1 : sy0;
        uint32_t wy = (uint32_t)((sy_fp & 0xffffu) >> 8);
        uint32_t iwy = 256u - wy;
        const uint32_t *row0 = src + (size_t)sy0 * (size_t)sw;
        const uint32_t *row1 = src + (size_t)sy1 * (size_t)sw;
        uint32_t *drow = dst + (size_t)(off_y + dy) * (size_t)dw + (size_t)off_x;

        for (int32_t dx = 0; dx < out_w; dx++) {
            uint64_t sx_fp =
                (out_w > 1 && sw > 1)
                    ? (((uint64_t)dx * (uint64_t)(sw - 1)) << 16) / (uint64_t)(out_w - 1)
                    : 0;
            int32_t sx0 = (int32_t)(sx_fp >> 16);
            int32_t sx1 = sx0 + 1 < sw ? sx0 + 1 : sx0;
            uint32_t wx = (uint32_t)((sx_fp & 0xffffu) >> 8);
            uint32_t iwx = 256u - wx;

            uint32_t c00 = row0[sx0], c10 = row0[sx1];
            uint32_t c01 = row1[sx0], c11 = row1[sx1];
            uint32_t w00 = iwx * iwy, w10 = wx * iwy, w01 = iwx * wy, w11 = wx * wy;

            uint32_t rr = (((c00 >> 16) & 0xffu) * w00 + ((c10 >> 16) & 0xffu) * w10 +
                           ((c01 >> 16) & 0xffu) * w01 + ((c11 >> 16) & 0xffu) * w11) >>
                          16;
            uint32_t gg = (((c00 >> 8) & 0xffu) * w00 + ((c10 >> 8) & 0xffu) * w10 +
                           ((c01 >> 8) & 0xffu) * w01 + ((c11 >> 8) & 0xffu) * w11) >>
                          16;
            uint32_t bb = ((c00 & 0xffu) * w00 + (c10 & 0xffu) * w10 + (c01 & 0xffu) * w01 +
                           (c11 & 0xffu) * w11) >>
                          16;
            drow[dx] = 0xff000000u | (rr << 16) | (gg << 8) | bb;
        }
    }
}

/* ----------------------------------------------------- wayland dinleyicileri */

static void on_wm_ping(void *data, struct xdg_wm_base *wm, uint32_t serial)
{
    (void)data;
    xdg_wm_base_pong(wm, serial);
}

static const struct xdg_wm_base_listener wm_listener = {
    .ping = on_wm_ping,
};

static void on_xdg_surf_configure(void *data, struct xdg_surface *surf, uint32_t serial)
{
    goz_view_wl *v = (goz_view_wl *)data;
    xdg_surface_ack_configure(surf, serial);
    if (v->pend_w > 0 && v->pend_h > 0) {
        v->win_w = v->pend_w;
        v->win_h = v->pend_h;
    }
    v->pend_w = 0;
    v->pend_h = 0;
    v->configured = 1;
    v->need_redraw = 1;
}

static const struct xdg_surface_listener xdg_surf_listener = {
    .configure = on_xdg_surf_configure,
};

static void on_top_configure(void *data, struct xdg_toplevel *top, int32_t width, int32_t height,
                             struct wl_array *states)
{
    (void)top;
    (void)states;
    goz_view_wl *v = (goz_view_wl *)data;
    if (width > 0 && height > 0) {
        v->pend_w = width;
        v->pend_h = height;
    }
}

static void on_top_close(void *data, struct xdg_toplevel *top)
{
    (void)top;
    goz_view_wl *v = (goz_view_wl *)data;
    v->closed = 1;
}

static const struct xdg_toplevel_listener top_listener = {
    .configure = on_top_configure,
    .close = on_top_close,
};

static void on_kbd_keymap(void *data, struct wl_keyboard *kbd, uint32_t fmt, int32_t fd,
                          uint32_t size)
{
    (void)data;
    (void)kbd;
    (void)fmt;
    (void)size;
    if (fd >= 0) close(fd);
}

static void on_kbd_enter(void *data, struct wl_keyboard *kbd, uint32_t serial,
                         struct wl_surface *surf, struct wl_array *keys)
{
    (void)data;
    (void)kbd;
    (void)serial;
    (void)surf;
    (void)keys;
}

static void on_kbd_leave(void *data, struct wl_keyboard *kbd, uint32_t serial,
                         struct wl_surface *surf)
{
    (void)data;
    (void)kbd;
    (void)serial;
    (void)surf;
}

static void on_kbd_key(void *data, struct wl_keyboard *kbd, uint32_t serial, uint32_t t,
                       uint32_t key, uint32_t state)
{
    (void)kbd;
    (void)serial;
    (void)t;
    goz_view_wl *v = (goz_view_wl *)data;
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED) return;
    if (key == KEY_Q || key == KEY_ESC) {
        v->closed = 1;
    } else if (key == KEY_1 && v->fb_w > 0 && v->fb_h > 0) {
        if ((v->fb_w > 1280 || v->fb_h > 800) && v->win_w == v->fb_w && v->win_h == v->fb_h) {
            v->win_w = v->fb_w > 1 ? v->fb_w / 2 : 1;
            v->win_h = v->fb_h > 1 ? v->fb_h / 2 : 1;
        } else {
            v->win_w = v->fb_w;
            v->win_h = v->fb_h;
        }
        v->need_redraw = 1;
    }
}

static void on_kbd_mods(void *data, struct wl_keyboard *kbd, uint32_t serial, uint32_t dep,
                        uint32_t lat, uint32_t lock, uint32_t grp)
{
    (void)data;
    (void)kbd;
    (void)serial;
    (void)dep;
    (void)lat;
    (void)lock;
    (void)grp;
}

static void on_kbd_repeat(void *data, struct wl_keyboard *kbd, int32_t rate, int32_t delay)
{
    (void)data;
    (void)kbd;
    (void)rate;
    (void)delay;
}

static const struct wl_keyboard_listener kbd_listener = {
    .keymap = on_kbd_keymap,
    .enter = on_kbd_enter,
    .leave = on_kbd_leave,
    .key = on_kbd_key,
    .modifiers = on_kbd_mods,
    .repeat_info = on_kbd_repeat,
};

static void on_seat_caps(void *data, struct wl_seat *seat, uint32_t caps)
{
    goz_view_wl *v = (goz_view_wl *)data;
    int has_kbd = (caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0;
    if (has_kbd && !v->kbd) {
        v->kbd = wl_seat_get_keyboard(seat);
        if (v->kbd) wl_keyboard_add_listener(v->kbd, &kbd_listener, v);
    } else if (!has_kbd && v->kbd) {
        wl_keyboard_destroy(v->kbd);
        v->kbd = NULL;
    }
}

static void on_seat_name(void *data, struct wl_seat *seat, const char *name)
{
    (void)data;
    (void)seat;
    (void)name;
}

static const struct wl_seat_listener seat_listener = {
    .capabilities = on_seat_caps,
    .name = on_seat_name,
};

static void on_view_global(void *data, struct wl_registry *reg, uint32_t name, const char *iface,
                           uint32_t ver)
{
    goz_view_wl *v = (goz_view_wl *)data;
    if (strcmp(iface, wl_compositor_interface.name) == 0 && !v->comp) {
        uint32_t bv = ver < 4 ? ver : 4;
        v->comp = (struct wl_compositor *)wl_registry_bind(reg, name, &wl_compositor_interface, bv);
    } else if (strcmp(iface, wl_shm_interface.name) == 0 && !v->shm) {
        v->shm = (struct wl_shm *)wl_registry_bind(reg, name, &wl_shm_interface, 1);
    } else if (strcmp(iface, xdg_wm_base_interface.name) == 0 && !v->wm) {
        uint32_t bv = ver < 2 ? ver : 2;
        v->wm = (struct xdg_wm_base *)wl_registry_bind(reg, name, &xdg_wm_base_interface, bv);
        if (v->wm) xdg_wm_base_add_listener(v->wm, &wm_listener, v);
    } else if (strcmp(iface, wl_seat_interface.name) == 0 && !v->seat) {
        uint32_t bv = ver < 5 ? ver : 5;
        v->seat = (struct wl_seat *)wl_registry_bind(reg, name, &wl_seat_interface, bv);
        if (v->seat) wl_seat_add_listener(v->seat, &seat_listener, v);
    }
}

static void on_view_global_remove(void *data, struct wl_registry *reg, uint32_t name)
{
    (void)data;
    (void)reg;
    (void)name;
}

static const struct wl_registry_listener view_reg_listener = {
    .global = on_view_global,
    .global_remove = on_view_global_remove,
};

/* ------------------------------------------------------------------- api */

int goz_view_wl_init(goz_view_wl *v, int32_t fb_w, int32_t fb_h, const char *title)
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

    v->dpy = wl_display_connect(NULL);
    if (!v->dpy) {
        fprintf(stderr, "goz: Wayland canlı pencere ekranına bağlanılamadı\n");
        return -1;
    }
    v->reg = wl_display_get_registry(v->dpy);
    if (!v->reg) {
        goz_view_wl_free(v);
        return -1;
    }
    wl_registry_add_listener(v->reg, &view_reg_listener, v);
    if (wl_display_roundtrip(v->dpy) < 0) {
        goz_view_wl_free(v);
        return -1;
    }

    if (!v->comp || !v->shm || !v->wm) {
        fprintf(stderr, "goz: Wayland bileştiricisi wl_compositor/wl_shm/xdg_wm_base sunmuyor\n");
        goz_view_wl_free(v);
        return -1;
    }

    v->surf = wl_compositor_create_surface(v->comp);
    if (!v->surf) {
        goz_view_wl_free(v);
        return -1;
    }
    v->xdg_surf = xdg_wm_base_get_xdg_surface(v->wm, v->surf);
    if (!v->xdg_surf) {
        goz_view_wl_free(v);
        return -1;
    }
    xdg_surface_add_listener(v->xdg_surf, &xdg_surf_listener, v);

    v->top = xdg_surface_get_toplevel(v->xdg_surf);
    if (!v->top) {
        goz_view_wl_free(v);
        return -1;
    }
    xdg_toplevel_add_listener(v->top, &top_listener, v);
    xdg_toplevel_set_title(v->top, title ? title : "göz");
    xdg_toplevel_set_app_id(v->top, "goz");

    wl_surface_commit(v->surf);
    if (wl_display_roundtrip(v->dpy) < 0) {
        goz_view_wl_free(v);
        return -1;
    }
    v->need_redraw = 1;
    return 0;
}

int goz_view_wl_fd(const goz_view_wl *v)
{
    return v && v->dpy ? wl_display_get_fd(v->dpy) : -1;
}

int goz_view_wl_poll(goz_view_wl *v)
{
    if (!v || !v->dpy || v->closed) return -1;

    while (wl_display_prepare_read(v->dpy) != 0) {
        if (wl_display_dispatch_pending(v->dpy) < 0) {
            v->closed = 1;
            return -1;
        }
    }
    if (wl_display_flush(v->dpy) < 0 && errno != EAGAIN) {
        wl_display_cancel_read(v->dpy);
        v->closed = 1;
        return -1;
    }

    struct pollfd pfd = {wl_display_get_fd(v->dpy), POLLIN, 0};
    int pr = poll(&pfd, 1, 0);
    if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
        if (wl_display_read_events(v->dpy) < 0) {
            v->closed = 1;
            return -1;
        }
    } else {
        wl_display_cancel_read(v->dpy);
    }

    if (wl_display_dispatch_pending(v->dpy) < 0 || wl_display_get_error(v->dpy) != 0) {
        v->closed = 1;
        return -1;
    }
    return v->closed ? -1 : 0;
}

void goz_view_wl_present(goz_view_wl *v, const goz_fb *fb)
{
    if (!v || !v->dpy || v->closed || !v->configured || !fb || !fb->px || fb->w <= 0 ||
        fb->h <= 0 || v->win_w <= 0 || v->win_h <= 0)
        return;

    v->fb_w = fb->w;
    v->fb_h = fb->h;

    int idx = v->cur_buf;
    if (v->bufs[idx].busy && !v->bufs[idx ^ 1].busy) idx ^= 1;
    goz_wl_buf *b = &v->bufs[idx];
    if (b->busy) {
        v->need_redraw = 1;
        return;
    }

    if (ensure_buf(v, b, v->win_w, v->win_h) != 0) return;
    blit_fb_wl(b->px, b->w, b->h, fb);
    b->busy = 1;

    wl_surface_attach(v->surf, b->buf, 0, 0);
    wl_surface_damage(v->surf, 0, 0, b->w, b->h);
    wl_surface_commit(v->surf);
    wl_display_flush(v->dpy);

    v->cur_buf = idx ^ 1;
    v->need_redraw = 0;
}

void goz_view_wl_flush(goz_view_wl *v)
{
    if (v && v->dpy) wl_display_flush(v->dpy);
}

void goz_view_wl_free(goz_view_wl *v)
{
    if (!v) return;
    release_buf(&v->bufs[0]);
    release_buf(&v->bufs[1]);
    if (v->kbd) {
        wl_keyboard_destroy(v->kbd);
        v->kbd = NULL;
    }
    if (v->seat) {
        wl_seat_destroy(v->seat);
        v->seat = NULL;
    }
    if (v->top) {
        xdg_toplevel_destroy(v->top);
        v->top = NULL;
    }
    if (v->xdg_surf) {
        xdg_surface_destroy(v->xdg_surf);
        v->xdg_surf = NULL;
    }
    if (v->surf) {
        wl_surface_destroy(v->surf);
        v->surf = NULL;
    }
    if (v->wm) {
        xdg_wm_base_destroy(v->wm);
        v->wm = NULL;
    }
    if (v->shm) {
        wl_shm_destroy(v->shm);
        v->shm = NULL;
    }
    if (v->comp) {
        wl_compositor_destroy(v->comp);
        v->comp = NULL;
    }
    if (v->reg) {
        wl_registry_destroy(v->reg);
        v->reg = NULL;
    }
    if (v->dpy) {
        wl_display_flush(v->dpy);
        wl_display_disconnect(v->dpy);
        v->dpy = NULL;
    }
}
