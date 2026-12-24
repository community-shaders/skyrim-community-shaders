"""Writes the plugin of the isw-dragonsreach data folder (interior-sun-windows.toml, interior-sun-openings.toml).

It overrides the cell records in CELLS with the sky lighting and sunlight shadow flags, which Interior Sun needs and no game cell
carries. Dragonsreach has mapped windows; the other cells have holes in their roofs. The rest of each record is the game's, without its name (a localized string's id, which only the game's own plugin can use).
Run: python tools/cs-test/data/make_isw_plugin.py "<game>/Data/Skyrim.esm"
"""

import struct
import sys
import zlib
from pathlib import Path

TARGET = Path(__file__).resolve().parent / "isw-dragonsreach" / "CSTestInteriorSun.esp"
CELLS = (b"WhiterunDragonsreach", b"BleakFallsBarrow01", b"SkyHavenTemple")
SHOW_SKY, SKY_LIGHTING, SUNLIGHT_SHADOWS = 0x80, 0x100, 0x8000
COMPRESSED = 0x40000


def subrecords(body):
    at = 0
    while at < len(body):
        size = struct.unpack_from("<H", body, at + 4)[0]
        yield body[at:at + 4], body[at + 6:at + 6 + size]
        at += 6 + size


def find_cells(data, at, end, found):
    """Adds the form id, version words and subrecords of each cell in CELLS among the interior cell groups in data[at:end], by name."""
    while at < end:
        kind, size = data[at:at + 4], struct.unpack_from("<I", data, at + 4)[0]
        if kind == b"GRUP":
            group = struct.unpack_from("<I", data, at + 12)[0]
            if (group == 0 and data[at + 8:at + 12] == b"CELL") or group in (2, 3):
                find_cells(data, at + 24, at + size, found)
            at += size
            continue
        if kind == b"CELL":
            flags, form = struct.unpack_from("<II", data, at + 8)
            body = data[at + 24:at + 24 + size]
            if flags & COMPRESSED:
                body = zlib.decompress(body[4:])
            fields = list(subrecords(body))
            name = next((value[:-1] for kind, value in fields if kind == b"EDID"), b"")
            if name in CELLS:
                found[name] = (form, data[at + 16:at + 24], fields)
        at += 24 + size


def field(kind, value):
    return kind + struct.pack("<H", len(value)) + value


def group(label, kind, content):
    return b"GRUP" + struct.pack("<I", len(content) + 24) + label + struct.pack("<III", kind, 0, 0) + content


def cell_record(name, form, versions, fields):
    body = b""
    for kind, value in fields:
        if kind == b"FULL":
            continue
        if kind == b"DATA":
            flags = int.from_bytes(value, "little") | SHOW_SKY | SKY_LIGHTING | SUNLIGHT_SHADOWS
            value = struct.pack("<H", flags)
            print(f"{name.decode()} {form:08X}, cell flags {flags:#x}")
        body += field(kind, value)
    return b"CELL" + struct.pack("<III", len(body), 0, form) + versions + body


def main():
    data = Path(sys.argv[1]).read_bytes()
    found = {}
    find_cells(data, 0, len(data), found)
    if missing := [name.decode() for name in CELLS if name not in found]:
        sys.exit(f"{sys.argv[1]} has no cell {', '.join(missing)}")
    # Interior cells are grouped by their form id's last two decimal digits.
    blocks = {}
    for name, (form, versions, fields) in found.items():
        blocks.setdefault(form % 10, {}).setdefault(form // 10 % 10, []).append(cell_record(name, form, versions, fields))
    content = b""
    for block, sub_blocks in sorted(blocks.items()):
        subs = b"".join(group(struct.pack("<I", sub), 3, b"".join(records)) for sub, records in sorted(sub_blocks.items()))
        content += group(struct.pack("<I", block), 2, subs)
    cells = group(b"CELL", 0, content)
    # The header counts records and groups.
    count = len(found) + len(blocks) + sum(len(sub_blocks) for sub_blocks in blocks.values()) + 1
    header = field(b"HEDR", struct.pack("<fII", 1.7, count, 0x800)) + field(b"MAST", b"Skyrim.esm\0") + field(b"DATA", bytes(8))
    TARGET.write_bytes(b"TES4" + struct.pack("<IIIIHH", len(header), 0, 0, 0, 44, 0) + header + cells)
    print(TARGET)


if __name__ == "__main__":
    main()
