#!/usr/bin/env python3
"""Local attacks against a PRIVATE plh-bridge instance (never the user's).
  bridge_attack.py <runtime_dir> <case>
Cases:
  garbage | hugesize | prehello | badtoken | halfmsg | preauth_oversize |
  ping_oversize | unix_ping | enc_uv_overflow | flood N [hold]
Prints a result line; exit code 0 if the behavior is safe, 1 otherwise."""
import os
import resource
import socket
import struct
import sys
import time

if len(sys.argv) < 3:
    print("usage: bridge_attack.py <runtime_dir> <case>", file=sys.stderr)
    sys.exit(2)

rd, case = sys.argv[1], sys.argv[2]
port = int(open(os.path.join(rd, "port")).read().strip())
sock_path = os.path.join(rd, "bridge.sock")

MAGIC = 0x42484C50
PLH_MAX_PAYLOAD = 1 << 20
PLH_F_REPLY = 0x0001
PLH_F_EVENT = 0x0002

PLH_MSG_HELLO = 0x0001
PLH_MSG_ERROR = 0x0002
PLH_MSG_PING = 0x0003
PLH_MSG_ENC_OPEN = 0x0202
PLH_MSG_ENC_FRAME = 0x0203
PLH_MSG_ENC_CLOSE = 0x0205

PLH_SVC_ENCODE = 0x02
PLH_FMT_NV12 = 5
PLH_ENC_CODEC_H264 = 0
PLH_ENC_RC_CQP = 0
PLH_ENC_SRC_SLOT = 0

PLH_E_AUTH = -3
PLH_E_INVAL = -5


def conn():
    return socket.create_connection(("127.0.0.1", port), timeout=3)


def unix_conn(timeout=3.0):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    s.connect(sock_path)
    return s


def read_token():
    with open(os.path.join(rd, "token"), "rb") as f:
        return f.read(32)


def recv_exact(s, n, wait=2.0):
    s.settimeout(wait)
    buf = bytearray()
    while len(buf) < n:
        try:
            chunk = s.recv(n - len(buf))
        except (ConnectionResetError, BrokenPipeError, socket.timeout):
            break
        if not chunk:
            break
        buf.extend(chunk)
    return bytes(buf)


def closed_by_peer(s, wait=2.0):
    s.settimeout(wait)
    try:
        while True:
            d = s.recv(65536)
            if not d:
                return True
    except (ConnectionResetError, BrokenPipeError):
        return True
    except socket.timeout:
        return False


def hdr(t, size, seq=1, flags=0):
    return struct.pack("<IHHII", MAGIC, t, flags, size, seq)


def recv_msg(s, wait=3.0):
    raw_h = recv_exact(s, 16, wait=wait)
    if len(raw_h) != 16:
        return None
    magic, mtype, flags, size, seq = struct.unpack("<IHHII", raw_h)
    if magic != MAGIC or size > PLH_MAX_PAYLOAD:
        return None
    payload = recv_exact(s, size, wait=wait) if size else b""
    if len(payload) != size:
        return None
    return (mtype, flags, seq, payload)


def recv_reply(s, want_seq, wait=3.0):
    deadline = time.monotonic() + wait
    while True:
        rem = deadline - time.monotonic()
        if rem <= 0:
            return None
        msg = recv_msg(s, wait=rem)
        if msg is None:
            return None
        mtype, flags, seq, payload = msg
        if (flags & PLH_F_REPLY) and seq == want_seq:
            return msg


def send_hello(s, use_token=False, name=b"attack"):
    tok = read_token() if use_token else (b"\0" * 32)
    hello = struct.pack("<HHIII", 1, 0, 6, os.getpid(), 0) + tok.ljust(32, b"\0")[:32] + name.ljust(64, b"\0")[:64]
    s.sendall(hdr(PLH_MSG_HELLO, len(hello), seq=1) + hello)
    rep = recv_reply(s, 1, wait=3.0)
    if rep is None:
        return None, 0
    mtype, _flags, _seq, payload = rep
    if mtype != PLH_MSG_HELLO or len(payload) < 32:
        return None, 0
    st, _vmaj, _vmin, services, _cid, _dtime, _uid, _res = struct.unpack("<iHHIIQII", payload[:32])
    return st, services


def check_ping(s, seq=2, data=b"alive"):
    try:
        s.sendall(hdr(PLH_MSG_PING, len(data), seq=seq) + data)
    except OSError:
        return False
    rep = recv_reply(s, seq, wait=3.0)
    if rep is None:
        return False
    mtype, _flags, _seq, payload = rep
    if mtype != PLH_MSG_PING or len(payload) != 8 + len(data):
        return False
    (dtime,) = struct.unpack("<Q", payload[:8])
    return dtime > 0 and payload[8:] == data


def check_unix_alive():
    try:
        with unix_conn(timeout=3.0) as u:
            st, _svcs = send_hello(u, use_token=False, name=b"unix-check")
            return st == 0 and check_ping(u, seq=2, data=b"unix-ok")
    except OSError:
        return False


if case == "garbage":
    s = conn()
    s.sendall(os.urandom(4096))
    r = closed_by_peer(s)
    s.close()
    print(f"garbage: connection closed={r}")
    sys.exit(0 if r else 1)

if case == "hugesize":
    s = conn()
    s.sendall(hdr(PLH_MSG_HELLO, 0xFFFFFFFF))
    r = closed_by_peer(s)
    s.close()
    print(f"size 0xFFFFFFFF: connection closed={r}")
    sys.exit(0 if r else 1)

if case == "prehello":
    s = conn()
    s.sendall(hdr(PLH_MSG_PING, 8) + b"x" * 8)
    r = closed_by_peer(s)
    s.close()
    print(f"PING before HELLO: connection closed={r}")
    sys.exit(0 if r else 1)

if case == "badtoken":
    s = conn()
    hello = struct.pack("<HHIII", 1, 0, 6, os.getpid(), 0) + os.urandom(32) + b"attack".ljust(64, b"\0")
    s.sendall(hdr(PLH_MSG_HELLO, len(hello)) + hello)
    d = recv_exact(s, 48, wait=2.0)
    r = closed_by_peer(s)
    s.close()
    if len(d) == 48:
        st, _vmaj, _vmin, services, cid, dtime, uid, res = struct.unpack("<iHHIIQII", d[16:48])
        leaked = (services != 0 or cid != 0 or dtime != 0 or uid != 0 or res != 0)
    else:
        st, leaked = None, True
    print(f"wrong token: status={st} closed={r} response_bytes={len(d)} leaked={leaked}")
    sys.exit(0 if (st == PLH_E_AUTH and r and not leaked) else 1)

if case == "halfmsg":
    s = conn()
    s.sendall(hdr(PLH_MSG_HELLO, 112) + b"\0" * 10)
    s.close()
    print("half message then close: sent")
    sys.exit(0)

if case == "preauth_oversize":
    s = conn()
    try:
        s.sendall(hdr(PLH_MSG_HELLO, 65536, seq=1) + b"\0" * 16)
    except OSError:
        pass
    r = closed_by_peer(s, wait=2.0)
    s.close()
    alive = check_unix_alive()
    print(f"pre-auth oversize (65536 B): closed={r} daemon_alive={alive}")
    sys.exit(0 if (r and alive) else 1)

if case == "ping_oversize":
    # Case 1: payload = PLH_MAX_PAYLOAD - 4 so sizeof(plh_pong) + size > PLH_MAX_PAYLOAD
    s1 = conn()
    st1, _ = send_hello(s1, use_token=True, name=b"ping-near-max")
    if st1 != 0:
        s1.close()
        print(f"ping_oversize: auth failed ({st1})")
        sys.exit(1)
    near_max = PLH_MAX_PAYLOAD - 4
    try:
        s1.sendall(hdr(PLH_MSG_PING, near_max, seq=2) + (b"A" * near_max))
        rep1 = recv_reply(s1, 2, wait=4.0)
    except OSError:
        rep1 = None
    if rep1 is not None:
        mtype1, _fl1, _sq1, pl1 = rep1
        err_st = struct.unpack("<i", pl1[:4])[0] if (mtype1 == PLH_MSG_ERROR and len(pl1) >= 4) else None
        near_ok = (mtype1 == PLH_MSG_ERROR and err_st == PLH_E_INVAL)
        same_conn_ok = check_ping(s1, seq=3, data=b"still-up")
    else:
        err_st = None
        near_ok = closed_by_peer(s1, wait=1.0)
        same_conn_ok = True
    s1.close()

    # Case 2: payload = PLH_MAX_PAYLOAD + 1 -> must disconnect cleanly
    s2 = conn()
    st2, _ = send_hello(s2, use_token=True, name=b"ping-over-max")
    if st2 != 0:
        s2.close()
        print(f"ping_oversize: second auth failed ({st2})")
        sys.exit(1)
    try:
        s2.sendall(hdr(PLH_MSG_PING, PLH_MAX_PAYLOAD + 1, seq=2) + (b"B" * 64))
    except OSError:
        pass
    over_closed = closed_by_peer(s2, wait=2.0)
    s2.close()

    alive = check_unix_alive()
    print(f"ping_oversize: near_max_err={err_st} near_ok={near_ok} same_conn_ping={same_conn_ok} "
          f"over_max_closed={over_closed} daemon_alive={alive}")
    sys.exit(0 if (near_ok and same_conn_ok and over_closed and alive) else 1)

if case == "unix_ping":
    ok = check_unix_alive()
    print(f"unix HELLO+PING: ok={ok}")
    sys.exit(0 if ok else 1)

if case == "enc_uv_overflow":
    s = unix_conn(timeout=4.0)
    st, svcs = send_hello(s, use_token=False, name=b"enc-uv-attack")
    if st != 0:
        s.close()
        print(f"enc_uv_overflow: HELLO failed ({st})")
        sys.exit(1)
    session_id = 1
    stride = 512
    opened = False
    if svcs & (1 << PLH_SVC_ENCODE):
        enc_open = struct.pack(
            "<15Ii4I",
            PLH_ENC_CODEC_H264, 0,
            320, 240,
            30, 1,
            PLH_ENC_RC_CQP,
            0, 0, 0,
            26, 26, 0, 0,
            60,
            -1,
            0,
            PLH_FMT_NV12,
            2,
            0,
        )
        s.sendall(hdr(PLH_MSG_ENC_OPEN, len(enc_open), seq=2) + enc_open)
        orep = recv_reply(s, 2, wait=5.0)
        if orep is not None and orep[0] == PLH_MSG_ENC_OPEN and len(orep[3]) >= 16:
            ost, sid, _sc, istr = struct.unpack("<iIII", orep[3][:16])
            if ost == 0 and sid != 0:
                session_id = sid
                stride = istr
                opened = True
    frame_req = struct.pack(
        "<8I3Q",
        session_id,
        PLH_ENC_SRC_SLOT,
        0,
        0,
        320, 240,
        stride,
        PLH_FMT_NV12,
        0xFFFFFFFFFFFFFFF0,
        0,
        1,
    )
    try:
        s.sendall(hdr(PLH_MSG_ENC_FRAME, len(frame_req), seq=3) + frame_req)
        frep = recv_reply(s, 3, wait=4.0)
    except OSError:
        frep = None
    rejected = False
    f_status = None
    if frep is None:
        rejected = closed_by_peer(s, wait=1.0)
    elif frep[0] == PLH_MSG_ERROR and len(frep[3]) >= 4:
        (f_status,) = struct.unpack("<i", frep[3][:4])
        rejected = (f_status < 0) and (not opened or f_status == PLH_E_INVAL)
    if opened and frep is not None:
        try:
            s.sendall(hdr(PLH_MSG_ENC_CLOSE, 8, seq=4) + struct.pack("<II", session_id, 0))
            recv_reply(s, 4, wait=2.0)
        except OSError:
            pass
    s.close()
    alive = check_unix_alive()
    print(f"enc_uv_overflow: session_opened={opened} status={f_status} rejected={rejected} daemon_alive={alive}")
    sys.exit(0 if (rejected and alive) else 1)

if case == "flood":
    n = int(sys.argv[3])
    hold = float(sys.argv[4]) if len(sys.argv) > 4 else 5
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (min(hard, n + 256), hard))
    socks = []
    for _ in range(n):
        try:
            x = socket.socket()
            x.setblocking(True)
            x.settimeout(1)
            x.connect(("127.0.0.1", port))
            socks.append(x)
        except OSError as e:
            print(f"flood: failed at connection {len(socks)+1} : {e!r}", flush=True)
            break
    print(f"flood: {len(socks)} idle unauthenticated TCP connections opened, held {hold}s", flush=True)
    time.sleep(hold)
    for x in socks:
        x.close()
    sys.exit(0)

print(f"unknown case: {case}", file=sys.stderr)
sys.exit(2)
