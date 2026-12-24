"""Writes the plugin of the lod-sprite data folder (lod-sprite.toml).

It gives Lux's hanging Whiterun lanterns the "has distant LOD" flag, so a cell's LOD waits for them. Their glow sprite is one that
Light Limit Fix draws as a light. The rest of each record is the mod's.
Run: python tools/cs-test/data/make_lod_sprite_plugin.py "<mods>/Lux - Via/Lux - Resources.esp"
"""

import struct
import sys
from pathlib import Path

from make_isw_plugin import field, group

TARGET = Path(__file__).resolve().parent / "lod-sprite" / "CSTestLodSprite.esp"
MODEL = b"lux_lanternwhiterunhanging"
DISTANT_LOD = 0x8000


def find_lanterns(data):
    records = []
    at = 24 + struct.unpack_from("<I", data, 4)[0]
    while at < len(data):
        size = struct.unpack_from("<I", data, at + 4)[0]
        if data[at + 8 : at + 12] == b"MSTT":
            entry, end = at + 24, at + size
            while entry < end:
                length, flags, form = struct.unpack_from("<III", data, entry + 4)
                body = data[entry + 24 : entry + 24 + length]
                if MODEL in body.lower():
                    records.append(b"MSTT" + struct.pack("<III", length, flags | DISTANT_LOD, form) + data[entry + 16 : entry + 24] + body)
                    print(f"{form:08X}, flags {flags | DISTANT_LOD:#x}")
                entry += 24 + length
        at += size
    return records


def main():
    source = Path(sys.argv[1])
    records = find_lanterns(source.read_bytes())
    if not records:
        sys.exit(f"{source} has no hanging Whiterun lantern")
    # The mod's own forms keep their index: it has one master, Skyrim.esm, and comes second here.
    masters = b"".join(field(b"MAST", name + b"\0") + field(b"DATA", bytes(8)) for name in (b"Skyrim.esm", source.name.encode()))
    header = field(b"HEDR", struct.pack("<fII", 1.7, len(records) + 1, 0x800)) + masters
    TARGET.parent.mkdir(exist_ok=True)
    TARGET.write_bytes(b"TES4" + struct.pack("<IIIIHH", len(header), 0, 0, 0, 44, 0) + header + group(b"MSTT", 0, b"".join(records)))
    print(TARGET)


if __name__ == "__main__":
    main()
