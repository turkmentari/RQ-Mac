#!/bin/sh
# RQ (RetroQualizer) - macOS derlemesi: RQ.app ve RQ.dmg üretir (Intel + Apple Silicon tek dosyada)
# Gerekenler: Xcode Command Line Tools  ->  xcode-select --install
# Kullanım:   sh build_mac.sh
set -e
cd "$(dirname "$0")"
SDL_VER=2.32.10
OUT=build
APP=$OUT/RQ.app
mkdir -p $OUT

# SDL2 (pencere, çizim, klavye/fare): resmi sürümün hazır framework'ü
if [ ! -d $OUT/SDL2.framework ]; then
    echo "SDL2 $SDL_VER indiriliyor..."
    curl -fsSL -o $OUT/SDL2.dmg "https://github.com/libsdl-org/SDL/releases/download/release-$SDL_VER/SDL2-$SDL_VER.dmg"
    MNT=$(mktemp -d)
    hdiutil attach -nobrowse -readonly -mountpoint "$MNT" $OUT/SDL2.dmg >/dev/null
    cp -R "$MNT/SDL2.framework" $OUT/
    hdiutil detach "$MNT" >/dev/null
    rm -f $OUT/SDL2.dmg
fi

echo "Derleniyor..."
rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources/fonts" "$APP/Contents/Frameworks"
clang -O2 -arch x86_64 -arch arm64 -mmacosx-version-min=13.0 -fobjc-arc \
    -Wno-unused-function -Wno-deprecated-declarations \
    -I$OUT/SDL2.framework/Headers -F$OUT \
    -o "$APP/Contents/MacOS/RQ" src/main.c src/mac_sck.m \
    -framework SDL2 -framework ScreenCaptureKit -framework CoreMedia -framework CoreGraphics \
    -framework CoreAudio -framework AudioToolbox -framework Foundation \
    -Wl,-rpath,@executable_path/../Frameworks
cp mac/Info.plist "$APP/Contents/"
cp mac/RQ.icns "$APP/Contents/Resources/"
cp fonts/DejaVuSansMono.ttf fonts/DejaVuSansMono-Bold.ttf "$APP/Contents/Resources/fonts/"
cp -R $OUT/SDL2.framework "$APP/Contents/Frameworks/"

# Apple geliştirici kimliği olmadan "ad-hoc" imza (Apple Silicon'da çalışması için gerekli)
# Sabit kimlik: yeni derlemelerde macOS ekran kaydı iznini aynı uygulamaya ait saysın
codesign --force --sign - "$APP/Contents/Frameworks/SDL2.framework"
codesign --force --sign - --identifier com.retroqualizer.rq \
    --requirements '=designated => identifier "com.retroqualizer.rq"' "$APP"
codesign -dr - "$APP" 2>&1 | tail -1

echo "DMG hazırlanıyor..."
rm -rf $OUT/dmg $OUT/RQ.dmg
mkdir -p $OUT/dmg
cp -R "$APP" $OUT/dmg/
ln -s /Applications $OUT/dmg/Applications
hdiutil create -volname RQ -srcfolder $OUT/dmg -format UDZO -ov $OUT/RQ.dmg >/dev/null
rm -rf $OUT/dmg
echo "Tamam: $APP ve $OUT/RQ.dmg"
