"""Writes the window mask of the isw-dragonsreach data folder (interior-sun-windows.toml).

Whiterun's window texture has no alpha, so as its own mask it is closed everywhere. This one is a lattice: open squares (alpha 0)
between closed bars, repeated over the whole texture, so every mapped pane lets a pattern of sun in wherever its texcoords lie.
Run: python tools/cs-test/data/make_isw_mask.py
"""

import struct
from pathlib import Path

TARGET = Path(__file__).resolve().parent / "isw-dragonsreach" / "textures" / "architecture" / "whiterun" / "cstest_wrwindows01_mask.dds"
SIZE, CELL, BAR = 128, 32, 6


def main():
    # An uncompressed B8G8R8A8 DDS with one mip.
    pixel_format = struct.pack("<II4sIIIII", 32, 0x41, bytes(4), 32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000)
    header = struct.pack("<7I44x", 124, 0x100F, SIZE, SIZE, SIZE * 4, 0, 1) + pixel_format + struct.pack("<5I", 0x1000, 0, 0, 0, 0)
    texels = bytearray()
    for y in range(SIZE):
        for x in range(SIZE):
            bar = x % CELL < BAR or y % CELL < BAR
            texels += bytes((255, 255, 255, 255)) if bar else bytes(4)
    TARGET.parent.mkdir(parents=True, exist_ok=True)
    TARGET.write_bytes(b"DDS " + header + texels)
    print(TARGET)


if __name__ == "__main__":
    main()
