"""Collecting a run's files with bounded sizes, and reading its log once for error kinds.

A lost device once flooded the log to 12 GB, and copying it hung the old harness. Logs are copied in
chunks, and only their first and last 64 MB when they are bigger.
"""

import json
import re
import shutil
import zlib
from collections import Counter
from pathlib import Path

HEAD_TAIL = 64 * 1024 * 1024
CHUNK = 4 * 1024 * 1024
LEVEL = re.compile(r"^\[[0-9:.]+\] \[\d+\] \[(?P<level>[A-Z])\] (?P<message>.*)$")


def bounded_copy(src, dst, head=HEAD_TAIL, tail=HEAD_TAIL):
    """Copies src to dst whole if it is at most head + tail bytes, else its head, a note, and its tail.
    Returns (bytes in the source, whether it was cut)."""
    src, dst = Path(src), Path(dst)
    size = src.stat().st_size
    dst.parent.mkdir(parents=True, exist_ok=True)
    with open(src, "rb") as fin, open(dst, "wb") as fout:
        if size <= head + tail:
            while chunk := fin.read(CHUNK):
                fout.write(chunk)
            return size, False
        left = head
        while left > 0 and (chunk := fin.read(min(CHUNK, left))):
            fout.write(chunk)
            left -= len(chunk)
        cut = size - head - tail
        fout.write(f"\n[cs-test] ... {cut} bytes cut: the log was {size} bytes; first and last {head // (1024 * 1024)} MB kept ...\n".encode())
        fin.seek(size - tail)
        while chunk := fin.read(CHUNK):
            fout.write(chunk)
    return size, True


def new_since(path, start_ts):
    """Whether a file was written at or after the run started (minus 2 s for file system time rounding)."""
    try:
        return Path(path).stat().st_mtime >= start_ts - 2
    except OSError:
        return False


NUMBERS = re.compile(r"0x[0-9a-fA-F]+|\b\d+(\.\d+)?\b")
PATHS = re.compile(r"[A-Za-z]:\\[^ '\"]*|'[^']*'")


def message_kind(message):
    """A message with its numbers, addresses and paths blanked, so repeats of one kind count together."""
    text = PATHS.sub("<path>", message)
    text = NUMBERS.sub("#", text)
    return text[:120]


def scan_log(path, limit_lines=5_000_000):
    """Error and warning counts by kind, the first error, and a device-fault address if one is logged."""
    counts = {"E": Counter(), "W": Counter(), "C": Counter()}
    first_error = ""
    fault = ""
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            for i, line in enumerate(f):
                if i >= limit_lines:
                    break
                m = LEVEL.match(line.rstrip("\n"))
                if not m:
                    continue
                level = m.group("level")
                if level not in counts:
                    continue
                message = m.group("message")
                counts[level][message_kind(message)] += 1
                if level in ("E", "C") and not first_error:
                    first_error = line.strip()
                if not fault and re.search(r"\bfault\b", message, re.IGNORECASE):
                    address = re.search(r"0x[0-9a-fA-F]{6,}", message)
                    if address:
                        fault = address.group(0)
    except OSError:
        pass
    return {
        "first_error": first_error,
        "fault_address": fault,
        "errors": sum(counts["E"].values()) + sum(counts["C"].values()),
        "warnings": sum(counts["W"].values()),
        "error_kinds": dict((counts["E"] + counts["C"]).most_common(50)),
        "warning_kinds": dict(counts["W"].most_common(50)),
    }


FGTEST = re.compile(r"^\[(?P<time>[0-9:.]+)\] .*\[FGTEST\] (?P<fps>\d+) fps, (?P<presents>\d+) FSR-FG presents")


def fgtest_seconds(path, day):
    """The [FGTEST] seconds in which FSR-FG presented, as (wall time, rendered fps). day: the run's start (epoch seconds)."""
    import datetime

    base = datetime.datetime.fromtimestamp(day).replace(hour=0, minute=0, second=0, microsecond=0)
    out = []
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                m = FGTEST.search(line)
                if m and int(m["presents"]) > 0:
                    h, mi, s = m["time"].split(":")
                    when = base + datetime.timedelta(hours=int(h), minutes=int(mi), seconds=float(s))
                    out.append((when.timestamp(), int(m["fps"])))
    except OSError:
        pass
    return out


def fgtest_rates(path):
    """Median rendered frames and FSR-FG presents per second over the [FGTEST] seconds in which FSR-FG presented."""
    rows = []
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                m = FGTEST.search(line)
                if m and int(m["presents"]) > 0:
                    rows.append((int(m["fps"]), int(m["presents"])))
    except OSError:
        pass
    if not rows:
        return {"fgtest_seconds": 0}
    fps = sorted(r[0] for r in rows)
    presents = sorted(r[1] for r in rows)
    return {"fgtest_seconds": len(rows), "rendered_fps_median": fps[len(fps) // 2], "fsrfg_presents_median": presents[len(presents) // 2]}


SCHEDULER_CPUS = re.compile(r"\[Scheduler\] oneTBB: (\d+) CPUs")


def scheduler_cpus(path):
    """The CPUs CS's scheduler sized itself for (its "[Scheduler] oneTBB: N CPUs" line), or None: no such line (an older
    build, or no log)."""
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                found = SCHEDULER_CPUS.search(line)
                if found:
                    return int(found.group(1))
    except OSError:
        pass
    return None


def log_contains(path, needles):
    """Which of the substrings appear in the log."""
    found = set()
    if not needles:
        return found
    try:
        with open(path, encoding="utf-8", errors="replace") as f:
            for line in f:
                for needle in needles:
                    if needle in line:
                        found.add(needle)
                if len(found) == len(needles):
                    break
    except OSError:
        pass
    return found


GAME_DIR = re.compile(r"Applied user settings from: (?P<dir>.+?)\\Data\\SKSE\\")
# SKSE-folder files a run writes, and whether they move (only this run needs them) or are copied.
SKSE_FILES = [
    (re.compile(r"^CS-AB-memory\.csv$"), "copy"),
    (re.compile(r"^CommunityShaders-VRAM-\d+\.json$"), "move"),
    # The holder table's census (holders-json), read by expect.holders (holders.py).
    (re.compile(r"^CommunityShaders-Holders-\d+\.json$"), "move"),
    # The streamed textures' windows (dclf:tex-dump=<name>), read by expect.streaming (streaming.py).
    (re.compile(r"^texture-[\w-]+\.tsv$"), "move"),
    (re.compile(r"^CommunityShaders-Hang-[\d-]+\.(txt|dmp)$"), "move"),
    # ORG's GPU memory ledger reports (device loss, GPU stall, a fatal finding).
    (re.compile(r"^GpuLedger-\d+\.json$"), "move"),
    (re.compile(r"^CommunityShaders-GpuCounters\.csv$"), "copy"),
    (re.compile(r"^CommunityShaders-DCLF-Compat-.*\.txt$"), "copy"),
    (re.compile(r"^CommunityShaders-Switches\.json$"), "copy"),
    # The sun trace's rows (CS_DCLF_SHADOW_TRACE=1).
    (re.compile(r"^CommunityShaders-ShadowTrace\.csv$"), "move"),
    # The diagnostic capture's zip (the capture step, or a user's capture), and as older builds name it.
    (re.compile(r"^(?:CS|DCLF)-Capture-[\d-]+\.zip$"), "move"),
    # Crash Logger's report, and the lab helper's log.
    (re.compile(r"^crash-[\d-]+\.log$"), "copy"),
    (re.compile(r"^CSTestLab\.log$"), "copy"),
    (re.compile(r"^CSTestLab-cursor\.jsonl$"), "copy"),
]
BOUNDED_LOGS = [re.compile(r"^CommunityShaders\.log$"), re.compile(r"^SkyrimSE_[a-z0-9]+\.log$")]


def newest_capture(run_dir):
    """The run's last diagnostic capture, or None. Older builds name the zip DCLF-Capture-<time>."""
    captures = [p for p in Path(run_dir).glob("*-Capture-*.zip") if p.name.startswith(("CS-", "DCLF-"))]
    return max(captures, key=lambda p: p.name.split("-Capture-")[1], default=None)


def collect_mod_logs(skse, run_dir, start_ts, skse_log=None, plugin_dir=None, log=print):
    """Every other plugin's log from the slot's SKSE folder (and its subfolders) into run_dir/skse, for runs that turn mods
    on (game.mods_on) or CS off. skse_log: SKSE's own skse64.log, which stays in the user's Documents (the lab helper loads
    after it is opened), so another run started at the same time may have written it. plugin_dir: the slot's
    Data/SKSE/Plugins, where some plugins write their log beside their DLL; those go into run_dir/skse/Data. Returns the
    names kept."""
    kept = collect_logs_from(skse, Path(run_dir) / "skse", start_ts, skse_log, log)
    if plugin_dir and Path(plugin_dir).exists():
        kept += [f"Data/{name}" for name in collect_logs_from(Path(plugin_dir), Path(run_dir) / "skse" / "Data", start_ts, None, log)]
    return kept


def collect_logs_from(skse, out, start_ts, skse_log, log):
    """The new .log files under skse (and skse_log) into out, without CS's own bounded logs."""
    skse, out = Path(skse), Path(out)
    kept = []
    sources = [p for p in skse.rglob("*.log")] if skse.exists() else []
    if skse_log and Path(skse_log).exists():
        sources.append(Path(skse_log))
    for path in sorted(sources):
        if not path.is_file() or not new_since(path, start_ts):
            continue
        name = path.name if path == skse_log or path.parent == skse else str(path.relative_to(skse)).replace("\\", "/")
        if path.parent == skse and any(p.match(path.name) for p in BOUNDED_LOGS):
            continue
        target = out / name
        target.parent.mkdir(parents=True, exist_ok=True)
        try:
            bounded_copy(path, target)
            kept.append(name)
        except OSError as error:
            log(f"Could not copy {name}: {error}")
    return kept


def game_dir_from_log(log):
    try:
        with open(log, encoding="utf-8", errors="replace") as f:
            for i, line in enumerate(f):
                m = GAME_DIR.search(line)
                if m:
                    return Path(m.group("dir"))
                if i > 2000:
                    break
    except OSError:
        pass
    return None


MEMCHECK_FOLDER = "CommunityShaders-Memcheck"


def collect_memcheck(skse, run_dir, start_ts, log=print):
    """Copies the memory write validation sessions this run wrote (<SKSE>\\CommunityShaders-Memcheck\\<time>: findings.jsonl,
    summary.json) into <run_dir>\\memcheck. The next run in the slot empties the SKSE folder, so they are kept only here."""
    sessions = Path(skse) / MEMCHECK_FOLDER
    kept = []
    if not sessions.is_dir():
        return kept
    for session in sorted(sessions.iterdir()):
        if not session.is_dir() or not any(new_since(f, start_ts) for f in session.iterdir() if f.is_file()):
            continue
        try:
            shutil.copytree(session, Path(run_dir) / "memcheck" / session.name, dirs_exist_ok=True)
            kept.append(session.name)
        except OSError as error:
            log(f"Could not collect memcheck session {session.name}: {error}")
    if kept:
        log(f"Memcheck findings kept in {Path(run_dir) / 'memcheck'}: {', '.join(kept)}")
    return kept


def collect(skse, run_dir, start_ts, game_dir=None, log=print):
    """Copies or moves this run's files from the slot's SKSE folder (and the slot's game folder: DXVK logs, the crash dump) into
    run_dir."""
    skse, run_dir = Path(skse), Path(run_dir)
    run_dir.mkdir(parents=True, exist_ok=True)
    collected = {"logs": {}, "files": [], "cut": []}
    if not skse.exists():
        return collected
    for entry in sorted(skse.iterdir()):
        if not entry.is_file() or not new_since(entry, start_ts):
            continue
        name = entry.name
        if any(p.match(name) for p in BOUNDED_LOGS):
            try:
                size, cut = bounded_copy(entry, run_dir / name)
                collected["logs"][name] = size
                if cut:
                    collected["cut"].append(name)
                    log(f"{name} was {size // (1024 * 1024)} MB: kept its first and last {HEAD_TAIL // (1024 * 1024)} MB")
            except OSError as error:
                log(f"Could not copy {name}: {error}")
            continue
        for pattern, how in SKSE_FILES:
            if pattern.match(name):
                try:
                    if how == "move":
                        shutil.move(str(entry), str(run_dir / name))
                    else:
                        bounded_copy(entry, run_dir / name)
                    collected["files"].append(name)
                except OSError as error:
                    log(f"Could not collect {name}: {error}")
                break
    # The old DCLF shot command writes to <SKSE>\dclf-shots; the new runner writes to <run_dir>\shots.
    legacy = skse / "dclf-shots"
    if legacy.exists():
        for shot in legacy.iterdir():
            if shot.is_file() and new_since(shot, start_ts):
                (run_dir / "shots").mkdir(exist_ok=True)
                shutil.copy2(shot, run_dir / "shots" / shot.name)
    collected["memcheck"] = collect_memcheck(skse, run_dir, start_ts, log=log)
    game_dir = game_dir or game_dir_from_log(run_dir / "CommunityShaders.log")
    if game_dir:
        # DXVK writes its logs beside the game unless DXVK_LOG_PATH moves them.
        for entry in Path(game_dir).glob("SkyrimSE_*.log"):
            if entry.name not in collected["logs"] and new_since(entry, start_ts):
                try:
                    collected["logs"][entry.name] = bounded_copy(entry, run_dir / entry.name)[0]
                except OSError as error:
                    log(f"Could not copy {entry}: {error}")
        dump = Path(game_dir) / "CommunityShaders.dmp"
        if dump.exists() and new_since(dump, start_ts):
            try:
                shutil.move(str(dump), str(run_dir / dump.name))
                collected["files"].append(dump.name)
            except OSError as error:
                log(f"Could not move {dump}: {error}")
        # RenderDoc's captures: the next run on the slot deletes what is left.
        for entry in sorted((Path(game_dir) / "Data/SKSE/Plugins/CommunityShaders/Captures").glob("*.rdc")):
            if new_since(entry, start_ts):
                try:
                    shutil.move(str(entry), str(run_dir / entry.name))
                    collected["files"].append(entry.name)
                except OSError as error:
                    log(f"Could not move {entry}: {error}")
    return collected


def png_pixels(path):
    """A PNG's header and its decompressed image data. Two files with the same pixels and filters give the same bytes, whatever the
    compression did."""
    data = Path(path).read_bytes()
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError(f"{path} is not a PNG")
    header, idat, at = b"", [], 8
    while at + 8 <= len(data):
        length = int.from_bytes(data[at:at + 4], "big")
        kind = data[at + 4:at + 8]
        body = data[at + 8:at + 8 + length]
        if kind == b"IHDR":
            header = body
        elif kind == b"IDAT":
            idat.append(body)
        at += 12 + length
    return header, zlib.decompress(b"".join(idat))


LIVE_SHOTS = ("_live-a", "_live-b")


def live_image(run_dir, expect):
    """expect.live_frames: the game's two shots that many frames apart must differ. A frozen final target gives the same image twice.
    Checked only for a run that expects the world. Returns what was found; "failure" is set when the check fails."""
    frames = expect.get("live_frames", 0)
    if not frames or expect.get("reach") != "world-ready":
        return {"checked": False}
    folder = Path(run_dir) / "shots"
    paths = [folder / f"{name}.png" for name in LIVE_SHOTS]
    missing = [p.stem for p in paths if not p.exists()]
    if missing:
        return {"checked": True, "frames": frames, "failure": f"live-image shots missing: {', '.join(missing)}"}
    try:
        a, b = (png_pixels(p) for p in paths)
    except (OSError, ValueError, zlib.error) as error:
        return {"checked": True, "frames": frames, "failure": f"live-image shots unreadable: {error}"}
    if a[0] != b[0]:
        return {"checked": True, "frames": frames, "same": False, "note": "the two shots differ in size or format"}
    changed = sum(1 for x, y in zip(a[1], b[1]) if x != y)
    result = {"checked": True, "frames": frames, "same": changed == 0, "changed_bytes": changed, "bytes": len(a[1])}
    if changed == 0:
        result["failure"] = f"the final image did not change in {frames} frames (_live-a and _live-b are the same image): a frozen final target"
    return result


def shots_in(run_dir):
    folder = Path(run_dir) / "shots"
    if not folder.exists():
        return []
    # The live-image shots are the check's own (live_image), not the config's.
    return sorted(p.stem for p in folder.iterdir() if p.is_file() and p.suffix.lower() in (".png", ".jpg", ".dds", ".bmp") and p.stem not in LIVE_SHOTS)


def final_status(run_dir, watched):
    """The game's last status: run_dir/status.json (copied after the exit) when it reads, else the one the watch saw."""
    try:
        return json.loads((Path(run_dir) / "status.json").read_text(encoding="utf-8-sig"))
    except (OSError, ValueError):
        return watched


def graph_frames(contract, status):
    """expect.graph_frames against the game's exit report (status "report.graph_frames"). "failures" is empty when it held."""
    expected = contract["expect"].get("graph_frames") or {}
    report = ((status or {}).get("report") or {}).get("graph_frames")
    result = {"expected": expected, "report": report, "failures": [], "skipped": ""}
    if not expected:
        result["skipped"] = "nothing expected"
        return result
    if contract.get("env", {}).get("CS_ORG") == "0":
        # Plain D3D11 mode: nothing runs on the graph.
        result["skipped"] = "skipped (CS_ORG=0)"
        return result
    if not isinstance(report, dict):
        result["failures"].append("no graph_frames report in the status file (a Release build or an older build)")
        return result
    clients = report.get("clients") or {}
    for client, least in expected.get("min", {}).items():
        frames = (clients.get(client) or {}).get("graph", 0)
        if frames < least:
            result["failures"].append(f"{client} ran on the graph in {frames} frames, at least {least} expected")
    return result


def detectors(status):
    """The snapshot detectors' exit reports (status "report.engine_reads" and "report.engine_render"), summarised.
    Live engine reads and engine render calls per world frame; empty when the build wrote neither."""
    report = (status or {}).get("report") or {}
    reads = report.get("engine_reads")
    render = report.get("engine_render")
    result = {}
    if isinstance(reads, dict):
        result["live_reads_per_world_frame"] = reads.get("world_per_frame")
        result["live_reads_by_category"] = reads.get("world_per_frame_by_category")
        result["live_reads_by_feature"] = {k: v.get("world_per_frame") for k, v in (reads.get("features") or {}).items()}
    if isinstance(render, dict) and render.get("installed"):
        world = (render.get("per_frame") or {}).get("world") or {}
        result["engine_render_calls_per_world_frame"] = world.get("per_frame")
        result["engine_render_calls_max_world_frame"] = world.get("max")
        result["engine_render_sites_wrapped"] = render.get("sites_wrapped")
    return result


# ORG's GPU memory ledger (ORG_GPU_LEDGER): its checks in the order of GpuMemoryLedger::Check, its periodic stats line, and one
# line per finding ("[GPULEDGER] <check name> #<n>: <text>", the first 200 of each check).
GPU_LEDGER_CHECKS = ("created-in-flight", "same-call", "first-use-uninitialized", "stale-contents", "interleave", "freed-in-flight",
                     "stale-bake")
GPU_LEDGER_STATS = re.compile(r"\[GPULEDGER\] stats: .*? (\d+) findings \[([\d,]*)\]")
GPU_LEDGER_FINDING = re.compile(r"\[GPULEDGER\] (?P<check>[a-z][a-z /-]+?) #(?P<n>\d+): (?P<text>.*)$")
GPU_LEDGER_SELFTEST = re.compile(r"\[GPULEDGER\] (the self-test .*)$")
GPU_LEDGER_KEPT = 50


def gpu_ledger(log_path, expected=False):
    """The ledger's findings in a run: counts per check from its last stats line (or from the finding lines when the run ended
    before one) and the first finding lines. Empty when the log has no ledger lines, or only {"built":
    False} when the run asked for the ledger (expected): the build is without CS_GPU_LEDGER."""
    try:
        lines = Path(log_path).read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return {}
    counts, logged, findings, seen, selftest = None, {}, [], False, ""
    for line in lines:
        if "[GPULEDGER]" not in line:
            continue
        seen = True
        stats = GPU_LEDGER_STATS.search(line)
        if stats:
            values = [int(v) for v in stats.group(2).split(",") if v]
            counts = dict(zip(GPU_LEDGER_CHECKS, values))
            continue
        tested = GPU_LEDGER_SELFTEST.search(line)
        if tested:
            selftest = tested.group(1)
            continue
        found = GPU_LEDGER_FINDING.search(line)
        if found and not found.group("check").startswith("finding"):
            logged[found.group("check")] = max(logged.get(found.group("check"), 0), int(found.group("n")))
            if len(findings) < GPU_LEDGER_KEPT:
                findings.append(f"{found.group('check')}: {found.group('text')[:400]}")
    if not seen:
        return {"built": False} if expected else {}
    by_name = {name: count for name, count in logged.items()}
    summary = {"counts": counts, "logged": by_name, "findings": findings,
               "total": sum(counts.values()) if counts else sum(by_name.values())}
    if selftest:
        summary["selftest"] = selftest
    return summary


def gpu_ledger_text(summary):
    """One clause for the run's summary line, or empty when the ledger found nothing."""
    if summary and summary.get("built") is False:
        return "no GPU ledger in this build (CS_GPU_LEDGER is off)"
    if summary and summary.get("selftest"):
        return f"GPU ledger: {summary['selftest']}"
    if not summary or not summary.get("total"):
        return ""
    if summary.get("counts"):
        parts = [f"{count} {name}" for name, count in summary["counts"].items() if count]
    else:
        parts = [f"{count} {name}" for name, count in summary["logged"].items() if count]
    return "GPU ledger: " + ", ".join(parts)


def detectors_text(summary):
    """One clause for the run's summary line, or empty."""
    parts = []
    if summary.get("live_reads_per_world_frame") is not None:
        parts.append(f"live engine reads {summary['live_reads_per_world_frame']:.0f}/world frame")
    if summary.get("engine_render_calls_per_world_frame") is not None:
        parts.append(f"engine render calls {summary['engine_render_calls_per_world_frame']:.0f}/world frame")
    return "; ".join(parts)
