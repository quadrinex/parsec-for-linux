#!/usr/bin/env bash
# Creates / updates the dedicated Wine prefix runtime/prefix (idempotent).
#  - isolated wine-staging (Kron4ek binaries) in runtime/downloads/ (never /usr/bin/wine)
#  - DXVK installed in the prefix only (prefix DllOverrides)
#  - Windows 10, no winemenubuilder
#  - Parsec installed in per-user mode if not yet present
# Usage: runtime/setup-prefix.sh [--no-dxvk]
set -euo pipefail
. "$(dirname "$0")/env.sh"

WITH_DXVK=1
for a in "$@"; do
    case "$a" in
        --no-dxvk) WITH_DXVK=0 ;;
        *) echo "usage: $0 [--no-dxvk]" >&2; exit 2 ;;
    esac
done

mkdir -p "$PLH_DL"

fetch() { # url sha256 dest
    local url=$1 sum=$2 dest=$3
    if [ -f "$dest" ] && echo "$sum  $dest" | sha256sum -c --status; then return 0; fi
    echo ">> downloading $url"
    curl -fsSL -o "$dest.part" "$url"
    echo "$sum  $dest.part" | sha256sum -c --status || { echo "!! invalid SHA256 sum for $url" >&2; rm -f "$dest.part"; exit 1; }
    mv "$dest.part" "$dest"
}

extract_atomic() { # archive dest check_rel tar_flags
    local archive=$1 dest=$2 check_rel=$3 flags=$4 tmp top
    [ -e "$dest/$check_rel" ] && return 0
    tmp="$(mktemp -d "$PLH_DL/.extract.XXXXXX")"
    if ! tar -C "$tmp" "$flags" "$archive"; then
        rm -rf "$tmp"
        exit 1
    fi
    top="$tmp/$(basename "$dest")"
    if [ ! -d "$top" ]; then
        echo "!! unexpected archive layout in $archive (expected $(basename "$dest"))" >&2
        rm -rf "$tmp"
        exit 1
    fi
    rm -rf "$dest"
    mv "$top" "$dest"
    rm -rf "$tmp"
}

fetch "$WINE_STAGING_URL" "$WINE_STAGING_SHA256" "$PLH_DL/$WINE_STAGING_NAME.tar.xz"
extract_atomic "$PLH_DL/$WINE_STAGING_NAME.tar.xz" "$PLH_WINE_DIR" "bin/wine" "-xf"
fetch "$DXVK_URL" "$DXVK_SHA256" "$PLH_DL/dxvk-$DXVK_VER.tar.gz"
extract_atomic "$PLH_DL/dxvk-$DXVK_VER.tar.gz" "$PLH_DXVK_DIR" "x64" "-xzf"
if [ ! -f "$PLH_DL/parsec-windows.exe" ]; then
    echo ">> downloading $PARSEC_URL"
    curl -fsSL -o "$PLH_DL/parsec-windows.exe.part" "$PARSEC_URL"
    mv "$PLH_DL/parsec-windows.exe.part" "$PLH_DL/parsec-windows.exe"
fi

# wine-plh: wine-staging + project fixes (ntdll, wtsapi32, winhttp, user32), rebuilt only when patches change.
# Falls back to stock Kron4ek wine-staging if mingw-w64 or build tools are absent on the host distro.
if [ "${PLH_WINE_FLAVOR:-plh}" = plh ]; then
    if command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 && command -v i686-w64-mingw32-gcc >/dev/null 2>&1; then
        "$PLH_RUNTIME/build-wine-plh.sh" || {
            echo "!! warning: build-wine-plh.sh failed; falling back to stock wine-staging" >&2
            export PLH_WINE_FLAVOR=staging
        }
    else
        echo ">> mingw-w64 (64+32-bit) not installed; using stock wine-staging (install mingw-w64 for wine-plh patches)" >&2
        export PLH_WINE_FLAVOR=staging
    fi
fi
. "$PLH_RUNTIME/env.sh"
echo ">> wine: $WINE $("$WINE" --version)  prefix: $WINEPREFIX"
case "$("$WINE" --version)" in *Staging*) ;; *) echo "!! this is not wine-staging" >&2; exit 1;; esac

# Create / update the prefix
"$WINE" wineboot -u >/dev/null 2>&1
"$WINESERVER" -w

reg_add() { "$WINE" reg add "$@" /f >/dev/null; }

# Windows 10
reg_add 'HKCU\Software\Wine' /v Version /t REG_SZ /d win10
# No file associations / menus in the host session
reg_add 'HKCU\Software\Wine\DllOverrides' /v winemenubuilder.exe /t REG_SZ /d ''

if [ "$WITH_DXVK" = 1 ]; then
    sys32="$WINEPREFIX/drive_c/windows/system32"
    syswow="$WINEPREFIX/drive_c/windows/syswow64"
    for d in d3d8 d3d9 d3d10core d3d11 dxgi; do
        install -m 644 "$PLH_DXVK_DIR/x64/$d.dll" "$sys32/$d.dll"
        install -m 644 "$PLH_DXVK_DIR/x32/$d.dll" "$syswow/$d.dll"
        reg_add 'HKCU\Software\Wine\DllOverrides' /v "$d" /t REG_SZ /d native
    done
    echo ">> DXVK $DXVK_VER installed in the prefix"
else
    for d in d3d8 d3d9 d3d10core d3d11 dxgi; do
        "$WINE" reg delete 'HKCU\Software\Wine\DllOverrides' /v "$d" /f >/dev/null 2>&1 || true
    done
    echo ">> DXVK overrides removed (Wine builtin DLLs)"
fi

PARSECD="$WINEPREFIX/drive_c/Program Files/Parsec/parsecd.exe"
if [ ! -f "$PARSECD" ]; then
    echo ">> installing Parsec into the prefix"
    "$WINE" "$PLH_DL/parsec-windows.exe" /silent /norun >/dev/null 2>&1
    "$WINESERVER" -w
    if [ ! -f "$PARSECD" ]; then
        echo "!! Parsec installer finished without creating $PARSECD" >&2
        exit 1
    fi
fi

"$WINESERVER" -w
echo ">> prefix ready"
