/*
 * goz_record.h - libavformat/libavcodec/libswscale ile süreç içi H.264 MP4 kaydedici.
 * 0x14 ekosisteminin gözü için harici süreç kullanmayan kayıt katmanı.
 */
#ifndef GOZ_RECORD_H
#define GOZ_RECORD_H

#include "goz_fb.h"

typedef struct goz_record goz_record;

goz_record *goz_record_open(const char *path, int32_t w, int32_t h, int32_t fps, int verbose);
int goz_record_frame(goz_record *r, const goz_fb *fb, int64_t now_ns);
int goz_record_close(goz_record *r, const goz_fb *final_fb, int64_t now_ns);
uint64_t goz_record_frames(const goz_record *r);

#endif /* GOZ_RECORD_H */
