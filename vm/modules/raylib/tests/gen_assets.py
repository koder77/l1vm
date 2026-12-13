#!/usr/bin/env python3
"""Provision the sandbox assets the raylib module tests expect.

The raylib module sandboxes every file path under ``$HOME/l1vm/`` (see
``vm/modules/file/file-sandbox.c``), and the tests reference a fixed set of
asset names inside that sandbox root.  This script creates the easy ones from
scratch (PNG, WAV, OBJ, VS, FS, TXT) so the suite is self-contained on a fresh
CI machine, and copies the two hard ones -- a real TTF font and an animated
GLB -- from a source location when one is available.

Missing font/GLB assets are fatal for the API smoke test only: the module's
invalid-handle error paths return NULL and the VM exits on a NULL module
return, so the runner gates the API test on both assets being present.  The
suite ships copies in ``assets/`` (Go-Regular.ttf, greenman.glb); without
those the runner will skip the API test.

Usage:
    ./gen_assets.py <dest-dir> [--font path/to/font.ttf] [--glb path/to/model.glb]

``<dest-dir>`` is the sandbox root (typically ``$HOME/l1vm``).  If ``--font`` /
``--glb`` are omitted the script probes a few common locations before giving
up (and reporting) on each.
"""

from __future__ import annotations

import argparse
import glob
import math
import struct
import sys
import zlib
from pathlib import Path

# ----- text assets (verbatim, known-good contents) --------------------------

TXT = "hello world\n"

OBJ = """o triangle
v 0.0 0.0 0.0
v 1.0 0.0 0.0
v 0.0 1.0 0.0
f 1 2 3
"""

# Minimal shaders using raylib's default attribute/uniform conventions so
# LoadShader() actually compiles them on a GL 3.3 context.
VS = """#version 330
in vec3 vertexPosition;
in vec2 vertexTexCoord;
in vec4 vertexColor;
uniform mat4 mvp;
out vec2 fragTexCoord;
out vec4 fragColor;
void main() {
    fragTexCoord = vertexTexCoord;
    fragColor = vertexColor;
    gl_Position = mvp*vec4(vertexPosition, 1.0);
}
"""

FS = """#version 330
in vec2 fragTexCoord;
in vec4 fragColor;
uniform sampler2D texture0;
uniform vec4 colDiffuse;
out vec4 finalColor;
void main() {
    vec4 texelColor = texture(texture0, fragTexCoord);
    finalColor = texelColor*colDiffuse*fragColor;
}
"""


# ----- binary assets (generated) --------------------------------------------

def make_png(width: int = 4, height: int = 4) -> bytes:
    """Return a minimal valid RGBA PNG (8-bit, color type 6)."""
    def chunk(typ: bytes, data: bytes) -> bytes:
        body = typ + data
        return (struct.pack(">I", len(data)) + body
                + struct.pack(">I", zlib.crc32(body) & 0xFFFFFFFF))

    raw = bytearray()
    for y in range(height):
        raw.append(0)  # filter: none
        for x in range(width):
            raw += bytes([(x * 60) % 256, (y * 60) % 256, 160, 255])

    ihdr = struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", ihdr)
            + chunk(b"IDAT", zlib.compress(bytes(raw), 9))
            + chunk(b"IEND", b""))


def make_wav(seconds: float = 0.3, rate: int = 44100, freq: float = 440.0) -> bytes:
    """Return a 16-bit mono PCM WAV holding a short sine tone."""
    n = int(seconds * rate)
    data = bytearray()
    for i in range(n):
        # fade in/out over the first/last 10 ms to avoid clicks
        env = min(1.0, i / (rate * 0.01), (n - 1 - i) / (rate * 0.01))
        s = int(0.35 * env * 32767.0 * math.sin(2.0 * math.pi * freq * i / rate))
        data += struct.pack("<h", s)

    byte_rate = rate * 2  # mono, 16-bit
    hdr = b"RIFF" + struct.pack("<I", 36 + len(data)) + b"WAVE"
    hdr += b"fmt " + struct.pack("<IHHIIHH", 16, 1, 1, rate, byte_rate, 2, 16)
    hdr += b"data" + struct.pack("<I", len(data))
    return hdr + bytes(data)


# ----- locating the hard-to-generate assets ---------------------------------

# Bundled with the test suite (tests/assets/): the API smoke test cannot
# tolerate missing font/GLB assets, because the module's invalid-handle error
# paths return NULL and the VM exits on a NULL module return.
ASSETS_DIR = Path(__file__).resolve().parent / "assets"

FONT_GLOBS = [
    str(ASSETS_DIR / "*.ttf"),
    "/usr/share/fonts/**/*.ttf",
    "/usr/local/share/fonts/**/*.ttf",
    str(Path.home() / ".fonts/**/*.ttf"),
    str(Path.home() / "l1vm/fonts/**/*.ttf"),
]


def find_font(explicit: str | None) -> Path | None:
    if explicit:
        p = Path(explicit)
        return p if p.is_file() else None
    for pat in FONT_GLOBS:
        hits = sorted(glob.glob(pat, recursive=True))
        if hits:
            return Path(hits[0])
    return None


def find_glb(explicit: str | None) -> Path | None:
    if explicit:
        p = Path(explicit)
        return p if p.is_file() else None
    hits = sorted(ASSETS_DIR.glob("*.glb"))
    if hits:
        return hits[0]
    # Fall back to the CWD and its parent.
    for base in (Path.cwd(), Path.cwd().parent):
        hits = sorted(base.glob("*.glb"))
        if hits:
            return hits[0]
    return None


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("dest", type=Path, help="sandbox root, e.g. $HOME/l1vm")
    ap.add_argument("--font", default=None, help="path to a .ttf font to install as test.ttf")
    ap.add_argument("--glb", default=None, help="path to an animated .glb to install as test_anim.glb")
    args = ap.parse_args()

    dest: Path = args.dest
    dest.mkdir(parents=True, exist_ok=True)

    written = []

    def put(name: str, data: bytes | str) -> None:
        (dest / name).write_bytes(data.encode() if isinstance(data, str) else data)
        written.append(name)

    put("test.txt", TXT)
    put("test.obj", OBJ)
    put("test.vs", VS)
    put("test.fs", FS)
    put("test.png", make_png())
    put("test.wav", make_wav())

    skipped = []
    font = find_font(args.font)
    if font:
        (dest / "test.ttf").write_bytes(font.read_bytes())
        written.append(f"test.ttf (from {font})")
    else:
        skipped.append("test.ttf (no .ttf found; the API test will be skipped)")

    glb = find_glb(args.glb)
    if glb:
        (dest / "test_anim.glb").write_bytes(glb.read_bytes())
        written.append(f"test_anim.glb (from {glb})")
    else:
        skipped.append("test_anim.glb (no .glb found; the API test will be skipped)")

    print(f"assets written to {dest}:")
    for name in written:
        print(f"  + {name}")
    if skipped:
        print("skipped (non-fatal):")
        for name in skipped:
            print(f"  - {name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
