#!/usr/bin/env python3
"""Prints what a DCLF capture's mesh/ folder says about a pixel.

    python tools/read-mesh-capture.py <capture folder or zip>            the failed meshes, and those that leave their bound
    python tools/read-mesh-capture.py <capture folder or zip> <x> <y>    the object drawn at a pixel of mesh/screenshot.png
    python tools/read-mesh-capture.py <capture folder or zip> --mesh <n> a mesh by its number in mesh/meshes.tsv

A stretched triangle covers pixels of its own, so take one inside it. mesh/README.txt describes the files.
"""

from __future__ import annotations

import argparse
import csv
import io
import json
import struct
import sys
import zipfile
from pathlib import Path

NO_DRAW = 0xFFFFFFFF


class Capture:
    """The files of the mesh folder, from a capture's folder or its zip."""

    def __init__(self, path: Path):
        self.archive = None
        if path.is_file():
            self.archive = zipfile.ZipFile(path)
            found = [n for n in self.archive.namelist() if n.replace("\\", "/").endswith("mesh/frame.json")]
            self.prefix = found[0][: -len("frame.json")] if found else None
        else:
            folder = path if (path / "frame.json").exists() else path / "mesh"
            self.prefix = folder if (folder / "frame.json").exists() else None
        if self.prefix is None:
            sys.exit(f"{path} has no mesh/frame.json. manifest.json says why under mesh/.")

    def has(self, name: str) -> bool:
        if self.archive:
            return self.prefix + name in self.archive.namelist()
        return (self.prefix / name).exists()

    def read(self, name: str) -> bytes:
        return self.archive.read(self.prefix + name) if self.archive else (self.prefix / name).read_bytes()

    def rows(self, name: str, delimiter: str) -> list[dict[str, str]]:
        text = self.read(name).decode("utf-8", "replace")
        return list(csv.DictReader(io.StringIO(text), delimiter=delimiter, quoting=csv.QUOTE_NONE))

    def history(self, mesh: str) -> str:
        lines, inside = [], False
        for line in self.read("history.txt").decode("utf-8", "replace").splitlines():
            if line.startswith("mesh "):
                inside = line.split()[1] == mesh
            if inside:
                lines.append(line)
        return "\n".join(lines) or "no history"


def print_object(row: dict[str, str]) -> None:
    print(f"object {row['object']}: {row['name < parents']}")
    print(f"  owner {row['owner']}, object LOD {'yes' if row['object LOD'] == '1' else 'no'}")
    print(f"  bound {row['bound x']} {row['bound y']} {row['bound z']}, radius {row['bound radius']}")
    print(f"  world {row['world (3 rows)']}")
    print(f"  draws index ranges {row['drawn index ranges']}")
    if own := row.get("the shape's mesh"):
        print(f"  the shape's own mesh against the drawn one: {own}")


def print_shape(capture: Capture, number: str) -> None:
    """What the scene learned of an object's shape, from shapes.txt. Older captures have none."""
    if not capture.has("shapes.txt"):
        return
    found = False
    for line in capture.read("shapes.txt").decode("utf-8", "replace").splitlines():
        if line.startswith("object "):
            found = line.split(" ", 2)[1] == number
            if found:
                print("its shape's history" + (" (drawn with another mesh than the shape has)" if line.endswith(" STALE") else ""))
        elif found:
            print(line)


def print_mesh(capture: Capture, row: dict[str, str]) -> None:
    print(f"mesh {row['mesh']}: {row['result']}" + (f", step: {row['step']}" if row["result"] == "FAILED" else ""))
    for check in ("vertices", "indices", "index pool", "draw", "indices in range"):
        print(f"  {check:17} {row[check]}")
    print(f"  farthest corner {row['farthest corner (radii)']} and longest edge {row['longest edge (radii)']} of the bound's radius"
          + (" (leaves its bound)" if row["leaves its bound"] == "1" else ""))
    print(f"  against the engine's own copy: vertices {row['engine' + chr(39) + 's vertices']}, indices {row['engine' + chr(39) + 's indices']}")
    if row["detail"]:
        print(f"  {row['detail']}")
    print(capture.history(row["mesh"]))


def print_list(meshes: list[dict[str, str]], objects: dict[str, dict[str, str]]) -> None:
    for title, test in (("failed", lambda m: m["result"] == "FAILED"),
                        ("leave their bound", lambda m: m["leaves its bound"] == "1" and m["result"] != "FAILED")):
        found = [m for m in meshes if test(m)]
        print(f"{len(found)} of {len(meshes)} meshes {title}")
        for mesh in found[:30]:
            owner = objects.get(mesh["objects"].split(",")[0], {})
            print(f"  mesh {mesh['mesh']}, {mesh['pixels']} pixels, {mesh['step']}: {owner.get('name < parents', '?')} ({owner.get('owner', '?')})"
                  f" farthest {mesh['farthest corner (radii)']} radii {mesh['detail']}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("capture", type=Path)
    parser.add_argument("x", type=int, nargs="?")
    parser.add_argument("y", type=int, nargs="?")
    parser.add_argument("--mesh", help="a mesh by its number")
    args = parser.parse_args()

    capture = Capture(args.capture)
    frame = json.loads(capture.read("frame.json"))
    meshes = capture.rows("meshes.tsv", "\t")
    objects = {row["object"]: row for row in capture.rows("objects.tsv", "\t")}
    by_mesh = {row["mesh"]: row for row in meshes}
    print(f"frame {frame['renderFrame']}, picture of it: {frame['screenshot']['file']}")
    if "testDamage" in frame:
        print(f"CS_DCLF_MESH_DAMAGE was set: {frame['testDamage']}")

    if args.mesh:
        if args.mesh not in by_mesh:
            sys.exit(f"mesh {args.mesh} was not drawn")
        for number in by_mesh[args.mesh]["objects"].split(","):
            print_object(objects[number])
            print_shape(capture, number)
        print_mesh(capture, by_mesh[args.mesh])
        return 0
    if args.x is None or args.y is None:
        print_list(meshes, objects)
        if capture.has("stale.tsv"):
            stale = capture.rows("stale.tsv", "\t")
            print(f"{len(stale)} of {frame['check']['objectsCompared']} objects are drawn with another mesh than their shape has")
            for row in stale[:30]:
                own = row["the shape's mesh"]
                print(f"  object {row['object']} at {row['x']} {row['y']} {row['z']}: {row['name < parents']}\n    {own}")
                print_shape(capture, row["object"])
        return 0
    if not capture.has("object-picture.bin"):
        print(f"There is no object picture ({frame['picture']}). The meshes:")
        print_list(meshes, objects)
        return 1
    picture = frame["picture"]
    width, height = picture["width"], picture["height"]
    shot_width, shot_height = struct.unpack(">II", capture.read(frame["screenshot"]["file"])[16:24])
    if not (0 <= args.x < shot_width and 0 <= args.y < shot_height):
        sys.exit(f"the screenshot is {shot_width} x {shot_height}")
    # With upscaling the frame was drawn smaller, into the picture's top left part.
    x = args.x * picture["drawnWidth"] // shot_width
    y = args.y * picture["drawnHeight"] // shot_height
    data = capture.read("object-picture.bin")
    at = (y * width + x) * 4
    plane = width * height * 4
    draw, triangle = struct.unpack_from("<I", data, at)[0], struct.unpack_from("<I", data, plane + at)[0]
    depth = struct.unpack_from("<f", data, 2 * plane + at)[0]
    if draw == NO_DRAW:
        print(f"({args.x}, {args.y}) has no draw of the Z-prepass: the sky, or something the picture leaves out (mesh/README.txt)")
        return 1
    row = next(d for d in capture.rows("draws.csv", ",") if int(d["draw"]) == draw)
    print(f"({args.x}, {args.y}), drawn as ({x}, {y}): draw {draw} of phase {row['phase']}, triangle {triangle}, depth {depth:.6f}, {row['pixels']} pixels in all")
    if row["object"] in objects:
        print_object(objects[row["object"]])
        print_shape(capture, row["object"])
    else:
        print(f"object {row['object']} is not in the tables: the draw itself is wrong")
    if row["mesh"] in by_mesh:
        print_mesh(capture, by_mesh[row["mesh"]])
    return 0


if __name__ == "__main__":
    sys.exit(main())
