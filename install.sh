#!/usr/bin/env bash
# Universal multi-distro installer for parsec-for-linux.
# Installs dependencies, configures /dev/uinput udev access, builds native/PE binaries,
# sets up the isolated Wine + DXVK + Parsec prefix, installs our DXGI/AMF shims, and
# registers the desktop launcher. Each system change is undone by uninstall.sh. Idempotent.
#
# Usage: ./install.sh [--dry-run] [--system-only] [--no-sudo] [--prebuilt-pe] [--enable|--no-enable]
set -euo pipefail

DRY=0
SYSTEM_ONLY=0
NO_SUDO=0
PREBUILT_PE=0
DO_ENABLE=1
for a in "$@"; do
  case "$a" in
    --dry-run) DRY=1 ;;
    --system-only) SYSTEM_ONLY=1 ;;
    --no-sudo) NO_SUDO=1 ;;
    --prebuilt-pe) PREBUILT_PE=1 ;;
    --enable) DO_ENABLE=1 ;;
    --no-enable) DO_ENABLE=0 ;;
    -h|--help)
      echo "Usage: $0 [--dry-run] [--system-only] [--no-sudo] [--prebuilt-pe] [--enable|--no-enable]"
      exit 0
      ;;
    *) echo "unknown option: $a" >&2; exit 2 ;;
  esac
done

HERE="$(cd "$(dirname "$0")" && pwd)"
run() { echo "+ $*"; [ "$DRY" = 1 ] || "$@"; }

have_prebuilt_pe() {
  local f
  for f in \
    build/dxgi/dxgi.dll \
    build/encode/amf/amfrt64.dll \
    build/input/pe/plh-input-hook.exe \
    build/input/pe/plh-pad-relay.exe \
    build/input/pe/plh-vigem.sys \
    build/clipboard/plh-clipsync.exe \
    build/runtime/winctl.exe; do
    [ -f "$HERE/$f" ] || return 1
  done
  return 0
}

install_opt_pacman() {
  local p
  for p in "$@"; do
    run sudo pacman -S --needed --noconfirm "$p" || echo "warning: optional package '$p' not installed" >&2
  done
}

install_opt_apt() {
  local p
  for p in "$@"; do
    run sudo apt-get install -y "$p" || echo "warning: optional package '$p' not installed" >&2
  done
}

install_opt_dnf() {
  local p
  for p in "$@"; do
    run sudo dnf install -y "$p" || echo "warning: optional package '$p' not installed" >&2
  done
}

install_opt_zypper() {
  local p
  for p in "$@"; do
    run sudo zypper --non-interactive install --no-recommends "$p" || echo "warning: optional package '$p' not installed" >&2
  done
}

if [ "$NO_SUDO" = 0 ]; then
  if command -v pacman >/dev/null 2>&1; then
    echo ">> detected package manager: pacman (Arch / Manjaro / EndeavourOS / CachyOS)"
    run sudo pacman -S --needed --noconfirm \
      gcc make pkgconf libva libdrm pipewire wayland wayland-protocols systemd-libs \
      curl python xorg-xrandr wl-clipboard libnotify libpulse desktop-file-utils \
      patch flex bison
    install_opt_pacman mingw-w64-gcc libei libxcb x264 pyside6 qt6-tools
  elif command -v apt-get >/dev/null 2>&1; then
    echo ">> detected package manager: apt (Debian / Ubuntu / Mint / Pop!_OS)"
    run sudo apt-get update
    run sudo apt-get install -y \
      build-essential pkg-config libva-dev libdrm-dev libpipewire-0.3-dev \
      libsystemd-dev libwayland-dev wayland-protocols libwayland-bin \
      curl python3 xz-utils x11-xserver-utils wl-clipboard libnotify-bin \
      pulseaudio-utils desktop-file-utils patch flex bison
    install_opt_apt \
      libgbm-dev gcc-mingw-w64-x86-64 g++-mingw-w64-x86-64 gcc-mingw-w64-i686 \
      libei-dev libxcb1-dev libxcb-shm0-dev libxcb-randr0-dev libxcb-xfixes0-dev \
      libx264-dev python3-pyside6.qtwidgets python3-pyside6.qtnetwork
  elif command -v dnf >/dev/null 2>&1; then
    echo ">> detected package manager: dnf (Fedora / Nobara / RHEL)"
    run sudo dnf install -y \
      gcc make pkgconf-pkg-config libva-devel libdrm-devel pipewire-devel \
      systemd-devel wayland-devel wayland-protocols-devel \
      curl python3 xz xrandr wl-clipboard libnotify pulseaudio-utils \
      desktop-file-utils patch flex bison
    install_opt_dnf \
      mesa-libgbm-devel mingw64-gcc mingw64-gcc-c++ mingw32-gcc libei-devel libxcb-devel \
      x264-devel python3-pyside6
  elif command -v zypper >/dev/null 2>&1; then
    echo ">> detected package manager: zypper (openSUSE)"
    run sudo zypper --non-interactive install \
      gcc make pkg-config libva-devel libdrm-devel pipewire-devel \
      systemd-devel wayland-devel wayland-protocols-devel \
      curl python3 xz xrandr wl-clipboard libnotify-tools pulseaudio-utils \
      desktop-file-utils patch flex bison
    install_opt_zypper \
      Mesa-libgbm-devel mingw64-cross-gcc mingw64-cross-gcc-c++ mingw32-cross-gcc \
      libei-devel libxcb-devel libx264-devel python3-pyside6
  elif command -v xbps-install >/dev/null 2>&1; then
    echo ">> detected package manager: xbps (Void Linux)"
    run sudo xbps-install -Sy \
      gcc make pkg-config libva-devel libdrm-devel pipewire-devel \
      elogind-devel wayland-devel wayland-protocols \
      curl python3 xz xrandr wl-clipboard libnotify pulseaudio-utils \
      desktop-file-utils patch flex bison
  elif command -v apk >/dev/null 2>&1; then
    echo ">> detected package manager: apk (Alpine Linux)"
    run sudo apk add \
      build-base pkgconf libva-dev libdrm-dev pipewire-dev \
      wayland-dev wayland-protocols curl python3 xz xrandr wl-clipboard \
      libnotify pulseaudio-utils desktop-file-utils patch flex bison
  else
    echo "warning: unrecognized package manager; make sure build/runtime dependencies from README.md are installed" >&2
  fi

  UDEV=70-parsec-linux-host-uinput.rules
  MODS=70-parsec-linux-host-uinput.conf
  run sudo install -m 644 "$HERE/src/input/udev/$UDEV" "/etc/udev/rules.d/$UDEV"
  run sudo install -m 644 "$HERE/src/input/udev/$MODS" "/etc/modules-load.d/$MODS"
  if command -v udevadm >/dev/null 2>&1 && [ -d /sys/class ]; then
    run sudo udevadm control --reload || true
    run sudo udevadm trigger --name-match=uinput || true
  fi
  if command -v modprobe >/dev/null 2>&1; then
    run sudo modprobe uinput || true
  fi
else
  echo ">> --no-sudo: skipping system packages and udev rules"
fi

[ "$SYSTEM_ONLY" = 1 ] && exit 0

# Build native daemon (always matched to host glibc/PipeWire/VA-API) and PE shims if needed.
if [ "$PREBUILT_PE" = 1 ] && have_prebuilt_pe; then
  echo ">> using prebuilt PE binaries from release archive; building native plh-bridge"
  run make -C "$HERE" native
elif ! command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 && have_prebuilt_pe; then
  echo ">> mingw-w64 not found, using prebuilt PE binaries from release archive; building native plh-bridge"
  run make -C "$HERE" native
else
  run make -C "$HERE"
fi

run "$HERE/runtime/setup-prefix.sh"
run "$HERE/src/encode/amf/install-amf.sh"
run "$HERE/src/capture/dxgi/install-proxy.sh"

# User CLI symlinks in ~/.local/bin so parsec-linux-host and parsec-tray are directly in PATH.
LOCAL_BIN="${XDG_BIN_HOME:-$HOME/.local/bin}"
run mkdir -p "$LOCAL_BIN"
run ln -sfn "$HERE/bin/parsec-linux-host" "$LOCAL_BIN/parsec-linux-host"
run ln -sfn "$HERE/bin/parsec-tray" "$LOCAL_BIN/parsec-tray"

if [ "$DO_ENABLE" = 1 ] && command -v systemctl >/dev/null 2>&1; then
  if [ "$DRY" = 1 ]; then
    run "$HERE/bin/parsec-linux-host" enable
  else
    "$HERE/bin/parsec-linux-host" enable || {
      echo "warning: systemd --user unavailable; falling back to desktop launcher only" >&2
      "$HERE/bin/parsec-linux-host" launcher add
    }
  fi
else
  run "$HERE/bin/parsec-linux-host" launcher add
fi

echo ""
echo "Installation complete!"
echo "  Start host:         $HERE/bin/parsec-linux-host start"
echo "  Open Parsec login:  $HERE/bin/parsec-linux-host open"
echo "  Control Center UI:  $HERE/bin/parsec-tray --settings"
echo "  Disable autostart:  $HERE/bin/parsec-linux-host disable"
