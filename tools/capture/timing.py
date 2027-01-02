"""timing: what set the frame rate, and the GPU's time per epoch and pass."""

from collections import Counter

from frame import reading

# Ranges of less than this a frame, in ms, have no line.
LEAST = 0.001


def percentile(values, percent):
    values = sorted(values)
    return values[min(len(values) - 1, len(values) * percent // 100)]


@reading("frames.csv")
def frame_times(capture):
    """Lines on the frame times of frames.csv: their length, the waits, the threads' CPU times and the GPU's clocks."""
    rows = capture.table("frames.csv")
    if not rows:
        return ["No frame was presented in the window."]

    def column(name):
        """An empty cell is a figure that was not taken, and an older capture may lack a column."""
        return [float(row[name]) for row in rows if row.get(name)]

    def mean(name):
        values = column(name)
        return sum(values) / len(values) if values else 0.0

    present = column("present_ms")
    lines = [f"Frame time over {len(rows)} frames: not known, no frame has its present_ms."] if not present else [
        f"Frame time over {len(rows)} frames: mean {mean('present_ms'):.3f} ms ({1000 / mean('present_ms') if mean('present_ms') else 0:.1f} fps), "
        f"p50 {percentile(present, 50):.3f}, p95 {percentile(present, 95):.3f}, max {max(present):.3f} ms."]
    lines += [
        f"The render thread waited {mean('render_wait_ms'):.3f} ms per frame for the GPU or the display. Near zero, the CPU set the frame rate.",
        f"CPU time per frame: main thread {mean('main_thread_cpu_ms'):.3f} ms, render thread {mean('render_thread_cpu_ms'):.3f} ms, "
        f"submission thread {mean('submit_thread_cpu_ms'):.3f} ms."]
    figures = (("gpu_clock_mhz", "{:.0f} MHz"), ("gpu_memory_clock_mhz", "memory {:.0f} MHz"), ("gpu_power_percent", "power {:.1f}% of its limit"), ("gpu_temperature_c", "{:.0f} C"))
    known = [text.format(value) for name, text in figures if (value := mean(name))]
    lines.append(f"GPU: {', '.join(known)}." if known else "GPU: the driver reports no clocks.")
    return lines


@reading("history/presents.csv")
def presents(capture):
    """Lines on the longest of the last presents, which reach back to before the capture. None in an older capture."""
    rows = [row for row in capture.table("history/presents.csv") if row.get("whole_ms")]
    if not rows:
        return []
    parts = (("waits_ms", "waits"), ("image_ms", "image"), ("call_ms", "Present"))
    lines = ["", f"The longest of the last {len(rows)} presents (history/slow-presents.txt has the stacks of the slow ones):"]
    for row in sorted(rows, key=lambda row: -float(row["whole_ms"]))[:5]:
        shown = f", {row['frames_shown']} shown" if row.get("frames_shown") else ""
        lines.append(f"  {float(row['seconds']):9.3f} s, render frame {row['render_frame']}: {float(row['whole_ms']):.1f} ms ("
            + ", ".join(f"{name} {float(row[key]):.1f}" for key, name in parts)
            + f"); camera turned {float(row['camera_turn_deg']):.2f} degrees; frame generation {row['frame_generation']}{shown}")
    return lines


@reading("a timing table")
def summary(capture):
    """The frame times, then each epoch with its passes, the longest first."""
    lines = frame_times(capture) + presents(capture)
    rows = capture.table("gpu-passes.csv")
    if not rows:
        return [*lines, "", f"No pass was timed: {capture.section('gpu-passes.csv', 'the capture has no gpu-passes.csv')}."]
    first, last = capture.manifest.get("renderFrames") or (0, -1)
    frames = last - first + 1 or len({row["render_frame"] for row in rows})
    spans, epochs, exclusive, inclusive = {}, Counter(), {}, Counter()
    for row in rows:
        segment, name = row["segment"], (row["kind"], row["pass"])
        if row["kind"] == "span":
            spans.setdefault(segment, Counter())[row["render_frame"]] += float(row["inclusive_ms"])
            epochs[segment] += 1
        else:
            exclusive.setdefault(segment, Counter())[name] += float(row["exclusive_ms"]) / frames
            inclusive[segment, name] += float(row["inclusive_ms"]) / frames
    dropped = capture.manifest.get("gpuEpochsDropped")
    lines += ["", f"GPU: render frames {first} to {last}, {sum(epochs.values())} timed epochs" + (f", and {dropped} dropped past the capture's capacity" if dropped else ""),
        f"Per frame is the total over the window by its {frames} frames. A span runs from an epoch's first pass to the end of its last, on the graphics",
        "queue. Exclusive time starts at the end of the pass before, so overlapping passes are not counted twice. A sub is a part of a pass.",
        "The timestamps cost time themselves: compare builds and settings by frame times from outside a capture."]
    for segment, by_frame in sorted(spans.items(), key=lambda entry: -sum(entry[1].values())):
        values, passes = list(by_frame.values()), exclusive.get(segment, Counter())
        lines += ["", f"{segment}: {sum(values) / frames:.3f} ms span per frame, {epochs[segment] / frames:.2f} epochs per frame; in the {len(values)} frames it ran: "
            f"p50 {percentile(values, 50):.3f}, p95 {percentile(values, 95):.3f}, max {max(values):.3f} ms",
            f"  in passes (exclusive): {sum(ms for (kind, _), ms in passes.items() if kind == 'pass'):.3f} ms per frame"]
        lines += [f"  {kind:<11} {ms:8.3f} excl {inclusive[segment, (kind, name)]:8.3f} incl  {name}" for (kind, name), ms in passes.most_common() if ms >= LEAST]
    return lines
