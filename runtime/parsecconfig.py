"""Read/write Parsec's AppData/Roaming/Parsec/config.json (including hidden/advanced settings)
and optional Parsec for Teams Guest Access Invite REST API helper.

No Qt here: imports cleanly without a display.
"""
import getpass
import json
import os
import re
import shutil
import tempfile
import urllib.error
import urllib.parse
import urllib.request
from pathlib import Path

import plhconfig

DEFAULT_HEADER = (
    "See https://parsec.app/config for documentation and example. "
    "JSON must be valid before saving or file be will be erased."
)

# Curated catalog of official and hidden Parsec config.json settings.
# Tuple fields: (key, section, label, kind, default, meta, hidden, description)
#   kind: "int" | "bool" | "str" | "choice"
#   meta: (min, max) for int; list of (value, display_label) for choice; None otherwise.
KNOWN_SETTINGS = [
    # --- Encoder ---
    ("encoder_bitrate", "Encoder", "Max bitrate (Mbps)", "int", 10, (1, 500), False,
     "Maximum streaming bandwidth limit in Mbps."),
    ("encoder_fps", "Encoder", "Target FPS", "int", 60, (1, 240), False,
     "Target capture and encode framerate (0 = monitor refresh rate)."),
    ("encoder_h265", "Encoder", "Prefer H.265 / HEVC", "bool", False, None, False,
     "Use H.265/HEVC instead of H.264 when supported by client."),
    ("encoder_min_bitrate", "Encoder", "Minimum bitrate (Mbps)", "int", 1, (0, 200), True,
     "Hidden: floor bitrate under congestion (Mbps)."),
    ("encoder_min_qp", "Encoder", "Minimum QP (quality floor)", "int", 5, (0, 51), True,
     "Hidden: lower = sharper image (default 5; very low values can raise latency)."),
    ("encoder_max_qp", "Encoder", "Maximum QP (quality ceiling)", "int", 42, (1, 51), True,
     "Hidden: upper quantization limit during heavy motion."),
    ("encoder_vbv_max", "Encoder", "VBV max burst (Kbps)", "int", 0, (0, 65536), True,
     "Hidden: video buffer verifier max burst (0 = Parsec default, e.g. 1024-4096 for high-motion)."),
    ("encoder_vbv_size", "Encoder", "VBV buffer size", "int", 0, (0, 65536), True,
     "Hidden: VBV buffer size override (0 = Parsec default)."),
    ("host_full_fps", "Encoder", "Force constant full FPS", "bool", False, None, True,
     "Hidden: keep encoding at full FPS even when the desktop image is static."),
    ("encoder_constant_fps", "Encoder", "Constant FPS mode", "bool", False, None, True,
     "Hidden: avoid dropping duplicate frames on static screens."),
    ("encoder_zero_copy", "Encoder", "Encoder zero-copy hint", "bool", False, None, True,
     "Hidden: request zero-copy encoder submission when supported."),

    # --- Host & Session ---
    ("app_host", "Host", "Enable hosting", "choice", 1, [(1, "Enabled (1)"), (0, "Disabled (0)")], False,
     "Allow remote connections to this computer."),
    ("host_name", "Host", "Host display name", "str", "", None, False,
     "Custom host name shown in Parsec (leave empty for default; avoid spaces)."),
    ("server_resolution_x", "Host", "Stream width override (px)", "int", 0, (0, 65535), False,
     "0 = match client, 65535 = keep host resolution, or explicit width in px."),
    ("server_resolution_y", "Host", "Stream height override (px)", "int", 0, (0, 65535), False,
     "0 = match client, 65535 = keep host resolution, or explicit height in px."),
    ("server_max_clients", "Host", "Max concurrent guests", "int", 20, (1, 64), True,
     "Hidden: maximum simultaneous guest connections allowed."),
    ("host_gamepad_type", "Host", "Virtual gamepad type", "choice", 1,
     [(1, "Xbox 360 (1)"), (2, "DualShock 4 (2)")], False,
     "Controller type emulated for remote players."),
    ("host_gamepad_mode", "Host", "Gamepad driver mode", "choice", 1,
     [(1, "ViGEm (1, required on Linux)"), (0, "Virtual USB (0)")], True,
     "Hidden: 1 uses ViGEm (plh-vigem.sys on Linux)."),
    ("host_audio_cancel", "Host", "Echo cancellation", "bool", False, None, False,
     "Cancel guest voice echo from host audio."),
    ("host_audio_bitrate", "Host", "Audio bitrate (Kbps)", "int", 128, (32, 512), True,
     "Hidden: Opus audio bitrate in Kbps (0 = default)."),
    ("app_flags", "Host", "Parsec app_flags bitmask", "int", 1, (0, 65535), True,
     "Hidden: internal Parsec application flags."),

    # --- Network ---
    ("network_server_start_port", "Network", "Host start UDP port", "int", 0, (0, 65535), False,
     "First UDP port used by host (0 = automatic)."),
    ("network_client_start_port", "Network", "Client start UDP port", "int", 0, (0, 65535), False,
     "First UDP port used by client (0 = automatic)."),
    ("network_try_lan", "Network", "Try direct LAN connection", "bool", True, None, False,
     "Prefer direct local network path when available."),
    ("network_upnp", "Network", "UPnP port forwarding", "bool", True, None, False,
     "Use UPnP for NAT traversal."),
    ("app_lan_quality", "Network", "LAN quality bias", "int", 0, (0, 100), True,
     "Hidden: quality/congestion bias on LAN links (0 = default)."),
    ("network_ipv6", "Network", "Prefer IPv6", "bool", True, None, True,
     "Hidden: allow/prefer IPv6 transport."),
]

KNOWN_BY_KEY = {row[0]: row for row in KNOWN_SETTINGS}
_KEY_RE = re.compile(r"^[A-Za-z0-9_.-]+$")


def parsec_dir():
    user = os.environ.get("USER") or getpass.getuser()
    return plhconfig.data_dir() / "prefix/drive_c/users" / user / "AppData/Roaming/Parsec"


def config_json_path():
    return parsec_dir() / "config.json"


def read_config(path=None):
    """Returns (header_str, {key: value}) from Parsec's config.json.

    Parsec stores entries as {"key": {"value": X}}. Any extra per-entry metadata
    is preserved on write via read_raw_config().
    """
    header, raw = read_raw_config(path)
    flat = {}
    for k, entry in raw.items():
        if isinstance(entry, dict) and "value" in entry:
            flat[k] = entry["value"]
        else:
            flat[k] = entry
    return header, flat


def read_raw_config(path=None):
    """Returns (header_str, raw_dict) preserving exact entry wrapper objects."""
    p = Path(path) if path is not None else config_json_path()
    try:
        data = json.loads(p.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return DEFAULT_HEADER, {}
    if isinstance(data, list) and len(data) >= 2 and isinstance(data[1], dict):
        hdr = data[0] if isinstance(data[0], str) else DEFAULT_HEADER
        return hdr, dict(data[1])
    if isinstance(data, dict):
        return DEFAULT_HEADER, dict(data)
    return DEFAULT_HEADER, {}


def write_config(updates, removals=(), path=None):
    """Atomically updates keys in Parsec's config.json, preserving untouched keys and formatting.

    Creates a `.bak` backup before replacing so Parsec's strict JSON parser can never lose settings.
    """
    p = Path(path) if path is not None else config_json_path()
    for k in list(updates.keys()) + list(removals):
        if not isinstance(k, str) or not _KEY_RE.fullmatch(k):
            raise ValueError(f"invalid Parsec config key: {k!r}")

    header, raw = read_raw_config(p)
    for k in removals:
        raw.pop(k, None)
    for k, v in updates.items():
        if not isinstance(v, (bool, int, float, str)):
            raise ValueError(f"unsupported value type for {k}: {type(v).__name__}")
        existing = raw.get(k)
        if isinstance(existing, dict):
            entry = dict(existing)
            entry["value"] = v
            raw[k] = entry
        else:
            raw[k] = {"value": v}

    payload = [header, raw]
    text = json.dumps(payload, indent=2, sort_keys=False) + "\n"
    # Re-parse to guarantee strict valid JSON before touching disk.
    json.loads(text)

    p.parent.mkdir(parents=True, exist_ok=True)
    if p.exists():
        try:
            shutil.copy2(p, p.with_suffix(".json.bak"))
        except OSError:
            pass
    fd, tmp = tempfile.mkstemp(dir=p.parent, prefix=".config.json.")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(text)
        os.replace(tmp, p)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise
    return p


def parse_typed_value(text, kind):
    """Parses a UI string into int / bool / str."""
    if kind == "bool":
        s = str(text).strip().lower()
        if s in ("1", "true", "yes", "on"):
            return True
        if s in ("0", "false", "no", "off"):
            return False
        raise ValueError(f"invalid boolean: {text!r}")
    if kind == "int":
        return int(str(text).strip(), 10)
    return str(text)


# ---- Optional official Parsec for Teams Guest Access Invites REST API ----

TEAMS_API_BASE = "https://api.parsec.app/v1"


def _teams_request(api_key, method, endpoint, body=None, timeout=10):
    if not api_key or not api_key.strip():
        raise ValueError("Teams API key is required")
    url = TEAMS_API_BASE + endpoint
    data = json.dumps(body).encode("utf-8") if body is not None else None
    headers = {
        "Authorization": f"Bearer {api_key.strip()}",
        "Accept": "application/json",
    }
    if data is not None:
        headers["Content-Type"] = "application/json"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            raw = resp.read().decode("utf-8", errors="replace")
            return json.loads(raw) if raw.strip() else {}
    except urllib.error.HTTPError as e:
        detail = e.read().decode("utf-8", errors="replace").strip()
        raise RuntimeError(f"HTTP {e.code}: {detail or e.reason}") from e
    except urllib.error.URLError as e:
        raise RuntimeError(f"Network error: {e.reason}") from e


def teams_list_invites(api_key, team_id, limit=25):
    tid = urllib.parse.quote(str(team_id).strip(), safe="")
    if not tid:
        raise ValueError("Team ID is required")
    return _teams_request(api_key, "GET", f"/teams/{tid}/guest-access-invites?limit={int(limit)}")


def teams_create_invite(api_key, team_id, computer_id, expires_minutes=60, guest_email=""):
    tid = urllib.parse.quote(str(team_id).strip(), safe="")
    if not tid:
        raise ValueError("Team ID is required")
    body = {"duration_minutes": max(5, int(expires_minutes))}
    if str(computer_id).strip():
        body["computer_id"] = str(computer_id).strip()
    if str(guest_email).strip():
        body["email"] = str(guest_email).strip()
    return _teams_request(api_key, "POST", f"/teams/{tid}/guest-access-invites", body=body)


def teams_delete_invite(api_key, team_id, invite_id):
    tid = urllib.parse.quote(str(team_id).strip(), safe="")
    iid = urllib.parse.quote(str(invite_id).strip(), safe="")
    if not tid or not iid:
        raise ValueError("Team ID and Invite ID are required")
    return _teams_request(api_key, "DELETE", f"/teams/{tid}/guest-access-invites/{iid}")


# ---- Parsec hotkey.json (MTY_Mod bitmask + USB HID Usage Page 0x07 keycodes) ----

MTY_MOD_LSHIFT = 0x0001
MTY_MOD_RSHIFT = 0x0002
MTY_MOD_LCTRL = 0x0040
MTY_MOD_RCTRL = 0x0080
MTY_MOD_LALT = 0x0100
MTY_MOD_RALT = 0x0200
MTY_MOD_LWIN = 0x0400
MTY_MOD_RWIN = 0x0800

# (action_id, category, label, default_mod, default_key, default_global, description)
KNOWN_HOTKEYS = [
    ("accept_all", "Host", "Accept all guests", MTY_MOD_LCTRL, 58, True,
     "Approve all pending incoming guest connection requests (default Ctrl+F1)."),
    ("kick_all", "Host", "Kick all guests", MTY_MOD_LCTRL, 60, True,
     "Disconnect all currently connected guests (default Ctrl+F3)."),
    ("ignore", "Host", "Ignore / Reject pending", 0, 0, False,
     "Ignore or reject pending incoming guest requests (unbound by default)."),
    ("menu", "Client", "Toggle overlay menu", MTY_MOD_LCTRL | MTY_MOD_LSHIFT, 16, False,
     "Open or close the Parsec overlay menu (default Ctrl+Shift+M)."),
    ("chat", "Client", "Toggle chat", MTY_MOD_LCTRL | MTY_MOD_LSHIFT, 6, False,
     "Open or close the Parsec chat drawer (default Ctrl+Shift+C)."),
    ("display", "Client", "Switch display", MTY_MOD_LCTRL | MTY_MOD_LSHIFT, 7, False,
     "Cycle to the next host display (default Ctrl+Shift+D)."),
    ("immersive", "Client", "Immersive mode", MTY_MOD_LCTRL | MTY_MOD_LSHIFT, 12, False,
     "Pass system shortcuts like Alt+Tab / Super to the host (default Ctrl+Shift+I)."),
    ("window_mode", "Client", "Windowed / Fullscreen", MTY_MOD_LCTRL | MTY_MOD_LSHIFT, 26, False,
     "Switch between fullscreen and windowed mode (default Ctrl+Shift+W)."),
    ("screen", "Client", "Screen / Screenshot", MTY_MOD_LCTRL | MTY_MOD_LSHIFT, 22, False,
     "Capture screenshot or screen action (default Ctrl+Shift+S)."),
    ("pen", "Client", "Pen / Tablet mode", MTY_MOD_LCTRL | MTY_MOD_LSHIFT, 19, False,
     "Toggle drawing tablet / pen input passthrough (default Ctrl+Shift+P)."),
    ("detach", "Client", "Detach cursor / focus", MTY_MOD_LCTRL | MTY_MOD_LALT, 29, False,
     "Release captured mouse and keyboard focus (default Ctrl+Alt+Z)."),
    ("disconnect", "Client", "Disconnect session", MTY_MOD_LCTRL | MTY_MOD_LALT, 53, False,
     "Disconnect from the remote host (default Ctrl+Alt+`)."),
    ("sas", "Client", "Send Ctrl+Alt+Del (SAS)", MTY_MOD_LCTRL | MTY_MOD_LALT, 77, False,
     "Send Secure Attention Sequence (Ctrl+Alt+Del) (default Ctrl+Alt+End)."),
]

KNOWN_HOTKEYS_BY_ID = {row[0]: row for row in KNOWN_HOTKEYS}

# USB HID Usage ID (Page 0x07) -> (display_label, winctl_token)
HID_TO_KEY = {}
for _i in range(26):
    _ch = chr(ord("A") + _i)
    HID_TO_KEY[4 + _i] = (_ch, _ch.lower())
for _i in range(9):
    _d = str(_i + 1)
    HID_TO_KEY[30 + _i] = (_d, _d)
HID_TO_KEY[39] = ("0", "0")
HID_TO_KEY.update({
    40: ("Enter", "enter"),
    41: ("Esc", "esc"),
    42: ("Backspace", "backspace"),
    43: ("Tab", "tab"),
    44: ("Space", "space"),
    45: ("-", "minus"),
    46: ("=", "equal"),
    47: ("[", "lbracket"),
    48: ("]", "rbracket"),
    49: ("\\", "backslash"),
    51: (";", "semicolon"),
    52: ("'", "apostrophe"),
    53: ("`", "grave"),
    54: (",", "comma"),
    55: (".", "period"),
    56: ("/", "slash"),
    70: ("PrintScreen", "printscreen"),
    73: ("Insert", "insert"),
    74: ("Home", "home"),
    75: ("PageUp", "pageup"),
    76: ("Delete", "delete"),
    77: ("End", "end"),
    78: ("PageDown", "pagedown"),
    79: ("Right", "right"),
    80: ("Left", "left"),
    81: ("Down", "down"),
    82: ("Up", "up"),
})
for _i in range(12):
    HID_TO_KEY[58 + _i] = (f"F{_i + 1}", f"f{_i + 1}")
for _i in range(12):
    HID_TO_KEY[104 + _i] = (f"F{_i + 13}", f"f{_i + 13}")

WINCTL_TOKEN_TO_HID = {tok: hid for hid, (_disp, tok) in HID_TO_KEY.items()}
WINCTL_TOKEN_TO_HID.update({"return": 40, "escape": 41, "backtick": 53, "del": 76, "pgup": 75, "pgdn": 78})


def hotkey_json_path():
    return parsec_dir() / "hotkey.json"


def hotkey_to_str(mod, key):
    """Formats a Parsec (mod, hid_key) pair into human-readable text like 'Ctrl+F1'."""
    if not key:
        return "(Unbound)"
    parts = []
    if mod & (MTY_MOD_LCTRL | MTY_MOD_RCTRL):
        parts.append("Ctrl")
    if mod & (MTY_MOD_LALT | MTY_MOD_RALT):
        parts.append("Alt")
    if mod & (MTY_MOD_LSHIFT | MTY_MOD_RSHIFT):
        parts.append("Shift")
    if mod & (MTY_MOD_LWIN | MTY_MOD_RWIN):
        parts.append("Super")
    disp = HID_TO_KEY.get(int(key), (f"Key#{int(key)}", ""))[0]
    parts.append(disp)
    return "+".join(parts)


def hotkey_to_winctl(mod, key):
    """Converts a Parsec (mod, hid_key) pair into a winctl.exe combo like 'ctrl+f1' (or '' if unbound)."""
    if not key:
        return ""
    entry = HID_TO_KEY.get(int(key))
    if not entry or not entry[1]:
        return ""
    parts = []
    if mod & MTY_MOD_RCTRL and not (mod & MTY_MOD_LCTRL):
        parts.append("rctrl")
    elif mod & (MTY_MOD_LCTRL | MTY_MOD_RCTRL):
        parts.append("ctrl")
    if mod & MTY_MOD_RALT and not (mod & MTY_MOD_LALT):
        parts.append("ralt")
    elif mod & (MTY_MOD_LALT | MTY_MOD_RALT):
        parts.append("alt")
    if mod & MTY_MOD_RSHIFT and not (mod & MTY_MOD_LSHIFT):
        parts.append("rshift")
    elif mod & (MTY_MOD_LSHIFT | MTY_MOD_RSHIFT):
        parts.append("shift")
    if mod & (MTY_MOD_LWIN | MTY_MOD_RWIN):
        parts.append("win")
    parts.append(entry[1])
    return "+".join(parts)


def str_to_hotkey(combo):
    """Parses a combo string like 'ctrl+shift+m' or 'Ctrl+F1' -> (mod, hid_key)."""
    s = str(combo).strip().lower()
    if not s or s in ("none", "unbound", "(unbound)"):
        return 0, 0
    mod = 0
    key = 0
    for tok in s.split("+"):
        t = tok.strip()
        if not t:
            continue
        if t in ("ctrl", "control", "lctrl"):
            mod |= MTY_MOD_LCTRL
        elif t == "rctrl":
            mod |= MTY_MOD_RCTRL
        elif t in ("alt", "lalt"):
            mod |= MTY_MOD_LALT
        elif t == "ralt":
            mod |= MTY_MOD_RALT
        elif t in ("shift", "lshift"):
            mod |= MTY_MOD_LSHIFT
        elif t == "rshift":
            mod |= MTY_MOD_RSHIFT
        elif t in ("win", "super", "meta", "lwin"):
            mod |= MTY_MOD_LWIN
        elif t in WINCTL_TOKEN_TO_HID:
            key = WINCTL_TOKEN_TO_HID[t]
        else:
            raise ValueError(f"unknown key token: {tok!r}")
    if key == 0:
        raise ValueError(f"hotkey missing non-modifier key: {combo!r}")
    return mod, key


def default_hotkeys():
    return {
        aid: {"mod": dmod, "key": dkey, "global": bool(dglob)}
        for aid, _cat, _lbl, dmod, dkey, dglob, _desc in KNOWN_HOTKEYS
    }


def read_hotkeys(path=None):
    """Reads Parsec's hotkey.json -> {action_id: {'mod': int, 'key': int, 'global': bool}}."""
    p = Path(path) if path is not None else hotkey_json_path()
    out = default_hotkeys()
    try:
        data = json.loads(p.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return out
    if not isinstance(data, dict):
        return out
    for k, v in data.items():
        if isinstance(v, dict):
            out[str(k)] = {
                "mod": int(v.get("mod", 0)),
                "key": int(v.get("key", 0)),
                "global": bool(v.get("global", False)),
            }
    return out


def write_hotkeys(hotkeys, path=None):
    """Atomically writes Parsec's hotkey.json with a .bak backup and strict JSON validation."""
    p = Path(path) if path is not None else hotkey_json_path()
    cleaned = {}
    for k, v in hotkeys.items():
        if not isinstance(k, str) or not _KEY_RE.fullmatch(k):
            raise ValueError(f"invalid hotkey action name: {k!r}")
        cleaned[k] = {
            "mod": int(v.get("mod", 0)),
            "key": int(v.get("key", 0)),
            "global": bool(v.get("global", False)),
        }
    text = json.dumps(cleaned, indent="\t") + "\n"
    json.loads(text)

    p.parent.mkdir(parents=True, exist_ok=True)
    if p.exists():
        try:
            shutil.copy2(p, p.with_suffix(".json.bak"))
        except OSError:
            pass
    fd, tmp = tempfile.mkstemp(dir=p.parent, prefix=".hotkey.json.")
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(text)
        os.replace(tmp, p)
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise
    return p


def get_action_winctl_combo(action, fallback="", path=None):
    """Resolves a Parsec hotkey action (e.g. 'accept_all', 'kick_all', 'ignore') to a winctl combo."""
    hk = read_hotkeys(path).get(action)
    if hk and hk.get("key"):
        combo = hotkey_to_winctl(hk["mod"], hk["key"])
        if combo:
            return combo
    return fallback
