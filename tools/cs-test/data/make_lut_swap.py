"""Writes lut-swap's finishing LUT: a 32^3 strip PNG (1024x32) that swaps red and blue (lut-colour-grading.toml)."""

import struct
import zlib
from pathlib import Path

N = 32


def write_png(path, f):
    w, h = N * N, N
    raw = bytearray()
    for y in range(h):
        raw.append(0)
        for x in range(w):
            r, g, b = (x % N) / (N - 1), y / (N - 1), (x // N) / (N - 1)
            raw += bytes(round(c * 255) for c in f(r, g, b))

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)

    data = b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(bytes(raw), 9)) + chunk(b"IEND", b"")
    path.write_bytes(data)


if __name__ == "__main__":
    out = Path(__file__).parent / "lut-swap" / "SKSE" / "Plugins" / "CommunityShaders" / "LUTs" / "cs-test-swap-rb.png"
    out.parent.mkdir(parents=True, exist_ok=True)
    write_png(out, lambda r, g, b: (b, g, r))
