#!/usr/bin/env bash
# Runs the official Parsec Windows app in the dedicated prefix, in user mode
# (parsecd.exe directly, not through the pservice.exe service).
# Usage: runtime/run-parsec.sh [--trace CHANNELS] [--fg] [--full] [--d3d-trace] [--] [parsecd args]
#   --trace CHANNELS : WINEDEBUG (e.g. +loaddll,+seh); log -> runtime/traces/parsec-<date>.log
#   --full           : grouped restart: amfrt64 (install-amf.sh), clipboard sync (plh-clipsync.exe --bridge,
#                      or legacy plh-clipd.sh + plh-clipsync.exe when PLH_CLIP_LEGACY=1),
#                      plh-input-hook.exe, bridge restarted with PLH_INPUT_BACKEND=uinput
#   --d3d-trace      : PLH_D3D_TRACE=1 (D3D11 tracer of the dxgi proxy)
#   --fg             : foreground (default: background, PID in runtime/traces/parsec.pid)
# Variables: PLH_DLLOVERRIDES (appended to WINEDLLOVERRIDES: project DLLs, prefix only).
set -euo pipefail
. "$(dirname "$0")/env.sh"

TRACE="" FG=0 FULL=0 D3DT=0
while [ $# -gt 0 ]; do
    case "$1" in
        --trace)
            [ $# -ge 2 ] || { echo "run-parsec: --trace requires an argument" >&2; exit 2; }
            TRACE=$2; shift 2;;
        --fg) FG=1; shift;;
        --full) FULL=1; shift;;
        --d3d-trace) D3DT=1; shift;;
        --) shift; break;;
        *) break;;
    esac
done

PARSECD="$WINEPREFIX/drive_c/Program Files/Parsec/parsecd.exe"
[ -f "$PARSECD" ] || { echo "Parsec not installed: run runtime/setup-prefix.sh" >&2; exit 1; }

# The Parsec service (pservice.exe, LocalSystem) is not used: manual start only.
"$WINE" reg add 'HKLM\System\CurrentControlSet\Services\Parsec' /v Start /t REG_DWORD /d 3 /f >/dev/null 2>&1 </dev/null || true

[ -n "${PLH_DLLOVERRIDES:-}" ] && export WINEDLLOVERRIDES="$WINEDLLOVERRIDES;$PLH_DLLOVERRIDES"
export WINEDEBUG="${TRACE:-${WINEDEBUG:--all}}"
# Focused trace set up by runtime/trace-display-list.sh (file removed by its --restore).
[ -f "$PLH_TRACES/wine-debug.override" ] && export WINEDEBUG="$(cat "$PLH_TRACES/wine-debug.override")"
# DXVK: HUD off, log in traces
export DXVK_LOG_PATH="$PLH_TRACES" DXVK_LOG_LEVEL="${DXVK_LOG_LEVEL:-info}"

# dxgi proxy (idempotent) + plh-bridge daemon (KWin capture) if not running.
ROOT_PLH="$(cd "$(dirname "$0")/.." && pwd)"
PLH_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
. "$ROOT_PLH/runtime/bridge-pid.sh"
if [ -f "$ROOT_PLH/build/dxgi/dxgi.dll" ]; then "$ROOT_PLH/src/capture/dxgi/install-proxy.sh" >/dev/null; fi
[ "$D3DT" = 1 ] && export PLH_D3D_TRACE=1
if [ "$FULL" = 1 ]; then
    # the bridge must be (re)started with the input backend; otherwise leave it as is
    plh_host_bridge_stop
    plh_stray_bridges | while read -r p; do echo "run-parsec: stopping stray bridge $p (uses the host directory without --runtime-dir)" >&2; kill "$p" 2>/dev/null || true; done
    sleep 1
    if [ "${PLH_ENABLE_INPUT:-1}" = 1 ]; then
        export PLH_INPUT_BACKEND="${PLH_INPUT_BACKEND:-uinput}"
    else
        export PLH_INPUT_BACKEND=off
    fi
    if [ "${PLH_ENABLE_CLIPBOARD:-1}" != 1 ] || [ "${PLH_CLIP_LEGACY:-0}" = 1 ]; then
        export PLH_CLIP_DISABLE=1
    fi
    if [ "${PLH_ENABLE_AMF:-1}" = 1 ]; then
        [ -f "$ROOT_PLH/build/encode/amf/amfrt64.dll" ] && "$ROOT_PLH/src/encode/amf/install-amf.sh" >/dev/null
    else
        rm -f "$WINEPREFIX/drive_c/windows/system32/amfrt64.dll"
    fi
fi
if [ -x "$ROOT_PLH/build/bridge/plh-bridge" ] && ! plh_host_bridge_pid >/dev/null; then
    for _p in $(plh_stray_bridges); do echo "run-parsec: WARNING stray bridge $_p holds the host directory; stopping it" >&2; kill "$_p" 2>/dev/null || true; sleep 1; done
    BRIDGE_ARGS=(--capture-backend "${PLH_CAPTURE_BACKEND:-kwin}")
    [ "${PLH_BRIDGE_VERBOSE:-0}" = 1 ] && BRIDGE_ARGS+=(-v)
    [ -n "${PLH_BRIDGE_PORT:-}" ] && [ "${PLH_BRIDGE_PORT:-0}" != 0 ] && BRIDGE_ARGS+=(--port "$PLH_BRIDGE_PORT")
    # Keep the previous session's log: a restart would otherwise erase what a bug report needs.
    [ -s "$PLH_TRACES/plh-bridge.log" ] && mv -f "$PLH_TRACES/plh-bridge.log" "$PLH_TRACES/plh-bridge.prev.log"
    nohup "$ROOT_PLH/build/bridge/plh-bridge" "${BRIDGE_ARGS[@]}" >"$PLH_TRACES/plh-bridge.log" 2>&1 </dev/null &
    bridge_pid=$!
    plh_host_bridge_record "$bridge_pid"
    for _ in $(seq 50); do
        if ! kill -0 "$bridge_pid" 2>/dev/null; then
            echo "run-parsec: plh-bridge exited prematurely (see $PLH_TRACES/plh-bridge.log)" >&2
            break
        fi
        if [ -S "$PLH_RUNTIME_DIR/plh-bridge/bridge.sock" ] || [ -s "$PLH_RUNTIME_DIR/plh-bridge/port" ]; then
            break
        fi
        sleep 0.1
    done
fi
if [ "$FULL" = 1 ]; then
    if [ "${PLH_ENABLE_CLIPBOARD:-1}" = 1 ]; then
        CLIPSYNC="$ROOT_PLH/build/clipboard/plh-clipsync.exe"
        if [ "${PLH_CLIP_LEGACY:-0}" = 1 ]; then
            # Legacy file-polling clipboard gateway: Linux half (plh-clipd.sh), then PE half in the prefix
            CLIPDIR="$PLH_RUNTIME_DIR/plh-bridge/clip"
            if ! pgrep -u "$(id -u)" -f plh-clipd.sh >/dev/null; then
                nohup "$ROOT_PLH/src/clipboard/plh-clipd.sh" >"$PLH_TRACES/plh-clipd.log" 2>&1 </dev/null &
            fi
            if [ ! -f "$CLIPSYNC" ]; then
                CACHE_CLIPSYNC="${XDG_CACHE_HOME:-$HOME/.cache}/parsec-for-linux/plh-clipsync.exe"
                if [ ! -f "$CACHE_CLIPSYNC" ] || [ "$ROOT_PLH/src/clipboard/plh-clipsync.c" -nt "$CACHE_CLIPSYNC" ]; then
                    if command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1; then
                        mkdir -p "$(dirname "$CACHE_CLIPSYNC")"
                        x86_64-w64-mingw32-gcc -std=c11 -O2 -I"$ROOT_PLH/src/bridge/client" -I"$ROOT_PLH/src/bridge/proto" \
                            -o "$CACHE_CLIPSYNC" "$ROOT_PLH/src/clipboard/plh-clipsync.c" "$ROOT_PLH/src/bridge/client/plh_client.c" \
                            -luser32 -lws2_32 2>/dev/null || \
                        x86_64-w64-mingw32-gcc -std=c11 -include string.h -o "$CACHE_CLIPSYNC" \
                            "$ROOT_PLH/src/clipboard/plh-clipsync.c" -luser32 2>/dev/null || true
                    fi
                fi
                [ -f "$CACHE_CLIPSYNC" ] && CLIPSYNC="$CACHE_CLIPSYNC"
            fi
            if [ -f "$CLIPSYNC" ]; then
                sleep 1
                WINEDEBUG=-all nohup "$WINE" "$CLIPSYNC" "$CLIPDIR" >"$PLH_TRACES/plh-clipsync.log" 2>&1 </dev/null &
            else
                echo "run-parsec: warning: plh-clipsync.exe missing (run make to build it); Windows clipboard sync disabled" >&2
            fi
        else
            # Native bridge clipboard sync (PLH_SVC_CLIPBOARD in plh-bridge <-> plh-clipsync.exe --bridge)
            if [ -f "$CLIPSYNC" ]; then
                WINEDEBUG=-all nohup "$WINE" "$CLIPSYNC" --bridge >"$PLH_TRACES/plh-clipsync.log" 2>&1 </dev/null &
            else
                echo "run-parsec: warning: plh-clipsync.exe missing (run make to build it); Windows clipboard sync disabled" >&2
            fi
        fi
    fi
    if [ "${PLH_ENABLE_INPUT:-1}" = 1 ]; then
        # relay of the inputs injected by Parsec (low-level hooks -> plh-bridge service 0x03)
        if [ -f "$ROOT_PLH/build/input/pe/plh-input-hook.exe" ]; then
            WINEDEBUG=-all nohup "$WINE" "$ROOT_PLH/build/input/pe/plh-input-hook.exe" >"$PLH_TRACES/plh-input-hook.log" 2>&1 </dev/null &
        fi
    fi
    if [ "${PLH_ENABLE_GAMEPAD:-1}" = 1 ] && [ -f "$ROOT_PLH/build/input/pe/plh-pad-relay.exe" ] && [ -f "$ROOT_PLH/build/input/pe/plh-vigem.sys" ]; then
        # gamepads: ViGEmBus-compatible driver in the prefix + relay to plh-bridge; the bus interface
        # must be published before parsecd starts (its keys are volatile, redone at every start)
        WINEDEBUG=-all nohup "$WINE" "$ROOT_PLH/build/input/pe/plh-pad-relay.exe" --install "$ROOT_PLH/build/input/pe/plh-vigem.sys" >"$PLH_TRACES/plh-pad-relay.log" 2>&1 </dev/null &
        pad_pid=$!
        for _ in $(seq 300); do
            grep -q READY "$PLH_TRACES/plh-pad-relay.log" 2>/dev/null && break
            kill -0 "$pad_pid" 2>/dev/null || break
            sleep 0.2
        done
    fi
fi

# One tray icon: bin/parsec-tray replaces Wine's blank item (read by explorer.exe at its next start).
"$WINE" reg add 'HKCU\Software\Microsoft\Windows\CurrentVersion\Policies\Explorer' /v NoTrayItemsDisplay /t REG_DWORD /d 1 /f >/dev/null 2>&1 </dev/null || true

# If PLH_DEFAULT_DISPLAY is pinned to a specific connector (not auto), clear Parsec's cached
# host_output so parsecd defaults to DXGI EnumOutputs(0), which plh_dxgi.c maps to PLH_DEFAULT_DISPLAY.
if [ -n "${PLH_DEFAULT_DISPLAY:-}" ] && [ "${PLH_DEFAULT_DISPLAY}" != "auto" ]; then
    python3 -I - "$ROOT_PLH/runtime" <<'PY' 2>/dev/null || true
import sys
sys.path.insert(0, sys.argv[1])
import parsecconfig
p = parsecconfig.config_json_path()
if p.exists():
    _, flat = parsecconfig.read_config(p)
    if "host_output" in flat:
        parsecconfig.write_config({}, removals=["host_output"], path=p)
PY
fi

# Optional PipeWire automatic audio isolation sink (excludes Discord/mic from Parsec stream).
if [ "${PLH_AUDIO_ISOLATE:-0}" = 1 ]; then
    "$ROOT_PLH/runtime/audio-isolate.sh" setup >/dev/null 2>&1 || true
    if [ -z "${PLH_AUDIO_SINK:-}" ] || [ "${PLH_AUDIO_SINK}" = "auto" ]; then
        export PULSE_SINK="plh_parsec_stream"
        export PULSE_SOURCE="plh_parsec_stream.monitor"
    fi
fi

# Optional PipeWire / PulseAudio sink override for Wine WASAPI loopback capture.
if [ -n "${PLH_AUDIO_SINK:-}" ] && [ "${PLH_AUDIO_SINK}" != "auto" ]; then
    export PULSE_SINK="$PLH_AUDIO_SINK"
    export PULSE_SOURCE="${PLH_AUDIO_SINK}.monitor"
fi

# Real monitor names for EnumDisplayDevices (patch 0005)
NAMES="$("$ROOT_PLH/runtime/monitor-names.py" 2>/dev/null || true)"
if [ -n "$NAMES" ]; then
    "$WINE" reg delete 'HKLM\Software\Wine\PlhMonitorNames' /f >/dev/null 2>&1 </dev/null || true
    while IFS=$'\t' read -r pos name; do
        "$WINE" reg add 'HKLM\Software\Wine\PlhMonitorNames' /v "$pos" /d "$name" /f >/dev/null 2>&1 </dev/null || true
    done <<<"$NAMES"
fi

# Keep the 20 most recent parsec-<timestamp>.log files.
mapfile -t _old_logs < <(find "$PLH_TRACES" -maxdepth 1 -type f -name 'parsec-*.log' -printf '%T@\t%p\n' 2>/dev/null | sort -rn | tail -n +20 | cut -f2-)
[ ${#_old_logs[@]} -gt 0 ] && rm -f -- "${_old_logs[@]}"

LOG="$PLH_TRACES/parsec-$(date +%Y%m%d-%H%M%S).log"
ln -sfn "$(basename "$LOG")" "$PLH_TRACES/parsec-latest.log"
echo ">> parsecd.exe ; Wine log: $LOG ; Parsec log: $WINEPREFIX/drive_c/users/$PLH_USER/AppData/Roaming/Parsec/log.txt"
cd "$WINEPREFIX/drive_c/Program Files/Parsec"
if [ "$FG" = 1 ]; then
    exec "$WINE" parsecd.exe "$@" >"$LOG" 2>&1
else
    nohup "$WINE" parsecd.exe "$@" >"$LOG" 2>&1 </dev/null &
    echo $! > "$PLH_TRACES/parsec.pid"
    echo ">> PID $(cat "$PLH_TRACES/parsec.pid")"
fi
