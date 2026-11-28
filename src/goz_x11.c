/*
 * goz_x11.c - Linux X11 arka ucu (MIT-SHM + DAMAGE + XFixes + XInput2).
 * 0x14 ekosistemi için yaratılmış bir programdır; 0x14 ekosisteminin gözü
 * olması için itinayla tasarlanmıştır.
 *
 * Ekran sabitken %0 CPU nasıl korunur:
 *   Kök pencere üzerindeki DAMAGE (NonEmpty) -> ekrana bir şey çizildiğinde X
 *   sunucusu TEK bir olay yollar. O ana dek ppoll() içinde uyuruz. Uyanınca
 *   birikmiş hasarı DamageSubtract ile alır ve yalnızca o şeritleri MIT-SHM
 *   üzerinden okuruz; canlı pencere açıkken kendi alanımızı hasardan düşeriz.
 */
#define _GNU_SOURCE
#include "goz_fb.h"
#include "goz_posix.h"
#include "goz_record.h"
#include "goz_view_x11.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ipc.h>
#include <sys/shm.h>
#include <time.h>

#include <xcb/damage.h>
#include <xcb/shm.h>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>
#include <xcb/xinput.h>

/* yakalama tamponu: ekranın en az bir hücre satırı, normalde 2 MiB */
#define GOZ_CAP_MIN_PX ((size_t)1 << 19)

typedef struct x11 {
    xcb_connection_t *c;
    xcb_window_t root;
    int32_t w, h;
    goz_pixfmt fmt;

    /* yakalama tamponu */
    int use_shm;
    xcb_shm_seg_t seg;
    uint32_t *shm_addr;
    size_t cap_px;

    /* değişim kaynakları */
    xcb_damage_damage_t damage;
    xcb_xfixes_region_t region;
    uint8_t damage_ev, xfixes_ev, xi_opcode;
    int has_xi, has_cursor_ev;

    /* olayların kurduğu bekleyen işler */
    int damage_pending, cursor_moved, cursor_shape, resized;
    int32_t new_w, new_h;

    /* durum */
    const goz_opts *o;
    goz_out *out;
    goz_grid grid;
    goz_cursor cur;
    goz_rect cur_drawn; /* imlecin ızgara durumunda boyandığı dikdörtgen */
    goz_rects rects;

    /* canlı izleyici ve MP4 kaydı */
    int want_fb;
    goz_fb fb;
    int view_active;
    goz_view_x11 view;
    goz_record *rec;
    int64_t rec_last_ns;
    xcb_xfixes_region_t self_reg, occ_reg, tmp_reg;

    /* istatistikler */
    uint64_t frames, captures, captured_px;
} x11;

static int mask_shift(uint32_t mask, uint8_t *shift)
{
    if (mask == 0) return -1;
    uint8_t s = 0;
    while (!(mask & 1u)) {
        mask >>= 1;
        s++;
    }
    if (mask != 0xffu) return -1; /* yalnızca 8 bit kanallar */
    *shift = s;
    return 0;
}

/* Kök görseli 32 bpp ile 24/32 bit TrueColor olmalıdır. */
static int detect_format(x11 *x, const xcb_setup_t *setup, xcb_screen_t *scr)
{
    uint8_t bpp = 0;
    for (xcb_format_iterator_t f = xcb_setup_pixmap_formats_iterator(setup); f.rem; xcb_format_next(&f))
        if (f.data->depth == scr->root_depth) bpp = f.data->bits_per_pixel;
    if (bpp != 32) {
        fprintf(stderr, "goz: kök derinliği %u için %u bpp kullanılıyor, 32 bpp gerekli\n", scr->root_depth, bpp);
        return -1;
    }
    xcb_visualtype_t *vis = NULL;
    for (xcb_depth_iterator_t d = xcb_screen_allowed_depths_iterator(scr); d.rem && !vis; xcb_depth_next(&d))
        for (xcb_visualtype_iterator_t v = xcb_depth_visuals_iterator(d.data); v.rem; xcb_visualtype_next(&v))
            if (v.data->visual_id == scr->root_visual) {
                vis = v.data;
                break;
            }
    uint8_t rs, gs, bs;
    if (!vis || vis->_class != XCB_VISUAL_CLASS_TRUE_COLOR || mask_shift(vis->red_mask, &rs) ||
        mask_shift(vis->green_mask, &gs) || mask_shift(vis->blue_mask, &bs)) {
        fprintf(stderr, "goz: kök görseli kanal başına 8-bit TrueColor değil\n");
        return -1;
    }
    /* görüntü baytları sunucunun bayt sırasında gelir; yerel uint32 okuruz */
    const uint16_t one = 1;
    const int host_lsb = *(const uint8_t *)&one == 1;
    const int img_lsb = setup->image_byte_order == XCB_IMAGE_ORDER_LSB_FIRST;
    if (host_lsb != img_lsb) {
        rs = (uint8_t)(24 - rs);
        gs = (uint8_t)(24 - gs);
        bs = (uint8_t)(24 - bs);
    }
    x->fmt = goz_pixfmt_make(rs, gs, bs);
    return 0;
}

static void shm_release(x11 *x)
{
    if (x->shm_addr) {
        if (x->c && !xcb_connection_has_error(x->c)) xcb_shm_detach(x->c, x->seg);
        shmdt(x->shm_addr);
        x->shm_addr = NULL;
    }
}

static int shm_alloc(x11 *x, size_t px)
{
    shm_release(x);
    int id = shmget(IPC_PRIVATE, px * 4u, IPC_CREAT | 0600);
    if (id < 0) return -1;
    void *addr = shmat(id, NULL, 0);
    if (addr == (void *)-1) {
        shmctl(id, IPC_RMID, NULL);
        return -1;
    }
    x->seg = xcb_generate_id(x->c);
    xcb_generic_error_t *e = xcb_request_check(x->c, xcb_shm_attach_checked(x->c, x->seg, (uint32_t)id, 0));
    /* şimdi silinmek üzere işaretle: çöksek bile her iki taraf ayrılınca çekirdek boşaltır */
    shmctl(id, IPC_RMID, NULL);
    if (e) {
        free(e);
        shmdt(addr);
        return -1;
    }
    x->shm_addr = (uint32_t *)addr;
    return 0;
}

/* w x h boyutlu ekran için ızgarayı ve yakalama tamponunu (yeniden) kur. */
static int setup_geometry(x11 *x, int32_t w, int32_t h)
{
    goz_grid_free(&x->grid);
    x->w = w;
    x->h = h;
    int32_t cell = goz_pick_cell(w, h, x->o->cell, x->o->budget);
    if (cell != x->o->cell)
        fprintf(stderr, "goz: %dx%d ve hücre %d için %zu KiB > bütçe; hücre %d kullanılıyor\n", w, h,
                x->o->cell, goz_grid_bytes(w, h, x->o->cell) / 1024, cell);
    if (goz_grid_init(&x->grid, w, h, cell, x->o->threshold, x->fmt) != 0) {
        fprintf(stderr, "goz: ızgara belleği yetersiz\n");
        return -1;
    }
    if (x->want_fb) {
        goz_fb_free(&x->fb);
        if (goz_fb_init(&x->fb, w, h) != 0) {
            fprintf(stderr, "goz: kare tamponu belleği yetersiz\n");
            return -1;
        }
    }
    size_t cap = (size_t)w * (size_t)cell;
    if (cap < GOZ_CAP_MIN_PX) cap = GOZ_CAP_MIN_PX;
    if (x->use_shm && (cap != x->cap_px || !x->shm_addr)) {
        if (shm_alloc(x, cap) != 0) {
            fprintf(stderr, "goz: MIT-SHM bağlanamadı, GetImage yoluna dönülüyor\n");
            x->use_shm = 0;
        }
    }
    x->cap_px = cap;
    if (x->o->verbose)
        fprintf(stderr, "goz: x11 %dx%d hücre %d ızgara %dx%d durum %zu KiB tampon %zu KiB (%s)\n", w, h,
                cell, x->grid.gw, x->grid.gh, goz_grid_bytes(w, h, cell) / 1024, cap * 4 / 1024,
                x->use_shm ? "shm" : "GetImage");
    return 0;
}

/* r dikdörtgenini ekrandan oku. Piksel dizisini (satır genişliği r.w) veya NULL döner.
   *to_free, kullanım sonrası serbest bırakılmalıdır (SHM dışı yol). */
static uint32_t *capture(x11 *x, goz_rect r, void **to_free)
{
    xcb_generic_error_t *e = NULL;
    *to_free = NULL;
    x->captures++;
    x->captured_px += (uint64_t)r.w * (uint64_t)r.h;
    if (x->use_shm) {
        xcb_shm_get_image_reply_t *rep = xcb_shm_get_image_reply(
            x->c,
            xcb_shm_get_image(x->c, x->root, (int16_t)r.x, (int16_t)r.y, (uint16_t)r.w, (uint16_t)r.h,
                              ~0u, XCB_IMAGE_FORMAT_Z_PIXMAP, x->seg, 0),
            &e);
        free(e);
        if (!rep) return NULL;
        free(rep);
        return x->shm_addr;
    }
    xcb_get_image_reply_t *rep = xcb_get_image_reply(
        x->c,
        xcb_get_image(x->c, XCB_IMAGE_FORMAT_Z_PIXMAP, x->root, (int16_t)r.x, (int16_t)r.y, (uint16_t)r.w,
                      (uint16_t)r.h, ~0u),
        &e);
    free(e);
    if (!rep) return NULL;
    if ((size_t)xcb_get_image_data_length(rep) < (size_t)r.w * (size_t)r.h * 4u) {
        free(rep);
        return NULL;
    }
    *to_free = rep;
    return (uint32_t *)xcb_get_image_data(rep);
}

static void process_rect(x11 *x, goz_rect r, goz_mode mode)
{
    const int32_t rows = goz_strip_rows(x->cap_px, r.w, x->grid.cell);
    for (int32_t y = r.y; y < r.y + r.h && !x->out->failed; y += rows) {
        goz_rect s = {r.x, y, r.w, (r.y + r.h - y) < rows ? (r.y + r.h - y) : rows};
        void *to_free = NULL;
        uint32_t *px = capture(x, s, &to_free);
        if (!px) continue; /* örn. ekran bu arada küçüldü; sonraki hasar olayı düzeltir */
        if (x->o->cursor) goz_cursor_blend(&x->cur, px, (size_t)s.w, s, x->fmt);
        goz_grid_process(&x->grid, px, (size_t)s.w, s, x->out, mode);
        if (x->want_fb && x->fb.px) goz_fb_sync_rect(&x->fb, &x->grid, s);
        free(to_free);
    }
}

static void fetch_cursor_image(x11 *x)
{
    xcb_xfixes_get_cursor_image_reply_t *rep =
        xcb_xfixes_get_cursor_image_reply(x->c, xcb_xfixes_get_cursor_image(x->c), NULL);
    if (!rep) {
        x->cur.visible = 0;
        return;
    }
    int len = xcb_xfixes_get_cursor_image_cursor_image_length(rep);
    if ((size_t)len >= (size_t)rep->width * (size_t)rep->height)
        goz_cursor_set_image(&x->cur, rep->width, rep->height, rep->xhot, rep->yhot,
                             xcb_xfixes_get_cursor_image_cursor_image(rep));
    x->cur.px = rep->x;
    x->cur.py = rep->y;
    free(rep);
}

static void query_pointer(x11 *x)
{
    xcb_query_pointer_reply_t *rep = xcb_query_pointer_reply(x->c, xcb_query_pointer(x->c, x->root), NULL);
    if (!rep) return;
    if (rep->same_screen) {
        x->cur.px = rep->root_x;
        x->cur.py = rep->root_y;
    }
    free(rep);
}

static void seed(x11 *x)
{
    if (x->o->cursor) {
        fetch_cursor_image(x);
        x->cur_drawn = goz_cursor_rect(&x->cur);
    }
    goz_rect all = {0, 0, x->w, x->h};
    process_rect(x, all, x->o->initial ? GOZ_SEED_EMIT : GOZ_SEED);
    goz_out_flush(x->out);
}

/*
 * Canlı izleyici penceresinin (varsa pencere yöneticisi çerçevesi dahil)
 * ekranda o an kapladığı alanı kurar ve üzerinde duran görünür InputOutput
 * pencereleri bu alandan çıkarır. Bu bölgenin DAMAGE hasarından düşülmesi,
 * canlı pencerenin üstüne sürüklenen pencereleri yakalamaya devam ederken
 * kendi kendini yansıtma (sonsuz ayna) döngüsünü kırar.
 */
static int build_self_visible_region(x11 *x)
{
    if (!x->view_active || x->view.closed) return 0;
    xcb_window_t vw = goz_view_x11_window(&x->view);
    if (vw == XCB_NONE) return 0;

    xcb_get_window_attributes_cookie_t ac = xcb_get_window_attributes(x->c, vw);
    xcb_get_geometry_cookie_t gc = xcb_get_geometry(x->c, vw);
    xcb_translate_coordinates_cookie_t tc = xcb_translate_coordinates(x->c, vw, x->root, 0, 0);

    xcb_get_window_attributes_reply_t *ar = xcb_get_window_attributes_reply(x->c, ac, NULL);
    xcb_get_geometry_reply_t *gr = xcb_get_geometry_reply(x->c, gc, NULL);
    xcb_translate_coordinates_reply_t *tr = xcb_translate_coordinates_reply(x->c, tc, NULL);

    if (!ar || !gr || !tr || ar->map_state != XCB_MAP_STATE_VIEWABLE) {
        free(ar);
        free(gr);
        free(tr);
        return 0;
    }

    goz_rect client_r = {tr->dst_x, tr->dst_y, gr->width, gr->height};
    free(ar);
    free(gr);
    free(tr);

    xcb_window_t view_top = vw;
    xcb_window_t cur_w = vw;
    for (int hop = 0; hop < 16; hop++) {
        xcb_query_tree_reply_t *qt =
            xcb_query_tree_reply(x->c, xcb_query_tree(x->c, cur_w), NULL);
        if (!qt) break;
        xcb_window_t parent = qt->parent;
        free(qt);
        if (parent == XCB_NONE || parent == x->root) {
            view_top = cur_w;
            break;
        }
        cur_w = parent;
    }

    goz_rect excl = client_r;
    if (view_top != vw) {
        xcb_get_geometry_reply_t *tg =
            xcb_get_geometry_reply(x->c, xcb_get_geometry(x->c, view_top), NULL);
        if (tg) {
            if ((int32_t)tg->width <= client_r.w + 200 &&
                (int32_t)tg->height <= client_r.h + 200) {
                int32_t bw = tg->border_width;
                excl.x = tg->x;
                excl.y = tg->y;
                excl.w = (int32_t)tg->width + 2 * bw;
                excl.h = (int32_t)tg->height + 2 * bw;
            }
            free(tg);
        }
    }

    goz_rect scr = {0, 0, x->w, x->h};
    excl = goz_rect_intersect(excl, scr);
    if (goz_rect_empty(excl)) return 0;

    xcb_rectangle_t srec = {(int16_t)excl.x, (int16_t)excl.y, (uint16_t)excl.w, (uint16_t)excl.h};
    xcb_xfixes_set_region(x->c, x->self_reg, 1, &srec);

    xcb_query_tree_reply_t *rt = xcb_query_tree_reply(x->c, xcb_query_tree(x->c, x->root), NULL);
    if (rt) {
        const xcb_window_t *ch = xcb_query_tree_children(rt);
        const int n = xcb_query_tree_children_length(rt);
        int pos = -1;
        for (int i = 0; i < n; i++) {
            if (ch[i] == view_top) {
                pos = i;
                break;
            }
        }
        if (pos >= 0 && pos + 1 < n) {
            const size_t above = (size_t)(n - (pos + 1));
            xcb_get_window_attributes_cookie_t *acs =
                (xcb_get_window_attributes_cookie_t *)malloc(above * sizeof(*acs));
            xcb_get_geometry_cookie_t *gcs =
                (xcb_get_geometry_cookie_t *)malloc(above * sizeof(*gcs));
            xcb_rectangle_t *orecs = (xcb_rectangle_t *)malloc(above * sizeof(*orecs));
            if (acs && gcs && orecs) {
                for (size_t k = 0; k < above; k++) {
                    xcb_window_t cw = ch[(size_t)(pos + 1) + k];
                    acs[k] = xcb_get_window_attributes(x->c, cw);
                    gcs[k] = xcb_get_geometry(x->c, cw);
                }
                size_t n_occ = 0;
                for (size_t k = 0; k < above; k++) {
                    xcb_get_window_attributes_reply_t *ca =
                        xcb_get_window_attributes_reply(x->c, acs[k], NULL);
                    xcb_get_geometry_reply_t *cg =
                        xcb_get_geometry_reply(x->c, gcs[k], NULL);
                    if (ca && cg && ca->map_state == XCB_MAP_STATE_VIEWABLE &&
                        ca->_class == XCB_WINDOW_CLASS_INPUT_OUTPUT && cg->width > 1 &&
                        cg->height > 1) {
                        int32_t bw = cg->border_width;
                        goz_rect cr = {cg->x, cg->y, (int32_t)cg->width + 2 * bw,
                                       (int32_t)cg->height + 2 * bw};
                        goz_rect isect = goz_rect_intersect(cr, excl);
                        if (!goz_rect_empty(isect)) {
                            orecs[n_occ].x = (int16_t)isect.x;
                            orecs[n_occ].y = (int16_t)isect.y;
                            orecs[n_occ].width = (uint16_t)isect.w;
                            orecs[n_occ].height = (uint16_t)isect.h;
                            n_occ++;
                        }
                    }
                    free(ca);
                    free(cg);
                }
                if (n_occ > 0) {
                    xcb_xfixes_set_region(x->c, x->occ_reg, (uint32_t)n_occ, orecs);
                    xcb_xfixes_subtract_region(x->c, x->self_reg, x->occ_reg, x->self_reg);
                }
            } else {
                /* Kısmi ayırmada aşağıdaki free() çağrıları belleği temizler. */
            }
            free(acs);
            free(gcs);
            free(orecs);
        }
        free(rt);
    }
    return 1;
}

static int frame(x11 *x)
{
    goz_rects_clear(&x->rects);

    int need_cur_rects = 0;
    goz_rect cur_prev = {0, 0, 0, 0};
    goz_rect cur_now = {0, 0, 0, 0};

    if (x->cursor_shape || x->cursor_moved) {
        if (x->cursor_shape)
            fetch_cursor_image(x); /* konumu da döndürür */
        else
            query_pointer(x);
        cur_now = goz_cursor_rect(&x->cur);
        if (x->cursor_shape || !goz_rect_equal(cur_now, x->cur_drawn)) {
            cur_prev = x->cur_drawn;
            need_cur_rects = 1;
        }
        x->cur_drawn = cur_now;
        x->cursor_shape = x->cursor_moved = 0;
    }

    if (x->view_active) {
        if (x->damage_pending) {
            x->damage_pending = 0;
            xcb_damage_subtract(x->c, x->damage, XCB_NONE, x->region);
        } else {
            xcb_xfixes_set_region(x->c, x->region, 0, NULL);
        }

        if (need_cur_rects) {
            goz_rect scr = {0, 0, x->w, x->h};
            goz_rect p = goz_rect_intersect(cur_prev, scr);
            goz_rect n = goz_rect_intersect(cur_now, scr);
            xcb_rectangle_t crecs[2];
            uint32_t nc = 0;
            if (!goz_rect_empty(p)) {
                crecs[nc].x = (int16_t)p.x;
                crecs[nc].y = (int16_t)p.y;
                crecs[nc].width = (uint16_t)p.w;
                crecs[nc].height = (uint16_t)p.h;
                nc++;
            }
            if (!goz_rect_empty(n)) {
                crecs[nc].x = (int16_t)n.x;
                crecs[nc].y = (int16_t)n.y;
                crecs[nc].width = (uint16_t)n.w;
                crecs[nc].height = (uint16_t)n.h;
                nc++;
            }
            if (nc > 0) {
                xcb_xfixes_set_region(x->c, x->tmp_reg, nc, crecs);
                xcb_xfixes_union_region(x->c, x->region, x->tmp_reg, x->region);
            }
        }

        if (build_self_visible_region(x))
            xcb_xfixes_subtract_region(x->c, x->region, x->self_reg, x->region);

        xcb_xfixes_fetch_region_reply_t *rep =
            xcb_xfixes_fetch_region_reply(x->c, xcb_xfixes_fetch_region(x->c, x->region), NULL);
        if (rep) {
            const xcb_rectangle_t *rr = xcb_xfixes_fetch_region_rectangles(rep);
            const int n = xcb_xfixes_fetch_region_rectangles_length(rep);
            for (int i = 0; i < n; i++) {
                goz_rect r = {rr[i].x, rr[i].y, rr[i].width, rr[i].height};
                goz_rects_add(&x->rects, r, &x->grid);
            }
            free(rep);
        }
        if (x->rects.n == 0) return 0;
    } else {
        if (x->damage_pending) {
            x->damage_pending = 0;
            /* şu ana kadar hasar gören her şeyi x->region içine taşı ve hasar
               nesnesini boşalt: bundan sonra çizilen her şey yeni olay üretir */
            xcb_damage_subtract(x->c, x->damage, XCB_NONE, x->region);
            xcb_xfixes_fetch_region_reply_t *rep =
                xcb_xfixes_fetch_region_reply(x->c, xcb_xfixes_fetch_region(x->c, x->region), NULL);
            if (rep) {
                const xcb_rectangle_t *rr = xcb_xfixes_fetch_region_rectangles(rep);
                const int n = xcb_xfixes_fetch_region_rectangles_length(rep);
                for (int i = 0; i < n; i++) {
                    goz_rect r = {rr[i].x, rr[i].y, rr[i].width, rr[i].height};
                    goz_rects_add(&x->rects, r, &x->grid);
                }
                free(rep);
            }
        }
        if (need_cur_rects) {
            goz_rects_add(&x->rects, cur_prev, &x->grid); /* eskisini sil */
            goz_rects_add(&x->rects, cur_now, &x->grid);  /* yenisini boya */
        }
    }

    x->frames++;
    for (int32_t i = 0; i < x->rects.n; i++) process_rect(x, x->rects.r[i], GOZ_DIFF);
    goz_out_flush(x->out);
    return x->rects.n > 0 ? 1 : 0;
}

static void handle_event(x11 *x, xcb_generic_event_t *ev)
{
    const uint8_t t = ev->response_type & 0x7f;
    if (t == 0) {
        if (x->o->verbose) {
            xcb_generic_error_t *e = (xcb_generic_error_t *)ev;
            fprintf(stderr, "goz: X hatası %u (istek %u.%u)\n", e->error_code, e->major_code, e->minor_code);
        }
    } else if (t == x->damage_ev + XCB_DAMAGE_NOTIFY) {
        x->damage_pending = 1;
    } else if (x->has_cursor_ev && t == x->xfixes_ev + XCB_XFIXES_CURSOR_NOTIFY) {
        x->cursor_shape = 1;
    } else if (t == XCB_GE_GENERIC) {
        const xcb_ge_generic_event_t *ge = (const xcb_ge_generic_event_t *)ev;
        if (x->has_xi && ge->extension == x->xi_opcode && ge->event_type == XCB_INPUT_RAW_MOTION)
            x->cursor_moved = 1;
    } else if (t == XCB_CONFIGURE_NOTIFY) {
        const xcb_configure_notify_event_t *cn = (const xcb_configure_notify_event_t *)ev;
        if (cn->window == x->root && (cn->width != x->w || cn->height != x->h)) {
            x->resized = 1;
            x->new_w = cn->width;
            x->new_h = cn->height;
        }
    }
}

static int init_x11(x11 *x, int quiet_probe)
{
    int scr_num = 0;
    x->c = xcb_connect(NULL, &scr_num);
    if (xcb_connection_has_error(x->c)) {
        if (!quiet_probe) fprintf(stderr, "goz: X ekranı açılamadı (DISPLAY ayarlı mı?)\n");
        return GOZ_RUN_UNAVAILABLE;
    }
    const xcb_setup_t *setup = xcb_get_setup(x->c);
    xcb_screen_iterator_t it = xcb_setup_roots_iterator(setup);
    for (int i = 0; i < scr_num && it.rem; i++) xcb_screen_next(&it);
    if (!it.rem) return GOZ_RUN_ERR;
    xcb_screen_t *scr = it.data;
    x->root = scr->root;
    if (detect_format(x, setup, scr) != 0) return GOZ_RUN_ERR;

    /* DAMAGE 1.1 + XFIXES 2.0 zorunludur */
    const xcb_query_extension_reply_t *ext = xcb_get_extension_data(x->c, &xcb_damage_id);
    const xcb_query_extension_reply_t *fx = xcb_get_extension_data(x->c, &xcb_xfixes_id);
    if (!ext || !ext->present || !fx || !fx->present) {
        fprintf(stderr, "goz: X sunucusunda DAMAGE veya XFIXES yok\n");
        return GOZ_RUN_ERR;
    }
    x->damage_ev = ext->first_event;
    x->xfixes_ev = fx->first_event;
    xcb_xfixes_query_version_reply_t *fv =
        xcb_xfixes_query_version_reply(x->c, xcb_xfixes_query_version(x->c, 5, 0), NULL);
    xcb_damage_query_version_reply_t *dv =
        xcb_damage_query_version_reply(x->c, xcb_damage_query_version(x->c, 1, 1), NULL);
    int ok = fv && dv && fv->major_version >= 2;
    free(fv);
    free(dv);
    if (!ok) {
        fprintf(stderr, "goz: XFIXES >= 2.0 ve DAMAGE >= 1.0 gerekli\n");
        return GOZ_RUN_ERR;
    }

    const xcb_query_extension_reply_t *sx = xcb_get_extension_data(x->c, &xcb_shm_id);
    if (sx && sx->present) {
        xcb_shm_query_version_reply_t *sv = xcb_shm_query_version_reply(x->c, xcb_shm_query_version(x->c), NULL);
        x->use_shm = sv != NULL;
        free(sv);
    }

    /* gerçek güncel boyut (RandR, setup bloğundan sonra değiştirmiş olabilir) */
    xcb_get_geometry_reply_t *geo = xcb_get_geometry_reply(x->c, xcb_get_geometry(x->c, x->root), NULL);
    if (!geo) return GOZ_RUN_ERR;
    int32_t w = geo->width, h = geo->height;
    free(geo);

    uint32_t mask = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    xcb_change_window_attributes(x->c, x->root, XCB_CW_EVENT_MASK, &mask);

    x->damage = xcb_generate_id(x->c);
    xcb_damage_create(x->c, x->damage, x->root, XCB_DAMAGE_REPORT_LEVEL_NON_EMPTY);
    x->region = xcb_generate_id(x->c);
    xcb_xfixes_create_region(x->c, x->region, 0, NULL);
    if (x->o->view) {
        x->self_reg = xcb_generate_id(x->c);
        xcb_xfixes_create_region(x->c, x->self_reg, 0, NULL);
        x->occ_reg = xcb_generate_id(x->c);
        xcb_xfixes_create_region(x->c, x->occ_reg, 0, NULL);
        x->tmp_reg = xcb_generate_id(x->c);
        xcb_xfixes_create_region(x->c, x->tmp_reg, 0, NULL);
    }

    if (x->o->cursor) {
        xcb_xfixes_select_cursor_input(x->c, x->root, XCB_XFIXES_CURSOR_NOTIFY_MASK_DISPLAY_CURSOR);
        x->has_cursor_ev = 1;
        const xcb_query_extension_reply_t *xi = xcb_get_extension_data(x->c, &xcb_input_id);
        if (xi && xi->present) {
            xcb_input_xi_query_version_reply_t *v =
                xcb_input_xi_query_version_reply(x->c, xcb_input_xi_query_version(x->c, 2, 0), NULL);
            if (v && v->major_version >= 2) {
                struct {
                    xcb_input_event_mask_t head;
                    uint32_t bits;
                } m;
                m.head.deviceid = XCB_INPUT_DEVICE_ALL_MASTER;
                m.head.mask_len = 1;
                m.bits = XCB_INPUT_XI_EVENT_MASK_RAW_MOTION;
                xcb_input_xi_select_events(x->c, x->root, 1, &m.head);
                x->has_xi = 1;
                x->xi_opcode = xi->major_opcode;
            }
            free(v);
        }
        if (!x->has_xi) fprintf(stderr, "goz: XInput2 yok; imleç konumu yalnızca biçim değişiminde güncellenir\n");
    }
    return setup_geometry(x, w, h) == 0 ? GOZ_RUN_OK : GOZ_RUN_ERR;
}

static void cleanup_x11(x11 *x)
{
    if (x->rec) {
        goz_record_close(x->rec, &x->fb, goz_posix_now_ns());
        x->rec = NULL;
    }
    if (x->view_active) {
        goz_view_x11_free(&x->view);
        x->view_active = 0;
    }
    goz_fb_free(&x->fb);

    if (x->c) {
        if (!xcb_connection_has_error(x->c)) {
            if (x->damage) xcb_damage_destroy(x->c, x->damage);
            if (x->region) xcb_xfixes_destroy_region(x->c, x->region);
            if (x->self_reg) xcb_xfixes_destroy_region(x->c, x->self_reg);
            if (x->occ_reg) xcb_xfixes_destroy_region(x->c, x->occ_reg);
            if (x->tmp_reg) xcb_xfixes_destroy_region(x->c, x->tmp_reg);
        }
        shm_release(x);
        xcb_flush(x->c);
        xcb_disconnect(x->c);
        x->c = NULL;
    }
    goz_grid_free(&x->grid);
    goz_cursor_free(&x->cur);
}

static int run(x11 *x)
{
    const int64_t interval = x->o->fps > 0 ? 1000000000LL / x->o->fps : 0;
    int64_t next_ok = 0;
    const int xfd = xcb_get_file_descriptor(x->c);

    /* Canlı pencereyi eşlemeden ÖNCE temiz masaüstünü tam olarak tohumla. */
    seed(x);

    if (x->o->view) {
        char title[96];
        snprintf(title, sizeof(title), "g\xC3\xB6z (%dx%d, h\xC3\xBC" "cre %d)", x->w, x->h, x->grid.cell);
        if (goz_view_x11_init(&x->view, x->w, x->h, title) != 0) return GOZ_RUN_ERR;
        x->view_active = 1;
        goz_view_x11_present(&x->view, &x->fb);
    }

    if (x->o->record) {
        int32_t rec_fps = x->o->fps > 0 ? x->o->fps : 30;
        x->rec = goz_record_open(x->o->record, x->w, x->h, rec_fps, x->o->verbose);
        if (!x->rec) return GOZ_RUN_ERR;
        x->rec_last_ns = goz_posix_now_ns();
        if (goz_record_frame(x->rec, &x->fb, x->rec_last_ns) != 0) return GOZ_RUN_ERR;
    }

    while (!goz_quit && !x->out->failed) {
        if (x->view_active) {
            if (goz_view_x11_poll(&x->view) != 0) break;
            if (x->view.need_redraw) goz_view_x11_present(&x->view, &x->fb);
        }

        xcb_generic_event_t *ev;
        while ((ev = xcb_poll_for_event(x->c)) != NULL) {
            handle_event(x, ev);
            free(ev);
        }
        if (xcb_connection_has_error(x->c)) {
            fprintf(stderr, "goz: X bağlantısı koptu\n");
            break;
        }
        if (x->resized) {
            x->resized = 0;
            xcb_damage_subtract(x->c, x->damage, XCB_NONE, XCB_NONE);
            x->damage_pending = 0;
            if (setup_geometry(x, x->new_w, x->new_h) != 0) break;
            seed(x);
            if (x->view_active) goz_view_x11_present(&x->view, &x->fb);
            if (x->rec) {
                int64_t now = goz_posix_now_ns();
                if (goz_record_frame(x->rec, &x->fb, now) != 0) break;
                x->rec_last_ns = now;
            }
            continue;
        }

        const int64_t now = goz_posix_now_ns();
        if (x->damage_pending || x->cursor_moved || x->cursor_shape) {
            if (now >= next_ok) {
                if (frame(x)) {
                    if (x->view_active) goz_view_x11_present(&x->view, &x->fb);
                    if (x->rec) {
                        if (goz_record_frame(x->rec, &x->fb, now) != 0) break;
                        x->rec_last_ns = now;
                    }
                }
                next_ok = now + interval;
                continue; /* yanıtlar yeni olayları sıraya sokmuş olabilir: önce boşalt */
            }
        }

        if (x->rec && (now - x->rec_last_ns >= 1000000000LL)) {
            if (goz_record_frame(x->rec, &x->fb, now) != 0) break;
            x->rec_last_ns = now;
        }

        int have_wake = 0;
        int64_t wake_ns = 0;
        if (x->damage_pending || x->cursor_moved || x->cursor_shape) {
            have_wake = 1;
            wake_ns = next_ok;
        }
        if (x->rec) {
            int64_t rec_wake = x->rec_last_ns + 1000000000LL;
            if (!have_wake || rec_wake < wake_ns) {
                have_wake = 1;
                wake_ns = rec_wake;
            }
        }

        struct timespec ts, *tsp = NULL; /* NULL = bir olay gelene dek uyu */
        if (have_wake) {
            int64_t rem = wake_ns > now ? wake_ns - now : 0;
            ts.tv_sec = (time_t)(rem / 1000000000LL);
            ts.tv_nsec = (long)(rem % 1000000000LL);
            tsp = &ts;
        }

        xcb_flush(x->c);
        if (x->view_active) goz_view_x11_flush(&x->view);

        struct pollfd pfds[2];
        size_t nfds = 1;
        pfds[0].fd = xfd;
        pfds[0].events = POLLIN;
        pfds[0].revents = 0;
        if (x->view_active) {
            pfds[1].fd = goz_view_x11_fd(&x->view);
            pfds[1].events = POLLIN;
            pfds[1].revents = 0;
            nfds = 2;
        }
        goz_posix_ppoll_fds(pfds, nfds, tsp);
    }
    return GOZ_RUN_OK;
}

int goz_run_x11(const goz_opts *o, goz_out *out, int quiet_probe)
{
    x11 x;
    memset(&x, 0, sizeof(x));
    x.o = o;
    x.out = out;
    x.want_fb = (o->view || o->record != NULL);

    int rc = init_x11(&x, quiet_probe);
    if (rc == GOZ_RUN_OK) rc = run(&x);
    if (o->verbose && rc == GOZ_RUN_OK) {
        if (x.rec)
            fprintf(stderr, "goz: kare %llu yakalama %llu piksel %llu nokta %llu kayit_kare %llu\n",
                    (unsigned long long)x.frames, (unsigned long long)x.captures,
                    (unsigned long long)x.captured_px, (unsigned long long)out->points,
                    (unsigned long long)goz_record_frames(x.rec));
        else
            fprintf(stderr, "goz: kare %llu yakalama %llu piksel %llu nokta %llu\n",
                    (unsigned long long)x.frames, (unsigned long long)x.captures,
                    (unsigned long long)x.captured_px, (unsigned long long)out->points);
    }
    cleanup_x11(&x);
    return rc;
}
