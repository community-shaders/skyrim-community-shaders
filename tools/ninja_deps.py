"""Check and repair ninja's dependency log (.ninja_deps). Run it only under the build folder's lock (build_lock.py).

The log is a header and records. A path record gives a path the next id: 0 for the first, and so on. It ends in the
complement of that id. A deps record names an output, its time and its inputs by id.

Two ninjas that write to one folder at the same time both hand out the next ids, so the log gets a path record with an id that
is already taken. Ninja stops reading there and drops everything after it, but keeps the bad record. So every later build loses
what the one before it recorded, and compiles it again.

The repair takes the bad path records out. An id that such a record claimed can mean two paths in the records after it: the one
the log gives it, or the one its writer meant. A deps record that uses such an id is dropped too, unless the id is an input and the
record also names the bad record's path by that path's own id, which only the other writer can do. Ninja builds an output again when it has no deps record
or an old one, so a dropped record costs a compile and never leaves a stale object.
"""

import os
import struct
from dataclasses import dataclass, field

NAME = ".ninja_deps"
HEADER = b"# ninjadeps\n" + struct.pack("<i", 4)
DEPS_BIT = 0x80000000
# Ninja refuses larger records (kMaxRecordSize).
MAX_RECORD = (1 << 19) - 1
TORN = "a torn last record"


@dataclass
class Scan:
    """What a log holds. data is the log without its faults. unsafe says why it cannot be repaired."""

    bad_paths: list = field(default_factory=list)
    dropped_deps: list = field(default_factory=list)
    torn: bool = False
    unsafe: str = ""
    data: bytes = b""

    @property
    def healthy(self):
        return not (self.bad_paths or self.dropped_deps or self.torn or self.unsafe)

    def text(self):
        parts = []
        if self.bad_paths:
            parts.append(f"{len(self.bad_paths)} path record(s) with a wrong id (the first is {self.bad_paths[0]})")
        if self.dropped_deps:
            parts.append(f"{len(self.dropped_deps)} deps record(s) that used such an id (those outputs build again)")
        if self.torn:
            parts.append(TORN)
        return ", ".join(parts)


def scan(log):
    """Reads a whole log. Never raises on a damaged one."""
    found = Scan()
    if log[: len(HEADER)] != HEADER:
        found.unsafe = "its header is not the one this ninja version writes"
        return found
    out = bytearray(HEADER)
    ids = {}  # path -> id
    claimed = {}  # an id a removed path record claimed -> the paths it was claimed for
    names = []
    at = len(HEADER)
    while at < len(log):
        if at + 4 > len(log):
            found.torn = True
            break
        head = struct.unpack_from("<I", log, at)[0]
        size = head & ~DEPS_BIT
        is_deps = bool(head & DEPS_BIT)
        # Past a size no ninja writes, nothing says where the next record starts.
        if size > MAX_RECORD or size % 4 or size < (12 if is_deps else 8):
            found.unsafe = f"the record at byte {at} has an impossible size ({size})"
            return found
        end = at + 4 + size
        if end > len(log):
            found.torn = True
            break
        body = log[at + 4 : end]
        if is_deps:
            values = struct.unpack(f"<{size // 4}I", body)
            used = {values[0], *values[3:]}
            if max(used) >= len(names) or values[0] in claimed or any(is_ambiguous(i, used, claimed, ids) for i in used & claimed.keys()):
                found.dropped_deps.append(names[values[0]] if values[0] < len(names) else f"id {values[0]}")
                at = end
                continue
        else:
            path = body[:-4].rstrip(b"\0")
            path_id = ~struct.unpack_from("<I", body, size - 4)[0] & 0xFFFFFFFF
            if path_id != len(names) or path in ids:
                claimed.setdefault(path_id, set()).add(path)
                found.bad_paths.append(path.decode("utf-8", "replace"))
                at = end
                continue
            ids[path] = path_id
            names.append(path.decode("utf-8", "replace"))
        out += log[at:end]
        at = end
    found.data = bytes(out)
    return found


def is_ambiguous(path_id, used, claimed, ids):
    """Whether a deps record may mean a removed record's path by the input path_id."""
    return any(ids.get(path) not in used or ids.get(path) == path_id for path in claimed[path_id])


def repair(build, log=print):
    """Repairs a build folder's log in place, or deletes one that can't be repaired. Prints one line when it does either, and
    nothing for a healthy or missing log. Returns "ok", "repaired" or "deleted"."""
    path = os.path.join(build, NAME)
    try:
        with open(path, "rb") as f:
            data = f.read()
    except FileNotFoundError:
        return "ok"
    if not data:
        return "ok"
    found = scan(data)
    if found.healthy:
        return "ok"
    if not found.unsafe and not scan(found.data).healthy:
        found.unsafe = "it still has faults after the repair"
    if found.unsafe:
        os.unlink(path)
        log(f"{path} is damaged and can't be repaired safely: {found.unsafe}. Deleted it: the next build compiles everything once")
        return "deleted"
    temporary = path + ".tmp"
    with open(temporary, "wb") as f:
        f.write(found.data)
    os.replace(temporary, path)
    log(f"repaired {path}: removed {found.text()}")
    return "repaired"
