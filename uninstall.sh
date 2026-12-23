#!/usr/bin/env bash
# Undoes all system changes recorded in ROLLBACK.md.
# Each block matches a ROLLBACK.md line (same number). Idempotent.
# Usage: ./uninstall.sh [--dry-run] [--keep-prefix]
set -u
DRY=0; KEEP_PREFIX=0
for a in "$@"; do
  case "$a" in
    --dry-run) DRY=1 ;;
    --keep-prefix) KEEP_PREFIX=1 ;;
    *) echo "unknown option: $a" >&2; exit 2 ;;
  esac
done
HERE="$(cd "$(dirname "$0")" && pwd)"
run() { echo "+ $*"; [ "$DRY" = 1 ] || "$@"; }

# Stop user systemd units first so Restart=on-failure does not respawn parsec-tray.
if command -v systemctl >/dev/null 2>&1; then
  run systemctl --user stop parsec-tray.service parsec-linux-host.service 2>/dev/null || true
fi

# Stop the host if it is running.
if [ -x "$HERE/bin/parsec-linux-host" ]; then run "$HERE/bin/parsec-linux-host" stop || true; fi

# The tray icon (it survives host restarts, so `stop` leaves it).
run pkill -u "$(id -u)" -f 'bin/parsec-tra[y]' || true

# --- Undo steps (one per ROLLBACK.md line) ---
BASE_PKGS="$HERE/backups/pkglist-all-20261030-072800.txt"
was_installed() { [ -f "$BASE_PKGS" ] && grep -q "^$1 " "$BASE_PKGS"; }

# [9] KWin's saved output config (kwinoutputconfig.json) after a virtual output named plh-*.
# With the baseline in backups/: put back the slot as it was and drop only the setups added since.
# Without it: drop the setups that use the slot. Slots are kept either way (setups index them).
KWIN_OUT="${PLH_KWIN_OUTPUT_CONFIG:-${XDG_CONFIG_HOME:-$HOME/.config}/kwinoutputconfig.json}"
KWIN_BASE="$HERE/backups/kwinoutputconfig.before-vout-spike.json"
if [ -f "$KWIN_OUT" ] && grep -q '"Virtual-plh' "$KWIN_OUT"; then
  echo "+ undo the Virtual-plh* output entries in $KWIN_OUT"
  [ "$DRY" = 1 ] || python3 - "$KWIN_OUT" "$KWIN_BASE" <<'PY'
import json, os, sys
path, base_path = sys.argv[1], sys.argv[2]
sec = lambda d, n: next((s["data"] for s in d if s.get("name") == n), [])
key = lambda x: json.dumps(x, sort_keys=True)
data = json.load(open(path))
base = json.load(open(base_path)) if os.path.isfile(base_path) else None
outs = sec(data, "outputs")
ours = {i for i, o in enumerate(outs) if str(o.get("connectorName", "")).startswith("Virtual-plh")}
old_setups = {key(st) for st in sec(base, "setups")} if base else set()
if base:
    bouts = sec(base, "outputs")
    for i in ours:
        if i < len(bouts) and bouts[i].get("uuid") == outs[i].get("uuid"):
            outs[i] = bouts[i]
for s in data:
    if s.get("name") == "setups":
        s["data"] = [st for st in s["data"] if key(st) in old_setups
                     or not any(o.get("outputIndex") in ours for o in st.get("outputs", []))]
tmp = path + ".plh-tmp"
with open(tmp, "w") as f:
    json.dump(data, f, indent=4)
os.replace(tmp, path)
PY
fi
# [8] tray unit, settings saved outside the repository ([6] and [8] units are removed by `disable`)
DATA_HOME="${XDG_DATA_HOME:-$HOME/.local/share}/parsec-for-linux"
run rm -f "$DATA_HOME/config.env"
# [7] application menu entry and icon
if [ -x "$HERE/bin/parsec-linux-host" ]; then run "$HERE/bin/parsec-linux-host" launcher remove; fi
# [6] optional user systemd service (host and tray)
if [ -e "${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user/parsec-linux-host.service" ] || [ -e "${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user/parsec-tray.service" ]; then
  run "$HERE/bin/parsec-linux-host" disable
fi
# [5] project user data, runtime PID/lock/socket files, and build caches
UID_CUR="$(id -u)"
RT_DIR="${XDG_RUNTIME_DIR:-/run/user/$UID_CUR}"
run rm -rf "${XDG_CONFIG_HOME:-$HOME/.config}/parsec-linux-host" "$RT_DIR/plh-bridge"
run rm -f "$RT_DIR/plh-bridge-host.pid" "$RT_DIR/plh-host-$UID_CUR.lock" "$RT_DIR/parsec-tray-$UID_CUR" "/tmp/plh-host-$UID_CUR.lock"
run rm -rf "${XDG_CACHE_HOME:-$HOME/.cache}/parsec-for-linux"
if [ -e /tmp/plh-eclaireur/winebuild ] && [ -O /tmp/plh-eclaireur/winebuild ]; then
  run rm -rf /tmp/plh-eclaireur/winebuild
fi
# [4] flat acceleration profile of the virtual mouse (kcminputrc)
if command -v kwriteconfig6 >/dev/null; then
  for k in PointerAccelerationProfile PointerAcceleration; do
    run kwriteconfig6 --file kcminputrc --group Libinput --group 7531 --group 28674 --group "PLH virtual mouse" --key "$k" --delete
  done
fi
# [3] uinput module at boot
run sudo rm -f /etc/modules-load.d/70-parsec-linux-host-uinput.conf
# [2] uinput udev rule
if [ -e /etc/udev/rules.d/70-parsec-linux-host-uinput.rules ]; then
  run sudo rm -f /etc/udev/rules.d/70-parsec-linux-host-uinput.rules
  run sudo udevadm control --reload
  run sudo udevadm trigger --name-match=uinput
fi
# [1] mingw-w64 (only when a pre-install package baseline exists, so pre-existing toolchains are kept)
if [ -f "$BASE_PKGS" ] && command -v pacman >/dev/null 2>&1; then
  rm_pkgs=()
  for p in mingw-w64-gcc mingw-w64-binutils mingw-w64-crt mingw-w64-headers mingw-w64-winpthreads; do
    pacman -Q "$p" >/dev/null 2>&1 && ! was_installed "$p" && rm_pkgs+=("$p")
  done
  [ ${#rm_pkgs[@]} -gt 0 ] && run sudo pacman -Rns --noconfirm "${rm_pkgs[@]}"
elif command -v pacman >/dev/null 2>&1; then
  echo "warning: package baseline not found ($BASE_PKGS); skipping package removal" >&2
fi

# --- Project-specific data ---
# PLH_NO_MKDIR=1 prevents env.sh from recreating downloads/ or traces/ during uninstall or --dry-run.
PLH_NO_MKDIR=1 . "$HERE/runtime/env.sh"
if [ "$KEEP_PREFIX" = 0 ]; then
  if [ -n "${WINEPREFIX:-}" ] && [ -d "$WINEPREFIX" ]; then
    run rm -rf "$WINEPREFIX"
  fi
  for sub in downloads traces prefix; do
    [ -d "$DATA_HOME/$sub" ] && run rm -rf "$DATA_HOME/$sub"
  done
  [ -d "$DATA_HOME" ] && run rmdir "$DATA_HOME" 2>/dev/null || true
fi
echo "uninstall complete."
