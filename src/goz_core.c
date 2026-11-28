/*
 * goz_core.c - platformdan bağımsız değişim algılayıcı çekirdeği. Bkz. goz_core.h.
 * 0x14 ekosistemi için yaratılmış bir programdır.
 */
#include "goz_core.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ----------------------------------------------------------- dikdörtgen */

int goz_rect_empty(goz_rect r) { return r.w <= 0 || r.h <= 0; }

goz_rect goz_rect_intersect(goz_rect a, goz_rect b)
{
    int32_t x0 = a.x > b.x ? a.x : b.x;
    int32_t y0 = a.y > b.y ? a.y : b.y;
    int32_t x1 = (a.x + a.w) < (b.x + b.w) ? (a.x + a.w) : (b.x + b.w);
    int32_t y1 = (a.y + a.h) < (b.y + b.h) ? (a.y + a.h) : (b.y + b.h);
    goz_rect r = {x0, y0, x1 - x0, y1 - y0};
    if (r.w < 0) r.w = 0;
    if (r.h < 0) r.h = 0;
    return r;
}

goz_rect goz_rect_union(goz_rect a, goz_rect b)
{
    if (goz_rect_empty(a)) return b;
    if (goz_rect_empty(b)) return a;
    int32_t x0 = a.x < b.x ? a.x : b.x;
    int32_t y0 = a.y < b.y ? a.y : b.y;
    int32_t x1 = (a.x + a.w) > (b.x + b.w) ? (a.x + a.w) : (b.x + b.w);
    int32_t y1 = (a.y + a.h) > (b.y + b.h) ? (a.y + a.h) : (b.y + b.h);
    goz_rect r = {x0, y0, x1 - x0, y1 - y0};
    return r;
}

int goz_rect_contains(goz_rect o, goz_rect i)
{
    return i.x >= o.x && i.y >= o.y && i.x + i.w <= o.x + o.w && i.y + i.h <= o.y + o.h;
}

int goz_rect_equal(goz_rect a, goz_rect b)
{
    return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h;
}

/* --------------------------------------------------------- piksel biçimi */

goz_pixfmt goz_pixfmt_make(uint8_t rs, uint8_t gs, uint8_t bs)
{
    goz_pixfmt f;
    f.rs = rs;
    f.gs = gs;
    f.bs = bs;
    f.mask = (0xffu << rs) | (0xffu << gs) | (0xffu << bs);
    return f;
}

/* ----------------------------------------------------------------- çıktı */

void goz_out_init(goz_out *o, goz_write_fn write, void *ctx)
{
    o->write = write;
    o->ctx = ctx;
    o->len = 0;
    o->failed = 0;
    o->points = 0;
}

int goz_out_flush(goz_out *o)
{
    if (o->failed || !o->write) return o->failed ? -1 : 0;
    if (o->len == 0) return 0;
    if (o->write(o->ctx, o->buf, o->len) != 0) o->failed = 1;
    o->len = 0;
    return o->failed ? -1 : 0;
}

static char *put_int(char *p, int32_t v)
{
    char tmp[12];
    int n = 0;
    uint32_t u;
    if (v < 0) {
        *p++ = '-';
        u = (uint32_t)0 - (uint32_t)v;
    } else {
        u = (uint32_t)v;
    }
    do {
        tmp[n++] = (char)('0' + (u % 10u));
        u /= 10u;
    } while (u != 0);
    while (n > 0) *p++ = tmp[--n];
    return p;
}

void goz_out_point(goz_out *o, int32_t x, int32_t y, uint32_t r, uint32_t g, uint32_t b)
{
    /* en uzun satır: "[-2147483648, -2147483648, 255, 255, 255]\n" = 43 bayt */
    if (!o || o->failed) return;
    if (!o->write) {
        o->points++;
        return;
    }
    if (o->len + 64 > GOZ_OUT_CAP && goz_out_flush(o) != 0) return;
    char *p = o->buf + o->len;
    *p++ = '[';
    p = put_int(p, x);
    *p++ = ',';
    *p++ = ' ';
    p = put_int(p, y);
    *p++ = ',';
    *p++ = ' ';
    p = put_int(p, (int32_t)r);
    *p++ = ',';
    *p++ = ' ';
    p = put_int(p, (int32_t)g);
    *p++ = ',';
    *p++ = ' ';
    p = put_int(p, (int32_t)b);
    *p++ = ']';
    *p++ = '\n';
    o->len = (size_t)(p - o->buf);
    o->points++;
}

/* ---------------------------------------------------------------- ızgara */

static int32_t div_up(int32_t a, int32_t b) { return (a + b - 1) / b; }

size_t goz_grid_bytes(int32_t w, int32_t h, int32_t cell)
{
    size_t cells = (size_t)div_up(w, cell) * (size_t)div_up(h, cell);
    /* piksel modu: 3 bayt renk; hücre modu: 4 bayt özet + 3 bayt renk */
    return cells * (cell == 1 ? 3u : 7u);
}

int32_t goz_pick_cell(int32_t w, int32_t h, int32_t cell, size_t budget)
{
    if (cell < 1) cell = 1;
    while (goz_grid_bytes(w, h, cell) > budget && cell < 256) cell++;
    return cell;
}

int goz_grid_init(goz_grid *g, int32_t w, int32_t h, int32_t cell, int32_t threshold, goz_pixfmt fmt)
{
    memset(g, 0, sizeof(*g));
    if (w <= 0 || h <= 0 || cell <= 0) return -1;
    g->width = w;
    g->height = h;
    g->cell = cell;
    g->gw = div_up(w, cell);
    g->gh = div_up(h, cell);
    g->threshold = threshold;
    g->fmt = fmt;
    size_t cells = (size_t)g->gw * (size_t)g->gh;
    g->rgb = (uint8_t *)calloc(cells, 3);
    if (!g->rgb) return -1;
    if (cell > 1) {
        g->hash = (uint32_t *)calloc(cells, sizeof(uint32_t));
        if (!g->hash) {
            free(g->rgb);
            g->rgb = NULL;
            return -1;
        }
    }
    return 0;
}

void goz_grid_free(goz_grid *g)
{
    free(g->hash);
    free(g->rgb);
    g->hash = NULL;
    g->rgb = NULL;
}

static uint32_t max_delta(const uint8_t *old, uint32_t r, uint32_t g, uint32_t b)
{
    uint32_t dr = r > old[0] ? r - old[0] : old[0] - r;
    uint32_t dg = g > old[1] ? g - old[1] : old[1] - g;
    uint32_t db = b > old[2] ? b - old[2] : old[2] - b;
    uint32_t m = dr > dg ? dr : dg;
    return m > db ? m : db;
}

static void process_pixels(goz_grid *g, const uint32_t *px, size_t stride, goz_rect r, goz_out *out,
                           goz_mode mode)
{
    const goz_pixfmt f = g->fmt;
    const uint32_t thr = (uint32_t)g->threshold;
    for (int32_t y = 0; y < r.h; y++) {
        const uint32_t *row = px + (size_t)y * stride;
        uint8_t *st = g->rgb + ((size_t)(r.y + y) * (size_t)g->gw + (size_t)r.x) * 3u;
        for (int32_t x = 0; x < r.w; x++, st += 3) {
            uint32_t p = row[x];
            uint32_t cr = (p >> f.rs) & 0xffu, cg = (p >> f.gs) & 0xffu, cb = (p >> f.bs) & 0xffu;
            if (mode == GOZ_DIFF) {
                if (thr == 0) {
                    if (st[0] == cr && st[1] == cg && st[2] == cb) continue;
                } else if (max_delta(st, cr, cg, cb) <= thr) {
                    continue;
                }
            }
            st[0] = (uint8_t)cr;
            st[1] = (uint8_t)cg;
            st[2] = (uint8_t)cb;
            if (mode != GOZ_SEED) goz_out_point(out, r.x + x, r.y + y, cr, cg, cb);
        }
    }
}

void goz_grid_process(goz_grid *g, const uint32_t *px, size_t stride, goz_rect r, goz_out *out,
                      goz_mode mode)
{
    const int32_t c = g->cell;
    /* Sözleşme: r hücre hizalı ve ekran içinde olmalı; aksi halde bellek dışına çıkmadan reddet. */
    if (goz_rect_empty(r) || r.x < 0 || r.y < 0 || r.x % c != 0 || r.y % c != 0 ||
        r.x + r.w > g->width || r.y + r.h > g->height)
        return;
    if (c == 1) {
        process_pixels(g, px, stride, r, out, mode);
        return;
    }

    const goz_pixfmt f = g->fmt;
    const uint32_t thr = (uint32_t)g->threshold;
    const int32_t x_end = r.x + r.w, y_end = r.y + r.h;

    for (int32_t y0 = r.y; y0 < y_end; y0 += c) {
        const int32_t ny = (y_end - y0) < c ? (y_end - y0) : c;
        const uint32_t *band = px + (size_t)(y0 - r.y) * stride;
        size_t idx = (size_t)(y0 / c) * (size_t)g->gw + (size_t)(r.x / c);

        for (int32_t x0 = r.x; x0 < x_end; x0 += c, idx++) {
            const int32_t nx = (x_end - x0) < c ? (x_end - x0) : c;
            const uint32_t *cellp = band + (x0 - r.x);

            /* 1. geçiş: maskelenmiş pikseller üzerinden içerik özeti (FNV-1a) - ucuz */
            uint32_t h = 2166136261u;
            for (int32_t y = 0; y < ny; y++) {
                const uint32_t *row = cellp + (size_t)y * stride;
                for (int32_t x = 0; x < nx; x++) h = (h ^ (row[x] & f.mask)) * 16777619u;
            }
            if (mode == GOZ_DIFF && h == g->hash[idx]) continue;
            g->hash[idx] = h;

            /* 2. geçiş: ortalama renk - yalnızca gerçekten değişen hücreler için */
            uint32_t sr = 0, sg = 0, sb = 0;
            for (int32_t y = 0; y < ny; y++) {
                const uint32_t *row = cellp + (size_t)y * stride;
                for (int32_t x = 0; x < nx; x++) {
                    uint32_t p = row[x];
                    sr += (p >> f.rs) & 0xffu;
                    sg += (p >> f.gs) & 0xffu;
                    sb += (p >> f.bs) & 0xffu;
                }
            }
            const uint32_t n = (uint32_t)(nx * ny);
            const uint32_t ar = (sr + n / 2) / n, ag = (sg + n / 2) / n, ab = (sb + n / 2) / n;
            uint8_t *st = g->rgb + idx * 3u;
            /* eşik değeri son *bildirilen* renkle karşılaştırır; yavaş kayma birikince yine raporlanır */
            if (mode == GOZ_DIFF && thr != 0 && max_delta(st, ar, ag, ab) <= thr) continue;
            st[0] = (uint8_t)ar;
            st[1] = (uint8_t)ag;
            st[2] = (uint8_t)ab;
            if (mode != GOZ_SEED) goz_out_point(out, x0, y0, ar, ag, ab);
        }
    }
}

int32_t goz_strip_rows(size_t cap_px, int32_t w, int32_t cell)
{
    if (w <= 0) return cell;
    size_t rows = cap_px / (size_t)w;
    rows -= rows % (size_t)cell;
    if (rows < (size_t)cell) rows = (size_t)cell;
    if (rows > 0x7fffffffu) rows = 0x7fffffffu;
    return (int32_t)rows;
}

/* -------------------------------------------------------- dikdörtgen küme */

void goz_rects_clear(goz_rects *s) { s->n = 0; }

void goz_rects_add(goz_rects *s, goz_rect r, const goz_grid *g)
{
    const int32_t c = g->cell;
    if (goz_rect_empty(r)) return;
    int32_t x0 = r.x < 0 ? 0 : r.x;
    int32_t y0 = r.y < 0 ? 0 : r.y;
    int32_t x1 = r.x + r.w, y1 = r.y + r.h;
    if (x1 > g->width) x1 = g->width;
    if (y1 > g->height) y1 = g->height;
    if (x1 <= x0 || y1 <= y0) return;
    x0 -= x0 % c;
    y0 -= y0 % c;
    x1 = div_up(x1, c) * c;
    y1 = div_up(y1, c) * c;
    if (x1 > g->width) x1 = g->width;
    if (y1 > g->height) y1 = g->height;
    goz_rect a = {x0, y0, x1 - x0, y1 - y0};

    for (int32_t i = 0; i < s->n; i++) {
        if (goz_rect_contains(s->r[i], a)) return;
        if (goz_rect_contains(a, s->r[i])) {
            s->r[i] = s->r[--s->n];
            i--;
        }
    }
    if (s->n == GOZ_MAX_RECTS) {
        for (int32_t i = 0; i < s->n; i++) a = goz_rect_union(a, s->r[i]);
        s->n = 0;
    }
    s->r[s->n++] = a;
}

/* ----------------------------------------------------------------- imleç */

int goz_cursor_set_image(goz_cursor *c, int32_t w, int32_t h, int32_t xhot, int32_t yhot,
                         const uint32_t *argb)
{
    if (w <= 0 || h <= 0 || w > 1024 || h > 1024 || !argb) {
        c->visible = 0;
        c->w = c->h = 0;
        return 0;
    }
    size_t need = (size_t)w * (size_t)h;
    if (need > c->cap) {
        uint32_t *p = (uint32_t *)realloc(c->argb, need * sizeof(uint32_t));
        if (!p) {
            c->visible = 0;
            c->w = c->h = 0;
            return -1;
        }
        c->argb = p;
        c->cap = need;
    }
    memcpy(c->argb, argb, need * sizeof(uint32_t));
    c->w = w;
    c->h = h;
    c->xhot = xhot;
    c->yhot = yhot;
    c->visible = 1;
    return 0;
}

goz_rect goz_cursor_rect(const goz_cursor *c)
{
    goz_rect r = {c->px - c->xhot, c->py - c->yhot, c->w, c->h};
    if (!c->visible) r.w = r.h = 0;
    return r;
}

void goz_cursor_blend(const goz_cursor *c, uint32_t *px, size_t stride, goz_rect r, goz_pixfmt f)
{
    if (!c->visible || !c->argb) return;
    const goz_rect cr = goz_cursor_rect(c);
    const goz_rect i = goz_rect_intersect(cr, r);
    if (goz_rect_empty(i)) return;
    for (int32_t y = i.y; y < i.y + i.h; y++) {
        const uint32_t *src = c->argb + (size_t)(y - cr.y) * (size_t)c->w + (size_t)(i.x - cr.x);
        uint32_t *dst = px + (size_t)(y - r.y) * stride + (size_t)(i.x - r.x);
        for (int32_t x = 0; x < i.w; x++) {
            const uint32_t s = src[x], a = s >> 24;
            if (a == 0) continue;
            uint32_t sr = (s >> 16) & 0xffu, sg = (s >> 8) & 0xffu, sb = s & 0xffu;
            if (a != 255) { /* ön-çarpımlı alfa harmanlama */
                const uint32_t d = dst[x], ia = 255u - a;
                sr += (((d >> f.rs) & 0xffu) * ia + 127u) / 255u;
                sg += (((d >> f.gs) & 0xffu) * ia + 127u) / 255u;
                sb += (((d >> f.bs) & 0xffu) * ia + 127u) / 255u;
                if (sr > 255u) sr = 255u;
                if (sg > 255u) sg = 255u;
                if (sb > 255u) sb = 255u;
            }
            dst[x] = (dst[x] & ~f.mask) | (sr << f.rs) | (sg << f.gs) | (sb << f.bs);
        }
    }
}

void goz_cursor_free(goz_cursor *c)
{
    free(c->argb);
    c->argb = NULL;
    c->cap = 0;
    c->visible = 0;
}

/* ------------------------------------------------------------ seçenekler */

void goz_usage(const char *prog)
{
    fprintf(stderr,
            "goz %s - 0x14 ekosistemi olay güdümlü ekran görme motoru\n"
            "\n"
            "kullanım: %s [seçenekler]\n"
            "  -s, --cell N        ızgara hücre kenarı 1..256 piksel, 1 = her piksel (varsayılan 8)\n"
            "  -t, --threshold N   kanal başına <= N renk değişimini yoksay (varsayılan 0)\n"
            "  -f, --fps N         saniyedeki azami kare, 0 = sınırsız (varsayılan 30)\n"
            "  -d, --monitor N     monitör/çıkış indeksi (Wayland/Windows, varsayılan 0)\n"
            "  -b, --backend AD    auto | x11 | wayland (Linux, varsayılan auto)\n"
            "  -o, --output HEDEF  - (stdout, varsayılan) | unix:/yol | tcp:host:port\n"
            "  -i, --initial       başlangıçta tüm ekranı bir kez bas\n"
            "  -m, --max-mem MB    ızgara durumu bellek bütçesi; aşılırsa hücre büyür (varsayılan 12, görsel modda 64)\n"
            "      --view          gözün gördüğü ekranı yerel pencerede canlı göster\n"
            "      --record DOSYA  kareleri doğrudan DOSYA.mp4 (H.264) olarak diske yaz\n"
            "      --no-cursor     fare imlecini görüntüye ekleme\n"
            "  -v, --verbose       stderr üzerinde istatistikleri göster\n"
            "  -h, --help          bu yardım metnini göster\n"
            "\n"
            "çıktı: değişen her hücre için bir satır: [X, Y, R, G, B]\n"
            "  X, Y = hücrenin sol üst pikseli, R, G, B = yeni ortalama renk\n"
            "  (--view/--record kullanıldığında -o HEDEF verilmedikçe metin çıktısı susturulur)\n",
            GOZ_VERSION, prog);
}

static int parse_long(const char *s, long lo, long hi, long *out)
{
    char *end = NULL;
    if (!s || !*s) return -1;
    errno = 0;
    long v = strtol(s, &end, 10);
    if (errno != 0 || *end != '\0' || v < lo || v > hi) return -1;
    *out = v;
    return 0;
}

/* "-x", "--uzun" veya "--uzun=değer" eşler. Değer alanlarda *val ayarlar. */
static int match_opt(int argc, char **argv, int *i, const char *sh, const char *lg, int takes,
                     const char **val)
{
    const char *a = argv[*i];
    size_t ll = strlen(lg);
    if ((sh && strcmp(a, sh) == 0) || strcmp(a, lg) == 0) {
        if (!takes) return 1;
        if (*i + 1 >= argc) return -1;
        *val = argv[++*i];
        return 1;
    }
    if (takes && strncmp(a, lg, ll) == 0 && a[ll] == '=') {
        *val = a + ll + 1;
        return 1;
    }
    return 0;
}

int goz_parse_args(int argc, char **argv, goz_opts *o)
{
    int cell_set = 0;
    int budget_set = 0;

    o->cell = 8;
    o->threshold = 0;
    o->fps = 30;
    o->monitor = 0;
    o->initial = 0;
    o->cursor = 1;
    o->verbose = 0;
    o->backend = GOZ_BACKEND_AUTO;
    o->view = 0;
    o->budget = (size_t)12 * 1024 * 1024;
    o->output = NULL;
    o->record = NULL;

    for (int i = 1; i < argc; i++) {
        const char *opt = argv[i];
        const char *v = NULL;
        long n = 0;
        int m;
        if ((m = match_opt(argc, argv, &i, "-s", "--cell", 1, &v)) != 0) {
            if (m < 0 || parse_long(v, 1, 256, &n) != 0) goto bad;
            o->cell = (int32_t)n;
            cell_set = 1;
        } else if ((m = match_opt(argc, argv, &i, "-t", "--threshold", 1, &v)) != 0) {
            if (m < 0 || parse_long(v, 0, 255, &n) != 0) goto bad;
            o->threshold = (int32_t)n;
        } else if ((m = match_opt(argc, argv, &i, "-f", "--fps", 1, &v)) != 0) {
            if (m < 0 || parse_long(v, 0, 1000, &n) != 0) goto bad;
            o->fps = (int32_t)n;
        } else if ((m = match_opt(argc, argv, &i, "-d", "--monitor", 1, &v)) != 0) {
            if (m < 0 || parse_long(v, 0, 64, &n) != 0) goto bad;
            o->monitor = (int32_t)n;
        } else if ((m = match_opt(argc, argv, &i, "-b", "--backend", 1, &v)) != 0) {
            if (m < 0 || !v) goto bad;
            if (strcmp(v, "auto") == 0) o->backend = GOZ_BACKEND_AUTO;
            else if (strcmp(v, "x11") == 0) o->backend = GOZ_BACKEND_X11;
            else if (strcmp(v, "wayland") == 0) o->backend = GOZ_BACKEND_WAYLAND;
            else goto bad;
        } else if ((m = match_opt(argc, argv, &i, "-o", "--output", 1, &v)) != 0) {
            if (m < 0 || !v || !*v) goto bad;
            o->output = v;
        } else if ((m = match_opt(argc, argv, &i, "-m", "--max-mem", 1, &v)) != 0) {
            if (m < 0 || parse_long(v, 1, 1024, &n) != 0) goto bad;
            o->budget = (size_t)n * 1024 * 1024;
            budget_set = 1;
        } else if (match_opt(argc, argv, &i, "-i", "--initial", 0, &v)) {
            o->initial = 1;
        } else if (match_opt(argc, argv, &i, "-v", "--verbose", 0, &v)) {
            o->verbose = 1;
        } else if (match_opt(argc, argv, &i, NULL, "--view", 0, &v)) {
            o->view = 1;
        } else if ((m = match_opt(argc, argv, &i, NULL, "--record", 1, &v)) != 0) {
            if (m < 0 || !v || !*v) goto bad;
            o->record = v;
        } else if (strcmp(argv[i], "--no-cursor") == 0) {
            o->cursor = 0;
        } else if (match_opt(argc, argv, &i, "-h", "--help", 0, &v)) {
            goz_usage(argv[0]);
            return 1;
        } else {
            fprintf(stderr, "goz: bilinmeyen seçenek '%s'\n", argv[i]);
            goz_usage(argv[0]);
            return -1;
        }
        continue;
    bad:
        fprintf(stderr, "goz: '%s' için geçersiz veya eksik değer\n", opt);
        return -1;
    }

    if (o->view || o->record != NULL) {
        if (!cell_set) o->cell = 1;
        if (!budget_set) o->budget = (size_t)64 * 1024 * 1024;
    }
    return 0;
}
