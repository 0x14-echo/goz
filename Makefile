# göz - olay güdümlü ekran algılama motoru (0x14 ekosistemi)
#
#   make            Linux çalıştırılabilir dosyası (X11 + Wayland wlr-screencopy) (./goz)
#   make asan       bellek/adres/tanımsız davranış denetçili derleme (./goz-asan)
#   make win        Windows çalıştırılabilir dosyası (DXGI + Win32 + MF) (./goz.exe)
#   make test       Xvfb + sahte Wayland bileştiricisi + bellek + ASan/UBSan testleri
#   make zig        zig cc ile taşınabilirlik derlemesi (./goz-zig)

CC      ?= cc
PKGS    := xcb xcb-shm xcb-damage xcb-xfixes xcb-xinput wayland-client
AVPKGS  := libavformat libavcodec libswscale libavutil
CFLAGS  ?= -O2
WARN    := -std=c11 -Wall -Wextra -Wpedantic -Wshadow -Wconversion -Wno-sign-conversion
XCFLAGS := $(shell pkg-config --cflags $(PKGS) $(AVPKGS)) -Ibuild
XLIBS   := $(shell pkg-config --libs $(PKGS)) -ldl

WLS     := $(shell pkg-config --cflags --libs wayland-server)
PROTO   := protocols/wlr-screencopy-unstable-v1.xml
WL_H    := build/wlr-screencopy-client-protocol.h
WL_C    := build/wlr-screencopy-protocol.c
WL_SH   := build/wlr-screencopy-server-protocol.h

XDG_PROTO := protocols/xdg-shell.xml
XDG_H     := build/xdg-shell-client-protocol.h
XDG_C     := build/xdg-shell-protocol.c
XDG_SH    := build/xdg-shell-server-protocol.h

CORE    := src/goz_core.c src/goz_core.h
POSIX   := src/goz_posix.c src/goz_posix.h
LINUX_C := src/goz_core.c src/goz_posix.c src/goz_fb.c src/goz_view_x11.c src/goz_view_wl.c src/goz_record.c src/goz_x11.c src/goz_wayland.c $(WL_C) $(XDG_C)
LINUX_H := $(CORE) $(POSIX) src/goz_fb.h src/goz_view_x11.h src/goz_view_wl.h src/goz_record.h $(WL_H) $(XDG_H)
WIN_C   := src/goz_core.c src/goz_fb.c src/goz_view_win.c src/goz_record_win.c src/goz_win.c
WIN_H   := $(CORE) src/goz_fb.h src/goz_view_win.h src/goz_record_win.h
MINGW   ?= x86_64-w64-mingw32-gcc

.PHONY: all asan win zig test clean

all: goz

$(WL_H): $(PROTO)
	@mkdir -p build
	wayland-scanner client-header $< $@

$(WL_C): $(PROTO)
	@mkdir -p build
	wayland-scanner private-code $< $@

$(WL_SH): $(PROTO)
	@mkdir -p build
	wayland-scanner server-header $< $@

$(XDG_H): $(XDG_PROTO)
	@mkdir -p build
	wayland-scanner client-header $< $@

$(XDG_C): $(XDG_PROTO)
	@mkdir -p build
	wayland-scanner private-code $< $@

$(XDG_SH): $(XDG_PROTO)
	@mkdir -p build
	wayland-scanner server-header $< $@

goz: $(LINUX_H) $(LINUX_C)
	$(CC) $(CFLAGS) $(WARN) $(XCFLAGS) -o $@ $(LINUX_C) $(XLIBS)

goz-asan: $(LINUX_H) $(LINUX_C)
	$(CC) -O1 -g -fno-omit-frame-pointer -fsanitize=address,undefined $(WARN) $(XCFLAGS) \
	  -o $@ $(LINUX_C) $(XLIBS)

asan: goz-asan

goz.exe: $(WIN_H) $(WIN_C)
	$(MINGW) -O2 $(WARN) -o $@ $(WIN_C) -ld3d11 -ldxgi -lws2_32 -lgdi32 -luser32 -lole32 -lmfplat -lmfreadwrite -lmfuuid -luuid

win: goz.exe

zig: $(LINUX_H) $(LINUX_C)
	zig cc -O2 $(WARN) $(XCFLAGS) -o goz-zig $(LINUX_C) $(XLIBS)

tests/draw: tests/draw.c
	$(CC) -O2 $(WARN) $(shell pkg-config --cflags --libs xcb) -o $@ tests/draw.c

tests/wl_mock: tests/wl_mock.c $(WL_SH) $(WL_C) $(XDG_SH) $(XDG_C)
	$(CC) -O2 $(WARN) -Ibuild $(WLS) -o $@ tests/wl_mock.c $(WL_C) $(XDG_C)

test: goz goz-asan tests/draw tests/wl_mock
	./tests/run_tests.sh

clean:
	rm -rf build goz goz-asan goz-zig goz.exe tests/draw tests/wl_mock
