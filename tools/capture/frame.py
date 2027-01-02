"""The data of a capture, as its files hold it."""

import contextlib
import csv
import fnmatch
import functools
import json
import pathlib
import re
import struct
import zipfile
import zlib
from collections import Counter
from dataclasses import dataclass, field

FORMAT_VERSION = 1

# Commands that do work, by the kind of work. Everything else is state, a barrier or a note.
WORK = {
    "draw": "draw", "draw-indexed": "draw", "dispatch-mesh": "draw", "dispatch": "dispatch", "trace-rays": "dispatch", "trace-rays-indirect": "dispatch",
    "execute-indirect": "indirect", "copy-texture": "copy", "copy-buffer": "copy", "copy-buffer-to-texture": "copy", "copy-texture-to-buffer": "copy",
    "clear-render-target": "clear", "clear-depth-stencil": "clear", "clear-uav": "clear", "build-acceleration-structure": "build",
    "copy-acceleration-structure": "build", "opaque": "opaque",
}


class CaptureError(Exception):
    pass


@contextlib.contextmanager
def reading(what):
    """Around code that reads or decodes a file: what fails on a damaged or cut one is a CaptureError that names it."""
    try:
        yield
    except (OSError, EOFError, RuntimeError, TypeError, ValueError, struct.error, csv.Error, zipfile.BadZipFile, zlib.error) as error:
        raise CaptureError(f"{what} is damaged or cut short ({error})") from error


def matches(pattern, name):
    """Whether a name is what the user gave: the whole name, a pattern, or a part of it."""
    if "*" in pattern or "?" in pattern:
        return fnmatch.fnmatch(name.lower(), pattern.lower())
    return pattern.lower() in name.lower()


@dataclass
class Run:
    """One pass as one list of the frame ran it."""

    name: str  # empty for commands outside every pass
    epoch: str
    commands: list
    recording: dict
    submission: dict
    skipped: bool = False
    inside: str = ""  # the pass whose list executes this one's

    @property
    def ticket(self):
        return self.submission.get("ticket")

    def work(self):
        return [c for c in self.commands if c["op"] in WORK]


class Capture:
    """The files of a capture's zip or folder."""

    def __init__(self, path, read, names):
        self.path = path
        self._read = read
        # The zip has one folder, named as the capture.
        roots = sorted(n.split("/", 1)[0] + "/" for n in names if n.count("/") == 1 and n.endswith("/manifest.json"))
        self._root = roots[0] if roots and "manifest.json" not in names else ""
        self.names = {n[len(self._root):] for n in names if n.startswith(self._root)}

    @classmethod
    def open(cls, path):
        path = pathlib.Path(path)
        if path.is_dir():
            names = {str(p.relative_to(path)).replace("\\", "/") for p in path.rglob("*") if p.is_file()}
            return cls(path, lambda name: (path / name).read_bytes(), names)
        try:
            archive = zipfile.ZipFile(path)
        except (OSError, zipfile.BadZipFile) as error:
            raise CaptureError(f"{path}: {error}") from error
        return cls(path, archive.read, set(archive.namelist()))

    def __contains__(self, name):
        return name in self.names

    def bytes(self, name):
        if name not in self.names:
            raise CaptureError(f"{self.path} has no {name}")
        with reading(name):
            return self._read(self._root + name)

    @functools.cached_property
    def _contents(self):
        return self.bytes("frame/contents.bin")

    def copied(self, row):
        """The bytes of a copy: a row of frame/contents.jsonl with an offset. A packed one is put back as the GPU wrote it."""
        data = self._contents[row["offset"]:row["offset"] + row["bytes"]]
        if len(data) < row["bytes"]:
            raise CaptureError(f"frame/contents.bin is cut short: {row.get('name', 'a copy')} has {len(data)} of {row['bytes']} bytes")
        if "packed" not in row:
            return data
        # The bytes of all texels' first byte, then of their second, each the difference to the same byte a row above.
        size, texel = row["packed"]
        if size <= 0 or texel <= 0 or size % texel:
            raise CaptureError(f"frame/contents.jsonl is damaged: {row.get('name', 'a copy')} has rows of {size} bytes with texels of {texel}")
        if size > len(data):
            return data  # without a whole row it is stored as it is
        whole = len(data) // size * size
        texels, out = whole // texel, bytearray(data)
        for place in range(texel):
            out[place:whole:texel] = data[place * texels:(place + 1) * texels]
        # A row's sums at once, as one number: the low seven bits of every byte added, then the highest bit without its carry.
        low, high = int.from_bytes(b"\x7f" * size, "little"), int.from_bytes(b"\x80" * size, "little")
        above = 0
        for at in range(0, whole, size):
            line = int.from_bytes(out[at:at + size], "little")
            above = ((above & low) + (line & low)) ^ ((above ^ line) & high)
            out[at:at + size] = above.to_bytes(size, "little")
        return bytes(out)

    def json(self, name, default=None):
        if name not in self.names and default is not None:
            return default
        with reading(name):
            return json.loads(self.bytes(name))

    def lines(self, name):
        """A .jsonl file's objects. None of a file the capture does not have."""
        if name not in self.names:
            return []
        with reading(name):
            return [json.loads(line) for line in self.bytes(name).decode("utf-8").splitlines() if line.strip()]

    def table(self, name):
        """The rows of a .csv or .tsv file by their column names. None of a file the capture does not have."""
        if name not in self.names:
            return []
        lines = [line for line in self.bytes(name).decode("utf-8", "replace").splitlines() if not line.startswith("#")]
        tabs = name.endswith(".tsv")
        with reading(name):
            return list(csv.DictReader(lines, delimiter="\t" if tabs else ",", quoting=csv.QUOTE_NONE if tabs else csv.QUOTE_MINIMAL))

    def section(self, name, unknown):
        """What the manifest says of a part, or unknown when it says nothing."""
        return self.manifest.get("sections", {}).get(name, unknown)

    def contents_rows(self):
        """frame/contents.jsonl's rows, or a failure with the manifest's reason."""
        rows = self.lines("frame/contents.jsonl")
        if not rows:
            why = self.section("frame/contents", "the capture is from a version without them, or CS_CAPTURE_BUDGET_MB=0 turned them off")
            raise CaptureError(f"{self.path} has no frame/contents ({why})")
        return rows

    @functools.cached_property
    def manifest(self):
        return self.json("manifest.json", {})

    @functools.cached_property
    def frame(self):
        """The frame of frame/, or None when the capture has none."""
        return Frame(self) if "frame/frame.json" in self else None

    @functools.cached_property
    def anchor(self):
        """The anchor frame, whose passes' writes frame/contents.jsonl has, or None."""
        return Frame(self, "frame/b/") if "frame/b/frame.json" in self else None

    def need_frame(self, anchor=False):
        frame, root = (self.anchor, "frame/b/") if anchor else (self.frame, "frame/")
        if not frame:
            why = self.section(root, "it is from a version without one, or was cut short")
            raise CaptureError(f"{self.path} has no {root} ({why})")
        return frame


class Frame:
    """One frame's submissions, recordings, schedules and objects: frame/ as the game was playing, or frame/b/, the anchor frame."""

    def __init__(self, capture, root="frame/"):
        self.capture = capture
        self.root = root
        self.info = capture.json(root + "frame.json")
        if self.info.get("formatVersion") != FORMAT_VERSION:
            raise CaptureError(f"{capture.path}: {root} is of format {self.info.get('formatVersion')}, and this tool reads {FORMAT_VERSION}")
        self.sizes = capture.json(root + "sizes.json", {})

    @functools.cached_property
    def events(self):
        return self.capture.lines(self.root + "submissions.jsonl")

    @functools.cached_property
    def recordings(self):
        return {r["id"]: r for r in self.capture.lines(self.root + "recordings.jsonl")}

    @functools.cached_property
    def resources(self):
        return {r["id"]: r for r in self.capture.lines(self.root + "resources.jsonl") if r["type"] != "acceleration-structure"}

    @functools.cached_property
    def pipelines(self):
        return {p["id"]: p for p in self.capture.lines(self.root + "pipelines.jsonl")}

    @functools.cached_property
    def descriptors(self):
        return self.capture.table(self.root + "descriptors.csv")

    @functools.cached_property
    def tickets(self):
        return {e["sequence"]: e for e in self.events if e["kind"] == "ticket"}

    @functools.cached_property
    def schedules(self):
        """Per epoch number: its schedules and the executions of them."""
        out = {}
        for ticket in self.tickets.values():
            if ticket["epoch"] not in out and self.root + ticket["schedule"] in self.capture:
                out[ticket["epoch"]] = self.capture.json(self.root + ticket["schedule"])
        return out

    def name(self, resource):
        """A resource's name, or its id without one."""
        if not resource:
            return "none"
        return self.resources.get(resource, {}).get("name") or f"resource {resource}"

    @functools.cached_property
    def runs(self):
        """Every pass in the order the lists were submitted. Queues run beside each other, so that is not one timeline."""
        out = []
        for event in self.events:
            if event["kind"] != "submit":
                continue
            for entry in event["lists"]:
                ticket = entry.get("ticket", event.get("ticket"))
                epoch = self.tickets[ticket]["name"] if ticket in self.tickets else event.get("what") or entry.get("what", "")
                submission = {"ticket": ticket, "queue": event.get("queue"), "sequence": event["sequence"], "batch": entry.get("batch")}
                self._add(out, entry["recording"], epoch, submission, "")
        return out

    def _add(self, out, serial, epoch, submission, inside):
        recording = self.recordings.get(serial)
        if not recording:
            return
        for entry in recording["entries"]:
            run = Run(entry["pass"] or "", epoch, entry["commands"], recording, submission, entry.get("skipped", False), inside)
            out.append(run)
            for command in entry["commands"]:
                if command["op"] == "execute-lists":
                    for each in command["lists"]:
                        self._add(out, each["recording"], epoch, submission, run.name)

    @functools.cached_property
    def _values(self):
        blocks = {(block["ticket"], block["block"]): block for block in self.capture.lines(self.root + "values.jsonl")}
        data = self.capture.bytes(self.root + "values.bin") if self.root + "values.bin" in self.capture else b""
        return blocks, data

    def values(self, ticket):
        """The host-written blocks of a ticket's run: name and bytes."""
        blocks, data = self._values
        return {name: data[b["at"]:b["at"] + b["bytes"]] for (of, name), b in blocks.items() if of == ticket}

    def counts(self, run, source):
        """The four words a 'counts-from' names, or None when the capture does not have them."""
        blocks, data = self._values
        block = blocks.get((run.ticket, source["block"]))
        if not block:
            return None
        if source["offset"] + 16 > block["bytes"]:
            # A run's block ends after its last written byte. What follows is zero.
            part = data[block["at"] + source["offset"]:block["at"] + block["bytes"]] if source["offset"] < block["bytes"] else b""
            return struct.unpack("<4I", part.ljust(16, b"\0"))
        return struct.unpack_from("<4I", data, block["at"] + source["offset"])


@dataclass
class Extent:
    """A size a run's commands state."""

    what: str  # area, viewport, scissor, copy, groups
    width: int
    height: int
    x: int = 0
    y: int = 0

    def text(self):
        corner = f"+{self.x}+{self.y}" if self.x or self.y else ""
        return f"{self.what} {self.width}x{self.height}{corner}"


@dataclass
class Shape:
    """What a run does, in short."""

    counts: Counter = field(default_factory=Counter)  # work kind: number
    extents: list = field(default_factory=list)
    opaque: list = field(default_factory=list)

    def text(self):
        work = [f"{count} {kind}{'s' if count > 1 and kind != 'dispatch' and kind != 'copy' else ''}" for kind, count in self.counts.items()]
        work += [f"opaque: {name}" for name in self.opaque]
        return ", ".join(work) or "no work"


def shape(frame, run):
    out = Shape()
    seen = set()
    pending = None
    unnamed = False

    def extent(*args):
        one = Extent(*args)
        if one.text() not in seen:
            seen.add(one.text())
            out.extents.append(one)

    for command in run.commands:
        op = command["op"]
        kind = WORK.get(op)
        if kind == "opaque":
            # The list was handed out. The work's own name follows, when it has one.
            if command["what"]:
                out.opaque.append(command["what"])
            else:
                unnamed = True
            continue
        if kind:
            out.counts[kind] += 1
        if op == "targets":
            extent("area", command["width"], command["height"], command["x"], command["y"])
        elif op == "viewports":
            for x, y, width, height, *_ in command["areas"]:
                if all(isinstance(v, (int, float)) for v in (x, y, width, height)):
                    extent("viewport", round(width), round(height), round(x), round(y))
        elif op == "scissors":
            for x, y, width, height in command["areas"]:
                extent("scissor", width, height, x, y)
        elif op == "copy-size":
            extent("copy", command["width"], command["height"])
        elif op == "dispatch":
            extent("groups", command["x"], command["y"])
        elif op == "counts-from":
            pending = command
        elif op == "execute-indirect":
            if pending and not pending["draw"] and (words := frame.counts(run, pending)):
                extent("groups", words[0], words[1])
            pending = None
    if unnamed and not out.opaque:
        out.opaque.append("unnamed work")
    return out


def natural(text):
    return [int(part) if part.isdigit() else part for part in re.split(r"(\d+)", text)]
