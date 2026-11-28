/*
 * goz_record_win.h - Windows Media Foundation (IMFSinkWriter) doğrudan MP4 kaydedici.
 */
#ifndef GOZ_RECORD_WIN_H
#define GOZ_RECORD_WIN_H

#include "goz_fb.h"
#include <stdint.h>

typedef struct goz_record_win goz_record_win;

goz_record_win *goz_record_win_open(const char *path, int32_t w, int32_t h, int32_t fps, int verbose);
int goz_record_win_frame(goz_record_win *r, const goz_fb *fb, uint64_t now_ms);
int goz_record_win_close(goz_record_win *r, const goz_fb *final_fb, uint64_t now_ms);
uint64_t goz_record_win_frames(const goz_record_win *r);

#endif /* GOZ_RECORD_WIN_H */
