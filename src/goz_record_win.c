/*
 * goz_record_win.c - Windows Media Foundation (IMFSinkWriter) doğrudan MP4 kaydedici.
 * Harici ffmpeg.exe veya pipe olmadan goz_fb karelerini H.264 MP4 dosyasına yazar.
 */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include "goz_record_win.h"

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfobjects.h>
#include <mfreadwrite.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct goz_record_win {
    IMFSinkWriter *writer;
    DWORD stream_idx;
    int32_t enc_w, enc_h;
    int32_t target_fps;
    int com_init;
    int mf_init;

    int has_frame;
    uint64_t start_ms;
    LONGLONG last_ts;
    uint64_t frames;
};

static HRESULT mf_set_pair(IMFAttributes *attr, REFGUID key, UINT32 hi, UINT32 lo)
{
    UINT64 packed = ((UINT64)hi << 32) | (UINT64)lo;
    return IMFAttributes_SetUINT64(attr, key, packed);
}

static void free_rec_win(goz_record_win *r)
{
    if (!r) return;
    if (r->writer) {
        IMFSinkWriter_Release(r->writer);
        r->writer = NULL;
    }
    if (r->mf_init) MFShutdown();
    if (r->com_init) CoUninitialize();
    free(r);
}

goz_record_win *goz_record_win_open(const char *path, int32_t w, int32_t h, int32_t fps, int verbose)
{
    (void)verbose;
    if (!path || !*path || w <= 0 || h <= 0) return NULL;

    goz_record_win *r = (goz_record_win *)calloc(1, sizeof(*r));
    if (!r) return NULL;

    r->enc_w = (w + 1) & ~1;
    r->enc_h = (h + 1) & ~1;
    r->target_fps = fps > 0 ? fps : 30;

    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) r->com_init = 1;
    else if (hr != RPC_E_CHANGED_MODE) {
        fprintf(stderr, "goz: CoInitializeEx başarısız (0x%08lx)\n", (unsigned long)hr);
        free_rec_win(r);
        return NULL;
    }

    hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
    if (FAILED(hr)) {
        fprintf(stderr, "goz: MFStartup başarısız (0x%08lx)\n", (unsigned long)hr);
        free_rec_win(r);
        return NULL;
    }
    r->mf_init = 1;

    WCHAR wpath[MAX_PATH];
    if (MultiByteToWideChar(CP_UTF8, 0, path, -1, wpath, MAX_PATH) <= 0) {
        fprintf(stderr, "goz: geçersiz kayıt dosya yolu\n");
        free_rec_win(r);
        return NULL;
    }

    IMFAttributes *attrs = NULL;
    if (SUCCEEDED(MFCreateAttributes(&attrs, 1))) {
        IMFAttributes_SetUINT32(attrs, &MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
    }

    hr = MFCreateSinkWriterFromURL(wpath, NULL, attrs, &r->writer);
    if (attrs) IMFAttributes_Release(attrs);
    if (FAILED(hr) || !r->writer) {
        fprintf(stderr, "goz: MP4 yazıcı açılamadı '%s' (0x%08lx)\n", path, (unsigned long)hr);
        free_rec_win(r);
        return NULL;
    }

    IMFMediaType *out_type = NULL;
    hr = MFCreateMediaType(&out_type);
    if (SUCCEEDED(hr)) {
        IMFMediaType_SetGUID(out_type, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
        IMFMediaType_SetGUID(out_type, &MF_MT_SUBTYPE, &MFVideoFormat_H264);
        IMFMediaType_SetUINT32(out_type, &MF_MT_AVG_BITRATE, 8000000);
        IMFMediaType_SetUINT32(out_type, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        mf_set_pair((IMFAttributes *)out_type, &MF_MT_FRAME_SIZE, (UINT32)r->enc_w, (UINT32)r->enc_h);
        mf_set_pair((IMFAttributes *)out_type, &MF_MT_FRAME_RATE, (UINT32)r->target_fps, 1);
        mf_set_pair((IMFAttributes *)out_type, &MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = IMFSinkWriter_AddStream(r->writer, out_type, &r->stream_idx);
        IMFMediaType_Release(out_type);
    }
    if (FAILED(hr)) {
        fprintf(stderr, "goz: H.264 çıkış akışı kurulamadı (0x%08lx)\n", (unsigned long)hr);
        free_rec_win(r);
        return NULL;
    }

    IMFMediaType *in_type = NULL;
    hr = MFCreateMediaType(&in_type);
    if (SUCCEEDED(hr)) {
        IMFMediaType_SetGUID(in_type, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
        IMFMediaType_SetGUID(in_type, &MF_MT_SUBTYPE, &MFVideoFormat_RGB32);
        IMFMediaType_SetUINT32(in_type, &MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        IMFMediaType_SetUINT32(in_type, &MF_MT_DEFAULT_STRIDE, (UINT32)(r->enc_w * 4));
        mf_set_pair((IMFAttributes *)in_type, &MF_MT_FRAME_SIZE, (UINT32)r->enc_w, (UINT32)r->enc_h);
        mf_set_pair((IMFAttributes *)in_type, &MF_MT_FRAME_RATE, (UINT32)r->target_fps, 1);
        mf_set_pair((IMFAttributes *)in_type, &MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = IMFSinkWriter_SetInputMediaType(r->writer, r->stream_idx, in_type, NULL);
        IMFMediaType_Release(in_type);
    }
    if (FAILED(hr)) {
        fprintf(stderr, "goz: RGB32 giriş biçimi ayarlanamadı (0x%08lx)\n", (unsigned long)hr);
        free_rec_win(r);
        return NULL;
    }

    hr = IMFSinkWriter_BeginWriting(r->writer);
    if (FAILED(hr)) {
        fprintf(stderr, "goz: MP4 yazımı başlatılamadı (0x%08lx)\n", (unsigned long)hr);
        free_rec_win(r);
        return NULL;
    }
    return r;
}

static int write_sample_at(goz_record_win *r, const goz_fb *fb, LONGLONG ts)
{
    const DWORD cb = (DWORD)((size_t)r->enc_w * (size_t)r->enc_h * 4u);
    IMFMediaBuffer *buf = NULL;
    if (FAILED(MFCreateMemoryBuffer(cb, &buf)) || !buf) return -1;

    BYTE *dst = NULL;
    HRESULT hr = IMFMediaBuffer_Lock(buf, &dst, NULL, NULL);
    if (SUCCEEDED(hr)) {
        memset(dst, 0, cb);
        int32_t copy_w = fb->w < r->enc_w ? fb->w : r->enc_w;
        int32_t copy_h = fb->h < r->enc_h ? fb->h : r->enc_h;
        for (int32_t y = 0; y < copy_h; y++) {
            memcpy(dst + (size_t)y * (size_t)r->enc_w * 4u,
                   fb->px + (size_t)y * (size_t)fb->w, (size_t)copy_w * 4u);
        }
        IMFMediaBuffer_Unlock(buf);
        IMFMediaBuffer_SetCurrentLength(buf, cb);
    } else {
        IMFMediaBuffer_Release(buf);
        return -1;
    }

    IMFSample *sample = NULL;
    hr = MFCreateSample(&sample);
    if (SUCCEEDED(hr) && sample) {
        IMFSample_AddBuffer(sample, buf);
        IMFSample_SetSampleTime(sample, ts);
        LONGLONG dur = 10000000LL / (LONGLONG)(r->target_fps > 0 ? r->target_fps : 30);
        IMFSample_SetSampleDuration(sample, dur > 0 ? dur : 333333LL);
        hr = IMFSinkWriter_WriteSample(r->writer, r->stream_idx, sample);
        IMFSample_Release(sample);
    }
    IMFMediaBuffer_Release(buf);
    if (FAILED(hr)) return -1;

    r->last_ts = ts;
    r->has_frame = 1;
    r->frames++;
    return 0;
}

int goz_record_win_frame(goz_record_win *r, const goz_fb *fb, uint64_t now_ms)
{
    if (!r || !fb || !fb->px || fb->w <= 0 || fb->h <= 0) return 0;
    if (!r->has_frame) r->start_ms = now_ms;
    LONGLONG ts = (LONGLONG)(now_ms - r->start_ms) * 10000LL;
    if (ts < 0) ts = 0;
    if (r->has_frame && ts <= r->last_ts) ts = r->last_ts + 10000LL;
    return write_sample_at(r, fb, ts);
}

int goz_record_win_close(goz_record_win *r, const goz_fb *final_fb, uint64_t now_ms)
{
    if (!r) return 0;
    int err = 0;
    if (final_fb && final_fb->px && final_fb->w > 0 && final_fb->h > 0 && r->has_frame) {
        LONGLONG end_ts = (LONGLONG)(now_ms - r->start_ms) * 10000LL;
        if (end_ts > r->last_ts && write_sample_at(r, final_fb, end_ts) != 0) err = -1;
    }
    if (FAILED(IMFSinkWriter_Finalize(r->writer))) err = -1;
    free_rec_win(r);
    return err;
}

uint64_t goz_record_win_frames(const goz_record_win *r) { return r ? r->frames : 0; }
