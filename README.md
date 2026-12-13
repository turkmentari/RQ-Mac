# RQ (RetroQualizer) — Mac

Windows RQ'nun macOS sürümü. Aynı `main.c` (analizör, renkler / Görünüm ekranı ve presetler,
J/K yazı boyutları, ölçüm modu, stereo, yardım, 4 dil), Pi sürümündeki SDL2 kabuğu üzerinde çalışır.

- **Sistem**: macOS 13 Ventura ve üstü, Intel ve Apple Silicon (tek dosya, universal).
- **Ses**: sistemin tüm sesi (Spotify, YouTube, Müzik...) ScreenCaptureKit ile okunur. Sürücü kurmak gerekmez.
  macOS bunun için **Ekran Kaydı** izni ister. Görüntü kaydedilmez, ses dosyaya yazılmaz.
- **Ekolayzer yok**: Windows'taki EQ, Windows'un ses eklentisi (APO) ile çalışır; Mac'te karşılığı yok.
  E tuşu "YALNIZ ANALIZ MODU: EQ YOK" der.
- **Ayarlar**: `~/Library/Application Support/RetroQualizer/settings.json` (çıkışta ve değişince 5 sn'de bir kaydedilir).

## Kurulum
1. `RQ.dmg`'yi açın, **RQ**'yu **Applications** (Uygulamalar) klasörüne sürükleyin.
2. İlk açılış: Uygulamalar'da RQ'ya **sağ tık > Aç**, çıkan pencerede yine **Aç**.
   (Uygulama Apple'ın ücretli geliştirici imzasını taşımadığı için çift tık ilk seferde engellenir.
   "Aç" düğmesi çıkmazsa: Sistem Ayarları > Gizlilik ve Güvenlik > aşağıda "RQ engellendi" > **Yine de Aç**.)
3. macOS "RQ ekran kaydı yapmak istiyor" der: **Sistem Ayarlarını Aç** > Ekran Kaydı listesinde **RQ**'yu açın >
   "Çık ve Yeniden Aç". İzin verilene kadar analizörde "EKRAN KAYDI IZNI GEREKLI" yazar.

## Mac'e özgü tuşlar
- Tam ekran: **F11**, **Cmd+F** ya da çift tık. Esc: tam ekrandan çık.
- Cmd = Ctrl: **Cmd+S** kaydet, **Cmd+Z** geri al, **Cmd+yön** pencere boyutu, **Cmd+Q** çıkış.
- Menü: **sağ tık** (ya da Ctrl+tık, iki parmakla tık): Görünüm / Yardım / Dil / Çıkış.
- W: başlık çubuğunu gizle; gizliyken analizörden sürükleyerek taşınır, kenarlardan boyutlandırılır.
- Diğer tüm tuşlar Windows'takiyle aynı (H: yardım).

## Derleme
**Bulutta (Mac gerekmez):** bu klasör bir GitHub deposuna konur; her push'ta (ya da Actions > "Mac derleme" > Run workflow)
GitHub'ın macOS makinesi `RQ.dmg` üretir, çalışmanın **Artifacts** bölümünden indirilir.

**Mac'te:** Terminal'de bir kez `xcode-select --install` (Apple'ın komut satırı araçları, Apple kimliği gerekmez), sonra
bu klasörde `sh build_mac.sh`. Sonuç: `build/RQ.app` ve `build/RQ.dmg`.

## Dosyalar
- `src/main.c`, `src/linux_*.inc`, `src/plat_linux.h`: RetroAnalyzerC ile ortak kod (Mac farkları `RQ_MAC` altında).
  2026-12-13'te RetroAnalyzerC/src'den alındı; Windows/Pi değişiklikleri buraya da kopyalanmalı.
- `src/mac_main.inc`, `src/mac_win.inc`: Mac penceresi, menü, tam ekran.
- `src/mac_sck.m`: ScreenCaptureKit ile sistem sesi, ekran kaydı izni, sistem dili.
- `test/mac_stub.c`: Linux'ta Mac kabuğunu denemek için sahte ses kaynağı
  (`gcc -DRQ_MAC src/main.c test/mac_stub.c $(sdl2-config --cflags --libs) -lm -lpthread`).
- `fonts/`: DejaVu Sans Mono (serbest lisans, LICENSE-DejaVu.txt).
