#!/usr/bin/env bash
# Non-intrusive regression suite (Axis 8):
#  1. Systemd supervision (bin/parsec-linux-host `run`, Type=simple, Restart=on-failure)
#     and Arch packaging (.install udev hook + PKGBUILD install= reference);
#  2. Native bridge clipboard service (PLH_SVC_CLIPBOARD = 1<<5):
#     PLH_MSG_CLIP_SUBSCRIBE + PLH_MSG_CLIP_SET -> PLH_MSG_CLIP_EVENT round-trip
#     (TEXT, PNG, DIB) between two native clients on an isolated daemon without
#     touching the user's real Wayland clipboard;
#  3. Encode protocol extensions: PLH_MSG_ENC_EXTRADATA, PLH_MSG_ENC_RECONFIG_EX,
#     and PLH_ENC_SRC_CAPTURE direct capture->encode handoff on --capture-backend test;
#  4. PLH_BRIDGE_PREFER_UNIX=1 PE client connectivity under Wine (AF_UNIX or clean
#     TCP fallback).
. "$(dirname "$0")/lib/common.sh"
need_cmd python3

errs=()
HOST="$REPO/bin/parsec-linux-host"
UNIT="$REPO/packaging/systemd/parsec-linux-host.service"
ARCH_INST="$REPO/packaging/arch/parsec-for-linux.install"
ARCH_PKG="$REPO/packaging/arch/PKGBUILD"
RUN_PARSEC="$REPO/runtime/run-parsec.sh"

# ---- 1. Supervision, clipboard launcher, and Arch packaging static checks ----
bash -n "$HOST" 2>&1 || errs+=("bin/parsec-linux-host: bash -n failed")
grep -qE '^[[:space:]]*run\)' "$HOST" || errs+=("bin/parsec-linux-host: missing run subcommand")
usage_out=$("$HOST" --invalid-subcommand-check 2>&1); usage_rc=$?
[ "$usage_rc" -eq 2 ] || errs+=("bin/parsec-linux-host: expected exit 2 on invalid arg, got $usage_rc")
echo "$usage_out" | grep -qw 'run' || errs+=("bin/parsec-linux-host: usage does not mention 'run': $usage_out")

[ -f "$UNIT" ] || errs+=("missing $UNIT")
grep -q '^Type=simple$' "$UNIT" || errs+=("$UNIT: missing Type=simple")
grep -q '^Restart=on-failure$' "$UNIT" || errs+=("$UNIT: missing Restart=on-failure")
grep -qE '^ExecStart=.*parsec-linux-host"? run$' "$UNIT" || errs+=("$UNIT: ExecStart does not invoke 'run'")
grep -qE '^ExecStop=.*parsec-linux-host"? stop$' "$UNIT" || errs+=("$UNIT: ExecStop does not invoke 'stop'")

[ -f "$ARCH_INST" ] || errs+=("missing $ARCH_INST")
bash -n "$ARCH_INST" 2>&1 || errs+=("$ARCH_INST: bash -n failed")
for fn in post_install post_upgrade post_remove; do
    grep -qE "^${fn}[[:space:]]*\(\)" "$ARCH_INST" || errs+=("$ARCH_INST: missing ${fn}()")
done
grep -q 'udevadm' "$ARCH_INST" || errs+=("$ARCH_INST: missing udevadm reload/trigger")
grep -q 'modprobe uinput' "$ARCH_INST" || errs+=("$ARCH_INST: missing modprobe uinput")

bash -n "$ARCH_PKG" 2>&1 || errs+=("$ARCH_PKG: bash -n failed")
grep -qE "^install=['\"]?parsec-for-linux\.install['\"]?$" "$ARCH_PKG" || errs+=("$ARCH_PKG: missing install=parsec-for-linux.install")

bash -n "$RUN_PARSEC" 2>&1 || errs+=("$RUN_PARSEC: bash -n failed")
grep -q -- '--bridge' "$RUN_PARSEC" || errs+=("$RUN_PARSEC: missing native --bridge clipboard launch")
grep -q 'PLH_CLIP_LEGACY' "$RUN_PARSEC" || errs+=("$RUN_PARSEC: missing PLH_CLIP_LEGACY fallback")
info "supervision, clipboard launcher, and Arch packaging checks completed"

# ---- 2 & 3. Isolated private plh-bridge (--capture-backend test, no real clipboard) ----
B="$REPO/build/bridge"
[ -x "$B/plh-bridge" ] || fail_or_skip C1 "plh-bridge not built ($B)"
rd="$TMPD/bridge-reg"; rm -rf "$rd"; mkdir -m 700 "$rd"
bp=""
cleanup() {
    [ -n "${bp:-}" ] && { kill "$bp" 2>/dev/null || true; wait "$bp" 2>/dev/null || true; }
    rm -rf "$rd"
}
trap cleanup EXIT

# Unset Wayland/X11/D-Bus display vars so the private daemon never touches the user's real clipboard.
env -u WAYLAND_DISPLAY -u DISPLAY -u DBUS_SESSION_BUS_ADDRESS \
    PLH_INPUT_BACKEND=none \
    "$B/plh-bridge" --runtime-dir "$rd" --capture-backend test >"$TMPD/bridge-reg.log" 2>&1 &
bp=$!
for _ in $(seq 50); do [ -S "$rd/bridge.sock" ] && [ -s "$rd/port" ] && break; sleep 0.1; done
[ -S "$rd/bridge.sock" ] && [ -s "$rd/port" ] || fail "private plh-bridge did not start: $(tail -5 "$TMPD/bridge-reg.log")"

py_out=$(python3 - "$rd" <<'PY' 2>&1
import os
import socket
import struct
import sys
import time
import zlib

rd = sys.argv[1]
sock_path = os.path.join(rd, "bridge.sock")

MAGIC = 0x42484C50
PLH_MAX_PAYLOAD = 1 << 20
PLH_F_REPLY = 0x0001
PLH_F_EVENT = 0x0002

PLH_SVC_CAPTURE = 0x01
PLH_SVC_ENCODE = 0x02
PLH_SVC_CLIPBOARD = 0x05

PLH_MSG_HELLO = 0x0001
PLH_MSG_ERROR = 0x0002
PLH_MSG_PING = 0x0003
PLH_MSG_BYE = 0x0004

PLH_MSG_CAP_LIST_OUTPUTS = 0x0101
PLH_MSG_CAP_OPEN = 0x0102
PLH_MSG_CAP_CLOSE = 0x0103
PLH_MSG_CAP_FRAME = 0x0104
PLH_MSG_CAP_RELEASE = 0x0105

PLH_MSG_ENC_CAPS = 0x0201
PLH_MSG_ENC_OPEN = 0x0202
PLH_MSG_ENC_FRAME = 0x0203
PLH_MSG_ENC_CLOSE = 0x0205
PLH_MSG_ENC_RECONFIG_EX = 0x0206
PLH_MSG_ENC_EXTRADATA = 0x0207

PLH_MSG_CLIP_SET = 0x0501
PLH_MSG_CLIP_EVENT = 0x0502
PLH_MSG_CLIP_SUBSCRIBE = 0x0503

PLH_CLIP_FMT_TEXT = 1
PLH_CLIP_FMT_PNG = 2
PLH_CLIP_FMT_DIB = 3

PLH_CAP_BACKEND_TEST = 3
PLH_FMT_BGRA8 = 1
PLH_FMT_NV12 = 5
PLH_ENC_CODEC_H264 = 0
PLH_ENC_RC_CBR = 1
PLH_ENC_SRC_CAPTURE = 1
PLH_ENC_FRAME_F_FORCE_IDR = 0x1
PLH_ENC_RECFG_BITRATE = 0x1
PLH_ENC_RECFG_FPS = 0x2
PLH_ENC_RECFG_QP = 0x4
PLH_E_INVAL = -5


class Client:
    def __init__(self, name):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.settimeout(5.0)
        self.s.connect(sock_path)
        self.seq = 0
        self.events = []
        self.services = 0
        hello = (
            struct.pack("<HHIII", 1, 0, 6, os.getpid(), 0)
            + (b"\0" * 32)
            + name.encode().ljust(64, b"\0")[:64]
        )
        mtype, payload = self.request(PLH_MSG_HELLO, hello)
        assert mtype == PLH_MSG_HELLO and len(payload) >= 32, f"bad hello reply: {mtype:#x}"
        st, _vmaj, _vmin, svcs, _cid, _dt, _uid, _res = struct.unpack("<iHHIIQII", payload[:32])
        assert st == 0, f"HELLO failed: status={st}"
        self.services = svcs

    def _recv_exact(self, n, timeout=5.0):
        self.s.settimeout(timeout)
        buf = bytearray()
        while len(buf) < n:
            chunk = self.s.recv(n - len(buf))
            if not chunk:
                raise EOFError("bridge closed connection")
            buf.extend(chunk)
        return bytes(buf)

    def _recv_msg(self, timeout=5.0):
        raw = self._recv_exact(16, timeout=timeout)
        magic, mtype, flags, size, seq = struct.unpack("<IHHII", raw)
        assert magic == MAGIC and size <= PLH_MAX_PAYLOAD, f"bad hdr magic={magic:#x} size={size}"
        payload = self._recv_exact(size, timeout=timeout) if size else b""
        return mtype, flags, seq, payload

    def send(self, mtype, payload=b"", seq=0):
        h = struct.pack("<IHHII", MAGIC, mtype, 0, len(payload), seq)
        self.s.sendall(h + payload)

    def request(self, mtype, payload=b"", timeout=5.0):
        self.seq += 1
        want = self.seq
        self.send(mtype, payload, seq=want)
        deadline = time.monotonic() + timeout
        while True:
            rem = deadline - time.monotonic()
            if rem <= 0:
                raise TimeoutError(f"timeout waiting for reply to {mtype:#x} seq={want}")
            rt, rf, rseq, rpl = self._recv_msg(timeout=rem)
            if (rf & PLH_F_REPLY) and rseq == want:
                return rt, rpl
            if rf & PLH_F_EVENT:
                self.events.append((rt, rpl))

    def wait_event(self, want_type, timeout=5.0):
        for i, (et, epl) in enumerate(self.events):
            if et == want_type:
                self.events.pop(i)
                return epl
        deadline = time.monotonic() + timeout
        while True:
            rem = deadline - time.monotonic()
            if rem <= 0:
                raise TimeoutError(f"timeout waiting for event {want_type:#x}")
            rt, rf, _rseq, rpl = self._recv_msg(timeout=rem)
            if (rf & PLH_F_EVENT) and rt == want_type:
                return rpl
            if rf & PLH_F_EVENT:
                self.events.append((rt, rpl))

    def close(self):
        try:
            self.send(PLH_MSG_BYE)
        except OSError:
            pass
        self.s.close()


def make_1x1_png():
    def chunk(tag, data):
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF)
    ihdr = struct.pack(">IIBBBBB", 1, 1, 8, 6, 0, 0, 0)
    idat = zlib.compress(b"\x00\x11\x22\x33\xff")
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", idat) + chunk(b"IEND", b"")


def make_1x1_dib():
    bih = struct.pack("<IiiHHIIiiII", 40, 1, 1, 1, 32, 0, 4, 0, 0, 0, 0)
    return bih + b"\x33\x22\x11\xff"


def parse_annexb_nals(data):
    starts = []
    i = 0
    n = len(data)
    while i < n:
        if i + 4 <= n and data[i:i + 4] == b"\x00\x00\x00\x01":
            starts.append((i, i + 4))
            i += 4
        elif i + 3 <= n and data[i:i + 3] == b"\x00\x00\x01":
            starts.append((i, i + 3))
            i += 3
        else:
            i += 1
    nals = []
    for idx, (_s, off) in enumerate(starts):
        end = starts[idx + 1][0] if idx + 1 < len(starts) else n
        if off < end:
            nals.append(data[off] & 0x1F)
    return nals


failures = []

# ---- Part A: Clipboard service (PLH_SVC_CLIPBOARD) ----
c1 = Client("reg-clip-1")
c2 = Client("reg-clip-2")
try:
    if not (c1.services & (1 << PLH_SVC_CLIPBOARD)):
        failures.append(f"PLH_SVC_CLIPBOARD (1<<5) not advertised in services={c1.services:#x}")
    else:
        for label, cli in (("c1", c1), ("c2", c2)):
            rt, _ = cli.request(PLH_MSG_CLIP_SUBSCRIBE)
            if rt != PLH_MSG_CLIP_SUBSCRIBE:
                failures.append(f"{label} CLIP_SUBSCRIBE failed: reply={rt:#x}")

        # 1) UTF-8 text round-trip c1 -> c2
        txt = "parsec-reg-utf8-\u00e9\u20ac\u00fc".encode("utf-8")
        hdr = struct.pack("<IIII", PLH_CLIP_FMT_TEXT, len(txt), 1, 0)
        rt, _ = c1.request(PLH_MSG_CLIP_SET, hdr + txt)
        if rt != PLH_MSG_CLIP_SET:
            failures.append(f"CLIP_SET TEXT failed: reply={rt:#x}")
        else:
            ev = c2.wait_event(PLH_MSG_CLIP_EVENT, timeout=4.0)
            fmt, sz, _cseq, _fl = struct.unpack("<IIII", ev[:16])
            body = ev[16:16 + sz]
            if fmt != PLH_CLIP_FMT_TEXT or body != txt:
                failures.append(f"CLIP_EVENT TEXT mismatch: fmt={fmt} len={len(body)} expected={len(txt)}")
            else:
                print("clipboard TEXT round-trip ok")

        # 2) PNG image round-trip c2 -> c1
        png = make_1x1_png()
        hdr = struct.pack("<IIII", PLH_CLIP_FMT_PNG, len(png), 2, 0)
        rt, _ = c2.request(PLH_MSG_CLIP_SET, hdr + png)
        if rt != PLH_MSG_CLIP_SET:
            failures.append(f"CLIP_SET PNG failed: reply={rt:#x}")
        else:
            ev = c1.wait_event(PLH_MSG_CLIP_EVENT, timeout=4.0)
            fmt, sz, _cseq, _fl = struct.unpack("<IIII", ev[:16])
            body = ev[16:16 + sz]
            if fmt not in (PLH_CLIP_FMT_PNG, PLH_CLIP_FMT_DIB) or len(body) == 0:
                failures.append(f"CLIP_EVENT PNG invalid: fmt={fmt} len={len(body)}")
            elif fmt == PLH_CLIP_FMT_PNG and body != png:
                failures.append("CLIP_EVENT PNG payload bytes differed")
            else:
                print(f"clipboard PNG round-trip ok (received fmt={fmt}, {len(body)} bytes)")

        # 3) DIB image round-trip c1 -> c2
        dib = make_1x1_dib()
        hdr = struct.pack("<IIII", PLH_CLIP_FMT_DIB, len(dib), 3, 0)
        rt, _ = c1.request(PLH_MSG_CLIP_SET, hdr + dib)
        if rt != PLH_MSG_CLIP_SET:
            failures.append(f"CLIP_SET DIB failed: reply={rt:#x}")
        else:
            ev = c2.wait_event(PLH_MSG_CLIP_EVENT, timeout=4.0)
            fmt, sz, _cseq, _fl = struct.unpack("<IIII", ev[:16])
            body = ev[16:16 + sz]
            if fmt not in (PLH_CLIP_FMT_DIB, PLH_CLIP_FMT_PNG) or len(body) == 0:
                failures.append(f"CLIP_EVENT DIB invalid: fmt={fmt} len={len(body)}")
            elif fmt == PLH_CLIP_FMT_DIB and body != dib:
                failures.append("CLIP_EVENT DIB payload bytes differed")
            else:
                print(f"clipboard DIB round-trip ok (received fmt={fmt}, {len(body)} bytes)")
except Exception as e:
    failures.append(f"clipboard test exception: {e!r}")
finally:
    c1.close()
    c2.close()

# ---- Part B: ENC_EXTRADATA, ENC_RECONFIG_EX, and PLH_ENC_SRC_CAPTURE handoff ----
ce = Client("reg-cap-enc")
stream_id = 0
session_id = 0
held_slot = None
try:
    if not (ce.services & (1 << PLH_SVC_CAPTURE)):
        failures.append(f"PLH_SVC_CAPTURE not advertised in services={ce.services:#x}")
    elif not (ce.services & (1 << PLH_SVC_ENCODE)):
        failures.append(f"PLH_SVC_ENCODE not advertised in services={ce.services:#x}")
    else:
        out_id = 1
        rt, pl = ce.request(PLH_MSG_CAP_LIST_OUTPUTS)
        if rt == PLH_MSG_CAP_LIST_OUTPUTS and len(pl) >= 8 + 168:
            out_count, _ = struct.unpack("<II", pl[:8])
            if out_count >= 1:
                out_id = struct.unpack("<I", pl[8:12])[0]

        cap_open = struct.pack("<6I", out_id, PLH_CAP_BACKEND_TEST, 0, 30, 3, PLH_FMT_BGRA8)
        rt, pl = ce.request(PLH_MSG_CAP_OPEN, cap_open)
        assert rt == PLH_MSG_CAP_OPEN and len(pl) >= 136, f"CAP_OPEN failed: {rt:#x}"
        cst, stream_id, cw, ch = struct.unpack("<iIII", pl[:16])
        assert cst == 0 and stream_id != 0, f"CAP_OPEN status={cst}"

        ev = ce.wait_event(PLH_MSG_CAP_FRAME, timeout=5.0)
        f_sid, f_slot, frame_id, _pts, _rdy, fw, fh, _fstr, _ffmt, _ffl, _drp, _dc, _res = struct.unpack(
            "<IIQQQ8I", ev[:64]
        )
        assert f_sid == stream_id, f"unexpected stream_id {f_sid} != {stream_id}"
        held_slot = f_slot

        rt, cpl = ce.request(PLH_MSG_ENC_CAPS)
        assert rt == PLH_MSG_ENC_CAPS and len(cpl) >= 40, f"ENC_CAPS failed: {rt:#x}"
        _ecst, codecs = struct.unpack("<iI", cpl[:8])
        (in_fmts,) = struct.unpack("<I", cpl[32:36])
        assert codecs & (1 << PLH_ENC_CODEC_H264), f"H.264 not supported (codecs={codecs:#x})"
        in_fmt = PLH_FMT_BGRA8 if (in_fmts & (1 << PLH_FMT_BGRA8)) else PLH_FMT_NV12

        enc_open = struct.pack(
            "<15Ii4I",
            PLH_ENC_CODEC_H264, 0,
            fw, fh,
            60, 1,
            PLH_ENC_RC_CBR,
            4000000, 6000000, 0,
            0, 0, 0, 0,
            60,
            -1,
            0,
            in_fmt,
            2,
            0,
        )
        rt, epl = ce.request(PLH_MSG_ENC_OPEN, enc_open, timeout=10.0)
        assert rt == PLH_MSG_ENC_OPEN and len(epl) >= 152, f"ENC_OPEN failed: {rt:#x}"
        est, session_id, _isc, _istr, _ioff, _issz, out_off, out_sz, shm_sz, shm_raw, backend_raw = struct.unpack(
            "<iIIIQQQQQ64s32s", epl[:152]
        )
        assert est == 0 and session_id != 0, f"ENC_OPEN status={est}"
        shm_name = shm_raw.split(b"\0", 1)[0].decode("ascii")
        backend = backend_raw.split(b"\0", 1)[0].decode("ascii", errors="replace")

        # 1) PLH_MSG_ENC_EXTRADATA
        rt, xpl = ce.request(PLH_MSG_ENC_EXTRADATA, struct.pack("<II", session_id, 0))
        if rt != PLH_MSG_ENC_EXTRADATA or len(xpl) < 8:
            failures.append(f"ENC_EXTRADATA failed: reply={rt:#x} len={len(xpl)}")
        else:
            xnals = parse_annexb_nals(xpl)
            if 7 not in xnals or 8 not in xnals:
                failures.append(f"ENC_EXTRADATA missing SPS(7)/PPS(8): nals={xnals} len={len(xpl)}")
            else:
                print(f"ENC_EXTRADATA ok (backend={backend}, len={len(xpl)}, nals={xnals})")

        # 2) PLH_MSG_ENC_RECONFIG_EX (valid bitrate + fps, then invalid QP rejected)
        recfg_ok = struct.pack(
            "<8I",
            session_id,
            PLH_ENC_RECFG_BITRATE | PLH_ENC_RECFG_FPS,
            6000000, 8000000,
            30, 1,
            0, 0,
        )
        rt, _ = ce.request(PLH_MSG_ENC_RECONFIG_EX, recfg_ok)
        if rt != PLH_MSG_ENC_RECONFIG_EX:
            failures.append(f"ENC_RECONFIG_EX valid request failed: reply={rt:#x}")
        else:
            recfg_bad = struct.pack("<8I", session_id, PLH_ENC_RECFG_QP, 0, 0, 0, 0, 99, 99)
            rt_bad, pl_bad = ce.request(PLH_MSG_ENC_RECONFIG_EX, recfg_bad)
            bad_st = struct.unpack("<i", pl_bad[:4])[0] if (rt_bad == PLH_MSG_ERROR and len(pl_bad) >= 4) else None
            if rt_bad != PLH_MSG_ERROR or bad_st != PLH_E_INVAL:
                failures.append(f"ENC_RECONFIG_EX invalid QP not rejected with PLH_E_INVAL: reply={rt_bad:#x} st={bad_st}")
            else:
                print("ENC_RECONFIG_EX ok (bitrate+fps accepted, invalid QP rejected)")

        # 3) PLH_ENC_SRC_CAPTURE direct capture -> encode handoff
        f_req = struct.pack(
            "<8I3Q",
            session_id,
            PLH_ENC_SRC_CAPTURE,
            0,
            PLH_ENC_FRAME_F_FORCE_IDR,
            fw, fh,
            0,
            0,
            0,
            frame_id,
            123456,
        )
        rt, fpl = ce.request(PLH_MSG_ENC_FRAME, f_req, timeout=10.0)
        if rt != PLH_MSG_ENC_FRAME or len(fpl) < 48:
            err_msg = ""
            if rt == PLH_MSG_ERROR and len(fpl) >= 136:
                es = struct.unpack("<i", fpl[:4])[0]
                em = fpl[8:136].split(b"\0", 1)[0].decode(errors="replace")
                err_msg = f" (status={es}: {em})"
            failures.append(f"ENC_FRAME PLH_ENC_SRC_CAPTURE failed: reply={rt:#x}{err_msg}")
        else:
            fst, keyframe, fidx, fpts, fsize, enc_ns, up_ns = struct.unpack("<iI5Q", fpl[:48])
            if fst != 0 or keyframe != 1 or fpts != 123456 or fsize == 0 or fsize > out_sz:
                failures.append(
                    f"ENC_FRAME PLH_ENC_SRC_CAPTURE bad reply: st={fst} key={keyframe} pts={fpts} size={fsize}"
                )
            else:
                with open(os.path.join("/dev/shm", shm_name), "rb") as sf:
                    sf.seek(out_off)
                    pkt = sf.read(fsize)
                pnals = parse_annexb_nals(pkt)
                if not pnals or 5 not in pnals:
                    failures.append(f"ENC_FRAME PLH_ENC_SRC_CAPTURE bitstream missing IDR NAL(5): nals={pnals}")
                else:
                    print(
                        f"PLH_ENC_SRC_CAPTURE direct handoff ok "
                        f"(frame_id={frame_id:#x}, {fw}x{fh}, size={fsize} B, nals={pnals}, "
                        f"enc={enc_ns / 1e6:.2f} ms, upload={up_ns / 1e6:.2f} ms)"
                    )
except Exception as e:
    failures.append(f"capture/encode test exception: {e!r}")
finally:
    try:
        if held_slot is not None and stream_id:
            ce.send(PLH_MSG_CAP_RELEASE, struct.pack("<II", stream_id, held_slot))
        if session_id:
            ce.request(PLH_MSG_ENC_CLOSE, struct.pack("<II", session_id, 0), timeout=2.0)
        if stream_id:
            ce.request(PLH_MSG_CAP_CLOSE, struct.pack("<II", stream_id, 0), timeout=2.0)
    except Exception:
        pass
    ce.close()

if failures:
    for f in failures:
        print("FAIL:", f)
    sys.exit(1)
PY
); py_rc=$?
while IFS= read -r line; do [ -n "$line" ] && info "$line"; done <<<"$py_out"
if [ "$py_rc" -ne 0 ]; then
    errs+=("bridge protocol regressions failed (see details above)")
fi

# ---- 4. PLH_BRIDGE_PREFER_UNIX=1 under Wine ----
if [ -f "$PREFIX_DIR/system.reg" ]; then
    probe=""
    probe_args=()
    if [ -f "$B/tests/bridge-probe.exe" ]; then
        probe="$B/tests/bridge-probe.exe"
    elif [ -f "$B/plh-captest.exe" ]; then
        probe="$B/plh-captest.exe"
        probe_args=(-b test -n 10 -q)
    fi
    if [ -n "$probe" ]; then
        pe_out=$( ( export PLH_BRIDGE_DIR="$rd" PLH_BRIDGE_PREFER_UNIX=1 PE_TIMEOUT=60; run_pe "$probe" "${probe_args[@]}" ) 2>"$TMPD/bridge-reg-pe.err"); pe_rc=$?
        if [ "$pe_rc" -eq 0 ]; then
            info "PLH_BRIDGE_PREFER_UNIX=1 ($(basename "$probe")) connected cleanly under Wine"
        else
            errs+=("PLH_BRIDGE_PREFER_UNIX=1 ($(basename "$probe")) failed rc=$pe_rc: $(tail -3 "$TMPD/bridge-reg-pe.err" | tr '\n' ' ')")
        fi
    else
        info "PE bridge probe not built (neither build/bridge/tests/bridge-probe.exe nor build/bridge/plh-captest.exe); skipped Wine check"
    fi
else
    info "dedicated Wine prefix missing ($PREFIX_DIR); skipped PLH_BRIDGE_PREFER_UNIX=1 Wine check"
fi

kill -0 "$bp" 2>/dev/null || errs+=("private plh-bridge died during regression suite")

if [ ${#errs[@]} -gt 0 ]; then
    printf '  # - %s\n' "${errs[@]}"
    fail "${#errs[@]} regression(s): ${errs[0]}"
fi
pass "systemd supervision, Arch .install hook, native clipboard service, encode extensions/direct handoff, and PE PLH_BRIDGE_PREFER_UNIX=1 verified"
