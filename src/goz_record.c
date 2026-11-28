/*
 * goz_record.c - FFmpeg C API (tembel dlopen) ile doğrudan süreç içi MP4 kaydedici.
 * 0x14 ekosisteminin gözü için harici süreç veya boru hattı kullanmaz.
 *
 * --record yalnızca istendiğinde libav* kütüphanelerini dlopen() ile yükler;
 * böylece normal/gömülü göz çalıştırmaları düşük bellek tüketimini korur.
 */
#define _GNU_SOURCE
#include "goz_record.h"

#include <dlfcn.h>
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/dict.h>
#include <libavutil/error.h>
#include <libavutil/frame.h>
#include <libavutil/log.h>
#include <libavutil/opt.h>
#include <libavutil/version.h>
#include <libswscale/swscale.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct av_api {
    int loaded;

    /* libavformat */
    int (*alloc_output_context2)(AVFormatContext **ctx, const AVOutputFormat *oformat,
                                 const char *format_name, const char *filename);
    AVStream *(*new_stream)(AVFormatContext *s, const AVCodec *c);
    int (*write_header)(AVFormatContext *s, AVDictionary **options);
    int (*interleaved_write_frame)(AVFormatContext *s, AVPacket *pkt);
    int (*write_trailer)(AVFormatContext *s);
    void (*free_context)(AVFormatContext *s);
    int (*avio_open)(AVIOContext **s, const char *url, int flags);
    int (*avio_closep)(AVIOContext **s);

    /* libavcodec */
    const AVCodec *(*find_encoder_by_name)(const char *name);
    const AVCodec *(*find_encoder)(enum AVCodecID id);
    AVCodecContext *(*alloc_context3)(const AVCodec *codec);
    int (*open2)(AVCodecContext *avctx, const AVCodec *codec, AVDictionary **options);
    int (*parameters_from_context)(AVCodecParameters *par, const AVCodecContext *codec);
    int (*send_frame)(AVCodecContext *avctx, const AVFrame *frame);
    int (*receive_packet)(AVCodecContext *avctx, AVPacket *avpkt);
    void (*free_codec_context)(AVCodecContext **avctx);
    AVPacket *(*packet_alloc)(void);
    void (*packet_free)(AVPacket **pkt);
    void (*packet_unref)(AVPacket *pkt);
    void (*packet_rescale_ts)(AVPacket *pkt, AVRational tb_src, AVRational tb_dst);

    /* libswscale */
    struct SwsContext *(*sws_getContext)(int srcW, int srcH, enum AVPixelFormat srcFormat,
                                         int dstW, int dstH, enum AVPixelFormat dstFormat,
                                         int flags, SwsFilter *srcFilter, SwsFilter *dstFilter,
                                         const double *param);
    int (*sws_scale)(struct SwsContext *c, const uint8_t *const srcSlice[],
                     const int srcStride[], int srcSliceY, int srcSliceH, uint8_t *const dst[],
                     const int dstStride[]);
    void (*sws_freeContext)(struct SwsContext *swsContext);

    /* libavutil */
    void (*log_set_level)(int level);
    int (*strerror_fn)(int errnum, char *errbuf, size_t errbuf_size);
    int (*opt_set)(void *obj, const char *name, const char *val, int search_flags);
    int (*dict_set)(AVDictionary **pm, const char *key, const char *value, int flags);
    void (*dict_free)(AVDictionary **m);
    AVFrame *(*frame_alloc)(void);
    void (*frame_free)(AVFrame **frame);
    int (*frame_get_buffer)(AVFrame *frame, int align);
    int (*frame_make_writable)(AVFrame *frame);
} av_api;

static av_api g_av;

static void *open_soname(const char *base, int major)
{
    char name[64];
    snprintf(name, sizeof(name), "%s.so.%d", base, major);
    void *h = dlopen(name, RTLD_LAZY | RTLD_LOCAL);
    if (!h) {
        snprintf(name, sizeof(name), "%s.so", base);
        h = dlopen(name, RTLD_LAZY | RTLD_LOCAL);
    }
    if (!h) fprintf(stderr, "goz: %s yüklenemedi (%s)\n", base, dlerror());
    return h;
}

static int load_sym(void *h, const char *name, void *dst, size_t sz)
{
    void *sym = dlsym(h, name);
    if (!sym) {
        fprintf(stderr, "goz: eksik FFmpeg sembolü '%s': %s\n", name, dlerror());
        return -1;
    }
    memcpy(dst, &sym, sz);
    return 0;
}

#define LOAD_AV(h, field, symname)                                            \
    do {                                                                      \
        if (load_sym((h), (symname), &g_av.field, sizeof(g_av.field)) != 0)   \
            return -1;                                                        \
    } while (0)

static int ensure_av_loaded(void)
{
    if (g_av.loaded) return 0;

    void *h_util = open_soname("libavutil", LIBAVUTIL_VERSION_MAJOR);
    void *h_sws = open_soname("libswscale", LIBSWSCALE_VERSION_MAJOR);
    void *h_codec = open_soname("libavcodec", LIBAVCODEC_VERSION_MAJOR);
    void *h_fmt = open_soname("libavformat", LIBAVFORMAT_VERSION_MAJOR);
    if (!h_util || !h_sws || !h_codec || !h_fmt) return -1;

    LOAD_AV(h_util, log_set_level, "av_log_set_level");
    LOAD_AV(h_util, strerror_fn, "av_strerror");
    LOAD_AV(h_util, opt_set, "av_opt_set");
    LOAD_AV(h_util, dict_set, "av_dict_set");
    LOAD_AV(h_util, dict_free, "av_dict_free");
    LOAD_AV(h_util, frame_alloc, "av_frame_alloc");
    LOAD_AV(h_util, frame_free, "av_frame_free");
    LOAD_AV(h_util, frame_get_buffer, "av_frame_get_buffer");
    LOAD_AV(h_util, frame_make_writable, "av_frame_make_writable");

    LOAD_AV(h_sws, sws_getContext, "sws_getContext");
    LOAD_AV(h_sws, sws_scale, "sws_scale");
    LOAD_AV(h_sws, sws_freeContext, "sws_freeContext");

    LOAD_AV(h_codec, find_encoder_by_name, "avcodec_find_encoder_by_name");
    LOAD_AV(h_codec, find_encoder, "avcodec_find_encoder");
    LOAD_AV(h_codec, alloc_context3, "avcodec_alloc_context3");
    LOAD_AV(h_codec, open2, "avcodec_open2");
    LOAD_AV(h_codec, parameters_from_context, "avcodec_parameters_from_context");
    LOAD_AV(h_codec, send_frame, "avcodec_send_frame");
    LOAD_AV(h_codec, receive_packet, "avcodec_receive_packet");
    LOAD_AV(h_codec, free_codec_context, "avcodec_free_context");
    LOAD_AV(h_codec, packet_alloc, "av_packet_alloc");
    LOAD_AV(h_codec, packet_free, "av_packet_free");
    LOAD_AV(h_codec, packet_unref, "av_packet_unref");
    LOAD_AV(h_codec, packet_rescale_ts, "av_packet_rescale_ts");

    LOAD_AV(h_fmt, alloc_output_context2, "avformat_alloc_output_context2");
    LOAD_AV(h_fmt, new_stream, "avformat_new_stream");
    LOAD_AV(h_fmt, write_header, "avformat_write_header");
    LOAD_AV(h_fmt, interleaved_write_frame, "av_interleaved_write_frame");
    LOAD_AV(h_fmt, write_trailer, "av_write_trailer");
    LOAD_AV(h_fmt, free_context, "avformat_free_context");
    LOAD_AV(h_fmt, avio_open, "avio_open");
    LOAD_AV(h_fmt, avio_closep, "avio_closep");

    g_av.loaded = 1;
    return 0;
}

struct goz_record {
    AVFormatContext *oc;
    AVStream *st;
    AVCodecContext *cc;
    AVFrame *yuv;
    AVPacket *pkt;
    struct SwsContext *sws;

    int32_t src_w, src_h;
    int32_t enc_w, enc_h;
    int32_t target_fps;

    int has_frame;
    int64_t start_ns;
    int64_t last_pts;
    uint64_t frames;
};

static void log_av_err(const char *prefix, int err)
{
    char ebuf[AV_ERROR_MAX_STRING_SIZE];
    g_av.strerror_fn(err, ebuf, sizeof(ebuf));
    fprintf(stderr, "goz: %s: %s\n", prefix, ebuf);
}

static int drain_packets(goz_record *r)
{
    for (;;) {
        int rc = g_av.receive_packet(r->cc, r->pkt);
        if (rc == AVERROR(EAGAIN) || rc == AVERROR_EOF) return 0;
        if (rc < 0) {
            log_av_err("avcodec_receive_packet", rc);
            return -1;
        }
        g_av.packet_rescale_ts(r->pkt, r->cc->time_base, r->st->time_base);
        r->pkt->stream_index = r->st->index;
        int wrc = g_av.interleaved_write_frame(r->oc, r->pkt);
        g_av.packet_unref(r->pkt);
        if (wrc < 0) {
            log_av_err("av_interleaved_write_frame", wrc);
            return -1;
        }
    }
}

static int encode_frame(goz_record *r, const goz_fb *fb, int64_t pts)
{
    if (fb->w != r->src_w || fb->h != r->src_h || !r->sws) {
        g_av.sws_freeContext(r->sws);
        r->sws = g_av.sws_getContext(fb->w, fb->h, AV_PIX_FMT_BGR0, r->enc_w, r->enc_h,
                                     AV_PIX_FMT_YUV420P, SWS_BILINEAR, NULL, NULL, NULL);
        if (!r->sws) {
            fprintf(stderr, "goz: sws_getContext başarısız\n");
            return -1;
        }
        r->src_w = fb->w;
        r->src_h = fb->h;
    }

    int rc = g_av.frame_make_writable(r->yuv);
    if (rc < 0) {
        log_av_err("av_frame_make_writable", rc);
        return -1;
    }

    const uint8_t *src_slices[1] = {(const uint8_t *)fb->px};
    int src_strides[1] = {fb->w * 4};
    g_av.sws_scale(r->sws, src_slices, src_strides, 0, fb->h, r->yuv->data, r->yuv->linesize);

    r->yuv->pts = pts;
    int64_t dur = 1000 / (r->target_fps > 0 ? r->target_fps : 30);
    r->yuv->duration = dur > 0 ? dur : 1;

    rc = g_av.send_frame(r->cc, r->yuv);
    if (rc < 0) {
        log_av_err("avcodec_send_frame", rc);
        return -1;
    }
    if (drain_packets(r) != 0) return -1;

    r->last_pts = pts;
    r->has_frame = 1;
    r->frames++;
    return 0;
}

static void free_recorder(goz_record *r)
{
    if (!r) return;
    if (r->sws) g_av.sws_freeContext(r->sws);
    if (r->pkt) g_av.packet_free(&r->pkt);
    if (r->yuv) g_av.frame_free(&r->yuv);
    if (r->cc) g_av.free_codec_context(&r->cc);
    if (r->oc) {
        if (!(r->oc->oformat->flags & AVFMT_NOFILE) && r->oc->pb) g_av.avio_closep(&r->oc->pb);
        g_av.free_context(r->oc);
    }
    free(r);
}

goz_record *goz_record_open(const char *path, int32_t w, int32_t h, int32_t fps, int verbose)
{
    if (!path || !*path || w <= 0 || h <= 0) return NULL;
    if (ensure_av_loaded() != 0) return NULL;

    g_av.log_set_level(verbose ? AV_LOG_WARNING : AV_LOG_ERROR);

    goz_record *r = (goz_record *)calloc(1, sizeof(*r));
    if (!r) return NULL;

    r->src_w = w;
    r->src_h = h;
    r->enc_w = (w + 1) & ~1;
    r->enc_h = (h + 1) & ~1;
    r->target_fps = fps > 0 ? fps : 30;

    int rc = g_av.alloc_output_context2(&r->oc, NULL, "mp4", path);
    if (rc < 0 || !r->oc) {
        log_av_err("avformat_alloc_output_context2", rc < 0 ? rc : AVERROR_UNKNOWN);
        free_recorder(r);
        return NULL;
    }

    const AVCodec *codec = g_av.find_encoder_by_name("libx264");
    if (!codec) codec = g_av.find_encoder(AV_CODEC_ID_H264);
    if (!codec) codec = g_av.find_encoder(AV_CODEC_ID_MPEG4);
    if (!codec) {
        fprintf(stderr, "goz: libavcodec içinde H.264 veya MPEG4 kodlayıcı bulunamadı\n");
        free_recorder(r);
        return NULL;
    }

    r->st = g_av.new_stream(r->oc, NULL);
    if (!r->st) {
        fprintf(stderr, "goz: avformat_new_stream başarısız\n");
        free_recorder(r);
        return NULL;
    }

    r->cc = g_av.alloc_context3(codec);
    if (!r->cc) {
        fprintf(stderr, "goz: avcodec_alloc_context3 başarısız\n");
        free_recorder(r);
        return NULL;
    }

    r->cc->codec_id = codec->id;
    r->cc->width = r->enc_w;
    r->cc->height = r->enc_h;
    r->cc->pix_fmt = AV_PIX_FMT_YUV420P;
    r->cc->time_base = (AVRational){1, 1000};
    r->cc->framerate = (AVRational){r->target_fps, 1};
    r->cc->gop_size = r->target_fps * 2;
    r->cc->max_b_frames = 0;

    if (r->oc->oformat->flags & AVFMT_GLOBALHEADER) r->cc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

    if (strcmp(codec->name, "libx264") == 0) {
        g_av.opt_set(r->cc->priv_data, "preset", "ultrafast", 0);
        g_av.opt_set(r->cc->priv_data, "tune", "zerolatency", 0);
        g_av.opt_set(r->cc->priv_data, "crf", "23", 0);
    } else {
        r->cc->bit_rate = 4000000;
    }

    rc = g_av.open2(r->cc, codec, NULL);
    if (rc < 0) {
        log_av_err("avcodec_open2", rc);
        free_recorder(r);
        return NULL;
    }

    rc = g_av.parameters_from_context(r->st->codecpar, r->cc);
    if (rc < 0) {
        log_av_err("avcodec_parameters_from_context", rc);
        free_recorder(r);
        return NULL;
    }
    r->st->time_base = r->cc->time_base;
    r->st->avg_frame_rate = r->cc->framerate;

    if (!(r->oc->oformat->flags & AVFMT_NOFILE)) {
        rc = g_av.avio_open(&r->oc->pb, path, AVIO_FLAG_WRITE);
        if (rc < 0) {
            log_av_err("avio_open", rc);
            free_recorder(r);
            return NULL;
        }
    }

    AVDictionary *mux_opts = NULL;
    g_av.dict_set(&mux_opts, "movflags", "+faststart", 0);
    rc = g_av.write_header(r->oc, &mux_opts);
    g_av.dict_free(&mux_opts);
    if (rc < 0) {
        log_av_err("avformat_write_header", rc);
        free_recorder(r);
        return NULL;
    }

    r->yuv = g_av.frame_alloc();
    r->pkt = g_av.packet_alloc();
    if (!r->yuv || !r->pkt) {
        fprintf(stderr, "goz: AVFrame/AVPacket için bellek yetersiz\n");
        free_recorder(r);
        return NULL;
    }
    r->yuv->format = r->cc->pix_fmt;
    r->yuv->width = r->cc->width;
    r->yuv->height = r->cc->height;
    rc = g_av.frame_get_buffer(r->yuv, 0);
    if (rc < 0) {
        log_av_err("av_frame_get_buffer", rc);
        free_recorder(r);
        return NULL;
    }

    r->sws = g_av.sws_getContext(w, h, AV_PIX_FMT_BGR0, r->enc_w, r->enc_h, AV_PIX_FMT_YUV420P,
                                 SWS_BILINEAR, NULL, NULL, NULL);
    if (!r->sws) {
        fprintf(stderr, "goz: sws_getContext başarısız\n");
        free_recorder(r);
        return NULL;
    }

    return r;
}

int goz_record_frame(goz_record *r, const goz_fb *fb, int64_t now_ns)
{
    if (!r || !fb || !fb->px || fb->w <= 0 || fb->h <= 0) return 0;

    if (!r->has_frame) r->start_ns = now_ns;
    int64_t pts = (now_ns - r->start_ns) / 1000000LL;
    if (pts < 0) pts = 0;
    if (r->has_frame && pts <= r->last_pts) pts = r->last_pts + 1;

    return encode_frame(r, fb, pts);
}

int goz_record_close(goz_record *r, const goz_fb *final_fb, int64_t now_ns)
{
    if (!r) return 0;
    int err = 0;

    if (final_fb && final_fb->px && final_fb->w > 0 && final_fb->h > 0 && r->has_frame) {
        int64_t end_pts = (now_ns - r->start_ns) / 1000000LL;
        if (end_pts > r->last_pts) {
            if (encode_frame(r, final_fb, end_pts) != 0) err = -1;
        }
    }

    int rc = g_av.send_frame(r->cc, NULL);
    if (rc < 0 && rc != AVERROR_EOF) {
        log_av_err("avcodec_send_frame(drain)", rc);
        err = -1;
    } else if (drain_packets(r) != 0) {
        err = -1;
    }

    rc = g_av.write_trailer(r->oc);
    if (rc < 0) {
        log_av_err("av_write_trailer", rc);
        err = -1;
    }

    free_recorder(r);
    return err;
}

uint64_t goz_record_frames(const goz_record *r) { return r ? r->frames : 0; }
