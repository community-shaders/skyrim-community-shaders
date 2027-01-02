"""screen: buffers that still show an earlier render size of the session, and pictures of what was copied whole. Needs numpy."""

import pathlib
import re

import numpy as np

import checks
from contents import Contents, small_float, uniform_layout
from frame import WORK, CaptureError
from pngio import write_rgb

COMPOSITE = "cs.deferred.composite"
# The grid the edges are looked for on: a reduced copy's, at most. An edge shows at a few pixels of a 1440p frame.
WIDTH, HEIGHT = 480, 270


def smaller_sizes(frame):
    """The earlier sizes inside the present render size. Outside it a texture rightly holds old frames, which end at old sizes."""
    render = frame.sizes.get("render") or (0, 0)
    return [size for size in checks.earlier_sizes(frame) if size[0] < render[0] and size[1] < render[1]]


def screen_size(frame, row):
    """The size of the frame that a copy's texture is a whole, a half, a quarter or an eighth of: the render or the display size. None when it is no picture of the screen."""
    if row["what"] == "buffer" or row["mip"] or row["slice"] or row.get("depth", 1) > 1 or row.get("integer"):
        return None
    return next((size for size in checks.current_sizes(frame) for k in (1, 2, 4, 8)
        if abs(row["width"] - size[0] / k) <= 1 and abs(row["height"] - size[1] / k) <= 1), None)


def texels(copy):
    """The texels of a whole copy or of its part, as (rows, columns, channels) floats in RGBA order, or None for a format that cannot be read here."""
    row = copy.row
    name, columns = row["format"].replace("_sRGB", ""), row.get("columns", row["width"])
    if name in ("R11G11B10_Float", "R10G10B10A2_UNorm", "D24_UNorm_S8_UInt"):
        layout = "I", 1, 1
    elif not (layout := uniform_layout(name)):
        return None
    code, count, scale = layout
    used = columns * count * np.dtype(code).itemsize
    # A device may leave the padding off the last row.
    if row["rowPitch"] < used or len(copy.data) < (row["rows"] - 1) * row["rowPitch"] + used:
        raise CaptureError(f"the copy of {row.get('name', 'a texture')} is cut short: {len(copy.data)} bytes for {row['rows']} rows of {row['rowPitch']}")
    line = np.dtype([("texels", f"<{code}", (columns, count)), ("rest", "V", row["rowPitch"] - used)])
    out = np.frombuffer(copy.data.ljust(row["rows"] * row["rowPitch"], b"\0"), line, row["rows"])["texels"]
    if name == "R11G11B10_Float":
        eleven, ten = (np.array([small_float(i, mantissa) for i in range(32 << mantissa)]) for mantissa in (6, 5))
        word = out[..., 0]
        return np.stack([eleven[word & 2047], eleven[word >> 11 & 2047], ten[word >> 22]], axis=-1)
    if name == "R10G10B10A2_UNorm":
        word = out[..., 0]
        return np.stack([(word & 1023) / 1023, (word >> 10 & 1023) / 1023, (word >> 20 & 1023) / 1023, (word >> 30) / 3], axis=-1)
    if name == "D24_UNorm_S8_UInt":
        return (out & 0xFFFFFF) / 0xFFFFFF
    if name.startswith("B8G8R8A8"):
        out = out[..., [2, 1, 0, 3]]
    return out / scale


def picture(copy):
    """A copy of a whole texture on the grid, or None."""
    if copy.what == "reduced":
        across, down = copy.gridWidth, copy.gridHeight
        out = np.frombuffer(copy.data, "<f2", across * down * 4).reshape(down, across, 4)
    elif copy.row.get("columns", copy.width) != copy.width or copy.rows != copy.height or (out := texels(copy)) is None:
        return None
    rows, columns = np.arange(HEIGHT) * out.shape[0] // HEIGHT, np.arange(WIDTH) * out.shape[1] // WIDTH
    return out[rows][:, columns].astype(np.float32)


def plane(values):
    """One channel, squeezed so that a step in the dark counts as one in the light does."""
    values = np.where(np.isfinite(values), values, 0)
    return np.arcsinh(values / max(np.median(np.abs(values)), 1e-5))


def edge_at(across, line, end):
    """Whether a step over a row of the picture runs along its first texels up to end, stands out from the rows around it and stops at end."""
    limit, length = across.shape

    def steps(begin, stop):
        """Per row from the third: the middle value of the step over it, and the share of the row with that sign."""
        part = across[:, begin:stop]
        # The texels at the edge are left out: an upsampled buffer blurs it over them.
        step = (part[5:-1] + part[6:] - part[:-6] - part[1:-5]) / 2
        middle = np.median(step, axis=1)
        return middle, np.mean(step * middle[:, None] > 0, axis=1)

    if end < 11:
        return False
    size, agree = steps(1, end - 2)
    near = [i for i in range(line - 4, line - 1) if 0 <= i < limit - 6]
    if not near:
        return False
    best = max(near, key=lambda i: abs(size[i]))
    if abs(size[best]) < 0.01 or agree[best] < 0.75:
        return False
    around = [abs(size[i]) for i in range(max(0, best - 60), min(limit - 6, best + 61)) if abs(i - best) > 5]
    if len(around) < 12 or abs(size[best]) < 3 * np.quantile(around, 0.9):
        return False
    # Past the corner both sides are outside the old size, so the step ends there. A wall's does not.
    if length - end >= length / 10:
        past = steps(end + 3, length - 1)[0][best]
        if past * size[best] > 0 and abs(past) > 0.35 * abs(size[best]):
            return False
    return True


def edges(values, whole, sizes):
    """The sizes whose right and bottom edge both show in one channel of a picture, and those of which one shows, as a wall's may."""
    both, one = [], []
    channels = [plane(values[..., i]) for i in range(values.shape[2])]
    for size in sizes:
        column, row = round(size[0] / whole[0] * WIDTH) - 1, round(size[1] / whole[1] * HEIGHT) - 1
        found = [(edge_at(channel.T, column, row), edge_at(channel, row, column)) for channel in channels]
        if any(right and bottom for right, bottom in found):
            both.append(size)
        elif any(map(any, found)):
            one.append(size)
    return both, one


def works(frame, run):
    """Whether a run's commands do anything. Counts the GPU makes are taken as work."""
    counts = None
    for command in run.commands:
        if command["op"] == "counts-from":
            counts = command
        elif command["op"] == "execute-indirect":
            if not counts or not counts["block"]:
                return True
            # A block that nothing wrote this frame reads as zeros.
            if (words := frame.counts(run, counts)) and all(words[:2] if counts["draw"] else words[:3]):
                return True
            counts = None
        elif command["op"] == "dispatch" and not (command["x"] and command["y"] and command["z"]):
            continue
        elif command["op"] in WORK:
            return True
    return False


def old_edges(capture):
    """The screen's buffers with an earlier size's edge: (findings, those with one edge only, the pictures looked through)."""
    contents = Contents(capture)
    frame, played = contents.frame, capture.need_frame()  # the sizes are with the frame as played
    sizes = smaller_sizes(played)
    if not sizes:
        return [], [], 0
    working = {(run.ticket, run.name) for run in frame.runs if works(frame, run)}
    # What no pass of the frame writes or reads keeps its last picture, from whatever size that was.
    used, writers, shown = set(), {}, {}
    for step in contents.steps:
        if step.ran and (step.ticket, step.name) in working:
            used.update(step.reads, step.writes)
            writers.update({handle: step for handle in step.writes})
        for copy in (*step.inputs, *step.copies):
            if whole := screen_size(played, copy.row):
                # Before the frame's first write, and after its last. The composite's are what it lights with.
                before = copy.is_input and step.name != COMPOSITE
                if copy.is_input:
                    shown.setdefault(copy.resource, {}).setdefault(before, (copy, step, whole))
                elif copy.what == "reduced":
                    shown.setdefault(copy.resource, {})[before] = copy, step, whole
    findings, single, looked = [], [], 0
    for handle, pictures in shown.items():
        seen, told = [], set()
        for before, (copy, step, whole) in sorted(pictures.items(), key=lambda item: not item[0]) if handle in used else ():
            if (values := picture(copy)) is not None:
                seen.append((before, f"{'before' if copy.is_input else 'after'} {step.name}", *edges(values, whole, sizes)))
        looked += len(seen)
        writer = f"last written by {writers[handle].name}" if handle in writers else "written by no pass of this frame"
        for before, place, both, one in seen:
            single += [f"{frame.name(handle)}, {place}: {w}x{h}" for w, h in one]
            for size in both:
                if size in told:
                    continue
                told.add(size)
                gone = before and len(seen) > 1 and size not in seen[1][2]
                findings.append(f"{frame.name(handle)}, {place}: {size[0]}x{size[1]}, {writer}" +
                    (". It is gone after the frame, whose passes were recorded again for the copies: a kept recording held the size" if gone else ""))
    return findings, single, looked


def add_edges(capture, findings, notes, about):
    """The edges as a part of the summary."""
    found, single, looked = old_edges(capture)
    if looked:
        about.append(f"pictures looked through for an earlier size's edges: {looked}")
    if found:
        findings.append(("Buffers with a straight edge at an earlier size of the session:", checks.grouped(found, 40)))
    if single:
        notes.append(("Buffers with only the right or the bottom edge of an earlier size. A wall or the horizon can be one:", checks.grouped(single)))


def summary(capture):
    """What of the frame has an earlier size of the session."""
    frame = capture.need_frame()
    findings, notes, about = [], [], []
    checks.sizes_summary(frame, findings, notes, about)
    if smaller_sizes(frame):
        add_edges(capture, findings, notes, about)
    else:
        about.append("no earlier size is smaller than the present one, so no picture can show its edge")
    return checks.summary_text(about, findings, notes)


def pictures(capture, folder):
    """Writes what was copied whole of the screen's buffers, texel for texel, as PNG files. Returns a line for each. A value's place between
    black and white is its 2.2nd root, so that the dark shows."""
    folder, contents = pathlib.Path(folder), Contents(capture)
    folder.mkdir(parents=True, exist_ok=True)
    lines = []
    for step in contents.steps:
        for copy in (*step.inputs, *step.copies):
            if copy.what != "full" or not screen_size(capture.need_frame(), copy.row) or (values := texels(copy)) is None:
                continue
            values = np.abs(values[..., :3].astype(np.float32))
            finite = values[np.isfinite(values)]
            white = max(float(np.quantile(finite, 0.99)) if finite.size else 0, 1e-6)
            values = np.minimum(np.nan_to_num(values, nan=0, posinf=white) / white, 1) ** (1 / 2.2)
            if values.shape[2] < 3:
                # One channel is grey. Two are red and green.
                values = np.repeat(values, 3, axis=2) if values.shape[2] == 1 else np.pad(values, ((0, 0), (0, 0), (0, 1)))
            place = f"{'before' if copy.is_input else 'after'} {step.name}"
            path = folder / re.sub(r"[^\w.-]+", "_", f"{len(lines):03}-{copy.name}-{place}.png")
            write_rgb(path, values.shape[1], (values * 65535).round().astype(">u2").reshape(values.shape[0], -1), bits=16)
            lines.append(f"  {path.name}: {values.shape[1]}x{values.shape[0]} at {copy.row.get('x', 0)},{copy.row.get('y', 0)} of {copy.width}x{copy.height}, white is {white:.4g}")
    return lines
