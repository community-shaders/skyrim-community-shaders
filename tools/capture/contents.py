"""What the anchor frame's passes wrote (frame/contents.*), and what each of them read, texel by texel."""

import bisect
import csv
import functools
import io
import math
import struct
from dataclasses import dataclass, field

from checks import nan_words_of
from frame import WORK, CaptureError, matches, shape

# Texture sizes of one shape are taken as pictures of the same screen.
SAME_SHAPE = 0.02


def small_float(bits, mantissa):
    """An unsigned float of 5 exponent bits, as R11G11B10_Float has."""
    exponent, fraction = bits >> mantissa, bits & ((1 << mantissa) - 1)
    if exponent == 31:
        return math.nan if fraction else math.inf
    if exponent == 0:
        return fraction / (1 << mantissa) * 2.0**-14
    return (1 + fraction / (1 << mantissa)) * 2.0 ** (exponent - 15)


def _packed(bits, scale):
    def decode(data):
        word, out = int.from_bytes(data, "little"), []
        for count, most in zip(bits, scale):
            out.append((word & ((1 << count) - 1)) / most)
            word >>= count
        return tuple(out)
    return decode


def _uniform(code, count, scale=1):
    def decode(data):
        values = struct.unpack(f"<{count}{code}", data)
        return values if scale == 1 else tuple(v / scale for v in values)
    return decode


def _r11g11b10(data):
    word = int.from_bytes(data, "little")
    return small_float(word & 2047, 6), small_float(word >> 11 & 2047, 6), small_float(word >> 22, 5)


def texel_format(name):
    """(bytes, decoder) of a format's texel in a copy, or None. A depth-stencil format's copy has its depth alone."""
    name = name.replace("_sRGB", "").replace("_Typeless", "_UInt")
    special = {
        "R11G11B10_Float": (4, _r11g11b10), "R10G10B10A2_UNorm": (4, _packed((10, 10, 10, 2), (1023, 1023, 1023, 3))),
        "D24_UNorm_S8_UInt": (4, _packed((24,), (0xFFFFFF,))), "D32_Float": (4, _uniform("f", 1)), "D32_Float_S8X24_UInt": (4, _uniform("f", 1)),
        "D16_UNorm": (2, _uniform("H", 1, 65535)), "A8_UNorm": (1, _uniform("B", 1, 255)),
    }
    if name in special:
        return special[name]
    layout, _, kind = name.rpartition("_")
    codes = {("Float", 16): ("e", 1), ("Float", 32): ("f", 1), ("UNorm", 8): ("B", 255), ("UNorm", 16): ("H", 65535), ("UInt", 8): ("B", 1),
        ("UInt", 16): ("H", 1), ("UInt", 32): ("I", 1), ("SInt", 8): ("b", 1), ("SInt", 16): ("h", 1), ("SInt", 32): ("i", 1)}
    for bits in (8, 16, 32):
        for count, channels in ((1, "R"), (2, "RG"), (3, "RGB"), (4, "RGBA"), (4, "BGRA")):
            if layout == "".join(f"{c}{bits}" for c in channels) and (kind, bits) in codes:
                code, scale = codes[kind, bits]
                return count * bits // 8, _uniform(code, count, scale)
    return None


@dataclass
class Value:
    """What a texel holds, or the mean of the texels around it."""

    channels: tuple
    texels: str = ""  # of a reduced picture: how many texels of the resource it is the mean of

    @property
    def bad(self):
        return any(isinstance(c, float) and not math.isfinite(c) for c in self.channels)

    @property
    def nan(self):
        return any(isinstance(c, float) and math.isnan(c) for c in self.channels)

    def text(self):
        out = " ".join(str(c) if isinstance(c, int) else f"{c:.6g}" for c in self.channels)
        return out + (f" (the mean of {self.texels} texels, from the reduced picture)" if self.texels else "")


class Copy:
    """One copy of what a pass wrote, or of what it was about to read."""

    def __init__(self, contents, row):
        self.contents, self.row = contents, row

    def __getattr__(self, name):
        try:
            return self.__dict__["row"][name]
        except KeyError:
            raise AttributeError(name) from None

    @functools.cached_property
    def data(self):
        return self.contents.capture.copied(self.row)

    @property
    def is_input(self):
        return self.row.get("input", False)

    def at(self, x, y):
        """The value at a texel of the resource's whole mip 0, or None when the copy does not have it."""
        if self.what == "buffer" or self.slice or self.row.get("depth", 1) > 1:
            return None
        x, y = x >> self.mip, y >> self.mip
        if x >= self.width or y >= self.height:
            return None
        if self.what == "full":
            known = texel_format(self.format)
            column, line = x - self.row.get("x", 0), y - self.row.get("y", 0)
            if not known or not (0 <= column < self.row.get("columns", self.width) and 0 <= line < self.rows):
                return None
            size, decode = known
            at = line * self.rowPitch + column * size
            return Value(decode(self.data[at:at + size]))
        across, down = self.gridWidth, self.gridHeight
        # The cell whose texels, as the reduce shader takes them, have this one.
        cell_x, cell_y = min(((x + 1) * across - 1) // self.width, across - 1), min(((y + 1) * down - 1) // self.height, down - 1)
        at = (cell_y * across + cell_x) * 8
        width, height = max(self.width // across, 1), max(self.height // down, 1)
        return Value(struct.unpack_from("<4H" if self.row.get("integer") else "<4e", self.data, at), f"{width}x{height}" if width * height > 1 else "")

    def nan_place(self):
        """A texel of a reduced picture's cell with a NaN, or None."""
        count = self.gridWidth * self.gridHeight * 4
        for i, half in enumerate(struct.unpack_from(f"<{count}H", self.data)) if not self.row.get("integer") else ():
            if half & 0x7C00 == 0x7C00 and half & 0x3FF:
                down, across = divmod(i // 4, self.gridWidth)
                return across * self.width // self.gridWidth << self.mip, down * self.height // self.gridHeight << self.mip
        return None

    @property
    def bad_texels(self):
        return self.row.get("nan", 0) + self.row.get("inf", 0)


@dataclass
class Step:
    """One pass of the anchor frame."""

    index: int
    name: str
    stage: str
    epoch: int
    ticket: int
    batch: int
    position: int
    ran: bool = True
    reads: list = field(default_factory=list)  # resource handles, in the schedule's order
    writes: list = field(default_factory=list)
    copies: list = field(default_factory=list)
    inputs: list = field(default_factory=list)
    left: dict = field(default_factory=dict)  # a resource's name: why it has no copy


class Contents:
    """The anchor frame's passes in the order they ran, each with its reads, its writes and the copies of them."""

    def __init__(self, capture):
        self.capture = capture
        self.frame = capture.need_frame(anchor=True)
        self.rows = capture.lines("frame/contents.jsonl")
        if not self.rows:
            raise CaptureError(f"{capture.path} has no frame/contents ({no_contents(capture)})")
        self.failed = {row["name"]: row["failed"] for row in self.rows if row["kind"] == "epoch" and row.get("failed")}
        self.steps = self._steps()
        self.writers = {}
        for step in self.steps:
            for handle in step.writes if step.ran else ():
                self.writers.setdefault(handle, []).append(step.index)

    def _steps(self):
        rows, copies, elsewhere = {}, {}, {}
        for row in self.rows:
            if row["kind"] == "pass":
                rows[row["epoch"], row["batch"], row["pass"]] = row
            elif row["kind"] == "copy":
                copies.setdefault((row["epoch"], row["batch"], row["pass"]), []).append(Copy(self, row))
            elif row["kind"] == "elsewhere":
                elsewhere.setdefault((row["epoch"], row["batch"], row["pass"]), {})[row["name"]] = f"whole in {row['file']}"
        ran = {(run.ticket, run.name) for run in self.frame.runs if run.name and not run.skipped}
        steps, taken = [], set()
        for sequence, ticket in sorted(self.frame.tickets.items()):
            schedule = self.frame.schedules.get(ticket["epoch"])
            for execution in schedule["executions"] if schedule else ():
                if execution["ticket"] != sequence or execution["schedule"] >= len(schedule["schedules"]):
                    continue
                # The copies are of an epoch's first run in the frame.
                first = ticket["epoch"] not in taken
                taken.add(ticket["epoch"])
                backings = [each.get("resource") for each in execution["resources"]]
                passes = [each for executable in schedule["schedules"][execution["schedule"]]["executables"] for each in executable["passes"]]
                for each in sorted(passes, key=lambda p: (p["batch"], p["position"])):
                    step = Step(len(steps), each["name"], ticket["name"], ticket["epoch"], sequence, each["batch"], each["position"])
                    for access in each["accesses"]:
                        handle = backings[access["resource"]] if access["resource"] < len(backings) else None
                        into = step.writes if access["write"] else step.reads
                        if handle and handle not in into:
                            into.append(handle)
                    place = (ticket["epoch"], each["batch"], each["position"])
                    row = rows.get(place) if first else None
                    if row and row["name"] == each["name"]:
                        step.ran = row["ran"]
                        step.left = {**elsewhere.get(place, {}), **dict(map(tuple, row.get("left", [])))}
                        for copy in copies.get(place, ()):
                            (step.inputs if copy.is_input else step.copies).append(copy)
                            # A pass may write what only its barriers say.
                            if not copy.is_input and copy.resource not in step.writes:
                                step.writes.append(copy.resource)
                    else:
                        step.ran = (sequence, each["name"]) in ran
                    steps.append(step)
        return steps

    def size(self, handle):
        known = self.frame.resources.get(handle, {})
        if known.get("type", "").startswith("texture2d") and known.get("depthOrLayers", 1) == 1:
            return known["width"], known["height"]
        return None

    def across(self, handle, x, y, other):
        """The texel of another texture at the same place of the screen, or None when it is no picture of the screen."""
        mine, its = self.size(handle), self.size(other)
        if not mine or not its or abs(mine[0] / mine[1] / (its[0] / its[1]) - 1) > SAME_SHAPE:
            return None
        return min(int((x + 0.5) * its[0] / mine[0]), its[0] - 1), min(int((y + 0.5) * its[1] / mine[1]), its[1] - 1)

    def last_writer(self, handle, before):
        """The pass that last wrote a resource before a step, or None."""
        steps = self.writers.get(handle, [])
        at = bisect.bisect_left(steps, before)
        return self.steps[steps[at - 1]] if at else None

    def written(self, step, handle, x, y):
        """The value a pass left at a texel: from a whole copy when there is one. None without a copy that has it."""
        found = [copy for copy in step.copies if copy.resource == handle and copy.what != "buffer"]
        for copy in sorted(found, key=lambda c: (c.what != "full", c.mip)):
            if (value := copy.at(x, y)) is not None:
                return value
        # What a later pass read of it is the same, until the next pass that writes it.
        for later in self.steps[step.index + 1:]:
            for copy in later.inputs:
                if copy.resource == handle and copy.what == "full" and (value := copy.at(x, y)) is not None:
                    return value
            if later.ran and handle in later.writes:
                break
        return None

    def before(self, step, handle, x, y):
        """The value a pass finds at a texel."""
        for copy in sorted((c for c in step.inputs if c.resource == handle and c.what != "buffer"), key=lambda c: c.what != "full"):
            if (value := copy.at(x, y)) is not None:
                return value
        writer = self.last_writer(handle, step.index)
        if writer:
            return self.written(writer, handle, x, y)
        for each in self.steps[:step.index]:
            for copy in each.inputs:
                if copy.resource == handle and copy.what != "buffer" and (value := copy.at(x, y)) is not None:
                    return value
        return None

    def reduced(self, step, handle):
        return next((c for c in step.copies if c.resource == handle and c.what == "reduced"), None)

    def changed(self, step, handle, x, y):
        """Whether a pass changed a texel: False only when copies of one kind, before and after it, are the same there."""
        pairs = []
        earlier = self.last_writer(handle, step.index)
        sources = (earlier.copies if earlier else []) + step.inputs
        for after in step.copies:
            for old in sources:
                if after.resource == old.resource == handle and after.what == old.what != "buffer" and after.mip == old.mip and after.slice == old.slice:
                    pairs.append((after.at(x, y), old.at(x, y)))
        return not any(a is not None and b is not None and struct.pack(f"<{len(a.channels)}d", *a.channels) == struct.pack(f"<{len(b.channels)}d", *b.channels)
            for a, b in pairs)

    def opaque(self, step):
        """The work of a pass that the capture has no commands of."""
        names = []
        for run in self._runs.get((step.ticket, step.name), ()):
            names += shape(self.frame, run).opaque
        return names

    @functools.cached_property
    def _runs(self):
        out = {}
        for run in self.frame.runs:
            if run.name:
                out.setdefault((run.ticket, run.name), []).append(run)
        return out

    def clears(self, step, handle):
        """Whether a pass starts from a cleared or undefined resource, so what was there before it is no input."""
        for run in self._runs.get((step.ticket, step.name), ()):
            for command in run.commands:
                if command["op"] == "targets":
                    for view in [*command["colors"], *([command["depth"]] if command.get("depth") else [])]:
                        if view["resource"] == handle and view.get("load") in ("clear", "discard", "dont-care"):
                            return True
                if command["op"] in ("clear-render-target", "clear-depth-stencil", "clear-uav") and command["resource"] == handle:
                    return True
                if command["op"] in WORK and command["op"] not in ("opaque",):
                    break
        return False

    def blocks(self, step):
        """The host-written blocks named like a pass: it reads some of them, and nothing says which."""
        family = step.name.split("@")[0].split(".")[:2]
        return {name: data for name, data in self.frame.values(step.ticket).items() if len(family) == 2 and name.split("::")[0].split(".")[:2] == family}

    def cpu_nans(self, step):
        """NaN the processor gave a pass: in its push constants, and in the blocks named like it."""
        found = []
        for run in self._runs.get((step.ticket, step.name), ()):
            for command in run.commands:
                if command["op"] == "push":
                    found += [f"push constant word {command['offset'] + i}" for i in nan_words_of(command["words"])]
        for name, data in self.blocks(step).items():
            words = struct.unpack(f"<{len(data) // 4}I", data[: len(data) // 4 * 4])
            found += [f"{name} word {i}" for i in nan_words_of(words)]
        return found


def no_contents(capture):
    return capture.manifest.get("sections", {}).get("frame/contents", "the capture is from a version without them, or CS_CAPTURE_CONTENTS turned them off")


def find(contents, pattern):
    """The resource of a name or handle that the frame writes. Of several, the one written last."""
    frame = contents.frame
    known = [h for h in {*contents.writers, *(h for s in contents.steps for h in s.reads)} if h in frame.resources]
    found = [h for h in known if pattern in (h, frame.name(h))] or [h for h in known if matches(pattern, frame.name(h))]
    names = sorted({frame.name(h) for h in found})
    if not found:
        raise CaptureError(f"no resource of the anchor frame matches '{pattern}'")
    if len(names) > 1:
        raise CaptureError(f"{len(names)} resources match '{pattern}': {', '.join(names[:12])}")
    return max(found, key=lambda h: contents.writers.get(h, [-1])[-1])


@dataclass
class Origin:
    """Where a NaN or an infinity starts: a pass whose output has one and whose inputs do not."""

    step: Step
    resource: str
    cpu: list
    nan: bool  # or an infinity, which some passes write on purpose


@dataclass
class Trace:
    """The passes that may have made a texel's value, from its last writer back."""

    origins: list
    passes: list  # names, in the order of the lines
    lines: list


def trace(contents, handle, x, y, most=200):
    """The Trace of a texel."""
    frame = contents.frame
    size = contents.size(handle)
    if not size or not (0 <= x < size[0] and 0 <= y < size[1]):
        raise CaptureError(f"{frame.name(handle)} is " + (f"{size[0]}x{size[1]}" if size else "no plain 2D texture"))
    lines, origins, passes, earlier = [], [], [], []
    # Passes with a NaN both in what they read and in a block named like them. The block may be another pass's of the family.
    shared = []
    # What holds a NaN comes first, then what has one elsewhere, then an infinity, then the rest, nearest passes first.
    seen, queue = set(), [(handle, x, y, len(contents.steps), 0, 3)]
    hidden = 0
    while queue:
        queue.sort(key=lambda entry: (entry[5], entry[4]))
        resource, at_x, at_y, before, depth, _ = queue.pop(0)
        step = contents.last_writer(resource, before)
        passed = 0
        while step and not contents.changed(step, resource, at_x, at_y):
            passed += 1
            step = contents.last_writer(resource, step.index)
        name = f"{frame.name(resource)} at {at_x},{at_y}"
        if not step:
            if (resource, None) not in seen:
                seen.add((resource, None))
                value = contents.before(contents.steps[min(before, len(contents.steps) - 1)], resource, at_x, at_y)
                earlier.append(f"  {name}: {value.text() if value else 'no copy has it'}")
            continue
        if (resource, step.index) in seen:
            continue
        seen.add((resource, step.index))
        if len(seen) > most:
            hidden += 1
            continue
        passes.append(step.name)
        value = contents.written(step, resource, at_x, at_y)
        picture = contents.reduced(step, resource)
        text = value.text() if value else "no copy has it" + (f": {step.left[frame.name(resource)]}" if frame.name(resource) in step.left else
            f": {contents.failed[step.stage]}" if step.stage in contents.failed else "")
        bad = bool(value and value.bad)
        if not bad and picture and picture.bad_texels:
            text += f"; {picture.bad_texels} of the picture's texels are NaN or infinite"
        lines.append(f"[{depth}] {name}: {text}{'  <- NaN or infinity' if bad else ''}")
        lines.append(f"      written by {step.name}, pass {step.index} of the frame, in {step.stage}" + (f" ({passed} later passes left the texel as it was)" if passed else ""))
        if what := contents.opaque(step):
            lines.append(f"      ends here: the capture cannot see what {', '.join(what)} does")
            continue
        inputs = []
        for other in [*step.reads, *([resource] if resource not in step.reads and not contents.clears(step, resource) else [])]:
            place = (at_x, at_y) if other == resource else contents.across(resource, at_x, at_y, other)
            writer = contents.last_writer(other, step.index)
            source = contents.reduced(writer, other) if writer else next((c for c in step.inputs if c.resource == other and c.what == "reduced"), None)
            if not place and bad and source and source.row.get("nan") and contents.size(other):
                # No picture of the screen, such as a spectrum, has no texel for this one. A NaN in it may reach any.
                place = source.nan_place()
            if not place:
                continue
            found = contents.before(step, other, *place)
            rank = 0 if found and found.nan else 1 if source and source.row.get("nan") else 2 if found and found.bad else 3
            inputs.append((other, place, found, bool(found and found.bad), bool(source and source.bad_texels), rank))
        for other, place, found, is_bad, near, _ in inputs:
            lines.append(f"      reads {frame.name(other)} at {place[0]},{place[1]}: {found.text() if found else 'no copy has it'}" +
                ("  <- NaN or infinity" if is_bad else "  (NaN or infinity elsewhere in it)" if near else ""))
        follow = inputs
        if bad:
            # A NaN comes from a NaN. A filter may take it from beside the texel.
            follow = [i for i in inputs if i[3]] or [i for i in inputs if i[4]]
            cpu = contents.cpu_nans(step)
            if cpu:
                lines.append(f"      the processor gave it NaN: {', '.join(cpu[:8])}")
            if not follow or any(each.startswith("push") for each in cpu):
                origins.append(Origin(step, frame.name(resource), cpu, value.nan or bool(cpu)))
            elif cpu:
                shared.append(Origin(step, frame.name(resource), cpu, True))
        elif blocks := contents.blocks(step):
            lines.append(f"      host-written blocks named like it: {', '.join(f'{name} ({len(data)} bytes)' for name, data in blocks.items())}")
        queue += [(other, *place, step.index, depth + 1, rank) for other, place, _, _, _, rank in follow]
    if not any(origin.nan for origin in origins):
        origins += shared
    if hidden:
        lines.append(f"and {hidden} more writes (--most)")
    if earlier:
        lines += ["", "Left by earlier frames, or written by none of the frame's passes:", *earlier]
    for title, those in (("NaN starts in:", [o for o in origins if o.nan]), ("Infinity starts in (some passes write it on purpose, for 'nothing here'):", [o for o in origins if not o.nan])):
        if those:
            lines += ["", title]
        for origin in sorted(those, key=lambda o: not o.cpu):
            lines.append(f"  {origin.step.name} ({origin.step.stage}), which writes {origin.resource}: " +
                (f"the processor gave it NaN ({', '.join(origin.cpu[:4])})" if origin.cpu else "nothing it reads has one there"))
    lines += ["", "These are candidates: a pass may read a texel elsewhere, and what it reads through bindless tables is not all declared."]
    return Trace(origins, passes, lines)


def final_image(contents):
    """The texture the screenshot was copied from."""
    for step in reversed(contents.steps):
        if step.name == "cs.screenshot.copy" and step.ran and step.reads:
            return step.reads[0]
    raise CaptureError("the anchor frame has no copy of its final image: the capture took no screenshot of it")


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


def drawn_at(capture, x, y):
    """The object, mesh and draw at a pixel of the screenshot, from the object picture (mesh/README.txt describes it)."""
    frame = capture.json("mesh/frame.json", {})
    if not frame:
        raise CaptureError(f"{capture.path} has no mesh/ ({capture.manifest.get('sections', {}).get('mesh/meshes.tsv', 'the capture is from a version without it')})")
    if "mesh/object-picture.bin" not in capture:
        raise CaptureError(f"there is no object picture ({frame.get('picture')})")
    picture = frame["picture"]
    shot = struct.unpack(">II", capture.bytes("mesh/" + frame["screenshot"]["file"])[16:24])
    if not (0 <= x < shot[0] and 0 <= y < shot[1]):
        raise CaptureError(f"the screenshot is {shot[0]}x{shot[1]}")
    out = Drawn(x * picture["drawnWidth"] // shot[0], y * picture["drawnHeight"] // shot[1], shot)
    data, plane = capture.bytes("mesh/object-picture.bin"), picture["width"] * picture["height"] * 4
    at = (out.y * picture["width"] + out.x) * 4
    draw, triangle = (struct.unpack_from("<I", data, plane * i + at)[0] for i in range(2))
    if draw == NO_DRAW:
        return out
    out.draw, out.triangle, out.depth = draw, triangle, struct.unpack_from("<f", data, 2 * plane + at)[0]

    def row(name, delimiter, key, value):
        rows = csv.DictReader(io.StringIO(capture.bytes(f"mesh/{name}").decode("utf-8", "replace")), delimiter=delimiter, quoting=csv.QUOTE_NONE)
        return next((r for r in rows if r[key] == str(value)), {})

    out.row = row("draws.csv", ",", "draw", draw)
    out.object = row("objects.tsv", "\t", "object", out.row.get("object"))
    out.mesh = row("meshes.tsv", "\t", "mesh", out.row.get("mesh"))
    return out


def pixel(capture, x, y, most=200):
    """What is drawn at a pixel of the screenshot, and the trace of its colour, as a Trace with the lines of both."""
    contents = Contents(capture)
    lines = []
    try:
        found = drawn_at(capture, x, y)
    except CaptureError as error:
        lines.append(f"object: not known, {error}")
    else:
        lines.append(f"pixel {x},{y} of the screenshot ({found.size[0]}x{found.size[1]}), {found.x},{found.y} of the drawn frame")
        if found.draw is None:
            lines.append("object: none of the Z-prepass is there. It is the sky, or what the object picture leaves out (mesh/README.txt).")
        else:
            thing, mesh, row = found.object, found.mesh, found.row
            lines.append(f"object {row.get('object')}: {thing.get('name < parents', 'not in objects.tsv')}, {thing.get('owner', '?')}, depth {found.depth:.6g}")
            lines.append(f"mesh {row.get('mesh')}: {mesh.get('result', 'not checked')}" + (f", {mesh.get('step')}: {mesh.get('detail')}" if mesh.get("result") == "FAILED" else ""))
            lines.append(f"draw {found.draw}: {row.get('index count')} indices from {row.get('first index')}, triangle {found.triangle}")
            lines.append(f"material {thing.get('material') or 'not known'}")
    image = final_image(contents)
    lines += ["", f"The colour, back from {contents.frame.name(image)}:"]
    traced = trace(contents, image, x, y, most)
    traced.lines[:0] = lines
    return traced
