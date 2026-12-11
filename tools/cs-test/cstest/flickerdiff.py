"""flickerdiff: lines up two runs' FlickerScope events and says which are deterministic (src/FlickerScope, flickerscope.py).

python -m cstest.flickerdiff <run A or scope dir> <run B or scope dir> [--instance <name>] [--json]

1. Alignment. Each event's frames are mapped from run A to run B:
   - by the camera: when the camera moves (a flight), each frame of A is mapped to the frame of B whose eye (fingerprint.bin) is
     nearest, so two runs over the same path line up although their frame times differ;
   - else by path_key (game frames since the instance started), which pins a still scene;
   - else by the dHash stream: the offset of B's fingerprints that best matches A's.
2. Matching, greedy by score: the same kind, first held frames at most FRAME_SLACK apart after mapping, rects that overlap
   (IoU), and the Hamming distance of dhash_b as a tie-break.
3. deterministic (in both), a_only, b_only.
"""

import argparse
import json
import math
import struct
from pathlib import Path

from .flickerscope import _jsonl, _overlap, _touches, scopes_in

FRAME_SLACK = 2
EYE_MOVING = 200.0  # game units the camera must travel over the run for the eye alignment
EYE_MATCH = 600.0   # a mapped frame's eye at most this far from the event's
RECORD = struct.Struct("<QQQff")


def fingerprints(scope_dir):
    """[(serial, dhash, snapshot, x, y)] from fingerprint.bin."""
    path = Path(scope_dir) / "fingerprint.bin"
    if not path.exists():
        return []
    data = path.read_bytes()
    out = []
    for offset in range(0, len(data) - RECORD.size + 1, RECORD.size):
        dhash, serial, snapshot, x, y = RECORD.unpack_from(data, offset)
        out.append((serial, dhash, snapshot, x, y))
    return out


class Mapper:
    """Maps a serial of run A to run B's frame."""

    def __init__(self, prints_a, prints_b):
        self.a = {p[0]: p for p in prints_a}
        self.b = prints_b
        self.mode = "path_key"
        self.offset = 0
        travel = 0.0
        if len(prints_a) > 1:
            first, last = prints_a[0], prints_a[-1]
            travel = max(math.dist((p[3], p[4]), (first[3], first[4])) for p in prints_a[:: max(1, len(prints_a) // 200)] + [last])
        if travel > EYE_MOVING and prints_b:
            self.mode = "eye"
            self.grid = {}
            for p in prints_b:
                self.grid.setdefault((int(p[3] // EYE_MATCH), int(p[4] // EYE_MATCH)), []).append(p)
        elif prints_a and prints_b:
            self.mode = "dhash"
            self.offset = self._best_offset(prints_a, prints_b)

    @staticmethod
    def _best_offset(prints_a, prints_b, window=600):
        """The serial offset (B - A) whose dHashes agree best over the first frames."""
        b_by_serial = {p[0]: p[1] for p in prints_b}
        sample = prints_a[: min(len(prints_a), 2000)]
        best, best_score = 0, -1
        for offset in range(-window, window + 1):
            score = 0
            for p in sample[::4]:
                other = b_by_serial.get(p[0] + offset)
                if other is not None:
                    score += 64 - bin(p[1] ^ other).count("1")
            if score > best_score:
                best, best_score = offset, score
        return best

    def map(self, event):
        """The B serial of event's first held frame, or None."""
        serial = event.get("test_serial", 0)
        if self.mode == "eye":
            eye = event.get("eye") or [0, 0, 0]
            cx, cy = int(eye[0] // EYE_MATCH), int(eye[1] // EYE_MATCH)
            best, best_d = None, EYE_MATCH
            for dx in (-1, 0, 1):
                for dy in (-1, 0, 1):
                    for p in self.grid.get((cx + dx, cy + dy), []):
                        d = math.dist((p[3], p[4]), (eye[0], eye[1]))
                        if d < best_d:
                            best, best_d = p[0], d
            return best
        if self.mode == "dhash":
            return serial + self.offset
        return None


def _scope_dir(path, instance):
    path = Path(path)
    if (path / "events.jsonl").exists() or (path / "summary.json").exists():
        return path
    names = scopes_in(path)
    if instance:
        return path / "flickerscope" / instance
    if len(names) != 1:
        raise SystemExit(f"{path}: name the instance (--instance), it has {names}")
    return path / "flickerscope" / names[0]


def diff(scope_a, scope_b):
    """{deterministic: [(a, b)], a_only: [a], b_only: [b], mode}."""
    events_a, events_b = _jsonl(Path(scope_a) / "events.jsonl"), _jsonl(Path(scope_b) / "events.jsonl")
    mapper = Mapper(fingerprints(scope_a), fingerprints(scope_b))
    candidates = []
    for i, a in enumerate(events_a):
        mapped = mapper.map(a)
        for j, b in enumerate(events_b):
            if a.get("kind") != b.get("kind"):
                continue
            if mapped is not None:
                frames = abs(b.get("test_serial", 0) - mapped)
            else:
                frames = abs(b.get("path_key", 0) - a.get("path_key", 0))
            if frames > FRAME_SLACK + (4 if mapped is None else 0):
                continue
            if a.get("kind") == "local" and not _touches(a["rect_norm"], b["rect_norm"], 0.02):
                continue
            iou = _overlap(a["rect_norm"], b["rect_norm"])
            hamming = bin(int(a.get("dhash_b", "0"), 16) ^ int(b.get("dhash_b", "0"), 16)).count("1")
            candidates.append((frames - 2.0 * iou + hamming / 64.0, i, j))
    used_a, used_b, pairs = set(), set(), []
    for _, i, j in sorted(candidates):
        if i in used_a or j in used_b:
            continue
        used_a.add(i)
        used_b.add(j)
        pairs.append((events_a[i], events_b[j]))
    return {"mode": mapper.mode, "deterministic": pairs, "a_only": [e for i, e in enumerate(events_a) if i not in used_a],
            "b_only": [e for j, e in enumerate(events_b) if j not in used_b]}


def _line(e):
    roles = {f["role"]: f["present"] for f in e.get("frames", [])}
    eye = e.get("eye") or [0, 0, 0]
    return (f"{e['kind']} hold {e['hold']} at {e['rect_px']} spike {e['spike']:.3f} ({e['ratio_over_floor']:.2f}x), present {roles.get('hold1')}, "
            f"path {e.get('path_key')}, eye {eye[0]:.0f},{eye[1]:.0f}")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("a")
    parser.add_argument("b")
    parser.add_argument("--instance")
    parser.add_argument("--json", action="store_true")
    args = parser.parse_args(argv)
    a, b = _scope_dir(args.a, args.instance), _scope_dir(args.b, args.instance)
    result = diff(a, b)
    if args.json:
        print(json.dumps({"mode": result["mode"], "deterministic": len(result["deterministic"]), "a_only": len(result["a_only"]),
                          "b_only": len(result["b_only"])}))
        return
    print(f"aligned by {result['mode']}: {len(result['deterministic'])} deterministic, {len(result['a_only'])} only in A, {len(result['b_only'])} only in B")
    for ea, eb in result["deterministic"]:
        print(f"  both: {_line(ea)}  |  B {_line(eb)}")
    for e in result["a_only"]:
        print(f"  A only: {_line(e)}")
    for e in result["b_only"]:
        print(f"  B only: {_line(e)}")


if __name__ == "__main__":
    main()
