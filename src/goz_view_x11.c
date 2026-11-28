/*
 * goz_view_x11.c - goz_fb için yerel XCB + MIT-SHM canlı pencere.
 * 0x14 ekosisteminin gözü için olay güdümlü görselleştirme katmanı.
 *
 * Kök yakalama bağlantısından ayrı bir xcb_connection_t kullanır; böylece
 * Expose/Configure/KeyPress olayları karışmadan tek ppoll() içinde uyur.
 */
#define _GNU_SOURCE
#include "goz_view_x11.h"

#include <X11/keysym.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>

static int view_mask_shift(uint32_t mask, uint8_t *shift)
{
    if (mask == 0) return -1;
    uint8_t s = 0;
    while (!(mask & 1u)) {
        mask >>= 1;
        s++;
    }
    if (mask != 0xffu) return -1;
    *shift = s;
    return 0;
}

static int view_detect_format(goz_view_x11 *v, const xcb_setup_t *setup, xcb_screen_t *scr)
{
    uint8_t bpp = 0;
    for (xcb_format_iterator_t f = xcb_setup_pixmap_formats_iterator(setup); f.rem;
         xcb_format_next(&f))
        if (f.data->depth == scr->root_depth) bpp = f.data->bits_per_pixel;
    if (bpp != 32) {
        fprintf(stderr, "goz: izleyici kök derinliği %u için %u bpp kullanıyor, 32 bpp gerekli\n",
                scr->root_depth, bpp);
        return -1;
    }

    xcb_visualtype_t *vis = NULL;
    for (xcb_depth_iterator_t d = xcb_screen_allowed_depths_iterator(scr); d.rem && !vis;
         xcb_depth_next(&d))
        for (xcb_visualtype_iterator_t vt = xcb_depth_visuals_iterator(d.data); vt.rem;
             xcb_visualtype_next(&vt))
            if (vt.data->visual_id == scr->root_visual) {
                vis = vt.data;
                break;
            }

    uint8_t rs, gs, bs;
    if (!vis || vis->_class != XCB_VISUAL_CLASS_TRUE_COLOR ||
        view_mask_shift(vis->red_mask, &rs) || view_mask_shift(vis->green_mask, &gs) ||
        view_mask_shift(vis->blue_mask, &bs)) {
        fprintf(stderr, "goz: izleyici kök görseli 8-bit TrueColor değil\n");
        return -1;
    }

    const uint16_t one = 1;
    const int host_lsb = *(const uint8_t *)&one == 1;
    const int img_lsb = setup->image_byte_order == XCB_IMAGE_ORDER_LSB_FIRST;
    if (host_lsb != img_lsb) {
        rs = (uint8_t)(24 - rs);
        gs = (uint8_t)(24 - gs);
        bs = (uint8_t)(24 - bs);
    }
    v->depth = scr->root_depth;
    v->fmt = goz_pixfmt_make(rs, gs, bs);
    v->native_bgrx = (rs == 16 && gs == 8 && bs == 0);
    return 0;
}

static xcb_atom_t intern_atom(xcb_connection_t *c, const char *name)
{
    xcb_intern_atom_reply_t *rep = xcb_intern_atom_reply(
        c, xcb_intern_atom(c, 0, (uint16_t)strlen(name), name), NULL);
    xcb_atom_t a = rep ? rep->atom : XCB_ATOM_NONE;
    free(rep);
    return a;
}

static void disp_release(goz_view_x11 *v)
{
    if (!v->disp_px) return;
    if (v->disp_is_shm) {
        if (v->c && !xcb_connection_has_error(v->c)) xcb_shm_detach(v->c, v->seg);
        shmdt(v->disp_px);
    } else {
        free(v->disp_px);
    }
    v->disp_px = NULL;
    v->disp_w = 0;
    v->disp_h = 0;
    v->disp_is_shm = 0;
}

static int disp_ensure(goz_view_x11 *v, int32_t w, int32_t h)
{
    if (v->disp_px && v->disp_w == w && v->disp_h == h) return 0;
    disp_release(v);
    if (w <= 0 || h <= 0) return -1;

    const size_t bytes = (size_t)w * (size_t)h * 4u;
    if (v->use_shm) {
        int id = shmget(IPC_PRIVATE, bytes, IPC_CREAT | 0600);
        if (id >= 0) {
            void *addr = shmat(id, NULL, 0);
            if (addr != (void *)-1) {
                v->seg = xcb_generate_id(v->c);
                xcb_generic_error_t *err = xcb_request_check(
                    v->c, xcb_shm_attach_checked(v->c, v->seg, (uint32_t)id, 0));
                shmctl(id, IPC_RMID, NULL);
                if (!err) {
                    v->disp_px = (uint32_t *)addr;
                    v->disp_w = w;
                    v->disp_h = h;
                    v->disp_is_shm = 1;
                    return 0;
                }
                free(err);
                shmdt(addr);
            } else {
                shmctl(id, IPC_RMID, NULL);
            }
        }
        v->use_shm = 0;
    }

    v->disp_px = (uint32_t *)calloc((size_t)w * (size_t)h, sizeof(uint32_t));
    if (!v->disp_px) return -1;
    v->disp_w = w;
    v->disp_h = h;
    v->disp_is_shm = 0;
    return 0;
}

static uint32_t pack_fb_px(uint32_t p, goz_pixfmt f)
{
    uint32_t r = (p >> 16) & 0xffu;
    uint32_t g = (p >> 8) & 0xffu;
    uint32_t b = p & 0xffu;
    return 0xff000000u | (r << f.rs) | (g << f.gs) | (b << f.bs);
}

static void blit_fb(goz_view_x11 *v, const goz_fb *fb)
{
    const int32_t sw = fb->w;
    const int32_t sh = fb->h;
    const int32_t dw = v->disp_w;
    const int32_t dh = v->disp_h;
    uint32_t *dst = v->disp_px;
    const uint32_t *src = fb->px;

    if (dw == sw && dh == sh && v->native_bgrx) {
        memcpy(dst, src, (size_t)dw * (size_t)dh * 4u);
        return;
    }

    if (dw * 2 == sw && dh * 2 == sh && v->native_bgrx) {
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
            (out_h > 1 && sh > 1) ? (((uint64_t)dy * (uint64_t)(sh - 1)) << 16) / (uint64_t)(out_h - 1)
                                  : 0;
        int32_t sy0 = (int32_t)(sy_fp >> 16);
        int32_t sy1 = sy0 + 1 < sh ? sy0 + 1 : sy0;
        uint32_t wy = (uint32_t)((sy_fp & 0xffffu) >> 8);
        uint32_t iwy = 256u - wy;
        const uint32_t *row0 = src + (size_t)sy0 * (size_t)sw;
        const uint32_t *row1 = src + (size_t)sy1 * (size_t)sw;
        uint32_t *drow = dst + (size_t)(off_y + dy) * (size_t)dw + (size_t)off_x;

        for (int32_t dx = 0; dx < out_w; dx++) {
            uint64_t sx_fp = (out_w > 1 && sw > 1)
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
            uint32_t px = 0xff000000u | (rr << 16) | (gg << 8) | bb;
            drow[dx] = v->native_bgrx ? px : pack_fb_px(px, v->fmt);
        }
    }
}

static xcb_keysym_t lookup_keysym(const goz_view_x11 *v, xcb_keycode_t kc, uint16_t state)
{
    if (!v->keymap || kc < v->min_keycode || kc > v->max_keycode) return XCB_NO_SYMBOL;
    uint8_t per = v->keymap->keysyms_per_keycode;
    if (per == 0) return XCB_NO_SYMBOL;
    const xcb_keysym_t *syms = xcb_get_keyboard_mapping_keysyms(v->keymap);
    int total = xcb_get_keyboard_mapping_keysyms_length(v->keymap);
    size_t base = (size_t)(kc - v->min_keycode) * (size_t)per;
    if (base >= (size_t)total) return XCB_NO_SYMBOL;
    size_t col = (state & XCB_MOD_MASK_SHIFT) && per > 1 ? 1u : 0u;
    xcb_keysym_t sym = syms[base + col];
    if (col != 0 && sym == XCB_NO_SYMBOL) sym = syms[base];
    return sym;
}

int goz_view_x11_init(goz_view_x11 *v, int32_t fb_w, int32_t fb_h, const char *title)
{
    memset(v, 0, sizeof(*v));
    v->fb_w = fb_w;
    v->fb_h = fb_h;

    int scr_num = 0;
    v->c = xcb_connect(NULL, &scr_num);
    if (xcb_connection_has_error(v->c)) {
        fprintf(stderr, "goz: izleyici X ekranına bağlanılamadı\n");
        goz_view_x11_free(v);
        return -1;
    }

    const xcb_setup_t *setup = xcb_get_setup(v->c);
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(setup);
    for (int i = 0; i < scr_num && it.rem; i++) xcb_screen_next(&it);
    if (!it.rem) {
        goz_view_x11_free(v);
        return -1;
    }
    xcb_screen_t *scr = it.data;
    v->root = scr->root;
    if (view_detect_format(v, setup, scr) != 0) {
        goz_view_x11_free(v);
        return -1;
    }

    const xcb_query_extension_reply_t *sx = xcb_get_extension_data(v->c, &xcb_shm_id);
    if (sx && sx->present) {
        xcb_shm_query_version_reply_t *sv =
            xcb_shm_query_version_reply(v->c, xcb_shm_query_version(v->c), NULL);
        v->use_shm = sv != NULL;
        free(sv);
    }

    v->min_keycode = setup->min_keycode;
    v->max_keycode = setup->max_keycode;
    if (v->max_keycode >= v->min_keycode) {
        uint8_t count = (uint8_t)(v->max_keycode - v->min_keycode + 1);
        v->keymap = xcb_get_keyboard_mapping_reply(
            v->c, xcb_get_keyboard_mapping(v->c, v->min_keycode, count), NULL);
    }

    if (fb_w <= 1280 && fb_h <= 800) {
        v->win_w = fb_w;
        v->win_h = fb_h;
    } else {
        v->win_w = fb_w > 1 ? fb_w / 2 : 1;
        v->win_h = fb_h > 1 ? fb_h / 2 : 1;
    }

    v->win = xcb_generate_id(v->c);
    uint32_t win_mask = XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK;
    uint32_t win_vals[2] = {
        scr->black_pixel,
        XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_KEY_PRESS,
    };
    xcb_create_window(v->c, XCB_COPY_FROM_PARENT, v->win, v->root, 0, 0, (uint16_t)v->win_w,
                      (uint16_t)v->win_h, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, scr->root_visual,
                      win_mask, win_vals);

    v->gc = xcb_generate_id(v->c);
    uint32_t gc_mask = XCB_GC_GRAPHICS_EXPOSURES;
    uint32_t gc_vals[1] = {0};
    xcb_create_gc(v->c, v->gc, v->win, gc_mask, gc_vals);

    const char *win_title = title ? title : "goz";
    xcb_change_property(v->c, XCB_PROP_MODE_REPLACE, v->win, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8,
                        (uint32_t)strlen(win_title), win_title);
    xcb_atom_t net_wm_name = intern_atom(v->c, "_NET_WM_NAME");
    xcb_atom_t utf8_str = intern_atom(v->c, "UTF8_STRING");
    if (net_wm_name != XCB_ATOM_NONE && utf8_str != XCB_ATOM_NONE) {
        xcb_change_property(v->c, XCB_PROP_MODE_REPLACE, v->win, net_wm_name, utf8_str, 8,
                            (uint32_t)strlen(win_title), win_title);
    }
    static const char wm_class[] = "goz\0Goz";
    xcb_change_property(v->c, XCB_PROP_MODE_REPLACE, v->win, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8,
                        sizeof(wm_class), wm_class);

    v->atom_wm_protocols = intern_atom(v->c, "WM_PROTOCOLS");
    v->atom_wm_delete = intern_atom(v->c, "WM_DELETE_WINDOW");
    if (v->atom_wm_protocols != XCB_ATOM_NONE && v->atom_wm_delete != XCB_ATOM_NONE) {
        xcb_change_property(v->c, XCB_PROP_MODE_REPLACE, v->win, v->atom_wm_protocols,
                            XCB_ATOM_ATOM, 32, 1, &v->atom_wm_delete);
    }

    xcb_map_window(v->c, v->win);
    xcb_flush(v->c);
    v->need_redraw = 1;
    return 0;
}

int goz_view_x11_fd(const goz_view_x11 *v)
{
    return v && v->c ? xcb_get_file_descriptor(v->c) : -1;
}

xcb_window_t goz_view_x11_window(const goz_view_x11 *v) { return v ? v->win : XCB_NONE; }

int goz_view_x11_poll(goz_view_x11 *v)
{
    if (!v || !v->c || v->closed) return -1;
    xcb_generic_event_t *ev;
    while ((ev = xcb_poll_for_event(v->c)) != NULL) {
        const uint8_t t = ev->response_type & 0x7f;
        if (t == XCB_EXPOSE) {
            const xcb_expose_event_t *ex = (const xcb_expose_event_t *)ev;
            if (ex->count == 0) v->need_redraw = 1;
        } else if (t == XCB_CONFIGURE_NOTIFY) {
            const xcb_configure_notify_event_t *cn = (const xcb_configure_notify_event_t *)ev;
            if (cn->window == v->win && cn->width > 0 && cn->height > 0 &&
                (cn->width != v->win_w || cn->height != v->win_h)) {
                v->win_w = cn->width;
                v->win_h = cn->height;
                v->need_redraw = 1;
            }
        } else if (t == XCB_MAP_NOTIFY) {
            const xcb_map_notify_event_t *mn = (const xcb_map_notify_event_t *)ev;
            if (mn->window == v->win) {
                v->mapped = 1;
                v->need_redraw = 1;
            }
        } else if (t == XCB_UNMAP_NOTIFY) {
            const xcb_unmap_notify_event_t *un = (const xcb_unmap_notify_event_t *)ev;
            if (un->window == v->win) v->mapped = 0;
        } else if (t == XCB_DESTROY_NOTIFY) {
            const xcb_destroy_notify_event_t *dn = (const xcb_destroy_notify_event_t *)ev;
            if (dn->window == v->win) v->closed = 1;
        } else if (t == XCB_CLIENT_MESSAGE) {
            const xcb_client_message_event_t *cm = (const xcb_client_message_event_t *)ev;
            if (cm->type == v->atom_wm_protocols && cm->data.data32[0] == v->atom_wm_delete)
                v->closed = 1;
        } else if (t == XCB_KEY_PRESS) {
            const xcb_key_press_event_t *kp = (const xcb_key_press_event_t *)ev;
            xcb_keysym_t sym = lookup_keysym(v, kp->detail, kp->state);
            if (sym == XK_q || sym == XK_Q || sym == XK_Escape) {
                v->closed = 1;
            } else if (sym == XK_1 && v->fb_w > 0 && v->fb_h > 0) {
                int32_t tw = v->fb_w, th = v->fb_h;
                if ((v->fb_w > 1280 || v->fb_h > 800) && v->win_w == v->fb_w &&
                    v->win_h == v->fb_h) {
                    tw = v->fb_w > 1 ? v->fb_w / 2 : 1;
                    th = v->fb_h > 1 ? v->fb_h / 2 : 1;
                }
                uint32_t vals[2] = {(uint32_t)tw, (uint32_t)th};
                xcb_configure_window(v->c, v->win,
                                     XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, vals);
                xcb_flush(v->c);
            }
        }
        free(ev);
    }
    if (xcb_connection_has_error(v->c)) v->closed = 1;
    return v->closed ? -1 : 0;
}

void goz_view_x11_present(goz_view_x11 *v, const goz_fb *fb)
{
    if (!v || !v->c || v->closed || !fb || !fb->px || fb->w <= 0 || fb->h <= 0 ||
        v->win_w <= 0 || v->win_h <= 0)
        return;

    v->fb_w = fb->w;
    v->fb_h = fb->h;
    if (disp_ensure(v, v->win_w, v->win_h) != 0) return;

    blit_fb(v, fb);
    v->need_redraw = 0;

    if (v->disp_is_shm) {
        xcb_shm_put_image(v->c, v->win, v->gc, (uint16_t)v->disp_w, (uint16_t)v->disp_h, 0, 0,
                          (uint16_t)v->disp_w, (uint16_t)v->disp_h, 0, 0, v->depth,
                          XCB_IMAGE_FORMAT_Z_PIXMAP, 0, v->seg, 0);
        /* Sonraki güncellemeden önce X sunucusunun disp_px okumasını bitirmesi için gidiş-dönüş. */
        free(xcb_get_input_focus_reply(v->c, xcb_get_input_focus(v->c), NULL));
        return;
    }

    size_t max_req = (size_t)xcb_get_maximum_request_length(v->c) * 4u;
    if (max_req < 4096u) max_req = 65536u;
    size_t avail = max_req > 256u ? max_req - 256u : 1024u;
    if (avail > 262144u) avail = 262144u;
    size_t row_bytes = (size_t)v->disp_w * 4u;
    int32_t strip = (int32_t)(avail / row_bytes);
    if (strip < 1) strip = 1;
    if (strip > v->disp_h) strip = v->disp_h;

    for (int32_t y = 0; y < v->disp_h; y += strip) {
        int32_t nh = (v->disp_h - y) < strip ? (v->disp_h - y) : strip;
        xcb_put_image(v->c, XCB_IMAGE_FORMAT_Z_PIXMAP, v->win, v->gc, (uint16_t)v->disp_w,
                      (uint16_t)nh, 0, (int16_t)y, 0, v->depth,
                      (uint32_t)((size_t)nh * row_bytes),
                      (const uint8_t *)(v->disp_px + (size_t)y * (size_t)v->disp_w));
    }
    xcb_flush(v->c);
}

void goz_view_x11_flush(goz_view_x11 *v)
{
    if (v && v->c && !xcb_connection_has_error(v->c)) xcb_flush(v->c);
}

void goz_view_x11_free(goz_view_x11 *v)
{
    if (!v) return;
    disp_release(v);
    free(v->keymap);
    v->keymap = NULL;
    if (v->c) {
        if (!xcb_connection_has_error(v->c)) {
            if (v->gc) xcb_free_gc(v->c, v->gc);
            if (v->win) xcb_destroy_window(v->c, v->win);
            xcb_flush(v->c);
        }
        xcb_disconnect(v->c);
        v->c = NULL;
    }
    v->win = XCB_NONE;
    v->gc = 0;
    v->mapped = 0;
}
