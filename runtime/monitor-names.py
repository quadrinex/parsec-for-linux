#!/usr/bin/env python3
"""Prints "x,y<TAB>name" per screen, for the user32 patch (0005). x,y is the Windows position."""
import glob
import re
import subprocess
import sys


def edid_name(connector):
    pattern = f"/sys/class/drm/card*-{glob.escape(connector)}/edid"
    for path in sorted(glob.glob(pattern)):
        try:
            with open(path, "rb") as f:
                edid = f.read()
        except OSError:
            continue
        for off in (54, 72, 90, 108):
            block = edid[off:off + 18]
            if len(block) == 18 and block[:3] == b"\0\0\0" and block[3] == 0xfc and block[4] == 0x00:
                raw = block[5:].split(b"\n")[0].decode("ascii", "replace")
                cleaned = "".join(ch for ch in raw if ch >= " " and ch != "\x7f").strip()
                if cleaned:
                    return cleaned
    return ""


out = subprocess.run(["xrandr", "--listmonitors"], capture_output=True, text=True, check=True).stdout
screens = re.findall(r"^\s*\d+:\s+\+(\*?)(\S+)\s+\d+/\d+x\d+/\d+([+-]\d+)([+-]\d+)", out, re.M)
screens = [s for s in screens if not s[1].startswith("Virtual-plh")]
if not screens:
    sys.exit(0)
primary = next(((int(x), int(y)) for star, _, x, y in screens if star), None)
px, py = primary if primary is not None else (int(screens[0][2]), int(screens[0][3]))
for _, connector, x, y in screens:
    name = edid_name(connector)
    label = f"{name} ({connector})" if name else connector
    label = "".join(ch for ch in label if ch >= " " and ch != "\x7f")
    print(f"{int(x) - px},{int(y) - py}\t{label}")
