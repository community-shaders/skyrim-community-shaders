"""Rebuild the RaceMenu extension from source using JPEXS FFDec 18.5."""
import argparse
from pathlib import Path
import struct
import subprocess
import tempfile


def tag(kind, data):
    return struct.pack("<H", kind << 6 | len(data)) + data


def empty_movie():
    # AS2 movie with one frame at 1280 x 720 (dimensions are in twips).
    rect = "10000" + "".join(format(v, "016b") for v in (0, 25600, 0, 14400)) + "000"
    body = int(rect, 2).to_bytes(9, "big") + struct.pack("<HH", 60 * 256, 1)
    body += tag(69, bytes(4)) + tag(12, bytes([7, 0])) + tag(1, b"") + tag(0, b"")
    return b"FWS\x08" + struct.pack("<I", len(body) + 8) + body


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("ffdec_jar", type=Path)
    args = parser.parse_args()
    source = Path(__file__).resolve().parent
    dest = source.parents[1] / "features/Skin/Interface/CSPaint.swf"
    with tempfile.TemporaryDirectory() as temp:
        base = Path(temp) / "base.swf"
        built = Path(temp) / "paint.swf"
        base.write_bytes(empty_movie())
        subprocess.run(["java", "-jar", args.ffdec_jar, "-importScript", base, built, source], check=True)
        if built.stat().st_size <= base.stat().st_size:
            raise RuntimeError("FFDec did not import the color picker")
        dest.parent.mkdir(parents=True, exist_ok=True)
        dest.write_bytes(built.read_bytes())
