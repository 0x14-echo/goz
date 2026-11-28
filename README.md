# göz

**0x14 ekosistemi için yaratılmış, olay tabanlı, düşük gecikmeli ve biyolojik retina mantığıyla çalışan ekran görme motoru.**

`göz`, masaüstünü saniyede onlarca kez baştan sona kopyalayarak işlemci yoran klasik ekran yakalama araçları gibi çalışmaz. Açıldığında ekranı bir kez kendi piksel ızgarasına (`grid.rgb`) alır; sonrasında ekran sabit durduğu sürece işletim sisteminin olay döngüsünde **%0 CPU** ile uyur. Ekranda yalnızca bir bölge değiştiğinde işletim sisteminin bildirdiği hasarlı dikdörtgenleri okur ve kendi iç hafızasını anlık günceller.

- **Sessiz / gömülü mod (`./goz`):** Yalnızca değişen piksel veya ızgara hücrelerini standart çıktıya ya da sokete yazar (`[X, Y, R, G, B]`). Bellek ayak izi ~11,7 MiB düzeyindedir.
- **Canlı izleme (`--view`):** Harici hiçbir araca ihtiyaç duymadan kendi yerel penceresini (X11, Wayland veya Win32) açar ve iç hafızasında gördüğü tam masaüstünü anlık gösterir.
- **Doğrudan video kaydı (`--record DOSYA.mp4`):** Harici süreç veya boru hattı (`|`) açmadan, gördüğü kareleri doğrudan süreç içinden H.264 MP4 olarak diske yazar.

## Mimari

- **`src/goz_core.h`, `src/goz_core.c`**: Platformdan bağımsız C11 çekirdeği. FNV-1a içerik özeti + son bildirilen ortalama RGB (`cell > 1` iken hücre başına 7 bayt, `cell = 1` piksel modunda 3 bayt), dikdörtgen hizalama/birleştirme, imleç harmanlama, 64 KiB çıktı tamponu ve komut satırı ayrıştırıcısı. `zig cc` ile doğrudan derlenebilir.
- **`src/goz_fb.h`, `src/goz_fb.c`**: Gözün gördüğü tam ekran piksel ızgarasını (`0xffRRGGBB`) tutan dahili kare tamponu.
- **`src/goz_x11.c`, `src/goz_view_x11.h`, `src/goz_view_x11.c`**: Linux X11 arka ucu ve yerel `xcb` + `MIT-SHM` canlı penceresi. `DAMAGE` + `XFixes` + `XInput2` olaylarını `ppoll()` üzerinde bekler; canlı pencerede kendi kapladığı alanı `XFixesSubtractRegion` ile hasardan düşerek sonsuz ayna döngüsünü önler.
- **`src/goz_wayland.c`, `src/goz_view_wl.h`, `src/goz_view_wl.c`**: Linux Wayland arka ucu (`wlr-screencopy-unstable-v1` v2/v3 + `wl_shm`) ve yerel `xdg-shell` canlı penceresi. İlk kareden sonra `copy_with_damage()` kullanarak bileştirici yeni hasar üretene dek `ppoll()` içinde %0 CPU ile uyur; `Y_INVERT` bayrağını destekler.
- **`src/goz_record.h`, `src/goz_record.c`**: Linux üzerinde `libavformat` / `libavcodec` / `libswscale` / `libavutil` kütüphanelerini yalnızca `--record` istendiğinde `dlopen()` ile yükleyen süreç içi H.264 MP4 kaydedici.
- **`src/goz_win.c`, `src/goz_view_win.h`, `src/goz_view_win.c`, `src/goz_record_win.h`, `src/goz_record_win.c`**: Windows DXGI Masaüstü Çoğaltma (`AcquireNextFrame`), `WDA_EXCLUDEFROMCAPTURE` korumalı yerel Win32 canlı penceresi ve Media Foundation (`IMFSinkWriter`) tabanlı doğrudan H.264 MP4 kaydedici.
- **`src/goz_posix.h`, `src/goz_posix.c`**: Paylaşılan POSIX çıktı katmanı (`stdout`, `unix:/yol`, `tcp:host:port`), sinyal güvenli çoklu dosya tanımlayıcılı `ppoll` ve Linux arka uç seçicisi (`auto` | `x11` | `wayland`).

## Derleme

```sh
make            # ./goz (Linux: X11 + Wayland wlr-screencopy + xdg-shell)
make asan       # ./goz-asan (ASan + LSan + UBSan bellek/tanımsız davranış denetçili derleme)
make zig        # ./goz-zig (zig cc taşınabilirlik derlemesi)
make win        # ./goz.exe (Windows 64-bit çapraz derleme)
make test       # X11 (Xvfb) + sahte Wayland bileştiricisi + bellek + ASan/UBSan + GUI/MP4 testleri
```

## Kullanım

```text
goz [seçenekler]
  -s, --cell N        ızgara hücre kenarı 1..256 piksel, 1 = her piksel (varsayılan 8; görsel modda 1)
  -t, --threshold N   kanal başına <= N renk değişimini yoksay (varsayılan 0)
  -f, --fps N         saniyedeki azami kare, 0 = sınırsız (varsayılan 30)
  -d, --monitor N     monitör / çıkış indeksi (Wayland/Windows, varsayılan 0)
  -b, --backend AD    auto | x11 | wayland (Linux, varsayılan auto)
  -o, --output HEDEF  - (stdout, varsayılan) | unix:/yol | tcp:host:port
  -i, --initial       başlangıçta tüm ekranı bir kez bas
  -m, --max-mem MB    ızgara durumu bellek bütçesi; aşılırsa hücre büyür (varsayılan 12; görsel modda 64)
      --view          gözün gördüğü ekranı yerel pencerede canlı göster
      --record DOSYA  gözün gördüğü kareleri doğrudan MP4 olarak diske yaz
      --no-cursor     fare imlecini görüntüye ekleme
  -v, --verbose       stderr üzerinde istatistikler
  -h, --help          bu yardım metnini göster
```

### Pencere Kısayolları (`--view`)

- **`1`**: Pencere boyutunu `1:1` tam çözünürlük ile `%50` ölçek arasında değiştirir (`1280×800` üzerindeki ekranlarda).
- **`q`** veya **`Esc`**: İzleyiciyi ve varsa MP4 kaydını temiz şekilde sonlandırır.

### Örnekler

```sh
# 8x8 hücrelerle yalnızca değişen blokları izle (sessiz gömülü mod)
./goz

# Piksel düzeyinde izleme ve başlangıç ekranını da bas
./goz -s 1 -i

# Canlı pencere ve doğrudan MP4 kaydı (tek çalıştırılabilir dosya, harici betik/boru yok)
./goz -s 1 -i --view --record goz_goruntusu.mp4

# 16x16 bloklarla düşük çözünürlüklü algıyı pencerede canlı gör
./goz -s 16 --view

# UNIX alan soketine akıt
./goz -o unix:/tmp/goz.sock

# Küçük gürültüleri bastır, saniyede en fazla 15 kare işle
./goz -s 4 -t 6 -f 15
```

## Lisans

Bu yazılım **uac lisansı (0x14 Ekosistemi)** ile lisanslanmıştır. Ayrıntılar için [LICENSE](LICENSE) dosyasına bakın.

> *0x14 ekosistemi için yaratılmış bir programdır. 0x14 ekosisteminin gözü olması için itinayla tasarlanmıştır.*
