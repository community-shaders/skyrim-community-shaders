"""engine/ of a capture: what the game's updates took and waited for, its checks, and two captures side by side."""

from frame import CaptureError

FILES = ("summary.txt", "updates.csv", "spans.csv", "list-rounds.csv", "list-waits.csv", "entries.csv", "functions.csv", "waits.csv", "threads.csv")

# The columns of engine/updates.csv that are no share of the interval: the interval itself, and views across its parts.
NOT_PARTS = {"start_ms", "interval_ms", "cpu_ms", "pass_ms", "outside_pass_ms", "unaccounted_cpu_ms", "unaccounted_wait_ms", "unseen_off_cpu_ms", "import_wait_ms"}


def need(capture):
    """Fails with the manifest's reason when the capture has no engine/."""
    if "engine/updates.csv" not in capture:
        why = capture.manifest.get("sections", {}).get("engine", "it was written by a version without it")
        raise CaptureError(f"{capture.path} has no engine/: {why}")


def updates(capture):
    """engine/updates.csv, its times as numbers."""
    need(capture)
    return [{key: float(value) if key.endswith("_ms") else value for key, value in row.items()} for row in capture.csv("engine/updates.csv")]


def parts(row):
    """The columns of an update that add up to its interval. unaccounted_ms is the sum of the unaccounted_... ones."""
    split = [key for key in row if key.startswith("unaccounted_") and key.endswith("_ms") and key not in NOT_PARTS and key != "unaccounted_ms"]
    return [key for key in row if key.endswith("_ms") and key not in NOT_PARTS and key not in split]


def problems(rows, tolerance=0.01):
    """The updates whose parts do not add up, as texts."""
    out = []
    for row in rows:
        total = sum(row[key] for key in parts(row))
        if abs(total - row["interval_ms"]) > tolerance:
            out.append(f"update {row['update']}: its parts add up to {total:.3f} ms of {row['interval_ms']:.3f}")
        split = sum(value for key, value in row.items() if key.startswith("unaccounted_") and key not in NOT_PARTS and key != "unaccounted_ms")
        if abs(split - row["unaccounted_ms"]) > tolerance:
            out.append(f"update {row['update']}: its unaccounted parts add up to {split:.3f} ms of {row['unaccounted_ms']:.3f}")
    return out


def rank(values, share):
    ordered = sorted(values)
    return ordered[min(len(ordered) - 1, int(share * len(ordered)))]


def waits_by_owner(capture, count, role="main"):
    """Milliseconds an update waited in each module's code, on the threads of a role."""
    sums = {}
    for row in capture.csv("engine/waits.csv"):
        if row["role"] == role:
            sums[row["owner"]] = sums.get(row["owner"], 0.0) + float(row["ms"]) / count
    return sums


def summary(capture):
    need(capture)
    lines = capture.bytes("engine/summary.txt").decode("utf-8").splitlines()
    return lines + [f"PROBLEM: {text}" for text in problems(updates(capture))]


def compare(first, second, least=0.02):
    """The updates of two captures side by side: every column whose mean, p95 or longest is worth a line, then the main and job threads' waits by module."""
    both = [updates(first), updates(second)]
    for capture, rows in zip((first, second), both):
        if not rows:
            raise CaptureError(f"{capture.path} has no whole update")
    names = [f"{len(rows)} updates" for rows in both]
    lines = [f"A: {first.path} ({names[0]})", f"B: {second.path} ({names[1]})", "",
             f"{'ms per update':<34}{'mean A':>9}{'mean B':>9}{'B - A':>9} |{'median A':>9}{'median B':>9} |{'p95 A':>9}{'p95 B':>9} |{'max A':>9}{'max B':>9}"]
    columns = [key for key in both[0][0] if key.endswith("_ms") and key != "start_ms"]
    columns += [key for key in both[1][0] if key.endswith("_ms") and key != "start_ms" and key not in columns]
    for key in columns:
        values = [[row.get(key, 0.0) for row in rows] for rows in both]
        if max(max(v) for v in values) < least:
            continue
        mean = [sum(v) / len(v) for v in values]
        cells = [f"{rank(v, 0.5):9.2f}" for v in values], [f"{rank(v, 0.95):9.2f}" for v in values], [f"{max(v):9.2f}" for v in values]
        lines.append(f"{key.removesuffix('_ms'):<34}{mean[0]:9.2f}{mean[1]:9.2f}{mean[1] - mean[0]:+9.2f} |" + " |".join("".join(pair) for pair in cells))
    for role in ("main", "job"):
        sums = [waits_by_owner(capture, len(rows), role) for capture, rows in zip((first, second), both)]
        owners = sorted(set(sums[0]) | set(sums[1]), key=lambda owner: -max(s.get(owner, 0.0) for s in sums))
        shown = [owner for owner in owners if max(s.get(owner, 0.0) for s in sums) >= least / 2][:12]
        lines += ["", f"Waits in each module's code on the {role} thread{'s' if role == 'job' else ''}, ms per update"]
        lines += [f"{owner:<34}{sums[0].get(owner, 0.0):9.3f}{sums[1].get(owner, 0.0):9.3f}" for owner in shown] or ["none"]
    return lines
