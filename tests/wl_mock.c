/*
 * tests/wl_mock.c - göz Wayland testleri için yalın Wayland bileştiricisi.
 *
 * wl_shm, wl_output, zwlr_screencopy_manager_v1 (v3), wl_compositor,
 * xdg_wm_base (v2) ve wl_seat protokollerini uygular.
 * Standart girdiden engellemesiz satır komutları okur:
 *   fill X Y W H RRGGBB   kare tamponuna dikdörtgen boya ve hasar üret
 *   yinvert 0|1           ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT aç/kapat
 *   closeview             açık xdg_toplevel penceresine close olayı yolla
 *   quit                  çık
 */
#define _POSIX_C_SOURCE 200809L
#include "wlr-screencopy-server-protocol.h"
#include "xdg-shell-server-protocol.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server.h>

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int s)
{
    (void)s;
    g_stop = 1;
}

typedef struct mock {
    struct wl_display *dpy;
    int32_t w, h;
    uint32_t *fb;

    int y_invert;
    int has_dmg;
    int32_t dx0, dy0, dx1, dy1;

    struct wl_resource *pending_frame;
    struct wl_resource *pending_buf;
    int pending_with_dmg;

    /* xdg-shell canlı pencere testi durumu */
    const char *view_out;
    struct wl_resource *surf_res;
    struct wl_resource *surf_buf;
    struct wl_resource *xdg_surf_res;
    struct wl_resource *xdg_top_res;
    int sent_init_cfg;
    uint32_t next_serial;
} mock;

static void noop_res(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    wl_resource_destroy(r);
}

/* ----------------------------------------------------- screencopy sunucu */

static void frame_resource_destroy(struct wl_resource *res)
{
    mock *m = (mock *)wl_resource_get_user_data(res);
    if (m && m->pending_frame == res) {
        m->pending_frame = NULL;
        m->pending_buf = NULL;
    }
}

static void fulfill_frame(mock *m, struct wl_resource *frame_res, struct wl_resource *buf_res,
                          int with_damage)
{
    struct wl_shm_buffer *shm = wl_shm_buffer_get(buf_res);
    if (!shm || wl_shm_buffer_get_width(shm) != m->w || wl_shm_buffer_get_height(shm) != m->h) {
        zwlr_screencopy_frame_v1_send_failed(frame_res);
        return;
    }
    int32_t stride = wl_shm_buffer_get_stride(shm);
    wl_shm_buffer_begin_access(shm);
    uint8_t *dst = (uint8_t *)wl_shm_buffer_get_data(shm);
    for (int32_t y = 0; y < m->h; y++) {
        int32_t src_y = m->y_invert ? (m->h - 1 - y) : y;
        memcpy(dst + (size_t)y * (size_t)stride, m->fb + (size_t)src_y * (size_t)m->w,
               (size_t)m->w * 4u);
    }
    wl_shm_buffer_end_access(shm);

    zwlr_screencopy_frame_v1_send_flags(
        frame_res, m->y_invert ? ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT : 0u);
    if (with_damage && m->has_dmg) {
        zwlr_screencopy_frame_v1_send_damage(frame_res, (uint32_t)m->dx0, (uint32_t)m->dy0,
                                             (uint32_t)(m->dx1 - m->dx0),
                                             (uint32_t)(m->dy1 - m->dy0));
    }
    m->has_dmg = 0;
    zwlr_screencopy_frame_v1_send_ready(frame_res, 0, 1, 0);
}

static void frame_copy_common(struct wl_client *client, struct wl_resource *res,
                              struct wl_resource *buffer, int with_damage)
{
    (void)client;
    mock *m = (mock *)wl_resource_get_user_data(res);
    if (!m) return;
    if (m->pending_frame == res) {
        wl_resource_post_error(res, ZWLR_SCREENCOPY_FRAME_V1_ERROR_ALREADY_USED, "zaten kullanıldı");
        return;
    }
    if (!with_damage || m->has_dmg) {
        fulfill_frame(m, res, buffer, with_damage);
    } else {
        m->pending_frame = res;
        m->pending_buf = buffer;
        m->pending_with_dmg = 1;
    }
}

static void frame_copy(struct wl_client *c, struct wl_resource *r, struct wl_resource *b)
{
    frame_copy_common(c, r, b, 0);
}

static void frame_copy_with_damage(struct wl_client *c, struct wl_resource *r, struct wl_resource *b)
{
    frame_copy_common(c, r, b, 1);
}

static const struct zwlr_screencopy_frame_v1_interface frame_impl = {
    .copy = frame_copy,
    .destroy = noop_res,
    .copy_with_damage = frame_copy_with_damage,
};

static void mgr_capture_output(struct wl_client *client, struct wl_resource *res, uint32_t id,
                               int32_t overlay_cursor, struct wl_resource *output)
{
    (void)overlay_cursor;
    (void)output;
    mock *m = (mock *)wl_resource_get_user_data(res);
    uint32_t ver = (uint32_t)wl_resource_get_version(res);
    struct wl_resource *fr =
        wl_resource_create(client, &zwlr_screencopy_frame_v1_interface, (int)ver, id);
    if (!fr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(fr, &frame_impl, m, frame_resource_destroy);
    zwlr_screencopy_frame_v1_send_buffer(fr, WL_SHM_FORMAT_XRGB8888, (uint32_t)m->w,
                                         (uint32_t)m->h, (uint32_t)(m->w * 4));
    if (ver >= 3) zwlr_screencopy_frame_v1_send_buffer_done(fr);
}

static void mgr_capture_output_region(struct wl_client *client, struct wl_resource *res, uint32_t id,
                                      int32_t overlay_cursor, struct wl_resource *output,
                                      int32_t x, int32_t y, int32_t w, int32_t h)
{
    (void)x;
    (void)y;
    (void)w;
    (void)h;
    mgr_capture_output(client, res, id, overlay_cursor, output);
}

static const struct zwlr_screencopy_manager_v1_interface mgr_impl = {
    .capture_output = mgr_capture_output,
    .capture_output_region = mgr_capture_output_region,
    .destroy = noop_res,
};

static void bind_mgr(struct wl_client *client, void *data, uint32_t ver, uint32_t id)
{
    struct wl_resource *r = wl_resource_create(client, &zwlr_screencopy_manager_v1_interface,
                                               (int)(ver < 3 ? ver : 3), id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &mgr_impl, data, NULL);
}

static void bind_output(struct wl_client *client, void *data, uint32_t ver, uint32_t id)
{
    mock *m = (mock *)data;
    struct wl_resource *r =
        wl_resource_create(client, &wl_output_interface, (int)(ver < 2 ? ver : 2), id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_output_send_geometry(r, 0, 0, m->w, m->h, WL_OUTPUT_SUBPIXEL_UNKNOWN, "mock", "mock",
                            WL_OUTPUT_TRANSFORM_NORMAL);
    wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, m->w, m->h, 60000);
    if (ver >= 2) wl_output_send_done(r);
}

/* ------------------------------------------- wl_compositor / xdg-shell / seat */

static void surf_destroy_cb(struct wl_resource *res)
{
    mock *m = (mock *)wl_resource_get_user_data(res);
    if (m && m->surf_res == res) {
        m->surf_res = NULL;
        m->surf_buf = NULL;
    }
}

static void xdg_surf_destroy_cb(struct wl_resource *res)
{
    mock *m = (mock *)wl_resource_get_user_data(res);
    if (m && m->xdg_surf_res == res) m->xdg_surf_res = NULL;
}

static void xdg_top_destroy_cb(struct wl_resource *res)
{
    mock *m = (mock *)wl_resource_get_user_data(res);
    if (m && m->xdg_top_res == res) m->xdg_top_res = NULL;
}

static void surf_attach(struct wl_client *c, struct wl_resource *r, struct wl_resource *buf,
                        int32_t x, int32_t y)
{
    (void)c;
    (void)x;
    (void)y;
    mock *m = (mock *)wl_resource_get_user_data(r);
    if (m) m->surf_buf = buf;
}

static void surf_damage(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w,
                        int32_t h)
{
    (void)c;
    (void)r;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
}

static void surf_frame(struct wl_client *c, struct wl_resource *r, uint32_t cb)
{
    (void)r;
    struct wl_resource *cr = wl_resource_create(c, &wl_callback_interface, 1, cb);
    if (cr) {
        wl_callback_send_done(cr, 0);
        wl_resource_destroy(cr);
    }
}

static void surf_set_region(struct wl_client *c, struct wl_resource *r, struct wl_resource *reg)
{
    (void)c;
    (void)r;
    (void)reg;
}

static void surf_commit(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    mock *m = (mock *)wl_resource_get_user_data(r);
    if (!m) return;

    if (!m->sent_init_cfg && m->xdg_surf_res && m->xdg_top_res) {
        struct wl_array st;
        wl_array_init(&st);
        xdg_toplevel_send_configure(m->xdg_top_res, 0, 0, &st);
        wl_array_release(&st);
        xdg_surface_send_configure(m->xdg_surf_res, ++m->next_serial);
        m->sent_init_cfg = 1;
    }

    if (m->surf_buf) {
        struct wl_shm_buffer *shm = wl_shm_buffer_get(m->surf_buf);
        if (shm) {
            int32_t bw = wl_shm_buffer_get_width(shm);
            int32_t bh = wl_shm_buffer_get_height(shm);
            int32_t stride = wl_shm_buffer_get_stride(shm);
            if (m->view_out && bw > 0 && bh > 0) {
                wl_shm_buffer_begin_access(shm);
                const uint8_t *px = (const uint8_t *)wl_shm_buffer_get_data(shm);
                int32_t lx = bw / 4, rx = (3 * bw) / 4, cy = bh / 2;
                const uint8_t *p1 = px + (size_t)cy * (size_t)stride + (size_t)lx * 4u;
                const uint8_t *p2 = px + (size_t)cy * (size_t)stride + (size_t)rx * 4u;
                FILE *fp = fopen(m->view_out, "w");
                if (fp) {
                    fprintf(fp, "%d %d %u %u %u %u %u %u\n", bw, bh, p1[2], p1[1], p1[0],
                            p2[2], p2[1], p2[0]);
                    fclose(fp);
                }
                wl_shm_buffer_end_access(shm);
            }
        }
        wl_buffer_send_release(m->surf_buf);
        m->surf_buf = NULL;
    }
}

static void surf_set_val(struct wl_client *c, struct wl_resource *r, int32_t v)
{
    (void)c;
    (void)r;
    (void)v;
}

static const struct wl_surface_interface surf_impl = {
    .destroy = noop_res,
    .attach = surf_attach,
    .damage = surf_damage,
    .frame = surf_frame,
    .set_opaque_region = surf_set_region,
    .set_input_region = surf_set_region,
    .commit = surf_commit,
    .set_buffer_transform = surf_set_val,
    .set_buffer_scale = surf_set_val,
    .damage_buffer = surf_damage,
};

static void comp_create_surface(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
    mock *m = (mock *)wl_resource_get_user_data(res);
    int ver = wl_resource_get_version(res);
    struct wl_resource *sr = wl_resource_create(client, &wl_surface_interface, ver, id);
    if (!sr) {
        wl_client_post_no_memory(client);
        return;
    }
    m->surf_res = sr;
    m->sent_init_cfg = 0;
    wl_resource_set_implementation(sr, &surf_impl, m, surf_destroy_cb);
}

static void region_rect(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y,
                        int32_t w, int32_t h)
{
    (void)c;
    (void)r;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
}

static const struct wl_region_interface region_impl = {
    .destroy = noop_res,
    .add = region_rect,
    .subtract = region_rect,
};

static void comp_create_region(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
    (void)res;
    struct wl_resource *rr = wl_resource_create(client, &wl_region_interface, 1, id);
    if (!rr) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(rr, &region_impl, NULL, NULL);
}

static const struct wl_compositor_interface comp_impl = {
    .create_surface = comp_create_surface,
    .create_region = comp_create_region,
};

static void bind_comp(struct wl_client *client, void *data, uint32_t ver, uint32_t id)
{
    struct wl_resource *r =
        wl_resource_create(client, &wl_compositor_interface, (int)(ver < 4 ? ver : 4), id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &comp_impl, data, NULL);
}

static void top_set_parent(struct wl_client *c, struct wl_resource *r, struct wl_resource *p)
{
    (void)c;
    (void)r;
    (void)p;
}
static void top_set_str(struct wl_client *c, struct wl_resource *r, const char *s)
{
    (void)c;
    (void)r;
    (void)s;
}
static void top_menu(struct wl_client *c, struct wl_resource *r, struct wl_resource *s,
                     uint32_t ser, int32_t x, int32_t y)
{
    (void)c;
    (void)r;
    (void)s;
    (void)ser;
    (void)x;
    (void)y;
}
static void top_move(struct wl_client *c, struct wl_resource *r, struct wl_resource *s,
                     uint32_t ser)
{
    (void)c;
    (void)r;
    (void)s;
    (void)ser;
}
static void top_resize(struct wl_client *c, struct wl_resource *r, struct wl_resource *s,
                       uint32_t ser, uint32_t edges)
{
    (void)c;
    (void)r;
    (void)s;
    (void)ser;
    (void)edges;
}
static void top_set_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h)
{
    (void)c;
    (void)r;
    (void)w;
    (void)h;
}
static void top_void(struct wl_client *c, struct wl_resource *r)
{
    (void)c;
    (void)r;
}
static void top_set_fs(struct wl_client *c, struct wl_resource *r, struct wl_resource *o)
{
    (void)c;
    (void)r;
    (void)o;
}

static const struct xdg_toplevel_interface top_impl = {
    .destroy = noop_res,
    .set_parent = top_set_parent,
    .set_title = top_set_str,
    .set_app_id = top_set_str,
    .show_window_menu = top_menu,
    .move = top_move,
    .resize = top_resize,
    .set_max_size = top_set_size,
    .set_min_size = top_set_size,
    .set_maximized = top_void,
    .unset_maximized = top_void,
    .set_fullscreen = top_set_fs,
    .unset_fullscreen = top_void,
    .set_minimized = top_void,
};

static void xdg_surf_get_toplevel(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
    mock *m = (mock *)wl_resource_get_user_data(res);
    int ver = wl_resource_get_version(res);
    struct wl_resource *tr = wl_resource_create(client, &xdg_toplevel_interface, ver, id);
    if (!tr) {
        wl_client_post_no_memory(client);
        return;
    }
    m->xdg_top_res = tr;
    wl_resource_set_implementation(tr, &top_impl, m, xdg_top_destroy_cb);
}

static void xdg_surf_get_popup(struct wl_client *c, struct wl_resource *r, uint32_t id,
                               struct wl_resource *p, struct wl_resource *pos)
{
    (void)c;
    (void)r;
    (void)id;
    (void)p;
    (void)pos;
}
static void xdg_surf_set_geom(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y,
                              int32_t w, int32_t h)
{
    (void)c;
    (void)r;
    (void)x;
    (void)y;
    (void)w;
    (void)h;
}
static void xdg_surf_ack(struct wl_client *c, struct wl_resource *r, uint32_t serial)
{
    (void)c;
    (void)r;
    (void)serial;
}

static const struct xdg_surface_interface xdg_surf_impl = {
    .destroy = noop_res,
    .get_toplevel = xdg_surf_get_toplevel,
    .get_popup = xdg_surf_get_popup,
    .set_window_geometry = xdg_surf_set_geom,
    .ack_configure = xdg_surf_ack,
};

static void wm_create_pos(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
    (void)c;
    (void)r;
    (void)id;
}

static void wm_get_xdg_surf(struct wl_client *client, struct wl_resource *res, uint32_t id,
                            struct wl_resource *surface)
{
    (void)surface;
    mock *m = (mock *)wl_resource_get_user_data(res);
    int ver = wl_resource_get_version(res);
    struct wl_resource *xr = wl_resource_create(client, &xdg_surface_interface, ver, id);
    if (!xr) {
        wl_client_post_no_memory(client);
        return;
    }
    m->xdg_surf_res = xr;
    wl_resource_set_implementation(xr, &xdg_surf_impl, m, xdg_surf_destroy_cb);
}

static void wm_pong(struct wl_client *c, struct wl_resource *r, uint32_t serial)
{
    (void)c;
    (void)r;
    (void)serial;
}

static const struct xdg_wm_base_interface wm_impl = {
    .destroy = noop_res,
    .create_positioner = wm_create_pos,
    .get_xdg_surface = wm_get_xdg_surf,
    .pong = wm_pong,
};

static void bind_wm(struct wl_client *client, void *data, uint32_t ver, uint32_t id)
{
    struct wl_resource *r =
        wl_resource_create(client, &xdg_wm_base_interface, (int)(ver < 2 ? ver : 2), id);
    if (!r) {
        wl_client_post_no_memory(client);
        return;
    }
    wl_resource_set_implementation(r, &wm_impl, data, NULL);
}

/* ----------------------------------------------------- girdi ve ana döngü */

static void apply_fill(mock *m, int32_t x, int32_t y, int32_t w, int32_t h, uint32_t rgb)
{
    int32_t x0 = x < 0 ? 0 : x;
    int32_t y0 = y < 0 ? 0 : y;
    int32_t x1 = x + w > m->w ? m->w : x + w;
    int32_t y1 = y + h > m->h ? m->h : y + h;
    if (x1 <= x0 || y1 <= y0) return;

    uint32_t px = 0xff000000u | (rgb & 0xffffffu);
    for (int32_t py = y0; py < y1; py++)
        for (int32_t qx = x0; qx < x1; qx++) m->fb[(size_t)py * (size_t)m->w + (size_t)qx] = px;

    if (!m->has_dmg) {
        m->dx0 = x0; m->dy0 = y0; m->dx1 = x1; m->dy1 = y1;
        m->has_dmg = 1;
    } else {
        if (x0 < m->dx0) m->dx0 = x0;
        if (y0 < m->dy0) m->dy0 = y0;
        if (x1 > m->dx1) m->dx1 = x1;
        if (y1 > m->dy1) m->dy1 = y1;
    }
    if (m->pending_frame) {
        struct wl_resource *fr = m->pending_frame;
        struct wl_resource *buf = m->pending_buf;
        int wd = m->pending_with_dmg;
        m->pending_frame = NULL;
        m->pending_buf = NULL;
        fulfill_frame(m, fr, buf, wd);
        wl_display_flush_clients(m->dpy);
    }
}

static void handle_line(mock *m, const char *line)
{
    int32_t x, y, w, h;
    unsigned int rgb;
    int inv;
    if (sscanf(line, "fill %d %d %d %d %x", &x, &y, &w, &h, &rgb) == 5) {
        apply_fill(m, x, y, w, h, rgb);
    } else if (sscanf(line, "yinvert %d", &inv) == 1) {
        m->y_invert = inv != 0;
    } else if (strncmp(line, "closeview", 9) == 0) {
        if (m->xdg_top_res) {
            xdg_toplevel_send_close(m->xdg_top_res);
            wl_display_flush_clients(m->dpy);
        }
    } else if (strncmp(line, "quit", 4) == 0) {
        g_stop = 1;
    }
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "kullanım: wl_mock SOKET G Y [--no-screencopy]\n");
        return 2;
    }
    const char *sock = argv[1];
    int32_t w = atoi(argv[2]);
    int32_t h = atoi(argv[3]);
    int with_sc = !(argc >= 5 && strcmp(argv[4], "--no-screencopy") == 0);

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sa.sa_handler = SIG_IGN;
    sigaction(SIGPIPE, &sa, NULL);

    mock m;
    memset(&m, 0, sizeof(m));
    m.w = w;
    m.h = h;
    m.view_out = getenv("WL_MOCK_VIEW_OUT");
    m.fb = (uint32_t *)calloc((size_t)w * (size_t)h, sizeof(uint32_t));
    if (!m.fb) return 1;

    m.dpy = wl_display_create();
    if (!m.dpy || wl_display_add_socket(m.dpy, sock) != 0) {
        fprintf(stderr, "wl_mock: soket bağlanamadı %s\n", sock);
        free(m.fb);
        if (m.dpy) wl_display_destroy(m.dpy);
        return 1;
    }
    wl_display_init_shm(m.dpy);
    wl_global_create(m.dpy, &wl_output_interface, 2, &m, bind_output);
    wl_global_create(m.dpy, &wl_compositor_interface, 4, &m, bind_comp);
    wl_global_create(m.dpy, &xdg_wm_base_interface, 2, &m, bind_wm);
    if (with_sc)
        wl_global_create(m.dpy, &zwlr_screencopy_manager_v1_interface, 3, &m, bind_mgr);

    printf("READY\n");
    fflush(stdout);

    struct wl_event_loop *loop = wl_display_get_event_loop(m.dpy);
    int wl_fd = wl_event_loop_get_fd(loop);
    int stdin_open = 1;
    char buf[1024];
    size_t blen = 0;

    while (!g_stop) {
        wl_event_loop_dispatch(loop, 0);
        wl_display_flush_clients(m.dpy);

        struct pollfd pfds[2];
        nfds_t nfds = 1;
        pfds[0].fd = wl_fd;
        pfds[0].events = POLLIN;
        if (stdin_open) {
            pfds[1].fd = STDIN_FILENO;
            pfds[1].events = POLLIN;
            nfds = 2;
        }
        if (g_stop) break;
        int pr = poll(pfds, nfds, 50);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        if (stdin_open && (pfds[1].revents & (POLLIN | POLLHUP))) {
            ssize_t k = read(STDIN_FILENO, buf + blen, sizeof(buf) - 1 - blen);
            if (k <= 0) {
                stdin_open = 0;
            } else {
                blen += (size_t)k;
                buf[blen] = '\0';
                char *start = buf, *nl;
                while ((nl = strchr(start, '\n')) != NULL) {
                    *nl = '\0';
                    handle_line(&m, start);
                    start = nl + 1;
                }
                size_t rem = strlen(start);
                memmove(buf, start, rem);
                blen = rem;
            }
        }
    }

    wl_display_destroy(m.dpy);
    free(m.fb);
    return 0;
}
