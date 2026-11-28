#!/usr/bin/env bash
# göz için fonksiyonel, bellek, Wayland (wlr-screencopy + xdg-shell),
# canlı pencere (--view), MP4 kayıt (--record) ve ASan/UBSan bellek denetimleri.
set -u
cd "$(dirname "$0")/.."

GOZ=${GOZ:-./goz}
DRAW=./tests/draw
WLMOCK=./tests/wl_mock
DISP=${TEST_DISPLAY:-:97}
TMP=$(mktemp -d)
PASS=0
FAIL=0
XVFB_PID=
WLMOCK_PID=
BG_PID=

stop_bg() {
    if [ -n "$BG_PID" ]; then
        kill "$BG_PID" 2>/dev/null
        wait "$BG_PID" 2>/dev/null || true
        BG_PID=
    fi
}

cleanup() {
    stop_bg
    printf "quit\n" >&3 2>/dev/null || true
    exec 3>&- 2>/dev/null || true
    if [ -n "$WLMOCK_PID" ]; then
        kill "$WLMOCK_PID" 2>/dev/null || true
        wait "$WLMOCK_PID" 2>/dev/null || true
    fi
    if [ -n "$XVFB_PID" ]; then
        kill "$XVFB_PID" 2>/dev/null || true
        wait "$XVFB_PID" 2>/dev/null || true
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT

ok()   { PASS=$((PASS + 1)); printf '  \033[32mGEÇTİ\033[0m %s\n' "$1"; }
bad()  { FAIL=$((FAIL + 1)); printf '  \033[31mKALDI\033[0m %s\n' "$1"; [ -n "${2:-}" ] && printf '%s\n' "$2" | sed 's/^/       /'; }

start_x() { # GxY
    stop_bg
    [ -n "$XVFB_PID" ] && kill "$XVFB_PID" 2>/dev/null && wait "$XVFB_PID" 2>/dev/null
    Xvfb "$DISP" -screen 0 "${1}x24" -br -nolisten tcp >/dev/null 2>&1 &
    XVFB_PID=$!
    export DISPLAY=$DISP
    unset WAYLAND_DISPLAY
    for _ in $(seq 50); do xdpyinfo >/dev/null 2>&1 && return 0; sleep 0.1; done
    echo "Xvfb başlatılamadı"; exit 1
}

stop_wl() {
    printf "quit\n" >&3 2>/dev/null || true
    exec 3>&- 2>/dev/null || true
    if [ -n "$WLMOCK_PID" ]; then
        kill "$WLMOCK_PID" 2>/dev/null || true
        wait "$WLMOCK_PID" 2>/dev/null || true
        WLMOCK_PID=
    fi
}

start_wl() { # G Y [ek]
    stop_wl
    export XDG_RUNTIME_DIR=$TMP/wl_run
    mkdir -p "$XDG_RUNTIME_DIR"
    chmod 700 "$XDG_RUNTIME_DIR"
    rm -f "$XDG_RUNTIME_DIR/goz-test-wl" "$TMP/wl.fifo" "$TMP/wl.ready"
    mkfifo "$TMP/wl.fifo"
    "$WLMOCK" goz-test-wl "$1" "$2" "${3:-}" <"$TMP/wl.fifo" >"$TMP/wl.ready" &
    WLMOCK_PID=$!
    exec 3>"$TMP/wl.fifo"
    for _ in $(seq 50); do [ -s "$TMP/wl.ready" ] && break; sleep 0.05; done
    if ! grep -q "READY" "$TMP/wl.ready"; then echo "wl_mock başlatılamadı"; exit 1; fi
    export WAYLAND_DISPLAY=goz-test-wl
}

# run_goz CIKTI_DOSYASI ARGUMANLAR... ; GOZ_PID ayarlar
run_goz() {
    local out=$1; shift
    "$GOZ" "$@" >"$out" 2>"$out.err" &
    GOZ_PID=$!
    sleep 0.4
}
stop_goz() {
    sleep "${1:-0.3}"
    kill -TERM "$GOZ_PID" 2>/dev/null
    wait "$GOZ_PID"
    GOZ_RC=$?
}
# expect AD DOSYA "satır1\nsatır2..." (sıradan bağımsız)
expect() {
    local want got
    want=$(printf '%b' "$3" | sort)
    got=$(sort "$2")
    if [ "$want" = "$got" ] && [ "$GOZ_RC" = 0 ]; then ok "$1"; else
        bad "$1" "rc=$GOZ_RC
beklenen:
$want
gelen:
$got
stderr:
$(cat "$2.err")"; fi
}

echo "== X11 işlevsel (Xvfb 64x48)"
start_x 64x48

# 1. başlangıç dökümü: 8x6 hücre, tamamı siyah
run_goz "$TMP/t1" --no-cursor -i -s 8
stop_goz
want=""; for y in 0 8 16 24 32 40; do for x in 0 8 16 24 32 40 48 56; do want+="[$x, $y, 0, 0, 0]\n"; done; done
expect "başlangıç dökümü tüm hücreleri basar" "$TMP/t1" "${want%\\n}"

# 2. sabit ekran hiçbir şey basmaz
run_goz "$TMP/t2" --no-cursor -s 8
stop_goz 1
expect "sabit ekran çıktı üretmez" "$TMP/t2" ""

# 3. pencere açılıp kapanır -> yalnızca kendi 4 hücresi iki kez basılır
run_goz "$TMP/t3" --no-cursor -s 8
$DRAW win 8 8 16 16 ff0000 sleep 300
stop_goz
expect "pencere aç/kapa tam olarak kendi hücrelerini bildirir" "$TMP/t3" \
"[8, 8, 255, 0, 0]\n[16, 8, 255, 0, 0]\n[8, 16, 255, 0, 0]\n[16, 16, 255, 0, 0]\n[8, 8, 0, 0, 0]\n[16, 8, 0, 0, 0]\n[8, 16, 0, 0, 0]\n[16, 16, 0, 0, 0]"

# 4. kök pencereye doğrudan çizim; kısmi hücre -> ortalama renk
run_goz "$TMP/t4" --no-cursor -s 8
$DRAW fill 0 0 4 4 ffffff sleep 200 fill 0 0 4 4 000000
stop_goz
expect "kısmi hücre ortalama rengi bildirir" "$TMP/t4" "[0, 0, 64, 64, 64]\n[0, 0, 0, 0, 0]"

# 5. piksel modu birebir doğrudur
run_goz "$TMP/t5" --no-cursor -s 1
$DRAW fill 10 10 2 2 00ff00 sleep 200 fill 63 47 1 1 0a141e
stop_goz
expect "piksel modu pikselleri tam bildirir" "$TMP/t5" \
"[10, 10, 0, 255, 0]\n[11, 10, 0, 255, 0]\n[10, 11, 0, 255, 0]\n[11, 11, 0, 255, 0]\n[63, 47, 10, 20, 30]"

# 6. eşik küçük değişimleri gizler, büyük değişimleri bildirir
run_goz "$TMP/t6" --no-cursor -s 8 -t 100
$DRAW fill 0 0 4 4 ffffff sleep 200 fill 56 40 8 8 ffffff
stop_goz
expect "eşik küçük değişimi gizler, büyük değişimi bildirir" "$TMP/t6" "[56, 40, 255, 255, 255]"
$DRAW fill 0 0 64 48 000000

# 7. tam bölünmeyen ekran kenarı: 60x45 ekran, hücre 8 -> kenar hücreleri 4 ve 5 piksel
start_x 60x45
run_goz "$TMP/t7" --no-cursor -s 8
$DRAW fill 56 40 4 5 ffffff
stop_goz
expect "ızgaradan küçük kenar hücresi doğru işlenir" "$TMP/t7" "[56, 40, 255, 255, 255]"
start_x 64x48

# 8. boşta CPU: ekran değişmezken 0 CPU tik ve 0 uyanma
run_goz "$TMP/t8" --no-cursor -s 1
read -r -a st1 < "/proc/$GOZ_PID/stat"
cs1=$(awk '/^voluntary_ctxt_switches/{v=$2} /^nonvoluntary_ctxt_switches/{n=$2} END{print v+n}' "/proc/$GOZ_PID/status")
sleep 3
read -r -a st2 < "/proc/$GOZ_PID/stat"
cs2=$(awk '/^voluntary_ctxt_switches/{v=$2} /^nonvoluntary_ctxt_switches/{n=$2} END{print v+n}' "/proc/$GOZ_PID/status")
wchan=$(cat "/proc/$GOZ_PID/wchan" 2>/dev/null)
stop_goz 0
cpu=$(( (st2[13] + st2[14]) - (st1[13] + st1[14]) ))
if [ "$cpu" = 0 ] && [ "$cs1" = "$cs2" ]; then ok "X11 boşta: 3 sn içinde 0 CPU tik, 0 uyanma ($wchan içinde uyuyor)"
else bad "X11 boşta: cpu tik=$cpu bağlam değişimi $wcs1 $cs1 -> $cs2"; fi

# 9. imleç: fare hareketi bildirilir, sabitken sessizdir
xdotool mousemove 40 30; sleep 0.2
run_goz "$TMP/t9" -s 8
xdotool mousemove 10 10; sleep 0.3
n1=$(wc -l < "$TMP/t9")
xdotool mousemove 10 10; sleep 0.5
n2=$(wc -l < "$TMP/t9")
stop_goz 0
if [ "$n1" -gt 0 ] && [ "$n1" = "$n2" ] && grep -q '^\[8, 8, ' "$TMP/t9"; then ok "imleç hareketi bildirildi ($n1 hücre), sabitken sessiz"
else bad "imleç hareketi" "n1=$n1 n2=$n2 $(head -5 "$TMP/t9")"; fi
xdotool mousemove 63 47

# 10. unix soket çıktısı
python3 - "$TMP/sock" "$TMP/t10" <<'EOF' &
import socket, sys
s = socket.socket(socket.AF_UNIX); s.bind(sys.argv[1]); s.listen(1)
c, _ = s.accept(); data = b""
while True:
    b = c.recv(65536)
    if not b: break
    data += b
open(sys.argv[2], "wb").write(data)
EOF
PY=$!
sleep 0.3
run_goz "$TMP/t10.stdout" --no-cursor -s 16 -i -o "unix:$TMP/sock"
stop_goz 0
wait $PY
n=$(grep -c '^\[[0-9]*, [0-9]*, 0, 0, 0\]$' "$TMP/t10")
if [ "$n" = 12 ] && [ ! -s "$TMP/t10.stdout" ]; then ok "unix soket çıktısı (12 hücre)"; else bad "unix soket" "n=$n"; fi

# 11. tcp soket çıktısı
python3 - "$TMP/t11" "$TMP/port" <<'EOF' &
import socket, sys
s = socket.socket(); s.bind(("127.0.0.1", 0)); s.listen(1)
open(sys.argv[2], "w").write(str(s.getsockname()[1]))
c, _ = s.accept(); data = b""
while True:
    b = c.recv(65536)
    if not b: break
    data += b
open(sys.argv[1], "wb").write(data)
EOF
PY=$!
for _ in $(seq 30); do [ -s "$TMP/port" ] && break; sleep 0.1; done
run_goz "$TMP/t11.stdout" --no-cursor -s 16 -i -o "tcp:127.0.0.1:$(cat "$TMP/port")"
stop_goz 0
wait $PY
n=$(wc -l < "$TMP/t11")
if [ "$n" = 12 ]; then ok "tcp soket çıktısı (12 hücre)"; else bad "tcp soket" "n=$n"; fi

# 12. okuyucu kapanınca -> goz temiz çıkar (askıda kalmaz, SIGPIPE çökmesi olmaz)
start_x 1920x1080
timeout 5 bash -c "\"$GOZ\" --no-cursor -s 1 -i | head -1 >/dev/null; exit \${PIPESTATUS[0]}"
rc=$?
if [ "$rc" = 0 ]; then ok "kapalı boru -> temiz çıkış"; else bad "kapalı boru rc=$rc"; fi

# 13. geçersiz argümanlar reddedilir
"$GOZ" -s 0 >/dev/null 2>&1; r1=$?
"$GOZ" --bogus >/dev/null 2>&1; r2=$?
"$GOZ" -b nope >/dev/null 2>&1; r3=$?
"$GOZ" -o nope:x >/dev/null 2>&1; r4=$?
if [ "$r1" = 2 ] && [ "$r2" = 2 ] && [ "$r3" = 2 ] && [ "$r4" = 1 ]; then ok "geçersiz argümanlar reddedildi"
else bad "geçersiz argüman $r1 $r2 $r3 $r4"; fi

echo "== Wayland (sahte wlr-screencopy v3 + xdg-shell bileştiricisi)"
start_wl 64 48
run_goz "$TMP/w1" -b wayland -i -s 16
stop_goz
want_w1=""
for y in 0 16 32; do for x in 0 16 32 48; do want_w1+="[$x, $y, 0, 0, 0]\n"; done; done
expect "Wayland başlangıç dökümü tüm hücreleri basar" "$TMP/w1" "${want_w1%\\n}"

# Wayland hasar + y_invert
run_goz "$TMP/w2" -b wayland -s 8
printf "fill 8 8 16 16 00ff00\n" >&3; sleep 0.2
printf "yinvert 1\nfill 48 32 8 8 112233\n" >&3; sleep 0.2
stop_goz
expect "Wayland copy_with_damage + y_invert birebir" "$TMP/w2" \
"[8, 8, 0, 255, 0]\n[16, 8, 0, 255, 0]\n[8, 16, 0, 255, 0]\n[16, 16, 0, 255, 0]\n[48, 32, 17, 34, 51]"

# Wayland boşta: ekran değişmezken 0 CPU tik ve 0 uyanma
run_goz "$TMP/w3" -b wayland -s 1
read -r -a wst1 < "/proc/$GOZ_PID/stat"
wcs1=$(awk '/^voluntary_ctxt_switches/{v=$2} /^nonvoluntary_ctxt_switches/{n=$2} END{print v+n}' "/proc/$GOZ_PID/status")
sleep 2
read -r -a wst2 < "/proc/$GOZ_PID/stat"
wcs2=$(awk '/^voluntary_ctxt_switches/{v=$2} /^nonvoluntary_ctxt_switches/{n=$2} END{print v+n}' "/proc/$GOZ_PID/status")
wwchan=$(cat "/proc/$GOZ_PID/wchan" 2>/dev/null)
stop_goz 0
wcpu=$(( (wst2[13] + wst2[14]) - (wst1[13] + wst1[14]) ))
if [ "$wcpu" = 0 ] && [ "$wcs1" = "$wcs2" ]; then ok "Wayland boşta: 2 sn içinde 0 CPU tik, 0 uyanma ($wwchan içinde uyuyor)"
else bad "Wayland boşta: cpu tik=$wcpu bağlam değişimi $wcs1 -> $wcs2"; fi

# wlr-screencopy yoksa auto arka uç X11'e düşer
start_x 64x48
start_wl 64 48 --no-screencopy
run_goz "$TMP/w4" -v -s 8
$DRAW fill 0 0 8 8 ff0000
stop_goz
expect "wlr-screencopy yoksa auto arka uç X11'e düşer" "$TMP/w4" "[0, 0, 255, 0, 0]"
stop_wl
unset WAYLAND_DISPLAY

echo "== bellek"
hwm() { awk '/^VmHWM/{print $2}' "/proc/$1/status"; }
# 14. 1920x1200 piksel modunda yoğun rastgele animasyon altında bellek
start_x 1920x1200
run_goz "$TMP/t14" --no-cursor -s 1
$DRAW anim 3000
m=$(hwm "$GOZ_PID"); stop_goz 0
if [ "$m" -lt 20480 ]; then ok "1920x1200 piksel modu, 3 sn animasyon: tepe RSS $((m / 1024)) MiB (${m} KiB)"
else bad "1920x1200 tepe RSS ${m} KiB" "$(cat "$TMP/t14.err")"; fi

# 15. 4K piksel modu 24 MiB ister -> 12 MiB bütçeye sığması için hücre 3 seçilir
start_x 3840x2160
run_goz "$TMP/t15" --no-cursor -s 1
$DRAW anim 2000
m=$(hwm "$GOZ_PID"); stop_goz 0
if [ "$m" -lt 20480 ] && grep -q "hücre 3 kullanılıyor" "$TMP/t15.err"; then ok "3840x2160 otomatik hücre 3: tepe RSS $((m / 1024)) MiB (${m} KiB)"
else bad "4K tepe RSS ${m} KiB" "$(cat "$TMP/t15.err")"; fi

# 16. Uzun animasyon altında RSS büyümez (sızıntı yok)
start_x 1280x720
run_goz "$TMP/t16" -s 4
$DRAW anim 1500; r1=$(awk '/^VmRSS/{print $2}' "/proc/$GOZ_PID/status")
$DRAW anim 4000; r2=$(awk '/^VmRSS/{print $2}' "/proc/$GOZ_PID/status")
stop_goz 0
if [ "$r2" -le $((r1 + 256)) ]; then ok "Yük altında RSS kararlı: $r1 KiB -> $r2 KiB"; else bad "RSS büyüdü $r1 -> $r2 KiB"; fi

echo "== ASan/UBSan bellek denetimleri (ASan + LSan + UBSan)"
if [ -x ./goz-asan ]; then
    start_x 64x48
    export ASAN_OPTIONS=detect_leaks=1:exitcode=99 UBSAN_OPTIONS=halt_on_error=1:exitcode=98
    GOZ_SAVE=$GOZ
    GOZ=./goz-asan
    run_goz "$TMP/a1" -s 8 -i -v
    $DRAW win 8 8 16 16 ff0000 sleep 200 fill 0 0 4 4 ffffff sleep 100
    xdotool mousemove 5 5; sleep 0.2; xdotool mousemove 50 40
    stop_goz; rc1=$GOZ_RC
    run_goz "$TMP/a2" -s 1 -t 3 -i
    $DRAW win 1 1 30 30 00ff00 sleep 200 kill 0 anim 500
    xdotool mousemove 20 20
    stop_goz; rc2=$GOZ_RC
    run_goz "$TMP/a3" -s 5 -i
    $DRAW anim 500 win 3 3 7 9 123456 sleep 100
    stop_goz; rc3=$GOZ_RC
    start_wl 64 48
    run_goz "$TMP/a4" -b wayland -s 4 -i -v
    printf "fill 4 4 12 12 abcdef\nyinvert 1\nfill 40 20 8 8 112233\n" >&3; sleep 0.2
    stop_goz; rc4=$GOZ_RC
    run_goz "$TMP/a6" -b wayland -s 1 -i --view --record "$TMP/asan_wl.mp4"
    printf "fill 10 10 20 20 33cc99\n" >&3; sleep 0.25
    stop_goz; rc6=$GOZ_RC
    stop_wl
    unset WAYLAND_DISPLAY
    start_x 128x96
    run_goz "$TMP/a5" -s 1 -i --view --record "$TMP/asan26.mp4"
    $DRAW fill 10 10 40 40 ff8800 sleep 200
    xdotool mousemove 20 20; sleep 0.2; xdotool mousemove 80 60
    stop_goz; rc5=$GOZ_RC
    GOZ=$GOZ_SAVE
    if [ "$rc1$rc2$rc3$rc4$rc5$rc6" = 000000 ] && ! grep -qE "Sanitizer|runtime error" "$TMP/a1.err" "$TMP/a2.err" "$TMP/a3.err" "$TMP/a4.err" "$TMP/a5.err" "$TMP/a6.err"; then
        ok "ASan/UBSan temiz, sızıntı yok (X11 + Wayland + view/record)"
    else bad "ASan/UBSan" "rc=$rc1/$rc2/$rc3/$rc4/$rc5/$rc6 $(cat "$TMP/a1.err" "$TMP/a2.err" "$TMP/a3.err" "$TMP/a4.err" "$TMP/a5.err" "$TMP/a6.err" | head -40)"; fi
fi

echo "== GUI (--view) ve MP4 (--record) — X11 + Wayland"

check_mp4_px() {
    python3 - "$@" <<'PY'
import subprocess, sys
path, want_w, want_h = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
checks = sys.argv[4:]
probe = subprocess.check_output([
    "ffprobe", "-v", "error", "-select_streams", "v:0",
    "-show_entries", "stream=codec_name,pix_fmt,width,height:format=duration",
    "-of", "default=noprint_wrappers=1:nokey=1", path
], text=True).strip().splitlines()
assert len(probe) >= 5, f"beklenmeyen ffprobe çıktısı: {probe}"
codec, w, h, pix = probe[0], int(probe[1]), int(probe[2]), probe[3]
dur = float(probe[4])
assert codec == "h264", f"h264 bekleniyordu, gelen: {codec}"
assert pix == "yuv420p", f"yuv420p bekleniyordu, gelen: {pix}"
assert w == want_w and h == want_h, f"çözünürlük {want_w}x{want_h} bekleniyordu, gelen: {w}x{h}"
assert dur > 0.0, f"süre > 0 olmalı, gelen: {dur}"
raw = subprocess.check_output([
    "ffmpeg", "-v", "error", "-i", path, "-f", "rawvideo", "-pix_fmt", "rgb24", "-"
])
frame_bytes = w * h * 3
assert len(raw) >= frame_bytes and len(raw) % frame_bytes == 0, f"ham uzunluk hatalı: {len(raw)}"
nframes = len(raw) // frame_bytes
for spec in checks:
    which, sx, sy, mode = spec.split(":")
    x, y = int(sx), int(sy)
    fidx = 0 if which == "first" else nframes - 1
    off = fidx * frame_bytes + (y * w + x) * 3
    r, g, b = raw[off], raw[off + 1], raw[off + 2]
    if mode == "red":
        assert r > 200 and g < 40 and b < 40, f"{which} ({x},{y}) kırmızı bekleniyordu, gelen {(r,g,b)}"
    elif mode == "green":
        assert r < 40 and g > 200 and b < 40, f"{which} ({x},{y}) yeşil bekleniyordu, gelen {(r,g,b)}"
    elif mode == "blue":
        assert r < 40 and g < 40 and b > 200, f"{which} ({x},{y}) mavi bekleniyordu, gelen {(r,g,b)}"
    elif mode == "cyan":
        assert r < 40 and g > 200 and b > 200, f"{which} ({x},{y}) camgöbeği bekleniyordu, gelen {(r,g,b)}"
    elif mode == "black":
        assert r < 35 and g < 35 and b < 35, f"{which} ({x},{y}) siyah bekleniyordu, gelen {(r,g,b)}"
    else:
        raise AssertionError(f"bilinmeyen kontrol modu: {mode}")
PY
}

read_win_px() {
    python3 - "$@" <<'PY'
import ctypes, sys
from ctypes import c_void_p, c_ulong, c_int, c_uint, POINTER, Structure

class XImage(Structure):
    _fields_ = [
        ("width", c_int), ("height", c_int), ("xoffset", c_int), ("format", c_int),
        ("data", POINTER(ctypes.c_ubyte)), ("byte_order", c_int), ("bitmap_unit", c_int),
        ("bitmap_bit_order", c_int), ("bitmap_pad", c_int), ("depth", c_int),
        ("bytes_per_line", c_int), ("bits_per_pixel", c_int),
        ("red_mask", c_ulong), ("green_mask", c_ulong), ("blue_mask", c_ulong),
        ("obdata", c_void_p),
    ]

x11 = ctypes.CDLL("libX11.so.6")
x11.XOpenDisplay.restype = c_void_p
x11.XCloseDisplay.argtypes = [c_void_p]
x11.XGetImage.argtypes = [c_void_p, c_ulong, c_int, c_int, c_uint, c_uint, c_ulong, c_int]
x11.XGetImage.restype = POINTER(XImage)
x11.XDestroyImage.argtypes = [POINTER(XImage)]

wid = int(sys.argv[1], 0)
w, h = int(sys.argv[2]), int(sys.argv[3])
dpy = x11.XOpenDisplay(None)
assert dpy, "XOpenDisplay başarısız"
img = x11.XGetImage(dpy, wid, 0, 0, w, h, 0xffffffff, 2)
assert img, "XGetImage başarısız"
bpp = img.contents.bits_per_pixel // 8
stride = img.contents.bytes_per_line
for arg in sys.argv[4:]:
    sx, sy, want = arg.split(":")
    x, y = int(sx), int(sy)
    off = y * stride + x * bpp
    b = img.contents.data[off]
    g = img.contents.data[off + 1]
    r = img.contents.data[off + 2]
    if want == "blue":
        assert r < 30 and g < 30 and b > 200, f"({x},{y}) mavi bekleniyordu, gelen {(r,g,b)}"
    elif want == "black":
        assert r < 30 and g < 30 and b < 30, f"({x},{y}) siyah bekleniyordu, gelen {(r,g,b)}"
    elif want == "yellow":
        assert r > 200 and g > 200 and b < 30, f"({x},{y}) sarı bekleniyordu, gelen {(r,g,b)}"
    elif want == "red":
        assert r > 200 and g < 30 and b < 30, f"({x},{y}) kırmızı bekleniyordu, gelen {(r,g,b)}"
x11.XDestroyImage(img)
x11.XCloseDisplay(dpy)
PY
}

# 22. X11 --record ilk kareden tam ekran + dinamik değişimleri yakalar (silüet yok)
start_x 128x96
$DRAW win 0 0 64 96 ff0000 sleep 15000 &
BG_PID=$!
sleep 0.25
run_goz "$TMP/t22" --no-cursor --record "$TMP/rec22.mp4"
sleep 0.3
$DRAW fill 64 0 64 96 00ff00
sleep 0.4
stop_goz 0
stop_bg
if [ "$GOZ_RC" = 0 ] && [ ! -s "$TMP/t22" ] && check_mp4_px "$TMP/rec22.mp4" 128 96 \
    first:32:48:red first:96:48:black last:32:48:red last:96:48:green; then
    ok "X11 --record ilk kareden tam ekran + dinamik değişimleri kaydeder (silüet yok)"
else
    bad "X11 --record tam ekran kontrolü" "rc=$GOZ_RC err=$(cat "$TMP/t22.err")"
fi

# 23. X11 --view küçük ekranda 1:1, büyük ekranda %50, canlı piksel, 0 boşta CPU, q ile çıkış
start_x 128x96
$DRAW win 0 0 128 96 ff0000 sleep 15000 &
BG_PID=$!
sleep 0.25
run_goz "$TMP/t23_small" --no-cursor --view
wid_s=""
for _ in $(seq 30); do
    wid_s=$(xdotool search --class "^goz$" 2>/dev/null | head -1)
    [ -n "$wid_s" ] && break
    sleep 0.1
done
eval "$(xdotool getwindowgeometry --shell "$wid_s" 2>/dev/null || echo WIDTH=0 HEIGHT=0)"
if [ -n "$wid_s" ] && [ "${WIDTH:-0}" = 128 ] && [ "${HEIGHT:-0}" = 96 ] && \
    read_win_px "$wid_s" 128 96 32:48:red; then
    ok "X11 --view 1:1 yerel pencere başlangıç masaüstünü birebir çizer (128x96)"
else
    bad "X11 --view 1:1 pencere" "wid=$wid_s ${WIDTH:-?}x${HEIGHT:-?} err=$(cat "$TMP/t23_small.err")"
fi
xdotool key --window "$wid_s" q 2>/dev/null || true
wait "$GOZ_PID" 2>/dev/null
rc_q1=$?
stop_bg

start_x 1440x900
$DRAW win 0 0 720 900 0000ff sleep 15000 &
BG_PID=$!
sleep 0.25
run_goz "$TMP/t23" --no-cursor --view
wid=""
for _ in $(seq 30); do
    wid=$(xdotool search --class "^goz$" 2>/dev/null | head -1)
    [ -n "$wid" ] && break
    sleep 0.1
done
eval "$(xdotool getwindowgeometry --shell "$wid" 2>/dev/null || echo WIDTH=0 HEIGHT=0)"
px_ok=0
if [ -n "$wid" ] && [ "${WIDTH:-0}" = 720 ] && [ "${HEIGHT:-0}" = 450 ] && \
    read_win_px "$wid" 720 450 180:225:blue 540:225:black; then
    $DRAW fill 720 0 720 900 ffff00
    sleep 0.4
    if read_win_px "$wid" 720 450 180:225:blue 540:225:yellow; then px_ok=1; fi
fi
read -r -a vst1 < "/proc/$GOZ_PID/stat"
vwcs1=$(awk '/^voluntary_ctxt_switches/{v=$2} /^nonvoluntary_ctxt_switches/{n=$2} END{print v+n}' "/proc/$GOZ_PID/status")
sleep 2
read -r -a vst2 < "/proc/$GOZ_PID/stat"
vwcs2=$(awk '/^voluntary_ctxt_switches/{v=$2} /^nonvoluntary_ctxt_switches/{n=$2} END{print v+n}' "/proc/$GOZ_PID/status")
vcpu=$(( (vst2[13] + vst2[14]) - (vst1[13] + vst1[14]) ))
xdotool key --window "$wid" q 2>/dev/null || true
wait "$GOZ_PID" 2>/dev/null
rc_q2=$?
stop_bg
if [ "$px_ok" = 1 ] && [ "$vcpu" = 0 ] && [ "$vwcs2" -le $((vwcs1 + 2)) ] && [ "$rc_q1" = 0 ] && [ "$rc_q2" = 0 ] && [ ! -s "$TMP/t23" ]; then
    ok "X11 --view canlı güncelleme, 0 boşta CPU ($vwcs1 -> $vwcs2 bağlam), temiz q çıkışı"
else
    bad "X11 --view canlı/boşta/çıkış" "px=$px_ok cpu=$vcpu ctx=$vwcs1->$vwcs2 rc=$rc_q1/$rc_q2 err=$(cat "$TMP/t23.err")"
fi

# 24. Tam kullanıcı komutu (-s 1 -i --view --record) + açık -s 8 + -o çıktısı
start_x 128x96
$DRAW win 0 0 128 96 00ffff sleep 15000 &
BG_PID=$!
sleep 0.25
run_goz "$TMP/t24" -s 1 -i --view --record "$TMP/combo24.mp4"
sleep 0.4
stop_goz 0
stop_bg
if [ "$GOZ_RC" = 0 ] && [ ! -s "$TMP/t24" ] && check_mp4_px "$TMP/combo24.mp4" 128 96 first:32:48:cyan last:32:48:cyan; then
    ok "X11 -s 1 -i --view --record sessiz stdout + tam ekran MP4"
else
    bad "X11 -s 1 -i --view --record" "rc=$GOZ_RC err=$(cat "$TMP/t24.err")"
fi

start_x 64x48
run_goz "$TMP/t24b" --no-cursor -s 8 -i --view --record "$TMP/combo24b.mp4" -o "$TMP/pts24.txt"
sleep 0.3
stop_goz 0
npts=$(wc -l < "$TMP/pts24.txt")
if [ "$GOZ_RC" = 0 ] && [ "$npts" = 48 ] && check_mp4_px "$TMP/combo24b.mp4" 64 48 first:16:16:black; then
    ok "X11 -s 8 -i -o DOSYA ile --view --record birlikte çalışır ($npts hücre)"
else
    bad "X11 -s 8 -o ile --view --record" "rc=$GOZ_RC npts=$npts err=$(cat "$TMP/t24b.err")"
fi

# 25. 1920x1200 tam çözünürlük animasyon altında --view --record
start_x 1920x1200
run_goz "$TMP/t25" -s 1 -i --view --record "$TMP/hd25.mp4"
wid25=""
for _ in $(seq 30); do
    wid25=$(xdotool search --class "^goz$" 2>/dev/null | head -1)
    [ -n "$wid25" ] && break
    sleep 0.1
done
eval "$(xdotool getwindowgeometry --shell "$wid25" 2>/dev/null || echo WIDTH=0 HEIGHT=0)"
$DRAW anim 1000
stop_goz 0
if [ "$GOZ_RC" = 0 ] && [ "${WIDTH:-0}" = 960 ] && [ "${HEIGHT:-0}" = 600 ] && \
    ffprobe -v error -select_streams v:0 -show_entries stream=codec_name,pix_fmt,width,height -of csv=p=0 "$TMP/hd25.mp4" | grep -q "^h264,1920,1200,yuv420p" && \
    ffmpeg -v error -i "$TMP/hd25.mp4" -f null - 2>"$TMP/hd25.dec.err"; then
    ok "X11 1920x1200 -s 1 -i --view --record animasyon altında (pencere 960x600, MP4 1920x1200)"
else
    bad "X11 1920x1200 --view --record" "rc=$GOZ_RC ${WIDTH:-?}x${HEIGHT:-?} err=$(cat "$TMP/t25.err") dec=$(cat "$TMP/hd25.dec.err")"
fi

# 26. Wayland --record ilk kareden tam ekran + dinamik değişim
start_wl 128 96
printf "fill 0 0 64 96 ff0000\n" >&3; sleep 0.1
run_goz "$TMP/wrec" -b wayland --no-cursor --record "$TMP/wrec26.mp4"
printf "fill 64 0 64 96 00ff00\n" >&3; sleep 0.4
stop_goz 0
if [ "$GOZ_RC" = 0 ] && [ ! -s "$TMP/wrec" ] && check_mp4_px "$TMP/wrec26.mp4" 128 96 \
    first:32:48:red first:96:48:black last:32:48:red last:96:48:green; then
    ok "Wayland --record ilk kareden tam ekran + dinamik değişimleri kaydeder"
else
    bad "Wayland --record" "rc=$GOZ_RC err=$(cat "$TMP/wrec.err")"
fi

# 27. Wayland --view (xdg-shell) canlı yüzey + close olayı ile temiz çıkış
export WL_MOCK_VIEW_OUT="$TMP/wl_view.txt"
rm -f "$WL_MOCK_VIEW_OUT"
start_wl 128 96
printf "fill 0 0 64 96 0000ff\nfill 64 0 64 96 000000\n" >&3; sleep 0.1
run_goz "$TMP/wview" -b wayland --no-cursor --view
sleep 0.25
v1=$(cat "$WL_MOCK_VIEW_OUT" 2>/dev/null || true)
printf "fill 64 0 64 96 ffff00\n" >&3; sleep 0.3
v2=$(cat "$WL_MOCK_VIEW_OUT" 2>/dev/null || true)
printf "closeview\n" >&3
wait "$GOZ_PID" 2>/dev/null
wvc=$?
unset WL_MOCK_VIEW_OUT
stop_wl
unset WAYLAND_DISPLAY
if [ "$wvc" = 0 ] && [ ! -s "$TMP/wview" ] && [ "$v1" = "128 96 0 0 255 0 0 0" ] && [ "$v2" = "128 96 0 0 255 255 255 0" ]; then
    ok "Wayland --view (xdg-shell) tam ekran çizim + canlı güncelleme + temiz kapanış"
else
    bad "Wayland --view" "rc=$wvc v1='$v1' v2='$v2' err=$(cat "$TMP/wview.err")"
fi

echo
echo "geçen $PASS, kalan $FAIL"
[ "$FAIL" = 0 ]
