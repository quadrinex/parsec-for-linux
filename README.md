# parsec-for-linux

Turns a Linux PC into a Parsec host: the official Windows Parsec app runs under an isolated Wine runtime, and a native compatibility bridge connects its capture, encoding, input, gamepad, audio, and clipboard APIs directly to your Linux desktop.

> **Status:** active development. Primary testbed: Arch Linux, KDE Plasma 6.8 (Wayland), AMD Radeon RX 6600. Multi-distro packaging (`pacman`, `apt`, `dnf`, `zypper`, `xbps`, `apk`) and multi-compositor Wayland support (KWin, Hyprland, Sway, GNOME via `xdg-desktop-portal`) are included; see `docs/compat-matrix.md` for what is proven vs. experimental.

This project is not affiliated with Parsec. See `NOTICE.md`.

---

## Features

| Function | What Parsec calls | Linux implementation |
|---|---|---|
| **Capture** | DXGI Desktop Duplication | `dxgi.dll` proxy → `plh-bridge` (`0x01`): KWin Wayland (`zkde_screencast_unstable_v1`), `xdg-desktop-portal` (Hyprland / Sway / GNOME), or optional X11 (`PLH_NO_X11=1`). **DMA-BUF zero-copy**, `VideoDamage`, HDR 10-bit (`PLH_CAP_HDR=1`), default display pinning (`PLH_DEFAULT_DISPLAY`), seamless monitor power-off failover, and on-demand / screens-off virtual displays (KWin, Hyprland, Sway). |
| **Encoding** | AMF (`amfrt64.dll`) | `amfrt64.dll` shim → `plh-bridge` (`0x02`, async worker): **VA-API** (H.264, HEVC, **HEVC Main 10 / HDR10 `P010`**, AV1), dynamic **NVENC** (`dlopen`, H.264/HEVC/AV1), and **x264** software fallback with SSE2 RGB→NV12. Direct capture-to-encode DMA-BUF handoff (`PLH_ENC_SRC_CAPTURE`). |
| **Input** | `SendInput` | `plh-input-hook.exe` → `plh-bridge` (`0x03`): `/dev/uinput` or `libei`, HiDPI/fractional scaling, `abs` / `auto` FPS / `rel` mouse modes with edge recentering, live per-device & per-gamepad-slot (`Pad 1..4`) permissions. |
| **Gamepads** | ViGEmBus | `plh-vigem.sys` + `plh-pad-relay.exe` → virtual Xbox 360 pads via `uinput`, including **bidirectional rumble / force feedback (`EV_FF`)**. |
| **Audio** | WASAPI loopback | Wine → PipeWire default sink or selected `PLH_AUDIO_SINK`, plus **1-click PipeWire audio isolation** (`runtime/audio-isolate.sh`, excludes Discord/mic from the stream). |
| **Clipboard** | Win32 Clipboard | Native event-driven service (`0x05`) + `plh-clipsync.exe --bridge` (`AddClipboardFormatListener` ↔ `wl-paste --watch`/`wl-copy`), supporting **UTF-8 text + PNG/DIB images** (zero polling). |
| **Control Center & Approval** | `Parsec/log.txt` & `hotkey.json` | `bin/parsec-tray` (PySide6): left-click opens the Control Center with **Live Stats**, **Clients & Session** (`Pad 1..4`, live input toggles), **Parsec Settings (`config.json`, including hidden keys)**, **Keybinds (`hotkey.json` recorder)**, **Linux Host (`config.env`)**, and **interactive KDE/desktop connection approval notifications** (*Approve / Open Parsec / Ignore*). |

Parsec's binaries are never modified, and your system Wine (`~/.wine`) is never touched.

---

## Quick Install (All Linux Distros, x86_64)

### Option 1 — One-line Release Installer (recommended)

Downloads the latest release archive (which includes distro-independent prebuilt Windows PE binaries), verifies `SHA256SUMS.txt`, installs distro packages, compiles native `plh-bridge` against your exact system libraries, sets up the Wine + DXVK + Parsec prefix, and enables automatic session startup (`systemd --user`) by default:

```sh
curl -fsSL https://github.com/quadrinex/parsec-for-linux/releases/latest/download/install-release.sh | bash
```

To install without enabling automatic startup at login:

```sh
curl -fsSL https://github.com/quadrinex/parsec-for-linux/releases/latest/download/install-release.sh | bash -s -- --no-enable
```

### Option 2 — From a Git Clone or Release Tarball

```sh
git clone https://github.com/quadrinex/parsec-for-linux.git
cd parsec-for-linux
./install.sh --dry-run   # preview what will be done
./install.sh             # install dependencies, udev rule, build, prefix, DXGI/AMF shims, autostart & launcher
```

Supported package managers in `install.sh`: `pacman` (Arch/Manjaro/EndeavourOS/CachyOS), `apt-get` (Debian/Ubuntu/Mint/Pop!_OS), `dnf` (Fedora/Nobara/RHEL), `zypper` (openSUSE), `xbps-install` (Void), and `apk` (Alpine). Flags: `--dry-run`, `--system-only`, `--no-sudo`, `--prebuilt-pe`, `--no-enable`.

### Option 3 — Arch Linux `PKGBUILD`

```sh
cd packaging/arch && makepkg -si
```

After installation, open Parsec (`parsec-linux-host open`) and sign in to your Parsec account. The project never handles your credentials.

---

## Usage

```sh
parsec-linux-host start       # start the host and tray
parsec-linux-host stop        # stop the host (and tear down isolated audio sink)
parsec-linux-host restart     # restart the host
parsec-linux-host status      # show component and client state
parsec-linux-host open        # show the native Parsec window
parsec-linux-host config      # open the Control Center UI (left-clicking the tray icon also opens it)
parsec-linux-host approve     # approve pending guest request (reads accept_all from hotkey.json)
parsec-linux-host kick        # kick all connected guests (reads kick_all from hotkey.json)
parsec-linux-host ignore      # reject pending request (if ignore is bound in hotkey.json)
parsec-linux-host hotkey <id> # trigger any Parsec hotkey (e.g. accept_all, kick_all, menu, ctrl+f1)
parsec-linux-host audio-isolate setup|teardown|status  # manage isolated PipeWire audio sink
parsec-linux-host enable      # enable systemd --user autostart (host + tray) and menu entry
parsec-linux-host disable     # disable autostart
parsec-linux-host launcher add|remove
```

---

## Building & Testing

```sh
make             # full build (native Linux + Windows PE shims/helpers)
make native      # native plh-bridge + tools only (no mingw-w64 needed with release PE binaries)
make test        # non-intrusive test suite
make test-full   # full suite including display/input/audio tests (intrusive)
```

---

## Uninstalling

```sh
./uninstall.sh --dry-run   # preview what would be undone
./uninstall.sh             # revert system changes and remove the Wine prefix
```

Each system change is documented in `ROLLBACK.md`.

## License

MIT, except third-party components listed in `NOTICE.md`.
