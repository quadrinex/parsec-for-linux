"""Lightweight native AF_UNIX client for plh-bridge (used by parsec-tray for live controls).

No Qt or third-party dependencies. Speaks the exact plh_proto.h wire format.
"""
import os
import socket
import struct

PLH_PROTO_MAGIC = 0x42484C50
PLH_PROTO_VERSION_MAJOR = 1
PLH_PROTO_VERSION_MINOR = 0
PLH_MSG_HELLO = 0x0001
PLH_MSG_ERROR = 0x0002
PLH_MSG_INPUT_SET_PERMS = 0x0304
PLH_MSG_INPUT_GET_PERMS = 0x0305
PLH_CLIENT_TOOL = 0
PLH_F_REPLY = 0x0001

PLH_IPERM_KEYBOARD = 0x01
PLH_IPERM_MOUSE = 0x02
PLH_IPERM_GAMEPAD = 0x04
PLH_IPERM_ALL = PLH_IPERM_KEYBOARD | PLH_IPERM_MOUSE | PLH_IPERM_GAMEPAD

_HDR_FMT = "<IHHII"  # magic, type, flags, size, seq (16 bytes)
_HELLO_FMT = "<HHIII32s64s"  # 112 bytes
_HELLO_REPLY_FMT = "<iHHIIQII"  # 32 bytes
_PERMS_FMT = "<II"  # 8 bytes


def bridge_sock_path():
    d = os.environ.get("PLH_BRIDGE_DIR")
    if d:
        return os.path.join(d, "bridge.sock")
    rd = os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
    return os.path.join(rd, "plh-bridge", "bridge.sock")


def _recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise OSError("bridge closed connection")
        buf.extend(chunk)
    return bytes(buf)


def _call(msg_type, payload=b"", sock_path=None, timeout=0.6):
    path = sock_path or bridge_sock_path()
    sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    sock.settimeout(timeout)
    try:
        sock.connect(path)
        name = b"parsec-tray\0".ljust(64, b"\0")
        hello = struct.pack(
            _HELLO_FMT,
            PLH_PROTO_VERSION_MAJOR,
            PLH_PROTO_VERSION_MINOR,
            PLH_CLIENT_TOOL,
            os.getpid(),
            0,
            b"\0" * 32,
            name,
        )
        sock.sendall(struct.pack(_HDR_FMT, PLH_PROTO_MAGIC, PLH_MSG_HELLO, 0, len(hello), 1) + hello)
        magic, rtype, _flags, rsize, _seq = struct.unpack(_HDR_FMT, _recv_exact(sock, 16))
        if magic != PLH_PROTO_MAGIC or rsize > (1 << 20):
            raise OSError("bad hello header")
        body = _recv_exact(sock, rsize) if rsize else b""
        if rtype != PLH_MSG_HELLO or len(body) < 32:
            raise OSError(f"hello failed (type=0x{rtype:04x})")
        status = struct.unpack_from("<i", body, 0)[0]
        if status != 0:
            raise OSError(f"hello status {status}")

        sock.sendall(struct.pack(_HDR_FMT, PLH_PROTO_MAGIC, msg_type, 0, len(payload), 2) + payload)
        while True:
            magic, rtype, flags, rsize, seq = struct.unpack(_HDR_FMT, _recv_exact(sock, 16))
            if magic != PLH_PROTO_MAGIC or rsize > (1 << 20):
                raise OSError("bad reply header")
            body = _recv_exact(sock, rsize) if rsize else b""
            if (flags & PLH_F_REPLY) and seq == 2:
                if rtype == PLH_MSG_ERROR and len(body) >= 8:
                    err_st = struct.unpack_from("<i", body, 0)[0]
                    err_msg = body[8:].split(b"\0", 1)[0].decode("utf-8", errors="replace")
                    raise OSError(f"bridge error {err_st}: {err_msg}")
                return body
    finally:
        sock.close()


def mask_to_dict(mask):
    return {
        "keyboard": bool(mask & PLH_IPERM_KEYBOARD),
        "mouse": bool(mask & PLH_IPERM_MOUSE),
        "gamepad": bool(mask & PLH_IPERM_GAMEPAD),
    }


def dict_to_mask(keyboard=True, mouse=True, gamepad=True):
    m = 0
    if keyboard:
        m |= PLH_IPERM_KEYBOARD
    if mouse:
        m |= PLH_IPERM_MOUSE
    if gamepad:
        m |= PLH_IPERM_GAMEPAD
    return m


def get_input_perms(sock_path=None):
    """Returns {'keyboard': bool, 'mouse': bool, 'gamepad': bool} or None if bridge unavailable."""
    try:
        body = _call(PLH_MSG_INPUT_GET_PERMS, b"", sock_path=sock_path)
        if len(body) < 8:
            return None
        mask, _ = struct.unpack(_PERMS_FMT, body[:8])
        return mask_to_dict(mask)
    except OSError:
        return None


def set_input_perms(keyboard=True, mouse=True, gamepad=True, sock_path=None):
    """Sets live host input permissions on plh-bridge. Returns updated dict or None on error."""
    mask = dict_to_mask(keyboard=keyboard, mouse=mouse, gamepad=gamepad)
    try:
        body = _call(PLH_MSG_INPUT_SET_PERMS, struct.pack(_PERMS_FMT, mask, 0), sock_path=sock_path)
        if len(body) < 8:
            return None
        rmask, _ = struct.unpack(_PERMS_FMT, body[:8])
        return mask_to_dict(rmask)
    except OSError:
        return None
