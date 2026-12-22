"""passes, pass, resource, diff and contents: a frame as text."""

import difflib
import pathlib
import re
import struct
import zlib

from frame import WORK, CaptureError, matches, natural, shape

BARRIERS = ("barriers",)


def table(rows, header):
    widths = [max(len(str(row[i])) for row in [header, *rows]) for i in range(len(header))]
    return ["  ".join(str(cell).ljust(width) for cell, width in zip(row, widths)).rstrip() for row in [header, *rows]]


def label(run):
    return run.name or ("(commands of the list)" if not run.inside else "(commands of a list)")


def passes(frame, pattern=None, skipped=False):
    rows = []
    for run in frame.runs:
        if run.skipped and not skipped or pattern and not matches(pattern, run.name):
            continue
        what = shape(frame, run)
        if not run.name and not what.counts and not what.opaque:
            continue
        rows.append((len(rows), run.epoch, ("  in " + run.inside + ": " if run.inside else "") + label(run), run.submission["queue"] or "",
            "skipped" if run.skipped else f"frame {run.recording['madeFrame']}" if run.recording["kept"] else "this frame", what.text(),
            "; ".join(e.text() for e in what.extents)))
    if not rows:
        raise CaptureError(f"no pass matches '{pattern}'" if pattern else "the frame has no passes")
    return table(rows, ("#", "stage", "pass", "queue", "recorded", "work", "given"))


def view_text(frame, view):
    text = frame.name(view["resource"])
    if view.get("mip"):
        text += f" mip {view['mip']}"
    if view.get("slice") or view.get("slices", 1) > 1:
        text += f" slices {view['slice']}+{view['slices']}"
    return text


def at_text(frame, place):
    return "none" if not place else frame.name(place["buffer"]) + (f"+{place['offset']}" if place["offset"] else "")


def command_text(frame, run, command):
    """One command, with names for handles."""
    op = command["op"]
    if op == "targets":
        parts = [f"{view_text(frame, c)} ({c['load']}, {c['store']})" for c in command["colors"]]
        if command.get("depth"):
            depth = command["depth"]
            parts.append(f"depth {view_text(frame, depth)} ({'read only' if depth['readOnly'] else depth['load'] + ', ' + depth['store']})")
        return f"targets {command['width']}x{command['height']}+{command['x']}+{command['y']}: {'; '.join(parts)}"
    if op == "pipeline":
        pipeline = frame.pipelines.get(command["id"], {})
        stages = ", ".join(f"{s['stage']} {s['hash']}" for s in pipeline.get("stages", []))
        return f"pipeline {pipeline.get('name') or command['id']} ({stages})"
    if op == "push":
        words = " ".join(f"{w:08X}" for w in command["words"])
        return f"push {command['set']}.{command['binding']} word {command['offset']}: {words}"
    if op == "counts-from":
        counts = frame.counts(run, command)
        return f"counts from {command['block']}+{command['offset']}: " + ("not in the capture" if counts is None else " ".join(map(str, counts)))
    if op in ("execute-indirect", "preprocess-indirect"):
        kinds = "+".join(command["signature"].get("args", []))
        count = f", count {at_text(frame, command['count'])}" if command["count"] else ""
        return f"{op} {kinds} from {at_text(frame, command['arguments'])}{count}, at most {command['max']}"
    if op == "copy-texture":
        ends = [f"{frame.name(e['texture'])} mip {e['mip']} slice {e['slice']} at {e['x']},{e['y']},{e['z']}" for e in (command["from"], command["to"])]
        return f"copy {ends[0]} to {ends[1]}"
    if op == "copy-buffer":
        return f"copy {command['bytes']} bytes from {at_text(frame, command['from'])} to {at_text(frame, command['to'])}"
    if op in ("copy-buffer-to-texture", "copy-texture-to-buffer"):
        ends = [frame.name(command["buffer"]) + f"+{command['offset']}", f"{frame.name(command['texture'])} mip {command['mip']} slice {command['slice']}"]
        source, target = ends if op == "copy-buffer-to-texture" else reversed(ends)
        return f"copy {command['width']}x{command['height']}x{command['depth']} from {source} to {target}"
    if op == "clear-render-target":
        return f"clear {view_text(frame, command)} to {command['color']}"
    if op == "clear-depth-stencil":
        return f"clear {view_text(frame, command)} to" + (f" depth {command['depth']}" if "depth" in command else "") + (f" stencil {command['stencil']}" if "stencil" in command else "")
    if op == "clear-uav":
        return f"clear {frame.name(command['resource'])} to {command['value']}"
    if op == "opaque":
        touched = ", ".join(frame.name(r) for r in command["resources"])
        return f"opaque {command['what'] or '(the list was handed out)'}" + (f": {touched}" if touched else "")
    if op == "execute-lists":
        return "execute lists: " + ", ".join(f"recording {e['recording']}" if e["recording"] else f"list {e['list']} without a log" for e in command["lists"])
    if op == "vertex-buffers":
        return f"vertex buffers from {command['first']}: " + ", ".join(f"{frame.name(b['buffer'])}+{b['offset']} stride {b['stride']}" for b in command["buffers"])
    if op == "index-buffer":
        return f"index buffer {frame.name(command['buffer'])}+{command['offset']}, {command['bytes']} bytes, {command['format']}"
    if op == "barriers":
        return "\n    ".join(["barriers", *(barrier_text(frame, b) for b in command["barriers"])])
    return op + "".join(f" {key} {value}" for key, value in command.items() if key != "op")


def barrier_text(frame, barrier):
    name = frame.name(barrier.get("texture") or barrier.get("buffer")) if not barrier.get("global") else "everything"
    parts = [f"{barrier['access'][0]} -> {barrier['access'][1]}", f"{barrier['sync'][0]} -> {barrier['sync'][1]}"]
    if "layout" in barrier:
        parts.append(f"{barrier['layout'][0]} -> {barrier['layout'][1]}")
    if barrier.get("discard"):
        parts.append("discard")
    if barrier.get("queue"):
        parts.append(f"{barrier['queue']} with {barrier['peer']}")
    return f"{name}: {', '.join(parts)}"


def uses(frame):
    """Every declared use: (epoch name, execution, schedule, pass, access, the backing)."""
    for schedule in frame.schedules.values():
        for execution in schedule["executions"]:
            if execution["schedule"] >= len(schedule["schedules"]):
                continue
            for executable in schedule["schedules"][execution["schedule"]]["executables"]:
                for each in executable["passes"]:
                    for access in each["accesses"]:
                        index = access["resource"]
                        yield schedule["name"], execution, executable, each, access, execution["resources"][index] if index < len(execution["resources"]) else {}


def use_text(executable, access, state=True):
    text = "writes" if access["write"] else "reads"
    if state and access.get("accessName"):
        text += f" ({access['accessName']}" + (f", {access['layoutName']}" if access.get("layoutName") else "") + ")"
    return text


def one_pass(frame, pattern, barriers=False, most=200):
    runs = [run for run in frame.runs if run.name and matches(pattern, run.name)]
    exact = [run for run in runs if run.name == pattern]
    runs = exact or runs
    names = sorted({run.name for run in runs}, key=natural)
    if not runs:
        close = difflib.get_close_matches(pattern, {run.name for run in frame.runs}, 5, 0.4)
        raise CaptureError(f"no pass matches '{pattern}'" + (f". Close: {', '.join(close)}" if close else ""))
    if len(names) > 8:
        return [f"{len(names)} passes match '{pattern}':", *("  " + name for name in names)]
    lines = []
    for name in names:
        lines.append(name)
        listed = set()
        for epoch, execution, executable, each, access, backing in uses(frame):
            if each["name"] != name:
                continue
            resource = executable["resources"][access["resource"]]["name"] or frame.name(backing.get("resource"))
            behind = frame.name(backing.get("resource"))
            text = f"  {use_text(executable, access)} {resource} ({'' if behind == resource else behind + ' '}{backing.get('resource')})"
            if text not in listed:
                listed.add(text)
                lines.append(text)
        for run in (run for run in runs if run.name == name):
            recording = run.recording
            made = f"kept since frame {recording['madeFrame']}" if recording["kept"] else f"recorded for the frame ({recording['madeFrame']})"
            size = "x".join(map(str, recording["render"]))
            lines.append(f"  in {run.epoch}, recording {recording['id']}, {made} at {size}" + (f", inside {run.inside}" if run.inside else "") + (": skipped" if run.skipped else ""))
            shown = [c for c in run.commands if barriers or c["op"] not in BARRIERS]
            lines += [f"    {command_text(frame, run, c)}" for c in shown[:most]]
            if len(shown) > most:
                lines.append(f"    and {len(shown) - most} more (--most)")
    return lines


def handles(command):
    """The resource handles a command names."""
    found = []

    def walk(value):
        if isinstance(value, dict):
            for key, each in value.items():
                if key in ("resource", "texture", "buffer") and isinstance(each, str):
                    found.append(each)
                elif key == "resources" and isinstance(each, list):
                    found.extend(e for e in each if isinstance(e, str))
                else:
                    walk(each)
        elif isinstance(value, list):
            for each in value:
                walk(each)

    walk(command)
    return found


def resource(frame, pattern):
    found = [r for r in frame.resources.values() if r["name"] == pattern or r["id"] == pattern] or [r for r in frame.resources.values() if matches(pattern, r["name"])]
    if not found:
        close = difflib.get_close_matches(pattern, {r["name"] for r in frame.resources.values()}, 5, 0.4)
        raise CaptureError(f"no resource matches '{pattern}'" + (f". Close: {', '.join(close)}" if close else ""))
    if len(found) > 8:
        names = sorted({r["name"] for r in found}, key=natural)
        return [f"{len(found)} resources match '{pattern}':", *(f"  {name}" for name in names[:100]), *([f"  and {len(names) - 100} more"] if len(names) > 100 else [])]
    lines = []
    for each in found:
        handle = each["id"]
        size = f"{each['bytes']} bytes" if each["type"] == "buffer" else f"{each['width']}x{each['height']}x{each['depthOrLayers']}, {each['mips']} mips, {each['format']}"
        lines.append(f"{each['name']} ({handle}): {each['type']} {size}, {each['memory']} memory" + (", imported" if each.get("imported") else "") + (", gone" if each.get("gone") else ""))
        if "heap" in each:
            lines.append(f"  in heap {each['heap']} at {each['heapOffset']}")
        if "aliasPool" in each:
            begin, end = each["aliasOffset"], each["aliasOffset"] + each["aliasBytes"]
            shares = [o["name"] for o in frame.resources.values() if o is not each and o.get("aliasPool") == each["aliasPool"] and o["aliasOffset"] < end and begin < o["aliasOffset"] + o["aliasBytes"]]
            lines.append(f"  alias pool {each['aliasPool']} at {begin}, {each['aliasBytes']} bytes, shares it with {', '.join(sorted(set(shares))[:8]) or 'nothing'}" + (f" and {len(set(shares)) - 8} more" if len(set(shares)) > 8 else ""))
        views = [d for d in frame.descriptors if d["resource"] == handle]
        for view in views[:16]:
            lines.append(f"  view {view['type']} {view['dimension']} {view['format']} heap {view['heap']} slot {view['slot']} {view['a']} {view['b']} {view['c']} {view['d']} {view['state']}".rstrip())
        if len(views) > 16:
            lines.append(f"  and {len(views) - 16} more views")
        lines.append("  used by, by stage and in each schedule's order:")
        listed = dict.fromkeys(f"    {epoch}: {each_pass['name']} {use_text(executable, access)}" for epoch, _, executable, each_pass, access, backing in uses(frame) if backing.get("resource") == handle)
        lines += listed or ["    no stage declares it"]
        lines.append("  named by commands of:")
        named = dict.fromkeys(f"    {run.epoch}: {label(run)}: {', '.join(sorted({c['op'] for c in run.commands if handle in handles(c)}))}"
                              for run in frame.runs if any(handle in handles(c) for c in run.commands))
        lines += named or ["    none"]
    return lines


# Diff.

def plain(frame, resource):
    """A resource's name without what differs between two frames: which of several like buffers it is."""
    if not resource:
        return "none"
    return re.sub(r"(ORG frame arena \([^)]*\)) \d+", r"\1", frame.name(resource))


def plain_pass(name):
    """A pass's name without the half of a history pair the frame writes, which alternates."""
    return re.sub(r"\.([ph])[01](?=\.|$)", r".\1*", name)


def is_upload_list(run):
    """A list of the upload service: what it copies follows what the scene loads."""
    return not run.name and "Upload" in run.epoch


def is_upload(command, frame):
    """Copies from a staging buffer. What is uploaded follows the frame's scene, and the lists for it are filled as it comes."""
    return command["op"].startswith("copy-buffer") and frame.resources.get(command["from"]["buffer"] if command["op"] == "copy-buffer" else command["buffer"], {}).get("memory") in ("upload", "host", "device-upload")


def work_key(frame, command, state):
    """A command for comparison: no handles, no offsets, and no counts that follow the scene."""
    op = command["op"]
    if op in ("draw", "draw-indexed"):
        return "draws"
    if op == "dispatch":
        return f"dispatch {command['x']}x{command['y']}x{command['z']}"
    if op == "execute-indirect":
        return f"indirect {'+'.join(k for k in command['signature'].get('args', []) if 'constant' not in k)}"
    if op == "copy-texture":
        return f"copy {plain(frame, command['from']['texture'])} to {plain(frame, command['to']['texture'])}"
    if op == "copy-size":
        return f"copy size {command['width']}x{command['height']}"
    if op == "copy-buffer":
        return f"copy {plain(frame, command['from']['buffer'])} to {plain(frame, command['to']['buffer'])}"
    if op in ("copy-buffer-to-texture", "copy-texture-to-buffer"):
        return f"{op} {plain(frame, command['texture'])} {command['width']}x{command['height']}x{command['depth']}"
    if op in ("clear-render-target", "clear-depth-stencil", "clear-uav"):
        return f"{op} {plain(frame, command['resource'])}"
    if op == "opaque":
        return f"opaque {command['what']}" if command["what"] else None
    if op == "execute-lists":
        return f"lists {len(command['lists'])}"
    if op in WORK:
        return op
    if not state:
        return None
    if op == "targets":
        return f"targets {command['width']}x{command['height']}, {len(command['colors'])} colours{', depth' if command.get('depth') else ''}"
    if op in ("viewports", "scissors"):
        return f"{op} " + " ".join("x".join(f"{v:g}" if isinstance(v, (int, float)) else str(v) for v in area[:4]) for area in command["areas"])
    if op == "pipeline":
        return f"pipeline {frame.pipelines.get(command['id'], {}).get('name') or 'without a name'}"
    return None


def keys_of(frame, state, known):
    """Per (stage, pass, its number there) the comparable commands, and the order the passes come in."""
    out, seen = {}, {}
    for run in frame.runs:
        if run.skipped or is_upload_list(run) or any(matches(k, run.name) for k in known):
            continue
        commands = run.commands
        if not run.name:
            commands = [c for c in commands if not is_upload(c, frame)]
        keys = [k for c in commands if (k := work_key(frame, c, state)) is not None]
        if not run.name and not keys:
            continue
        place = (run.epoch, plain_pass(label(run)))
        seen[place] = seen.get(place, -1) + 1
        # Draws in a row are one entry, direct or a bucket each: how many there are follows the scene.
        short = [k for i, k in enumerate(keys) if not k.startswith(("draws", "indirect draw")) or i == 0 or keys[i - 1] != k]
        out[(*place, seen[place])] = short
    return out


def diff(a, b, state=False, known=()):
    """(whether they differ, the lines)."""
    first, second = keys_of(a, state, known), keys_of(b, state, known)
    lines = [f"a: {a.capture.path} ({a.info['backend']}), {len(first)} passes", f"b: {b.capture.path} ({b.info['backend']}), {len(second)} passes"]
    lines.append("Uploads outside a pass are left out, a row of draws counts as one, and the two halves of a history pair as the same.")
    different = False

    def name(key):
        return f"{key[0]}: {key[1]}" + (f" (run {key[2] + 1})" if key[2] else "")

    for title, here, there in (("only in a:", first, second), ("only in b:", second, first)):
        only = [key for key in here if key not in there]
        if only:
            different = True
            lines += ["", title, *(f"  {name(key)}: {', '.join(here[key][:4]) or 'no work'}" for key in only)]
    changed = [key for key in first if key in second and first[key] != second[key]]
    if changed:
        different = True
        lines += ["", "with other commands:"]
        for key in changed:
            lines.append(f"  {name(key)}")
            delta = [line for line in difflib.unified_diff(first[key], second[key], lineterm="", n=0) if not line.startswith(("---", "+++", "@@"))]
            lines += [f"    {line}" for line in delta[:12]]
            if len(delta) > 12:
                lines.append(f"    and {len(delta) - 12} more")
    shared = [key for key in first if key in second]
    order = {}
    for key in shared:
        order.setdefault(key[0], []).append(key)
    for stage, keys in order.items():
        other = [key for key in second if key[0] == stage and key in first]
        if keys != other:
            at = next(i for i, (x, y) in enumerate(zip(keys, other)) if x != y)
            lines += ["", f"{stage} runs its passes in another order, from {name(keys[at])} on"]
    lines += ["", f"{len(shared)} passes in both, {len(shared) - len(changed)} with the same commands."]
    return different, lines


def contents(capture, name=None):
    """What the passes of the copied epochs wrote (frame/contents.jsonl), pass by pass."""
    rows = capture.lines("frame/contents.jsonl")
    if not rows:
        why = capture.manifest.get("sections", {}).get("frame/contents", "the capture is from a version without them, or CS_CAPTURE_CONTENTS turned them off")
        raise CaptureError(f"{capture.path} has no frame/contents ({why})")
    lines, epochs, shown = [], {}, False
    for row in rows:
        if row["kind"] == "epoch":
            epochs[row["epoch"]] = row["name"]
            if row.get("failed"):
                lines.append(f"{row['name']}: no copies, {row['failed']}")
        elif row["kind"] == "pass":
            shown = not name or matches(name, row["name"])
            if shown:
                lines.append(f"{epochs[row['epoch']]}: {row['name']}" + ("" if row["ran"] else " (skipped this run)"))
                lines += [f"  {left} is left out: {why}" for left, why in row.get("left", [])]
        elif shown:
            if row["what"] == "buffer":
                lines.append(f"  {row['name']} buffer, {row['bytes']} of {row['sourceBytes']} bytes" + (", from byte 0" if row["bytes"] < row["sourceBytes"] else ""))
                continue
            line = f"  {'reads ' if row.get('input') else ''}{row['name']} {row['format']} {row['width']}x{row['height']}" + (f"x{row['depth']}" if row.get("depth", 1) > 1 else "")
            if row["mip"] or row["slice"] or row.get("writtenMips") or row.get("writtenSlices"):
                line += f" mip {row['mip']} slice {row['slice']} (writes {row.get('writtenMips', 1)} mips, {row.get('writtenSlices', 1)} slices)"
            if row["what"] == "full":
                part = row.get("columns", row["width"]), row.get("rows", row["height"])
                lines.append(line + (", whole" if part == (row["width"], row["height"]) else f", its part {part[0]}x{part[1]} at {row.get('x', 0)},{row.get('y', 0)}"))
                continue
            line += "".join(f", {end} {_values(row[end])}" for end in ("min", "max"))
            line += "".join(f", {row[count]} {text} of {row['texels']} texels" for count, text in (("nan", "NaN"), ("inf", "infinite")) if row[count])
            lines.append(line)
    return lines


def _values(values):
    return " ".join("-" if v is None else f"{v:.6g}" for v in values)


def pictures(capture, folder, name=None):
    """Writes the reduced pictures as PNG files, each channel scaled to its range. Returns their paths."""
    folder = pathlib.Path(folder)
    folder.mkdir(parents=True, exist_ok=True)
    data, passes, paths = None, {}, []
    for row in capture.lines("frame/contents.jsonl"):
        if row["kind"] == "pass":
            passes[row["epoch"], row["batch"], row["pass"]] = row["name"]
        if row["kind"] != "copy" or row["what"] != "reduced":
            continue
        label = passes[row["epoch"], row["batch"], row["pass"]]
        if name and not matches(name, label):
            continue
        data = data or capture.bytes("frame/contents.bin")
        width, height = row["gridWidth"], row["gridHeight"]
        cells = struct.unpack_from(f"<{width * height * 4}{'H' if row.get('integer') else 'e'}", data, row["offset"])
        least = [v or 0.0 for v in row["min"]]
        # A channel with one value is black.
        spans = [(most or 0.0) - low or 1.0 for most, low in zip(row["max"], least)]
        out = bytearray()
        for y in range(height):
            out.append(0)
            for x in range(width):
                at = (y * width + x) * 4
                for c in range(3):
                    v = cells[at + c]
                    out.append(255 if v != v else max(0, min(255, int((v - least[c]) / spans[c] * 255))))

        def chunk(kind, body):
            return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))

        path = folder / re.sub(r"[^\w.-]+", "_", f"{len(paths):03}-{label}-{row['name']}.png")
        path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(bytes(out), 6)) + chunk(b"IEND", b""))
        paths.append(path)
    return paths
