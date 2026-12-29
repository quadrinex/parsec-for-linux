#!/usr/bin/env bash
# Universal one-line installer for parsec-for-linux on any x86_64 Linux distro.
# Downloads the latest (or PLH_VERSION=vX.Y.Z) release archive from GitHub,
# verifies SHA256SUMS.txt, extracts to ~/.local/share/parsec-for-linux/app,
# and invokes ./install.sh (building native plh-bridge against host libraries).
#
# Usage:
#   curl -fsSL https://github.com/quadrinex/parsec-for-linux/releases/latest/download/install-release.sh | bash
#   curl -fsSL ... | bash -s -- --no-enable
set -euo pipefail

REPO="${PLH_GITHUB_REPO:-quadrinex/parsec-for-linux}"
INSTALL_DIR="${PLH_INSTALL_DIR:-${XDG_DATA_HOME:-$HOME/.local/share}/parsec-for-linux/app}"
DATA_DIR="${PLH_DATA_DIR:-${XDG_DATA_HOME:-$HOME/.local/share}/parsec-for-linux}"

for cmd in curl tar sha256sum; do
  if ! command -v "$cmd" >/dev/null 2>&1; then
    echo "!! required command not found: $cmd" >&2
    exit 1
  fi
done

if [ "$(uname -m)" != "x86_64" ]; then
  echo "!! parsec-for-linux requires x86_64 Linux (detected: $(uname -m))" >&2
  exit 1
fi

TAG="${PLH_VERSION:-}"
if [ -z "$TAG" ]; then
  echo ">> resolving latest release of $REPO"
  TAG="$(curl -fsSL "https://api.github.com/repos/$REPO/releases/latest" \
    | sed -n 's/^[[:space:]]*"tag_name"[[:space:]]*:[[:space:]]*"\([^"]*\)".*/\1/p' | head -n1)"
  if [ -z "$TAG" ]; then
    echo "!! could not determine latest release tag from GitHub API" >&2
    exit 1
  fi
fi

ARCHIVE="parsec-for-linux-${TAG}-linux-x86_64.tar.gz"
BASE_URL="https://github.com/$REPO/releases/download/$TAG"
TMP="$(mktemp -d /tmp/plh-webinstall.XXXXXX)"
trap 'rm -rf "$TMP"' EXIT

echo ">> downloading $ARCHIVE ($TAG)"
curl -fsSL -o "$TMP/$ARCHIVE" "$BASE_URL/$ARCHIVE"
curl -fsSL -o "$TMP/SHA256SUMS.txt" "$BASE_URL/SHA256SUMS.txt"

echo ">> verifying SHA-256 checksum"
(
  cd "$TMP"
  grep -F "  $ARCHIVE" SHA256SUMS.txt | sha256sum -c -
)

echo ">> extracting to $INSTALL_DIR"
mkdir -p "$(dirname "$INSTALL_DIR")" "$DATA_DIR"
tar -xzf "$TMP/$ARCHIVE" -C "$TMP"
rm -rf "${INSTALL_DIR}.new"
mv "$TMP/parsec-for-linux-${TAG}" "${INSTALL_DIR}.new"
rm -rf "$INSTALL_DIR"
mv "${INSTALL_DIR}.new" "$INSTALL_DIR"

export PLH_DATA_DIR="$DATA_DIR"
echo ">> running $INSTALL_DIR/install.sh $*"
exec "$INSTALL_DIR/install.sh" "$@"
