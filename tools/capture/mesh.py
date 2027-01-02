"""mesh/ of a capture: the meshes drawn in one frame, their checks and their history. mesh/README.txt describes the files."""

import struct
from dataclasses import dataclass, field

from frame import CaptureError, reading


def row(capture, name, key, value):
    """The first row of a table of mesh/ whose column has the value, or none."""
    return next((each for each in capture.table("mesh/" + name) if each[key] == value), {})


def section(capture, name, title, number):
    """The lines of history.txt or shapes.txt below the title line of this number, with that line."""
    lines, inside = [], False
    if f"mesh/{name}" in capture:
        for line in capture.bytes(f"mesh/{name}").decode("utf-8", "replace").splitlines():
            if line.startswith(title + " "):
                inside = line.split()[1] == number
            if inside:
                lines.append(line)
    return lines


def shape_lines(capture, number):
    """What the scene learned of an object's shape."""
    lines = section(capture, "shapes.txt", "object", number)
    if not lines:
        return []
    return ["its shape's history" + (" (drawn with another mesh than the shape has)" if lines[0].endswith(" STALE") else ""), *lines[1:]]


def object_lines(capture, row):
    lines = [f"object {row['object']}: {row['name < parents']}",
             f"  owner {row['owner']}, object LOD {'yes' if row['object LOD'] == '1' else 'no'}",
             f"  bound {row['bound x']} {row['bound y']} {row['bound z']}, radius {row['bound radius']}",
             f"  world {row['world (3 rows)']}",
             f"  draws index ranges {row['drawn index ranges']}"]
    if own := row.get("the shape's mesh"):
        lines.append(f"  the shape's own mesh against the drawn one: {own}")
    return lines + shape_lines(capture, row["object"])


def mesh_lines(capture, row):
    lines = [f"mesh {row['mesh']}: {row['result']}" + (f", step: {row['step']}" if row["result"] == "FAILED" else "")]
    lines += [f"  {check:17} {row[check]}" for check in ("vertices", "indices", "index pool", "draw", "indices in range")]
    lines.append(f"  farthest corner {row['farthest corner (radii)']} and longest edge {row['longest edge (radii)']} of the bound's radius"
                 + (" (leaves its bound)" if row["leaves its bound"] == "1" else ""))
    vertices, indices = row["engine's vertices"], row["engine's indices"]
    lines.append(f"  against the engine's own copy: vertices {vertices}, indices {indices}")
    if row["detail"]:
        lines.append(f"  {row['detail']}")
    return lines + (section(capture, "history.txt", "mesh", row["mesh"]) or ["no history"])


@dataclass
class Drawn:
    """What the object picture has at a pixel."""

    x: int  # the pixel in the drawn frame, which upscaling makes smaller than the screenshot
    y: int
    size: tuple  # the screenshot's
    draw: int | None = None
    triangle: int | None = None
    depth: float | None = None
    row: dict = field(default_factory=dict)  # of draws.csv
    object: dict = field(default_factory=dict)  # of objects.tsv
    mesh: dict = field(default_factory=dict)  # of meshes.tsv


NO_DRAW = 0xFFFFFFFF


def need_mesh(capture):
    """mesh/frame.json, or a failure with the manifest's reason."""
    frame = capture.json("mesh/frame.json", {})
    if not frame:
        raise CaptureError(f"{capture.path} has no mesh/ ({capture.section('mesh/meshes.tsv', 'the capture is from a version without it')})")
    return frame


def drawn_at(capture, x, y):
    """The object, mesh and draw at a pixel of the screenshot, from the object picture (mesh/README.txt describes it)."""
    frame = need_mesh(capture)
    if "mesh/object-picture.bin" not in capture:
        raise CaptureError(f"there is no object picture ({frame.get('picture')})")
    picture = frame["picture"]
    file = "mesh/" + frame["screenshot"]["file"]
    with reading(file):
        shot = struct.unpack_from(">II", capture.bytes(file), 16)
    if not (0 <= x < shot[0] and 0 <= y < shot[1]):
        raise CaptureError(f"the screenshot is {shot[0]}x{shot[1]}")
    out = Drawn(x * picture["drawnWidth"] // shot[0], y * picture["drawnHeight"] // shot[1], shot)
    data, plane = capture.bytes("mesh/object-picture.bin"), picture["width"] * picture["height"] * 4
    at = (out.y * picture["width"] + out.x) * 4
    with reading("mesh/object-picture.bin"):
        draw, triangle = (struct.unpack_from("<I", data, plane * i + at)[0] for i in range(2))
        depth = struct.unpack_from("<f", data, 2 * plane + at)[0]
    if draw == NO_DRAW:
        return out
    out.draw, out.triangle, out.depth = draw, triangle, depth

    out.row = row(capture, "draws.csv", "draw", str(draw))
    out.object = row(capture, "objects.tsv", "object", out.row.get("object"))
    out.mesh = row(capture, "meshes.tsv", "mesh", out.row.get("mesh"))
    return out


def head(capture):
    frame = need_mesh(capture)
    return [f"frame {frame['renderFrame']}, picture of it: {frame['screenshot']['file']}"]


def suspects(capture):
    """The failed meshes, those that leave their bound, and the objects drawn with another mesh than their shape has."""
    lines = head(capture)
    meshes = capture.table("mesh/meshes.tsv")
    objects = {each["object"]: each for each in capture.table("mesh/objects.tsv")}
    for title, test in (("failed", lambda m: m["result"] == "FAILED"),
                        ("leave their bound", lambda m: m["leaves its bound"] == "1" and m["result"] != "FAILED")):
        found = [m for m in meshes if test(m)]
        lines.append(f"{len(found)} of {len(meshes)} meshes {title}")
        for mesh in found[:30]:
            owner = objects.get(mesh["objects"].split(",")[0], {})
            lines.append(f"  mesh {mesh['mesh']}, {mesh['pixels']} pixels, {mesh['step']}: {owner.get('name < parents', '?')} ({owner.get('owner', '?')})"
                         f" farthest {mesh['farthest corner (radii)']} radii {mesh['detail']}")
    if "mesh/stale.tsv" in capture:
        stale = capture.table("mesh/stale.tsv")
        lines.append(f"{len(stale)} of {need_mesh(capture)['check']['objectsCompared']} objects are drawn with another mesh than their shape has")
        for row in stale[:30]:
            own = row["the shape's mesh"]
            lines += [f"  object {row['object']} at {row['x']} {row['y']} {row['z']}: {row['name < parents']}", f"    {own}",
                      *([f"    its range in the index pool: {pool}"] if (pool := row.get("index pool", "same")) != "same" else []), *shape_lines(capture, row["object"])]
    return lines


def by_number(capture, number):
    """A mesh by its number in meshes.tsv, with its objects."""
    lines = head(capture)
    mesh = row(capture, "meshes.tsv", "mesh", number)
    if not mesh:
        raise CaptureError(f"mesh {number} was not drawn")
    owners = mesh["objects"].split(",")
    for each in capture.table("mesh/objects.tsv"):
        if each["object"] in owners:
            lines += object_lines(capture, each)
    return lines + mesh_lines(capture, mesh)


def at_pixel(capture, x, y):
    """The object, mesh, draw and material at a pixel of the screenshot."""
    found = drawn_at(capture, x, y)
    lines = [*head(capture), f"pixel {x},{y} of the screenshot ({found.size[0]}x{found.size[1]}), {found.x},{found.y} of the drawn frame"]
    if found.draw is None:
        return [*lines, "object: none of the Z-prepass is there. It is the sky, or what the object picture leaves out (mesh/README.txt)."]
    drawn = found.row
    lines.append(f"draw {found.draw} of phase {drawn.get('phase')}: {drawn.get('index count')} indices from {drawn.get('first index')}, triangle {found.triangle}, "
                 f"depth {found.depth:.6g}, {drawn.get('pixels')} pixels in all")
    lines += object_lines(capture, found.object) if found.object else [f"object {drawn.get('object')} is not in the tables: the draw itself is wrong"]
    lines.append(f"material {found.object.get('material') or 'not known'}")
    return lines + (mesh_lines(capture, found.mesh) if found.mesh else [f"mesh {drawn.get('mesh')}: not checked"])
