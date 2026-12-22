"""expect.shot_pairs: equal shots pass, a wrong tile or a colour shift fails, a missing shot fails."""

import struct
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from cstest import shotpairs

SIZE = shotpairs.CELL * 10


def write_png(path, pixel):
    rows = b"".join(b"\0" + b"".join(bytes(pixel(x, y)) for x in range(SIZE)) for y in range(SIZE))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", SIZE, SIZE, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


class ShotPairs(unittest.TestCase):
    def run_pair(self, first, second, **pair):
        with tempfile.TemporaryDirectory() as folder:
            shots = Path(folder) / "shots"
            shots.mkdir()
            write_png(shots / "a.png", first)
            if second:
                write_png(shots / "b.png", second)
            return shotpairs.check_run({"shot_pairs": {"p": {"a": "a", "b": "b", **pair}}}, folder)

    def test_same_picture_passes(self):
        self.assertEqual(self.run_pair(lambda x, y: (90, 80, 70), lambda x, y: (92, 80, 70))["failures"], [])

    def test_exposure_leaves_out_the_region_s_brightness_only(self):
        dimmer = lambda x, y: (72, 64, 56)
        tile = lambda x, y: (150, 80, 70) if x < SIZE // 2 and y < SIZE // 2 else (72, 64, 56)
        self.assertTrue(self.run_pair(lambda x, y: (90, 80, 70), dimmer)["failures"])
        self.assertEqual(self.run_pair(lambda x, y: (90, 80, 70), dimmer, exposure=True)["failures"], [])
        self.assertTrue(self.run_pair(lambda x, y: (90, 80, 70), tile, exposure=True)["failures"])

    def test_wrong_tile_fails(self):
        wrong = lambda x, y: (150, 80, 70) if x < SIZE // 2 and y < SIZE // 2 else (90, 80, 70)
        self.assertTrue(self.run_pair(lambda x, y: (90, 80, 70), wrong)["failures"])
        self.assertEqual(self.run_pair(lambda x, y: (90, 80, 70), wrong, region=[0.5, 0.5, 1, 1])["failures"], [])

    def test_colour_shift_fails(self):
        self.assertTrue(self.run_pair(lambda x, y: (90, 80, 70), lambda x, y: (98, 80, 70))["failures"])

    def test_missing_shot_fails(self):
        self.assertTrue(self.run_pair(lambda x, y: (90, 80, 70), None)["failures"])

    def test_pair_that_must_differ(self):
        same = lambda x, y: (90, 80, 70)
        self.assertTrue(self.run_pair(same, same, min_off=0.1)["failures"])

    def test_bad_fields(self):
        self.assertTrue(shotpairs.check_expect({"p": {"a": "x"}}))
        self.assertTrue(shotpairs.check_expect({"p": {"a": "x", "b": "y", "regoin": []}}))
        self.assertEqual(shotpairs.check_expect({"p": {"a": "x", "b": "y", "region": [0, 0.3, 1, 1]}}), "")


if __name__ == "__main__":
    unittest.main()
