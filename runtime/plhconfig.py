"""Settings file of the Parsec host (config.env), shared by bin/parsec-tray and the tests.

The file is sourced by runtime/env.sh. Each setting is a pair of lines
    : "${PLH_ENABLE_AMF:=1}"
    export PLH_ENABLE_AMF
so an environment variable set by the caller still wins. This module reads and rewrites only the
keys it is asked to change and keeps every other line (comments, other variables) as it is.

No Qt here: it must import without a display.
"""
import fcntl
import os
import re
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
RUNTIME = ROOT / "runtime"

# key -> (label, default). Defaults are those of runtime/run-parsec.sh when the key is absent.
OPTIONS = {
    "PLH_ENABLE_AMF": ("Hardware video encoding (AMF API over VA-API)", "1"),
    "PLH_CAP_DMABUF": ("Zero-copy DMA-BUF capture to encoder", "1"),
    "PLH_ENABLE_INPUT": ("Remote keyboard and mouse", "1"),
    "PLH_INPUT_MOUSE_MODE": ("Remote mouse mode (abs / auto FPS / rel)", "abs"),
    "PLH_INPUT_BACKEND": ("Linux input injection backend", "uinput"),
    "PLH_ENABLE_GAMEPAD": ("Remote gamepads (with rumble)", "1"),
    "PLH_ENABLE_CLIPBOARD": ("Clipboard sharing (text and images)", "1"),
    "PLH_CLIP_LEGACY": ("Legacy file-polling clipboard mode", "0"),
    "PLH_BRIDGE_PREFER_UNIX": ("Prefer Win32 AF_UNIX bridge transport (experimental)", "0"),
    "PLH_BRIDGE_VERBOSE": ("Verbose bridge log (for bug reports)", "0"),
    "PLH_VIRTUAL_DISPLAY": ("Offer a virtual display", "0"),
    "PLH_VIRTUAL_DISPLAY_AUTO": ("Use a virtual display when the screens are off", "0"),
    "PLH_VIRTUAL_DISPLAY_MODE": ("Virtual display resolution", "1920x1080"),
    "PLH_DEFAULT_DISPLAY": ("Default Parsec display (connector name or auto)", "auto"),
}

# Options that are not on/off switches: key -> allowed values (first = default). A settings window must offer
# these as a choice, not as a checkbox; see valid_mode() for the accepted free-form syntax.
CHOICES = {
    "PLH_INPUT_MOUSE_MODE": ["abs", "auto", "rel"],
    "PLH_INPUT_BACKEND": ["uinput", "ei"],
    "PLH_VIRTUAL_DISPLAY_MODE": ["1920x1080", "2560x1440", "1280x720", "3840x2160"],
    "PLH_DEFAULT_DISPLAY": ["auto"],
}


def valid_display(text):
    """True for 'auto' or a safe Linux connector name like 'DP-2', 'HDMI-A-1', 'eDP-1'."""
    s = str(text).strip()
    return bool(re.fullmatch(r"[A-Za-z0-9._-]{1,32}", s))


def valid_mode(text):
    """True for 'WIDTHxHEIGHT' with even sizes within the encoder limits (320..4096 wide, 200..2304 high)."""
    m = re.fullmatch(r"(\d{3,4})x(\d{3,4})", str(text))
    if not m:
        return False
    w, h = int(m.group(1)), int(m.group(2))
    return 320 <= w <= 4096 and 200 <= h <= 2304 and w % 2 == 0 and h % 2 == 0


_KEY_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")
_UNSAFE_VAL_RE = re.compile(r'[\r\n\x00"}$`\\]')
_LINE = re.compile(r'^:\s+"\$\{([A-Za-z_][A-Za-z0-9_]*):=(.*)\}"\s*$')
_EXPORT = re.compile(r'^export\s+([A-Za-z_][A-Za-z0-9_]*)(?:\s|$)')
_HEADER = (
    "# shellcheck shell=bash\n"
    "# Written by the settings window (bin/parsec-linux-host config) — bridge configuration.\n"
    '# Uses ": \\"${VAR:=val}\\"" so an environment variable overrides the file.\n\n'
)


def data_dir():
    """Same rule as runtime/env.sh."""
    if os.environ.get("PLH_DATA_DIR"):
        return Path(os.environ["PLH_DATA_DIR"])
    if not os.access(RUNTIME, os.W_OK):
        base = os.environ.get("XDG_DATA_HOME") or (Path.home() / ".local/share")
        return Path(base) / "parsec-for-linux"
    return RUNTIME


def config_path():
    """Where settings are saved. env.sh reads this file first, then runtime/config.env."""
    d = data_dir()
    return d / "config.env"


def traces_dir():
    return data_dir() / "traces"


def read(path=None):
    """Returns {key: value} for every `: "${KEY:=value}"` line of the file ({} if missing).

    Matches bash `: "${KEY:=value}"` first-wins semantics when duplicate keys exist.
    """
    path = Path(path or config_path())
    out = {}
    try:
        text = path.read_text()
    except OSError:
        return out
    for line in text.splitlines():
        m = _LINE.match(line)
        if m and m.group(1) not in out:
            out[m.group(1)] = m.group(2)
    return out


def effective(path=None):
    """Value of each known option: the saved one, else the value in runtime/config.env, else the default."""
    vals = {k: d for k, (_l, d) in OPTIONS.items()}
    for p in (RUNTIME / "config.env", Path(path or config_path())):
        vals.update({k: v for k, v in read(p).items() if k in OPTIONS})
    return vals


def write(updates, path=None):
    """Sets the given keys in the file, creating it if needed. Atomic and locked. Returns the path."""
    path = Path(path or config_path())
    for k, v in updates.items():
        if not isinstance(k, str) or not _KEY_RE.fullmatch(k) or _UNSAFE_VAL_RE.search(str(v)):
            raise ValueError(f"unsafe setting {k!r}")
        if k == "PLH_VIRTUAL_DISPLAY_MODE" and not valid_mode(v):
            raise ValueError(f"invalid value for {k}: {v!r}")
        elif k == "PLH_DEFAULT_DISPLAY" and not valid_display(v):
            raise ValueError(f"invalid value for {k}: {v!r}")
        elif k in CHOICES and k not in ("PLH_VIRTUAL_DISPLAY_MODE", "PLH_DEFAULT_DISPLAY") and str(v) not in CHOICES[k]:
            raise ValueError(f"invalid value for {k}: {v!r}")
    path.parent.mkdir(parents=True, exist_ok=True)
    lock_path = path.parent / f".{path.name}.lock"
    with open(lock_path, "a+") as lf:
        fcntl.flock(lf.fileno(), fcntl.LOCK_EX)
        try:
            try:
                lines = path.read_text().splitlines()
            except OSError:
                lines = _HEADER.splitlines()
            exported = set()
            for line in lines:
                em = _EXPORT.match(line)
                if em:
                    exported.add(em.group(1))
            todo = {k: str(v) for k, v in updates.items()}
            seen = set()
            new_lines = []
            for line in lines:
                m = _LINE.match(line)
                if m and m.group(1) in updates:
                    key = m.group(1)
                    if key in todo:
                        new_lines.append(f': "${{{key}:={todo.pop(key)}}}"')
                        seen.add(key)
                    # Drop duplicate `: "${KEY:=...}"` lines for updated keys so first-wins stays consistent.
                    continue
                new_lines.append(line)
            for k in seen:
                if k not in exported:
                    new_lines.append(f"export {k}")
                    exported.add(k)
            for k, v in todo.items():
                new_lines.append(f': "${{{k}:={v}}}"')
                if k not in exported:
                    new_lines.append(f"export {k}")
                    exported.add(k)
            fd, tmp = tempfile.mkstemp(dir=path.parent, prefix=".config.env.")
            try:
                with os.fdopen(fd, "w") as f:
                    f.write("\n".join(new_lines) + "\n")
                os.replace(tmp, path)
            except BaseException:
                os.unlink(tmp)
                raise
        finally:
            fcntl.flock(lf.fileno(), fcntl.LOCK_UN)
    return path
