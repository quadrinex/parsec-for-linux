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
