#!/usr/bin/env bash
# Proof E5 (UTF-8 text, both directions) via plh-clipd.sh + plh-clipsync.exe. Saves/restores the KDE clipboard.
set -euo pipefail
R=$(cd "$(dirname "$0")/../.." && pwd)
. "$R/runtime/env.sh"
T=$(mktemp -d /tmp/plh-eclaireur.XXXXXX)
chmod 700 "$T"
CLIP_DIR="$T/clip"
K="qdbus6 org.kde.klipper /klipper"
saved=$($K getClipboardContents)
p1=""; p2=""; p3=""
cleanup() {
    kill ${p1:-} ${p2:-} ${p3:-} 2>/dev/null || true
    wait ${p1:-} ${p2:-} ${p3:-} 2>/dev/null || true
    $K setClipboardContents "$saved" >/dev/null 2>&1 || true
    rm -rf "$T"
}
trap cleanup EXIT
x86_64-w64-mingw32-gcc -std=c11 -O2 -Wall -Wextra -o "$T/plh-clipsync.exe" "$R/src/clipboard/plh-clipsync.c" -luser32
x86_64-w64-mingw32-gcc -municode -o "$T/probe.exe" "$R/tests/pe/clipboard_probe.c" -luser32
PLH_CLIP_DIR="$CLIP_DIR" "$R/src/clipboard/plh-clipd.sh" 25 & p2=$!
sleep 0.5
WINEDEBUG=-all "$WINE" "$T/plh-clipsync.exe" "$CLIP_DIR" --seconds 25 >/dev/null 2>&1 & p1=$!
sleep 4; fail=0
t1="plh-l2w-$RANDOM-é€"; $K setClipboardContents "$t1"; sleep 2
g=$(WINEDEBUG=-all "$WINE" "$T/probe.exe" get 2>/dev/null | sed -n 's/^text=//p' | tr -d '\r')
echo "L->W set=$t1 got=$g"; [ "$g" = "$t1" ] || fail=1
t2="plh-w2l-$RANDOM-ü"
WINEDEBUG=-all "$WINE" "$T/probe.exe" set "$t2" 6000 >/dev/null 2>&1 & p3=$!; sleep 3
g2=$($K getClipboardContents)
echo "W->L set=$t2 got=$g2"; [ "$g2" = "$t2" ] || fail=1
wait ${p3:-} ${p1:-} ${p2:-} 2>/dev/null || true
ls -A "$CLIP_DIR" 2>/dev/null | wc -l | sed "s/^/remaining files: /"
stat -c "dir %a" "$CLIP_DIR"
[ $fail = 0 ] && echo "PASS E5" || { echo "FAIL E5"; exit 1; }
