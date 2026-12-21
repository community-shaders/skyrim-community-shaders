"""Writes the plugin of the isw-dragonsreach data folder (interior-sun-windows.toml).

It overrides Dragonsreach's cell record with the sky lighting and sunlight shadow flags, which Interior Sun needs and no game cell
carries. The rest of the record is the game's, without its name (a localized string's id, which only the game's own plugin can use).
Run: python tools/cs-test/data/make_isw_plugin.py "<game>/Data/Skyrim.esm"
"""

import struct
import sys
import zlib
from pathlib import Path

TARGET = Path(__file__).resolve().parent / "isw-dragonsreach" / "CSTestInteriorSun.esp"
CELL = b"WhiterunDragonsreach"
SHOW_SKY, SKY_LIGHTING, SUNLIGHT_SHADOWS = 0x80, 0x100, 0x8000
COMPRESSED = 0x40000


def subrecords(body):
    at = 0
    while at < len(body):
        size = struct.unpack_from("<H", body, at + 4)[0]
        yield body[at:at + 4], body[at + 6:at + 6 + size]
        at += 6 + size


def find_cell(data, at, end):
    """The form id, version words and subrecords of CELL among the interior cell groups in data[at:end]."""
    while at < end:
        kind, size = data[at:at + 4], struct.unpack_from("<I", data, at + 4)[0]
        if kind == b"GRUP":
            group = struct.unpack_from("<I", data, at + 12)[0]
            if (group == 0 and data[at + 8:at + 12] == b"CELL") or group in (2, 3):
                if found := find_cell(data, at + 24, at + size):
                    return found
            at += size
            continue
        if kind == b"CELL":
            flags, form = struct.unpack_from("<II", data, at + 8)
            body = data[at + 24:at + 24 + size]
            if flags & COMPRESSED:
                body = zlib.decompress(body[4:])
            fields = list(subrecords(body))
            if (b"EDID", CELL + b"\0") in fields:
                return form, data[at + 16:at + 24], fields
        at += 24 + size
    return None


def field(kind, value):
    return kind + struct.pack("<H", len(value)) + value


def group(label, kind, content):
    return b"GRUP" + struct.pack("<I", len(content) + 24) + label + struct.pack("<III", kind, 0, 0) + content


def main():
    data = Path(sys.argv[1]).read_bytes()
    found = find_cell(data, 0, len(data))
    if not found:
        sys.exit(f"{sys.argv[1]} has no cell {CELL.decode()}")
    form, versions, fields = found
    body = b""
    for kind, value in fields:
        if kind == b"FULL":
            continue
        if kind == b"DATA":
            flags = int.from_bytes(value, "little") | SHOW_SKY | SKY_LIGHTING | SUNLIGHT_SHADOWS
            value = struct.pack("<H", flags)
        body += field(kind, value)
    record = b"CELL" + struct.pack("<III", len(body), 0, form) + versions + body
    # Interior cells are grouped by their form id's last two decimal digits.
    sub_block = group(struct.pack("<I", form // 10 % 10), 3, record)
    cells = group(b"CELL", 0, group(struct.pack("<I", form % 10), 2, sub_block))
    header = field(b"HEDR", struct.pack("<fII", 1.7, 4, 0x800)) + field(b"MAST", b"Skyrim.esm\0") + field(b"DATA", bytes(8))
    TARGET.write_bytes(b"TES4" + struct.pack("<IIIIHH", len(header), 0, 0, 0, 44, 0) + header + cells)
    print(f"{TARGET}: {CELL.decode()} {form:08X}, cell flags {flags:#x}")


if __name__ == "__main__":
    main()
