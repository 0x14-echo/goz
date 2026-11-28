/*
 * tests/draw.c - göz testleri için küçük X11 çizim yardımcısı.
 *
 * kullanım: draw KOMUT... burada KOMUT şunlardan biridir:
 *   win X Y W H RRGGBB   verilen renkle override-redirect pencere aç
 *   kill N               oluşturulan N. pencereyi kapat (0 tabanlı)
 *   fill X Y W H RRGGBB  doğrudan kök pencereye boya
 *   sleep MS             bekle
 *   anim MS              MS milisaniye boyunca rastgele tam ekran dikdörtgenler boya
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <xcb/xcb.h>

static void msleep(long ms)
{
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

static long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

int main(int argc, char **argv)
{
    xcb_connection_t *c = xcb_connect(NULL, NULL);
    if (xcb_connection_has_error(c)) return 1;
    xcb_screen_t *s = xcb_setup_roots_iterator(xcb_get_setup(c)).data;
    xcb_window_t wins[64];
    int nwin = 0;
    xcb_gcontext_t gc = xcb_generate_id(c);
    uint32_t gcv[2] = {0, XCB_SUBWINDOW_MODE_INCLUDE_INFERIORS};
    xcb_create_gc(c, gc, s->root, XCB_GC_FOREGROUND | XCB_GC_SUBWINDOW_MODE, gcv);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "win") == 0 && i + 5 < argc && nwin < 64) {
            xcb_window_t w = xcb_generate_id(c);
            uint32_t vals[2] = {(uint32_t)strtoul(argv[i + 5], NULL, 16), 1};
            xcb_create_window(c, XCB_COPY_FROM_PARENT, w, s->root, (int16_t)atoi(argv[i + 1]),
                              (int16_t)atoi(argv[i + 2]), (uint16_t)atoi(argv[i + 3]), (uint16_t)atoi(argv[i + 4]), 0,
                              XCB_WINDOW_CLASS_INPUT_OUTPUT, s->root_visual,
                              XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT, vals);
            xcb_map_window(c, w);
            wins[nwin++] = w;
            i += 5;
        } else if (strcmp(argv[i], "kill") == 0 && i + 1 < argc) {
            int n = atoi(argv[++i]);
            if (n >= 0 && n < nwin) xcb_destroy_window(c, wins[n]);
        } else if (strcmp(argv[i], "fill") == 0 && i + 5 < argc) {
            uint32_t fg = (uint32_t)strtoul(argv[i + 5], NULL, 16);
            xcb_change_gc(c, gc, XCB_GC_FOREGROUND, &fg);
            xcb_rectangle_t r = {(int16_t)atoi(argv[i + 1]), (int16_t)atoi(argv[i + 2]),
                                 (uint16_t)atoi(argv[i + 3]), (uint16_t)atoi(argv[i + 4])};
            xcb_poly_fill_rectangle(c, s->root, gc, 1, &r);
            i += 5;
        } else if (strcmp(argv[i], "sleep") == 0 && i + 1 < argc) {
            free(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL)); /* senkronizasyon */
            msleep(atol(argv[++i]));
        } else if (strcmp(argv[i], "anim") == 0 && i + 1 < argc) {
            long end = now_ms() + atol(argv[++i]);
            unsigned seed = 1;
            while (now_ms() < end) {
                for (int k = 0; k < 32; k++) {
                    seed = seed * 1103515245u + 12345u;
                    uint32_t fg = seed & 0xffffffu;
                    xcb_change_gc(c, gc, XCB_GC_FOREGROUND, &fg);
                    seed = seed * 1103515245u + 12345u;
                    xcb_rectangle_t r = {(int16_t)(seed % s->width_in_pixels), (int16_t)((seed >> 12) % s->height_in_pixels),
                                         (uint16_t)(1 + (seed >> 3) % 400), (uint16_t)(1 + (seed >> 7) % 300)};
                    xcb_poly_fill_rectangle(c, s->root, gc, 1, &r);
                }
                free(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL));
                msleep(16);
            }
        } else {
            fprintf(stderr, "draw: geçersiz komut '%s'\n", argv[i]);
            xcb_disconnect(c);
            return 2;
        }
    }
    free(xcb_get_input_focus_reply(c, xcb_get_input_focus(c), NULL));
    xcb_disconnect(c);
    return 0;
}
