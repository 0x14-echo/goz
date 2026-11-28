/*
 * goz_core.h - platformdan bağımsız değişim algılayıcı ("göz") çekirdeği.
 * 0x14 ekosistemi için yaratılmış bir programdır; 0x14 ekosisteminin gözü
 * olması için itinayla tasarlanmıştır.
 *
 * Çekirdek işletim sistemiyle doğrudan konuşmaz. Arka uçlar (X11, Wayland,
 * Windows DXGI) hasarlı ekran şeritlerini 32-bit piksel olarak besler;
 * çekirdek önceki ızgara durumuyla karşılaştırır ve değişen her hücre için
 * "[X, Y, R, G, B]" satırı üretir.
 *
 * Tasarım kuralları:
 *   - yalın C11, sabit genişlikli tamsayılar, mantıklı makro ve varargs I/O yok
 *   - sıcak yolda bellek ayırma yok; tüm tamponlar başlangıçta ayrılır
 *   - her yapı kendi belleğinin sahibidir ve eşleşen *_free() işlevine sahiptir
 */
#ifndef GOZ_CORE_H
#define GOZ_CORE_H

#include <stddef.h>
#include <stdint.h>

#define GOZ_VERSION "1.0.0"

/* ----------------------------------------------------------- dikdörtgen */

typedef struct goz_rect {
    int32_t x, y, w, h;
} goz_rect;

int goz_rect_empty(goz_rect r);
goz_rect goz_rect_intersect(goz_rect a, goz_rect b);
goz_rect goz_rect_union(goz_rect a, goz_rect b);
int goz_rect_contains(goz_rect outer, goz_rect inner);
int goz_rect_equal(goz_rect a, goz_rect b);

/* --------------------------------------------------------- piksel biçimi */

/* Yerel uint32 olarak okunan 32-bit piksel; kanal = (p >> shift) & 0xff. */
typedef struct goz_pixfmt {
    uint8_t rs, gs, bs;
    uint32_t mask; /* (0xff<<rs)|(0xff<<gs)|(0xff<<bs), dolgu bitleri yoksayılır */
} goz_pixfmt;

goz_pixfmt goz_pixfmt_make(uint8_t rs, uint8_t gs, uint8_t bs);

/* ------------------------------------------------------------------ çıktı */

/* Başarıda 0, ölümcül hatada (eş kapandı, disk dolu vb.) -1 döner. */
typedef int (*goz_write_fn)(void *ctx, const char *data, size_t len);

#define GOZ_OUT_CAP (64u * 1024u)

typedef struct goz_out {
    goz_write_fn write;
    void *ctx;
    size_t len;
    int failed;
    uint64_t points; /* toplam yazılan satır */
    char buf[GOZ_OUT_CAP];
} goz_out;

void goz_out_init(goz_out *o, goz_write_fn write, void *ctx);
void goz_out_point(goz_out *o, int32_t x, int32_t y, uint32_t r, uint32_t g, uint32_t b);
int goz_out_flush(goz_out *o); /* 0 tamam, -1 hata */

/* ----------------------------------------------------------------- ızgara */

typedef enum goz_mode {
    GOZ_SEED = 0,      /* durumu kaydet, çıktı basma           */
    GOZ_SEED_EMIT = 1, /* durumu kaydet, tüm hücreleri bas     */
    GOZ_DIFF = 2       /* yalnızca değişen hücreleri bas       */
} goz_mode;

typedef struct goz_grid {
    int32_t width, height; /* piksel cinsinden ekran boyutu          */
    int32_t cell;          /* hücre kenarı 1..256 (1 = tek piksel)   */
    int32_t gw, gh;        /* hücre cinsinden ızgara boyutu          */
    int32_t threshold;     /* 0 = her değişim, aksi azami kanal farkı */
    goz_pixfmt fmt;
    uint32_t *hash; /* hücre başı içerik özeti, piksel modunda NULL */
    uint8_t *rgb;   /* hücre başı son bildirilen renk, 3 bayt       */
} goz_grid;

/* goz_grid_init() çağrısının ayıracağı durum baytı. */
size_t goz_grid_bytes(int32_t w, int32_t h, int32_t cell);
/* Durumu `budget` bayta sığan `cell` >= en küçük hücre boyutu. */
int32_t goz_pick_cell(int32_t w, int32_t h, int32_t cell, size_t budget);

int goz_grid_init(goz_grid *g, int32_t w, int32_t h, int32_t cell, int32_t threshold, goz_pixfmt fmt);
void goz_grid_free(goz_grid *g);

/*
 * Bir piksel bloğunu kayıtlı durumla karşılaştırır.
 *   px     : (r.x, r.y) ekran konumundaki piksel
 *   stride : satırlar arası piksel adımı
 *   r      : hücre hizalı (bkz. goz_rects_add) ve ekran içinde
 */
void goz_grid_process(goz_grid *g, const uint32_t *px, size_t stride, goz_rect r, goz_out *out,
                      goz_mode mode);

/* w*rows <= cap_px ve cell katı olacak şekilde şerit satır sayısı. */
int32_t goz_strip_rows(size_t cap_px, int32_t w, int32_t cell);

/* -------------------------------------------------------- dikdörtgen küme */

#define GOZ_MAX_RECTS 64

typedef struct goz_rects {
    int32_t n;
    goz_rect r[GOZ_MAX_RECTS];
} goz_rects;

void goz_rects_clear(goz_rects *s);
/* r'yi hücre ızgarasına hizala, ekrana kırp, tekilleştir ve ekle.
   Küme dolduğunda her şey tek bir kapsayan dikdörtgende birleştirilir. */
void goz_rects_add(goz_rects *s, goz_rect r, const goz_grid *g);

/* ------------------------------------------------------------------ imleç */

/* Donanım imleci kare tamponuna dahil değildir; arka uç imleç bit eşlemini
   verir, çekirdek her şeride harmanlar. */
typedef struct goz_cursor {
    int32_t px, py;     /* imleç konumu                         */
    int32_t xhot, yhot; /* bit eşlem içi sıcak nokta            */
    int32_t w, h;
    int32_t visible;
    uint32_t *argb; /* ön-çarpımlı 0xAARRGGBB, w*h piksel   */
    size_t cap;     /* ayrılan piksel sayısı                */
} goz_cursor;

/* Görüntüyü kopyalar. 0 tamam, -1 bellek yetersiz (imleç gizlenir). */
int goz_cursor_set_image(goz_cursor *c, int32_t w, int32_t h, int32_t xhot, int32_t yhot,
                         const uint32_t *argb_premul);
goz_rect goz_cursor_rect(const goz_cursor *c);
void goz_cursor_blend(const goz_cursor *c, uint32_t *px, size_t stride, goz_rect r, goz_pixfmt fmt);
void goz_cursor_free(goz_cursor *c);

/* -------------------------------------------------------------- seçenekler */

typedef enum goz_backend {
    GOZ_BACKEND_AUTO = 0,
    GOZ_BACKEND_X11 = 1,
    GOZ_BACKEND_WAYLAND = 2
} goz_backend;

typedef struct goz_opts {
    int32_t cell;        /* -s */
    int32_t threshold;   /* -t */
    int32_t fps;         /* -f, 0 = sınırsız */
    int32_t monitor;     /* -d, çıkış/monitör indeksi (Wayland/Windows) */
    int32_t initial;     /* -i */
    int32_t cursor;      /* varsayılan 1, --no-cursor */
    int32_t verbose;     /* -v */
    int32_t backend;     /* -b, goz_backend */
    int32_t view;        /* --view: yerel canlı pencere aç */
    size_t budget;       /* -m, ızgara durumu bellek bütçesi */
    const char *output;  /* -o, NULL veya "-" = stdout */
    const char *record;  /* --record DOSYA.mp4: süreç içi MP4 kaydı */
} goz_opts;

/* Dönüş: 0 = çalıştır, 1 = temiz çık (yardım/sürüm), -1 = kullanım hatası. */
int goz_parse_args(int argc, char **argv, goz_opts *o);
void goz_usage(const char *prog);

#endif /* GOZ_CORE_H */
