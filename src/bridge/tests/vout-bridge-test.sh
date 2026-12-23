#!/usr/bin/env bash
set -u
cd "$(dirname "$(readlink -f "$0")")/../../.."
B=build/bridge
mkdir -p /tmp/plh-capture
exec 9>/tmp/plh-vout.lock
flock -w 180 9 || { echo "vout-bridge-test: /tmp/plh-vout.lock busy" >&2; exit 1; }
RD=$(mktemp -d /tmp/plh-capture/rt.XXXXXX)
chmod 700 "$RD"
BP=""; CP=""; DP=""; EP=""
cleanup() {
    kill -KILL ${CP:-} ${DP:-} ${EP:-} 2>/dev/null || true
    kill ${BP:-} 2>/dev/null || true
    wait ${CP:-} ${DP:-} ${EP:-} ${BP:-} 2>/dev/null || true
    rm -rf "${RD:-}"
}
trap cleanup EXIT
export PLH_BRIDGE_DIR="$RD" PLH_INPUT_BACKEND=none PLH_VIRTUAL_DISPLAY=1
cnt() { xrandr --listmonitors | grep -c Virtual-plh; }
"$B/plh-bridge" --runtime-dir "$RD" > /tmp/plh-capture/bridge.log 2>&1 9>&- & BP=$!
for _ in $(seq 50); do [ -S "$RD/bridge.sock" ] && [ -s "$RD/port" ] && break; sleep 0.1; done
echo "before: virtual outputs=$(cnt)"
"$B/plh-vout-test" state
echo "--- A: create, hold 2s, no destroy (connection closes)"
"$B/plh-vout-test" create -t 2 -f | tee /tmp/plh-capture/A.out | grep -v '^LIST'
sleep 0.5; echo "after A (connection closed): $(cnt)"
echo "--- B: create + destroy"
"$B/plh-vout-test" create -t 1 -d | grep -E "VOUT|DESTROYED"
sleep 0.3; echo "after B: $(cnt)"
echo "--- C: kill client -9 while holding"
"$B/plh-vout-test" create -k > /tmp/plh-capture/C.out 9>&- & CP=$!
sleep 2; echo "during C: $(cnt)"; kill -9 "$CP"; wait "$CP" 2>/dev/null || true; CP=""; sleep 0.8; echo "after C: $(cnt)"
echo "--- D: kill bridge while holding"
"$B/plh-vout-test" create -k > /tmp/plh-capture/D.out 9>&- & DP=$!
sleep 2; echo "during D: $(cnt)"; kill -9 "$BP"; wait "$BP" 2>/dev/null || true; BP=""; sleep 2; echo "after D bridge SIGKILL: $(cnt)"; kill "$DP" 2>/dev/null || true; wait "$DP" 2>/dev/null || true; DP=""
echo "--- E: bridge SIGTERM exit"
"$B/plh-bridge" --runtime-dir "$RD" >> /tmp/plh-capture/bridge.log 2>&1 9>&- & BP=$!
for _ in $(seq 50); do [ -S "$RD/bridge.sock" ] && [ -s "$RD/port" ] && sleep 0.3 && break; sleep 0.1; done
"$B/plh-vout-test" create -k > /dev/null 9>&- & EP=$!
sleep 2; echo "during E: $(cnt)"; kill -TERM "$BP"; wait "$BP" 2>/dev/null || true; BP=""; sleep 1.5; echo "after E: $(cnt)"; kill "$EP" 2>/dev/null || true; wait "$EP" 2>/dev/null || true; EP=""
