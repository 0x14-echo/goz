/*
 * goz_posix.h - paylaşılan POSIX çıktı, sinyal, zamanlama ve arka uç giriş noktaları.
 */
#ifndef GOZ_POSIX_H
#define GOZ_POSIX_H

#include "goz_core.h"
#include <poll.h>
#include <signal.h>
#include <time.h>

#define GOZ_RUN_OK 0
#define GOZ_RUN_ERR 1
#define GOZ_RUN_UNAVAILABLE 2

extern volatile sig_atomic_t goz_quit;

int64_t goz_posix_now_ns(void);
/* Dosya tanımlayıcısı hazır olana (veya tsp zaman aşımına) kadar sinyalleri güvenli biçimde bekler. */
int goz_posix_ppoll(int fd, const struct timespec *tsp);
int goz_posix_ppoll_fds(struct pollfd *pfds, size_t nfds, const struct timespec *tsp);

int goz_run_x11(const goz_opts *o, goz_out *out, int quiet_probe);
int goz_run_wayland(const goz_opts *o, goz_out *out, int quiet_probe);

#endif /* GOZ_POSIX_H */
