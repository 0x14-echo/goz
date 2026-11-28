/*
 * goz_posix.c - POSIX giriş noktası, stdout/unix/tcp çıktısı, sinyal/ppoll yardımcıları.
 * 0x14 ekosistemi için yaratılmış bir programdır.
 */
#define _GNU_SOURCE
#include "goz_posix.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

volatile sig_atomic_t goz_quit = 0;

static void on_signal(int sig)
{
    (void)sig;
    goz_quit = 1;
}

int64_t goz_posix_now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

int goz_posix_ppoll_fds(struct pollfd *pfds, size_t nfds, const struct timespec *tsp)
{
    sigset_t block, orig;
    sigemptyset(&block);
    sigaddset(&block, SIGINT);
    sigaddset(&block, SIGTERM);
    sigaddset(&block, SIGHUP);

    /* goz_quit kontrolü ile uyku arasında sinyalleri blokla; ppoll atomik
       olarak orig maskesini geri yüklediği için sinyal asla kaybolmaz. */
    sigprocmask(SIG_BLOCK, &block, &orig);
    int rc = 0;
    if (!goz_quit) rc = ppoll(pfds, (nfds_t)nfds, tsp, &orig);
    sigprocmask(SIG_SETMASK, &orig, NULL);
    return rc;
}

int goz_posix_ppoll(int fd, const struct timespec *tsp)
{
    struct pollfd pfd = {fd, POLLIN, 0};
    return goz_posix_ppoll_fds(&pfd, 1, tsp);
}

static int fd_write(void *ctx, const char *data, size_t len)
{
    const int fd = *(const int *)ctx;
    while (len > 0) {
        ssize_t k = write(fd, data, len);
        if (k < 0) {
            if (errno == EINTR && !goz_quit) continue;
            return -1;
        }
        data += k;
        len -= (size_t)k;
    }
    return 0;
}

static int open_unix(const char *path)
{
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(sa.sun_path)) {
        fprintf(stderr, "goz: unix soket yolu çok uzun\n");
        return -1;
    }
    memcpy(sa.sun_path, path, strlen(path) + 1);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        fprintf(stderr, "goz: bağlanılamadı %s: %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }
    return fd;
}

static int open_tcp(const char *hostport)
{
    char host[256];
    const char *colon = strrchr(hostport, ':');
    if (!colon || colon == hostport || (size_t)(colon - hostport) >= sizeof(host) || !colon[1]) {
        fprintf(stderr, "goz: tcp:host:port biçimi bekleniyordu\n");
        return -1;
    }
    memcpy(host, hostport, (size_t)(colon - hostport));
    host[colon - hostport] = '\0';
    char *h = host;
    size_t hl = strlen(h);
    if (hl >= 2 && h[0] == '[' && h[hl - 1] == ']') {
        h[hl - 1] = '\0';
        h++;
    }
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    int rc = getaddrinfo(h, colon + 1, &hints, &res);
    if (rc != 0) {
        fprintf(stderr, "goz: %s: %s\n", hostport, gai_strerror(rc));
        return -1;
    }
    int fd = -1;
    for (struct addrinfo *a = res; a; a = a->ai_next) {
        fd = socket(a->ai_family, a->ai_socktype | SOCK_CLOEXEC, a->ai_protocol);
        if (fd < 0) continue;
        if (connect(fd, a->ai_addr, a->ai_addrlen) == 0) break;
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) fprintf(stderr, "goz: %s adresine bağlanılamadı\n", hostport);
    return fd;
}

static int open_file(const char *path)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) fprintf(stderr, "goz: dosya açılamadı %s: %s\n", path, strerror(errno));
    return fd;
}

static int open_output(const char *spec)
{
    if (!spec || strcmp(spec, "-") == 0) return STDOUT_FILENO;
    if (strncmp(spec, "unix:", 5) == 0) return open_unix(spec + 5);
    if (strncmp(spec, "tcp:", 4) == 0) return open_tcp(spec + 4);
    if (!strchr(spec, ':')) return open_file(spec);
    fprintf(stderr, "goz: bilinmeyen çıktı '%s' (-, /yol, unix:/yol veya tcp:host:port kullanın)\n", spec);
    return -1;
}

static int has_env(const char *name)
{
    const char *v = getenv(name);
    return v && *v;
}

int main(int argc, char **argv)
{
    goz_opts o;
    int pr = goz_parse_args(argc, argv, &o);
    if (pr != 0) return pr > 0 ? 0 : 2;

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal; /* SA_RESTART yok: bloklanan write() EINTR ile döner */
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    signal(SIGPIPE, SIG_IGN); /* okuyucu kapanırsa write() EPIPE döner */

    const int emit_text = (!o.view && !o.record) || (o.output != NULL);
    int fd = -1;
    if (emit_text) {
        fd = open_output(o.output);
        if (fd < 0) return 1;
    }

    static goz_out out; /* 64 KiB, yığında tutma */
    goz_out_init(&out, emit_text ? fd_write : NULL, emit_text ? &fd : NULL);

    int res = GOZ_RUN_ERR;
    if (o.backend == GOZ_BACKEND_WAYLAND) {
        res = goz_run_wayland(&o, &out, 0);
    } else if (o.backend == GOZ_BACKEND_X11) {
        res = goz_run_x11(&o, &out, 0);
    } else {
        int tried_wl = 0;
        if (has_env("WAYLAND_DISPLAY")) {
            tried_wl = 1;
            res = goz_run_wayland(&o, &out, has_env("DISPLAY"));
            if (res == GOZ_RUN_UNAVAILABLE && has_env("DISPLAY")) {
                if (o.verbose)
                    fprintf(stderr, "goz: Wayland wlr-screencopy v2+ yok, X11 arka ucuna geçiliyor\n");
                res = goz_run_x11(&o, &out, 0);
            }
        } else {
            res = goz_run_x11(&o, &out, 0);
        }
        if (res == GOZ_RUN_UNAVAILABLE) {
            fprintf(stderr, tried_wl
                                ? "goz: Wayland bileştiricisinde wlr-screencopy v2+ yok ve DISPLAY ayarlı değil\n"
                                : "goz: ne DISPLAY ne de WAYLAND_DISPLAY ayarlı\n");
            res = GOZ_RUN_ERR;
        }
    }

    goz_out_flush(&out);
    if (fd >= 0 && fd != STDOUT_FILENO) close(fd);
    return res == GOZ_RUN_OK ? 0 : 1;
}
