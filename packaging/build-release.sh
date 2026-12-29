#!/usr/bin/env bash
# Builds a clean, reproducible cross-distro release archive for Linux x86_64.
# Uses `git archive HEAD` for source files (guaranteeing zero personal data, logs,
# prefixes, or untracked files) and embeds the distro-independent prebuilt Windows PE
# shims/helpers so target distros without mingw-w64 can install via `make native`.
#
# Usage: ./packaging/build-release.sh <version-tag>   (e.g. v0.2.0)
set -euo pipefail

VER="${1:-}"
if [ -z "$VER" ]; then
  echo "Usage: $0 <version-tag>   (e.g. v0.2.0)" >&2
  exit 2
fi

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DIST="$ROOT/dist"
STAGE="$(mktemp -d /tmp/plh-release.XXXXXX)"
trap 'rm -rf "$STAGE"' EXIT

PKG_DIR="parsec-for-linux-${VER}"
TARBALL="$DIST/${PKG_DIR}-linux-x86_64.tar.gz"

echo ">> building all targets (including PE shims/helpers)"
make -C "$ROOT"

PE_FILES=(
  build/dxgi/dxgi.dll
  build/encode/amf/amfrt64.dll
  build/input/pe/plh-input-hook.exe
  build/input/pe/plh-pad-relay.exe
  build/input/pe/plh-vigem.sys
  build/clipboard/plh-clipsync.exe
  build/runtime/winctl.exe
)

for f in "${PE_FILES[@]}"; do
  if [ ! -f "$ROOT/$f" ]; then
    echo "!! missing required PE artifact: $f" >&2
    exit 1
  fi
done

echo ">> exporting clean tracked repository tree from HEAD"
mkdir -p "$STAGE/$PKG_DIR"
git -C "$ROOT" archive --format=tar HEAD | tar -xf - -C "$STAGE/$PKG_DIR"

echo ">> embedding distro-independent prebuilt PE binaries"
for f in "${PE_FILES[@]}"; do
  install -Dm755 "$ROOT/$f" "$STAGE/$PKG_DIR/$f"
done
printf '%s\n' "$VER" > "$STAGE/$PKG_DIR/VERSION"

mkdir -p "$DIST"
rm -f "$TARBALL" "$DIST/install-release.sh" "$DIST/SHA256SUMS.txt"

echo ">> packing $TARBALL"
tar -C "$STAGE" -czf "$TARBALL" "$PKG_DIR"
install -m 755 "$ROOT/packaging/install-release.sh" "$DIST/install-release.sh"

(
  cd "$DIST"
  sha256sum "$(basename "$TARBALL")" install-release.sh > SHA256SUMS.txt
)

echo ">> release artifacts ready in $DIST:"
ls -lh "$DIST"
cat "$DIST/SHA256SUMS.txt"
