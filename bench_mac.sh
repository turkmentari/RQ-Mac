#!/bin/bash
# CPU karşılaştırması: eski sürüm (ESKI_COMMIT) ile bu sürüm, aynı deneme sesiyle (RQ_FAKE_AUDIO).
# Her deneme: 31 bant stereo, 5 sn ısınma + 20 sn ölçüm; işlemci süresi ps ile.
# Kullanım: bash bench_mac.sh <eski_commit>   (derleme dizini: build/, eski: build_old/)
set -u
OLD=${1:?eski commit}
ROOT=$(cd "$(dirname "$0")" && pwd)
cd "$ROOT"
# eski sürümü derle (yakalama dosyası bu sürümden: deneme sesi ikisinde aynı)
rm -rf /tmp/rq_old && git worktree add -f /tmp/rq_old "$OLD" >/dev/null 2>&1 || { git fetch --depth=50 origin; git worktree add -f /tmp/rq_old "$OLD"; }
cp src/mac_sck.m /tmp/rq_old/src/mac_sck.m

mkdir -p /tmp/rq_old/build && cp -R build/SDL2.framework /tmp/rq_old/build/
(cd /tmp/rq_old && sh build_mac.sh >/dev/null 2>&1) || { echo "eski surum derlenemedi"; exit 1; }

SET="$HOME/Library/Application Support/RetroQualizer"
LOG="$HOME/Library/Logs/RQ.log"
secs() { ps -o time= -p "$1" | awk -F: '{ if (NF==3) print $1*3600+$2*60+$3; else print $1*60+$2 }'; }
run() { # ad uygulama tam_ekran ek_ortam
    local name=$1 app=$2 fs=$3 env=${4:-}
    mkdir -p "$SET"
    echo "{\"language\": 0, \"stereo\": true, \"bands\": 31, \"window_w\": 1000, \"window_h\": 560, \"start_fullscreen\": $fs}" > "$SET/settings.json"
    rm -f "$LOG"
    env RQ_FAKE_AUDIO=1 $env "$app" >/dev/null 2>&1 &
    local pid=$!
    sleep 5
    local a=$(secs $pid)
    sleep 20
    local b=$(secs $pid)
    [ "$fs" = true ] && screencapture -x "build/bench_$(echo "$name" | tr -dc "a-z")_.png" 2>/dev/null
    kill $pid; wait $pid 2>/dev/null
    local cpu=$(awk -v a="$a" -v b="$b" 'BEGIN { printf "%.1f", (b - a) / 20 * 100 }')
    local fr=$(grep "ekran:" "$LOG" | tail -1 | sed 's/.*ekran: //')
    printf "%-34s CPU %%%5s   (%s)\n" "$name" "$cpu" "$fr"
}
{
echo "RQ Mac CPU karsilastirmasi ($(sysctl -n machdep.cpu.brand_string), $(sw_vers -productVersion))"
echo "Ekran: $(system_profiler SPDisplaysDataType 2>/dev/null | grep -m1 Resolution | sed 's/^ *//')"
echo "31 bant stereo, ayni deneme sesi, 20 sn olcum. CPU %100 = bir cekirdek."
echo
for fs in false true; do
    m=$([ $fs = true ] && echo "tam ekran" || echo "pencere 1000x560")
    run "eski ($m)" /tmp/rq_old/build/RQ.app/Contents/MacOS/RQ $fs
    run "yeni ($m)" build/RQ.app/Contents/MacOS/RQ $fs
done
} | tee build/bench.txt
git worktree remove --force /tmp/rq_old >/dev/null 2>&1 || true
