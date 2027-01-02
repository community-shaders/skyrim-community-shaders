"""summary: what a capture shows to be wrong, and what it could not take."""

import re
import struct
from collections import Counter
from itertools import groupby

import memory
import timing
from frame import Extent, shape

# How often a size may be halved, and the texels a group may cover.
HALVINGS = 8
GROUPS = (4, 8, 16, 32, 64)
MOST_NAMED = 12


def fits(size, extent):
    """The divisor by which an extent is a whole size's, or 0. A group count covers a size that need not be a multiple."""
    width, height = size
    if not width or not height:
        return 0
    if extent.what == "groups":
        return next((d for d in (g << n for n in range(HALVINGS) for g in GROUPS) if (-(-width // d), -(-height // d)) == (extent.width, extent.height)), 0)
    if extent.x or extent.y:
        return 0
    for n in range(HALVINGS):
        d = 1 << n
        if extent.width in (width // d, -(-width // d)) and extent.height in (height // d, -(-height // d)):
            return d
    return 0


def current_sizes(frame):
    """The frame's render and display size."""
    return [tuple(frame.sizes[key]) for key in ("render", "display") if frame.sizes.get(key)]


def earlier_sizes(frame):
    """The session's other render and display sizes."""
    sizes = [tuple(size) for key in ("renderSizes", "displaySizes") for size in frame.sizes.get(key, [])]
    now = current_sizes(frame)
    return [size for size in dict.fromkeys(sizes) if size not in now and size[0] and size[1]]


def patterns(size, frame):
    """The eight bytes a shader's constants hold a size as."""
    width, height = size
    out = {
        struct.pack("<2I", width, height): "size",
        struct.pack("<2f", width, height): "size",
        struct.pack("<2f", 1 / width, 1 / height): "1/size",
    }
    display = frame.sizes.get("display")
    # A half and a half say nothing of a size.
    if display and display[0] and display[1] and not fits(display, Extent("area", *size)):
        out[struct.pack("<2f", width / display[0], height / display[1])] = "ratio to the display"
    return out


def constants_of(size, frame, data):
    """Where a size is in a block: (byte, form)."""
    found = []
    for pattern, form in patterns(size, frame).items():
        at = data.find(pattern)
        while at >= 0:
            if at % 4 == 0:
                found.append((at, form))
            at = data.find(pattern, at + 1)
    return sorted(found)


def wrong_sizes(frame):
    """Passes whose commands state an earlier size of the session and none of the frame's: (run, what they state, the size)."""
    now, earlier = current_sizes(frame), earlier_sizes(frame)
    found = []
    for run in frame.runs if earlier else []:
        for extent in shape(frame, run).extents:
            # A few texels or groups fit any size.
            if min(extent.width, extent.height) < 8 or any(fits(size, extent) for size in now):
                continue
            old = next((size for size in earlier if fits(size, extent)), None)
            if old:
                found.append((run, extent.text(), old))
        for command in run.commands:
            if command["op"] != "push" or not command["words"]:
                continue
            data = struct.pack(f"<{len(command['words'])}I", *command["words"])
            for size in earlier:
                found += [(run, f"push constants at word {command['offset'] + at // 4}: {form}", size) for at, form in constants_of(size, frame, data)]
    return found


def old_blocks(frame):
    """Host-written blocks that hold an earlier size: (epoch, block, byte, form, size)."""
    found = []
    for sequence, ticket in frame.tickets.items():
        for name, data in frame.values(sequence).items():
            for size in earlier_sizes(frame):
                found += [(ticket["name"], name, at, form, size) for at, form in constants_of(size, frame, data)]
    return found


# NaN as the processor makes it.
QUIET = (0x7FC00000, 0xFFC00000)


def words_of(data):
    return struct.unpack(f"<{len(data) // 4}I", data[:len(data) // 4 * 4])


def nan_words_of(words):
    return [i for i, word in enumerate(words) if word in QUIET]


def nan_words(frame):
    """NaN as the processor makes it: in push constants, and in host-written blocks, as texts."""
    pushed, blocks = [], []
    for run in frame.runs:
        for command in run.commands:
            if command["op"] == "push":
                pushed += [f"{run.name} in {run.epoch}: word {command['offset'] + i}" for i in nan_words_of(command["words"])]
    for sequence, ticket in frame.tickets.items():
        for name, data in frame.values(sequence).items():
            # Words that follow each other differ from their place in the list by the same number.
            for _, group in groupby(enumerate(nan_words_of(words_of(data))), lambda entry: entry[1] - entry[0]):
                row = [word for _, word in group]
                blocks.append(f"{name} of {ticket['name']}: " + (f"words {row[0]} to {row[-1]}" if len(row) > 1 else f"word {row[0]}"))
    return pushed, blocks


def grouped(rows, most=MOST_NAMED):
    """Lines, each once with its count, and how many more there are."""
    counts = Counter(rows)
    lines = [f"  {row}" + (f"  (x{count})" if count > 1 else "") for row, count in list(counts.items())[:most]]
    if len(counts) > most:
        lines.append(f"  and {len(counts) - most} more")
    return lines


def history(capture, notes):
    """What history/events.tsv tells of the time before the window and in it: the events by what they are, with their times."""
    groups = {}
    for row in capture.table("history/events.tsv"):
        if row["detail"] is not None:  # the last line may be cut short
            groups.setdefault((row["kind"], row["what"]), []).append((float(row["seconds"]), row["detail"]))
    lines = []
    for (kind, what), events in sorted(groups.items()):
        last, detail = events[-1]
        inside = sum(at >= 0 for at, _ in events)
        lines.append(f"  {kind} {what}: {len(events)}, {inside} of them in the window. The last at {last:+.1f} s: {detail}")
    if lines:
        notes.append(("Before the window (history/events.tsv, seconds from the window's start):", lines))


def summary(capture):
    """(whether there are findings, the lines)."""
    findings, notes, about = [], [], []
    manifest = capture.manifest
    sections = manifest.get("sections", {})

    about.append(f"{capture.path}: {manifest.get('seconds', '?')} s, {manifest.get('frames', '?')} frames")
    recovered = manifest.get("recovered")
    if recovered:
        about[-1] = f"{capture.path}: what the session of {recovered.get('started', '?')} left, packaged by the next one"
        rows = [f"  faults/{f['file']} ({f['of']})" for f in recovered.get("faults", [])]
        rows += [f"  {name}: {state}" for name, state in sections.items() if name.startswith("cut-off/")]
        findings.append((f"The session ended badly: {recovered.get('end', 'unknown')}. Its last lines are at the end of its CommunityShaders log in logs/.", rows))
    if not manifest:
        findings.append(("The capture has no manifest: it was cut short.", []))

    failed = [f"{name}: {state}" for name, state in sections.items() if state.startswith(("failed", "timed out", "left out", "late"))]
    skipped = [f"{name}: {state}" for name, state in sections.items() if state.startswith("skipped")]
    if failed:
        findings.append((f"{len(failed)} parts failed or came too late:", grouped(failed, 40)))
    if skipped:
        notes.append((f"{len(skipped)} parts were skipped:", grouped(skipped, 40)))

    findings += [(problem, []) for problem in memory.problems(capture)]
    history(capture, notes)
    if recovered:
        return summary_text(about, findings, notes)
    about += timing.frame_times(capture)

    frame = capture.frame
    if not frame:
        notes.append(("There is no frame/, so nothing is known of the frame's passes: " + sections.get("frame/", "the capture is from a version without one."), []))
    else:
        frame_summary(frame, findings, notes, about)
    rows = capture.lines("frame/contents.jsonl")
    contents_summary(rows, findings, about)
    if frame and rows and capture.anchor:
        edges_summary(capture, findings, notes, about)
    looked = values_summary(rows, capture.copied, compute_passes(frame) if frame else set(), findings, notes, about)
    if not looked:
        notes.append(("Nothing was looked through for NaN and infinity: the capture has no copies.", []))
    return summary_text(about, findings, notes)


def summary_text(about, findings, notes):
    lines = [*about, "", "FINDINGS" if findings else "FINDINGS: none."]
    for title, rows in findings:
        lines += [title, *rows]
    if notes:
        lines += ["", "NOTES"]
        for title, rows in notes:
            lines += [title, *rows]
    return bool(findings), lines


def edges_summary(capture, findings, notes, about):
    try:
        import screen  # it imports this module
    except ImportError as error:
        notes.append((f"No picture was looked through for an earlier size's edge: that needs numpy ({error}).", []))
    else:
        screen.add_edges(capture, findings, notes, about)


def contents_summary(rows, findings, about):
    """What the copies of the anchor frame say (frame/contents.jsonl)."""
    epochs, copies, missing, stale = [], 0, [], []
    for row in rows:
        if row["kind"] == "epoch":
            epochs.append(row["name"])
            if row.get("failed"):
                missing.append(f"{row['name']}: {row['failed']}")
            if row.get("otherLists"):
                stale.append(f"{row['name']}: {row['otherLists']} of {row.get('commands', {}).get('lists', '?')} lists")
        elif row["kind"] == "copy" and not row.get("input"):
            copies += 1
    if epochs:
        about.append(f"anchor frame: {copies} copies of what the passes of {len(epochs) - len(missing)} epochs wrote")
    if missing:
        findings.append(("Epochs without copies of what they wrote:", grouped(missing)))
    if stale:
        findings.append(("Kept recordings with other commands than recording them again gave:", grouped(stale)))


def compute_passes(frame):
    """The names of the passes that set no render target or depth, so whose work cannot be draws."""
    drawing = {run.name for run in frame.runs if any(command["op"] == "targets" for command in run.commands)}
    return {run.name for run in frame.runs if run.work()} - drawing


def values_summary(rows, data_of, compute, findings, notes, about):
    """NaN and infinity in every copy of the anchor frame that can hold one. Returns how many copies were looked through."""
    from contents import non_finite  # contents imports this module

    def place(row):
        return *(row.get(key) for key in ("epoch", "batch", "pass", "name", "mip", "slice")), bool(row.get("input"))

    # A resource copied in full mostly has a reduced picture too, whose counts are of all its texels.
    counted = {place(row) for row in rows if row["kind"] == "copy" and "nan" in row}
    passes, looked, unread = {}, {"textures": 0, "buffers": 0}, set()
    drawn, dispatched, before, buffers = {}, {}, {}, {}
    for row in rows:
        if row["kind"] == "pass":
            passes[row["epoch"], row["batch"], row["pass"]] = row["name"]
        if row["kind"] != "copy" or ("nan" not in row and place(row) in counted):
            continue
        buffer = row.get("what") == "buffer"
        found = non_finite(row, b"" if "nan" in row else data_of(row))
        if not found:
            if re.search(r"Float|_[US]F16", row["format"]):
                unread.add(f"{row['name']}: {row['format']}")
            continue
        looked["buffers" if buffer else "textures"] += 1
        nan, infinite, count = found
        if nan or infinite:
            name = passes[row["epoch"], row["batch"], row["pass"]]
            into = before if row.get("input") else buffers if buffer else dispatched if name in compute else drawn
            what = ", ".join(f"{n} {text}" for n, text in ((nan, "NaN"), (infinite, "infinite")) if n)
            into.setdefault(row["name"], f"{row['name']}: first in {name}, {what} of {count} {'words' if buffer else 'texels'}")
    if any(looked.values()):
        about.append(f"copies looked through for NaN and infinity: {looked['textures']} of textures, {looked['buffers']} of buffers")
    if drawn:
        findings.append(("NaN or infinity in what passes drew ('trace' follows one back):", grouped(drawn.values())))
    if dispatched:
        notes.append(("NaN or infinity in what compute passes wrote (texels a pass skips keep what the memory held before):", grouped(dispatched.values())))
    if before:
        notes.append(("NaN or infinity that was there before the pass that reads or draws over it:", grouped(before.values())))
    if buffers:
        notes.append(("Words of buffers that are NaN or infinite if they are floats:", grouped(buffers.values())))
    if unread:
        notes.append(("Float copies in a format this tool cannot read:", grouped(sorted(unread))))
    return sum(looked.values())


def frame_summary(frame, findings, notes, about):
    info, counts, dropped = frame.info, frame.info["counts"], frame.info["dropped"]
    sizes = [f"{w}x{h}" for w, h in current_sizes(frame)]
    about.append(f"frame {info.get('renderFrame', '?')} on {info['backend']}: renders at {sizes[0] if sizes else '?'}, displays at {sizes[-1] if sizes else '?'}")
    skipped = sum(run.skipped for run in frame.runs)
    about.append(f"{counts['submissions']} submissions of {counts['lists']} lists, {counts['passes']} passes ran and {skipped} skipped, {counts['commands']} commands")

    # What the log does not have.
    if dropped["unloggedLists"]:
        rows = []
        for event in frame.events:
            for entry in event.get("lists", []):
                if entry["recording"] is None:
                    ticket = frame.tickets.get(entry.get("ticket", event.get("ticket")), {}).get("name") or event.get("what") or "no name"
                    rows.append(f"{ticket}: {', '.join(entry.get('passes', [])[:4]) or 'unknown passes'}")
        findings.append((f"{dropped['unloggedLists']} submitted lists have no log of their commands:", grouped(rows)))
    if dropped["cutRecordings"]:
        rows = [f"{r['entries'][0]['pass'] if r['entries'] else '?'}: left out {', '.join(f'{n} {k}' for k, n in r['cut'].items())}" for r in frame.recordings.values() if r.get("cut")]
        findings.append((f"{dropped['cutRecordings']} recordings are over the log's limit:", grouped(rows)))
    if dropped["epochsWithoutValues"]:
        notes.append((f"{len(dropped['epochsWithoutValues'])} stages have no host-written values, so their indirect counts are not known: epochs "
                      f"{', '.join(map(str, dropped['epochsWithoutValues']))}", []))
    unknown = [event for event in frame.events if event["kind"] == "backend" and not event.get("what")]
    if unknown:
        findings.append((f"{len(unknown)} submissions went to a queue past the API, so nothing is known of them.", []))
    opaque = [f"{event.get('what') or 'unnamed'}, outside every list" for event in frame.events if event["kind"] == "opaque"]
    opaque += [f"{what}, in {run.name or run.epoch}" for run in frame.runs for what in shape(frame, run).opaque]
    if opaque:
        notes.append(("Work the capture cannot see:", grouped(opaque)))

    sizes_summary(frame, findings, notes, about)
    now = [list(size) for size in current_sizes(frame)]
    stale = []
    for run in frame.runs:
        recording = run.recording
        if recording["kept"] and run.name and now and recording["render"] != now[0]:
            stale.append(f"{run.name}: recorded in frame {recording['madeFrame']} at {recording['render'][0]}x{recording['render'][1]}")
    if stale:
        notes.append((f"{len(stale)} passes run recordings made while the session rendered at another size. That is an error only if they use it:", grouped(stale)))
    pushed, written = nan_words(frame)
    if pushed:
        findings.append(("NaN in push constants:", grouped(pushed)))
    if written:
        notes.append(("NaN in what the CPU wrote for the stages (their passes may not read those words):", grouped(written)))


def sizes_summary(frame, findings, notes, about):
    """What uses an earlier size of the session."""
    earlier = earlier_sizes(frame)
    wrong = wrong_sizes(frame)
    if wrong:
        rows = [f"{run.name or '(outside a pass)'} in {run.epoch}: {text} is of {w}x{h}, recorded in frame {run.recording['madeFrame']}" for run, text, (w, h) in wrong]
        findings.append(("Passes that use an earlier size of the session:", grouped(rows)))
    blocks = old_blocks(frame)
    if blocks:
        rows = [f"{block} of {epoch}: {form} of {w}x{h} at byte {at}" for epoch, block, at, form, (w, h) in blocks]
        notes.append(("Blocks the frame's passes read that hold an earlier size (their passes may not read those bytes):", grouped(rows)))
    # A pass that keeps such a size looks like one that works at that fraction.
    fractions = [(old, size, d) for old in earlier for size in current_sizes(frame) if (d := fits(size, Extent("area", *old))) > 1]
    if fractions:
        notes.append(("Earlier sizes that cannot be told from a fraction of the frame's:", [f"  {o[0]}x{o[1]} is 1/{d} of {s[0]}x{s[1]}" for o, s, d in fractions]))
    about.append(f"earlier sizes of the session: {', '.join(f'{w}x{h}' for w, h in earlier) or 'none, so a pass that keeps one could not show'}")
