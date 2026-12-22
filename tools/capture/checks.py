"""summary: what a capture shows to be wrong, and what it could not take."""

import re
import struct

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
    """The session's other sizes: every render size, and the display sizes its changes name."""
    sizes = [tuple(size) for size in frame.sizes.get("renderSizes", [])]
    for change in frame.sizes.get("changes", []):
        if change["variable"] == "DisplaySize":
            for text in change["change"].split(" -> "):
                width, _, height = text.partition("x")
                if width.isdigit() and height.isdigit():
                    sizes.append((int(width), int(height)))
    now = current_sizes(frame)
    return [size for size in dict.fromkeys(sizes) if size not in now and size[0] and size[1]]


def patterns(size):
    """The eight bytes a shader's constants hold a size as."""
    width, height = size
    return {
        struct.pack("<2I", width, height): "size",
        struct.pack("<2f", width, height): "size",
        struct.pack("<2f", 1 / width, 1 / height): "1/size",
    }


def constants_of(size, data):
    """Where a size is in a block: (byte, form)."""
    found = []
    for pattern, form in patterns(size).items():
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
                found += [(run, f"push constants at word {command['offset'] + at // 4}: {form}", size) for at, form in constants_of(size, data)]
    return found


def old_blocks(frame):
    """Host-written blocks that hold an earlier size: (epoch, block, byte, form, size)."""
    found = []
    for sequence, ticket in frame.tickets.items():
        for name, data in frame.values(sequence).items():
            for size in earlier_sizes(frame):
                found += [(ticket["name"], name, at, form, size) for at, form in constants_of(size, data)]
    return found


def timelines(frame):
    """
    What does not add up in the frame's timeline points: (timeline, text).

    A submission's value may stand for several batches, so values are left out. They only rise. A wait for a value that no submission
    of the frame reaches, on a timeline the frame signals, waits for something the log did not see.
    """
    signals, names, problems = {}, {}, []
    for event in frame.events:
        for point in event.get("signals", []):
            names[point["timeline"]] = point.get("name") or f"timeline {point['timeline']}"
            signals.setdefault(point["timeline"], []).append(point["value"])
    for timeline, values in signals.items():
        if any(b <= a for a, b in zip(values, values[1:])):
            problems.append((names[timeline], "its signals do not rise"))
    for event in frame.events:
        for point in event.get("waits", []):
            values = signals.get(point["timeline"])
            if values and point["value"] > max(values):
                problems.append((names[point["timeline"]], f"event {event['sequence']} waits for {point['value']}, and the last signal is {max(values)}"))
    return problems


# NaN as the processor makes it.
QUIET = (0x7FC00000, 0xFFC00000)


def nan_words_of(words):
    return [i for i, word in enumerate(words) if word in QUIET]


def nan_words(frame):
    """NaN as the processor makes it: in push constants, and in host-written blocks, as texts."""
    pushed, blocks = [], []
    for run in frame.runs:
        for command in run.commands:
            if command["op"] == "push":
                pushed += [f"{run.name} in {run.epoch}: word {command['offset'] + i}" for i, word in enumerate(command["words"]) if word in QUIET]
    for sequence, ticket in frame.tickets.items():
        for name, data in frame.values(sequence).items():
            words = struct.unpack(f"<{len(data) // 4}I", data[: len(data) // 4 * 4])
            index = 0
            while index < len(words):
                first = index
                while index < len(words) and words[index] in QUIET:
                    index += 1
                if index > first:
                    blocks.append(f"{name} of {ticket['name']}: words {first} to {index - 1}" if index - first > 1 else f"{name} of {ticket['name']}: word {first}")
                index += 1
    return pushed, blocks


def grouped(rows, most=MOST_NAMED):
    """Lines, each once with its count, and how many more there are."""
    counts = dict.fromkeys(rows, 0)
    for row in rows:
        counts[row] += 1
    lines = [f"  {row}" + (f"  (x{count})" if count > 1 else "") for row, count in list(counts.items())[:most]]
    if len(counts) > most:
        lines.append(f"  and {len(counts) - most} more")
    return lines


def history(capture, notes):
    """What history/events.tsv tells of the time before the window and in it: the events by what they are, with their times."""
    text = capture.bytes("history/events.tsv").decode("utf-8", "replace") if "history/events.tsv" in capture else ""
    rows = [line.split("\t") for line in text.splitlines() if line and not line.startswith("#")][1:]
    groups = {}
    for row in rows:
        if len(row) >= 5:
            groups.setdefault((row[2], row[3]), []).append((float(row[0]), row[4]))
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
        findings.append((f"The session ended badly: {recovered.get('end', 'unknown')}. Its last lines are at the end of logs/CommunityShaders-Last.log.", rows))
    if not manifest:
        findings.append(("The capture has no manifest: it was cut short.", []))

    failed = [f"{name}: {state}" for name, state in sections.items() if state.startswith(("failed", "timed out", "left out", "late"))]
    skipped = [f"{name}: {state}" for name, state in sections.items() if state.startswith("skipped")]
    if failed:
        findings.append((f"{len(failed)} parts failed or came too late:", grouped(failed, 40)))
    if skipped:
        notes.append((f"{len(skipped)} parts were skipped:", grouped(skipped, 40)))

    history(capture, notes)
    if recovered:
        return summary_text(about, findings, notes)

    pictures = capture.json("screen/surface/surface.json", {}).get("pictures", [])
    bad = [f"{p['buffer']} before {p['before']}: {p['nonFinite']} texels ({p['file']})" for p in pictures if p.get("nonFinite")]
    if bad:
        findings.append(("NaN or infinity in the frame's buffers:", grouped(bad)))
    if pictures:
        about.append(f"NaN and infinity were looked for in {', '.join(p['buffer'] for p in pictures)}")
    else:
        notes.append(("No buffer was looked through for NaN and infinity: the capture has no screen/surface.", []))

    frame = capture.frame
    if not frame:
        notes.append(("There is no frame/, so nothing is known of the frame's passes: " + sections.get("frame/", "the capture is from a version without one."), []))
    else:
        frame_summary(frame, findings, notes, about)
    contents_summary(capture.lines("frame/contents.jsonl"), findings, notes, about)
    return summary_text(about, findings, notes)


def summary_text(about, findings, notes):
    lines = list(about)
    lines.append("")
    lines.append("FINDINGS" if findings else "FINDINGS: none.")
    for title, rows in findings:
        lines += [title, *rows]
    if notes:
        lines += ["", "NOTES"]
        for title, rows in notes:
            lines += [title, *rows]
    return bool(findings), lines


def contents_summary(rows, findings, notes, about):
    """What the copies of the anchor frame say (frame/contents.jsonl)."""
    epochs, passes, copies, missing, stale, words, changed, nans = [], {}, 0, [], [], [], [], {}
    for row in rows:
        if row["kind"] == "epoch":
            epochs.append(row["name"])
            commands = row.get("commands", {})
            if row.get("failed"):
                missing.append(f"{row['name']}: {row['failed']}")
            if row.get("otherLists"):
                stale.append(f"{row['name']}: {row['otherLists']} of {commands.get('lists', '?')} lists")
            if commands.get("otherWords"):
                words.append(f"{row['name']}: {commands['otherWords']} of {commands['words']} words")
            changed += [f"{row['name']}: {re.sub(r'[0-9]+', '*', name)}" for name in commands.get("changedPasses", [])]
        elif row["kind"] == "pass":
            passes[row["epoch"], row["batch"], row["pass"]] = row["name"]
        elif not row.get("input"):
            copies += 1
            if row.get("nan"):
                nans.setdefault(row["name"], f"{row['name']}: first in {passes[row['epoch'], row['batch'], row['pass']]}, {row['nan']} of {row['texels']} texels")
    if epochs:
        about.append(f"anchor frame: {copies} copies of what the passes of {len(epochs) - len(missing)} epochs wrote")
    if missing:
        findings.append(("Epochs without copies of what they wrote:", grouped(missing)))
    if stale:
        findings.append(("Kept recordings with other commands than recording them again gave:", grouped(stale)))
    if words:
        notes.append(("Kept recordings whose commands have other numbers than recording them again gave (descriptors made anew have other indices):", grouped(words)))
    if changed:
        notes.append((f"{len(changed)} passes of kept recordings have changed since, and their commands have not:" if not stale and not words else f"{len(changed)} passes of kept recordings have changed since:", grouped(changed)))
    if nans:
        notes.append(("NaN in what passes wrote ('trace' follows one back):", grouped(nans.values())))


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
    late = [f"list {r['id']}" for r in frame.recordings.values() if not r["fromStart"]]
    if late:
        notes.append(("Lists that had commands before their log began:", grouped(late)))
    unknown = [event for event in frame.events if event["kind"] == "backend" and not event.get("what")]
    problems = timelines(frame)
    if unknown:
        problems.append((f"{len(unknown)} submissions", "they went to a queue past the API, so nothing is known of them"))
    if problems:
        findings.append(("The submissions are not complete:", [f"  {name}: {text}" for name, text in problems]))
    opaque = []
    for event in frame.events:
        if event["kind"] == "opaque":
            opaque.append(f"{event.get('what') or 'unnamed'}, outside every list")
    for run in frame.runs:
        opaque += [f"{what}, in {run.name or run.epoch}" for what in shape(frame, run).opaque]
    if opaque:
        notes.append(("Work the capture cannot see:", grouped(opaque)))

    # Sizes.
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
    if earlier:
        about.append(f"earlier sizes of the session: {', '.join(f'{w}x{h}' for w, h in earlier)}")
    else:
        notes.append(("The session had no other size, so a pass that keeps one could not show.", []))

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
