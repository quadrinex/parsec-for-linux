#!/usr/bin/env bash
# plh-clipd : Linux half of the clipboard gateway (Klipper D-Bus / Wayland <-> $XDG_RUNTIME_DIR/plh-bridge/clip, 0700).
# Files are deleted as soon as they are consumed. Usage: plh-clipd.sh [seconds]. Text only.
set -u
umask 077

D="${PLH_CLIP_DIR:-${XDG_RUNTIME_DIR:?XDG_RUNTIME_DIR unset}/plh-bridge/clip}"
D="${D%/}"
if [ -z "$D" ] || [ -L "$D" ]; then
    echo "plh-clipd: unsafe clip directory '$D'" >&2
    exit 1
fi
if [ -z "${PLH_CLIP_DIR:-}" ]; then
    if [ -L "$XDG_RUNTIME_DIR/plh-bridge" ]; then
        echo "plh-clipd: unsafe runtime directory '$XDG_RUNTIME_DIR/plh-bridge'" >&2
        exit 1
    fi
    mkdir -p "$XDG_RUNTIME_DIR/plh-bridge"
    chmod 700 "$XDG_RUNTIME_DIR/plh-bridge"
fi
mkdir -p "$D"
if [ ! -d "$D" ] || [ -L "$D" ]; then
    echo "plh-clipd: '$D' is not a real directory" >&2
    exit 1
fi
chmod 700 "$D"

exec 9>"${D}.lock"
flock -n 9 || { echo "plh-clipd: already running for $D" >&2; exit 1; }
trap 'rm -f "$D/linux.txt" "$D/linux.tmp" "$D/linux.reading" "$D/windows.txt" "$D/windows.reading"' EXIT

end=0
if [ -n "${1:-}" ]; then
    if [[ ! "$1" =~ ^[0-9]+$ ]]; then
        echo "plh-clipd: invalid seconds '$1'" >&2
        exit 2
    fi
    end=$(( $(date +%s) + $1 ))
fi

K="qdbus6 org.kde.klipper /klipper"

get_clip() {
    local out rc
    out=$($K getClipboardContents 2>/dev/null && printf x)
    rc=$?
    [ $rc -eq 0 ] || return 1
    out=${out%x}
    out=${out%$'\n'}
    REPLY=$out
    return 0
}

set_clip() {
    if [ -n "${WAYLAND_DISPLAY:-}" ] && [ -n "${XDG_RUNTIME_DIR:-}" ] && \
       [ -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ] && command -v wl-copy >/dev/null 2>&1; then
        if [ -z "$1" ]; then
            wl-copy --clear >/dev/null 2>&1 9>&- && return 0
        else
            printf '%s' "$1" | wl-copy >/dev/null 2>&1 9>&- && return 0
        fi
    fi
    $K setClipboardContents "$1" >/dev/null 2>&1 9>&- || true
}

last=""
if get_clip; then
    last=$REPLY
fi

while [ "$end" = 0 ] || [ "$(date +%s)" -lt "$end" ]; do
    if get_clip; then
        cur=$REPLY
        if [ "$cur" != "$last" ]; then
            # Images: Klipper returns a placeholder ("▨ WxH"); only forward if the clipboard really holds text.
            if types=$(wl-paste -l 2>/dev/null); then
                if ! printf '%s\n' "$types" | grep -qiE '^text/plain([[:space:]]*;.*)?$|^(UTF8_STRING|STRING|TEXT)$'; then
                    last=$cur
                fi
            fi
        fi
        if [ "$cur" != "$last" ]; then
            last=$cur
            printf '%s' "$cur" > "$D/linux.tmp" && mv -f "$D/linux.tmp" "$D/linux.txt"
        fi
    fi
    if [ -f "$D/windows.txt" ] && mv -f "$D/windows.txt" "$D/windows.reading" 2>/dev/null; then
        w=$(cat "$D/windows.reading" && printf x)
        rc=$?
        rm -f "$D/windows.reading"
        if [ $rc -eq 0 ]; then
            w=${w%x}
            if [ "$w" != "$last" ]; then
                last=$w
                set_clip "$w"
            fi
        fi
    fi
    sleep 0.3
done
