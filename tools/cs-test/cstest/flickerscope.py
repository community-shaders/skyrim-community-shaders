"""FlickerScope: the game's flicker-scope instances (src/FlickerScope, docs/development/plans/flickerscope.md), read after a run.

Each instance writes <run>/flickerscope/<name>/: events.jsonl (one line per event), summary.json (its counts, written when it
stops), fingerprint.bin (a dHash, serial, snapshot and eye per frame, for flickerdiff.py), and with the injector on,
injected.jsonl (the artifacts it wrote into its analysis copy). Here:

- summary: events by kind, events a minute, readback bytes.
- score: the injector's recall per artifact kind, precision and localisation IoU. An injected artifact is found by an event of
  the matching kind (blank -> blank, flash -> flash, vanish/blip/shadow -> local or widespread) whose first held frame is within one
  frame of the artifact's and, for a local artifact, whose rect overlaps it. A further local event touching a local artifact, whose
  window starts within the artifact's frames, is a fragment of it. Events that match no artifact and are no fragment are false events.
- expect.flicker_scope: max_events (all instances, or the kinds listed in kinds), min_recall (injector), deterministic_vs (a run
  whose events this run must reproduce, flickerdiff.py).
"""

import json
from pathlib import Path

EXPECT_FIELDS = {"max_events": int, "kinds": list, "min_recall": (int, float), "max_false_per_min": (int, float), "deterministic_vs": str, "instance": str}
KIND_OF = {"blank": ("blank",), "flash": ("flash",), "vanish": ("local", "widespread"), "blip": ("local", "widespread"), "shadow": ("local", "widespread")}
ARTIFACT_KINDS = ("blank", "flash", "vanish", "blip", "shadow")


def scopes_in(run_dir):
    """The instances a run wrote: their names, sorted."""
    folder = Path(run_dir) / "flickerscope"
    return sorted(p.name for p in folder.iterdir() if p.is_dir()) if folder.exists() else []


def _jsonl(path):
    out = []
    if Path(path).exists():
        for line in Path(path).read_text(encoding="utf-8").splitlines():
            if line.strip():
                try:
                    out.append(json.loads(line))
                except ValueError:
                    continue
    return out


def load(scope_dir):
    """(events, injected, summary) of one instance's folder."""
    scope_dir = Path(scope_dir)
    summary_path = scope_dir / "summary.json"
    summary = json.loads(summary_path.read_text(encoding="utf-8")) if summary_path.exists() else {}
    return _jsonl(scope_dir / "events.jsonl"), _jsonl(scope_dir / "injected.jsonl"), summary


def _overlap(a, b):
    """IoU of two [x, y, w, h] rects."""
    ax1, ay1, bx1, by1 = a[0] + a[2], a[1] + a[3], b[0] + b[2], b[1] + b[3]
    iw, ih = max(0.0, min(ax1, bx1) - max(a[0], b[0])), max(0.0, min(ay1, by1) - max(a[1], b[1]))
    inter = iw * ih
    union = a[2] * a[3] + b[2] * b[3] - inter
    return inter / union if union > 0 else 0.0


def _touches(a, b, pad=0.01):
    """Whether two [x, y, w, h] rects overlap, with a little slack for the cell grid."""
    return a[0] - pad < b[0] + b[2] and b[0] - pad < a[0] + a[2] and a[1] - pad < b[1] + b[3] and b[1] - pad < a[1] + a[3]


def score(events, injected, slack=1):
    """The injector's recall per kind, precision, IoU, and the events that matched nothing (false events)."""
    used = set()
    per_kind = {k: {"injected": 0, "found": 0, "iou": []} for k in ARTIFACT_KINDS}
    misses = []
    for art in injected:
        kind = art.get("kind")
        if kind not in per_kind:
            continue
        per_kind[kind]["injected"] += 1
        best, best_iou = None, -1.0
        for i, e in enumerate(events):
            if i in used or e.get("kind") not in KIND_OF[kind] or abs(e.get("test_serial", -99) - art["start"]) > slack:
                continue
            if kind in ("vanish", "blip", "shadow") and e.get("kind") == "local" and not _touches(e["rect_norm"], art["rect_norm"]):
                continue
            iou = _overlap(e["rect_norm"], art["rect_norm"])
            if iou > best_iou:
                best, best_iou = i, iou
        if best is None:
            misses.append(art)
            continue
        used.add(best)
        per_kind[kind]["found"] += 1
        if kind in ("vanish", "blip", "shadow") and events[best].get("kind") == "local":
            per_kind[kind]["iou"].append(best_iou)
    # A local event left over that touches a local artifact and tests a window within the artifact's frames (its edges as the
    # camera moves, the frames after it) is a piece of it, not a false event.
    local_arts = [a for a in injected if a.get("kind") in ("vanish", "blip", "shadow")]
    fragments = [i for i, e in enumerate(events) if i not in used and e.get("kind") == "local" and any(
        a["start"] - slack <= e.get("test_serial", -99) <= a["start"] + a.get("hold", 1) + slack and _touches(e["rect_norm"], a["rect_norm"])
        for a in local_arts)]
    used.update(fragments)
    false = [e for i, e in enumerate(events) if i not in used]
    total = sum(v["injected"] for v in per_kind.values())
    found = sum(v["found"] for v in per_kind.values())
    out = {"injected": total, "found": found, "recall": round(found / total, 3) if total else None,
           "precision": round((len(events) - len(false)) / len(events), 3) if events else None, "false_events": len(false),
           "fragments": len(fragments), "kinds": {}, "misses": misses[:20]}
    for kind, v in per_kind.items():
        if v["injected"]:
            out["kinds"][kind] = {"injected": v["injected"], "found": v["found"], "recall": round(v["found"] / v["injected"], 3),
                                  "iou_mean": round(sum(v["iou"]) / len(v["iou"]), 3) if v["iou"] else None}
    return out, false


def summary(scope_dir):
    """One instance's numbers for result.json."""
    events, injected, info = load(scope_dir)
    kinds = {}
    for e in events:
        kinds[e.get("kind", "?")] = kinds.get(e.get("kind", "?"), 0) + 1
    seconds = info.get("seconds", 0) or 0
    out = {"events": len(events), "kinds": kinds, "seconds": seconds, "readbacks": info.get("readbacks", 0),
           "bytes_avg": round(info["bytes"] / info["readbacks"]) if info.get("readbacks") else 0, "bytes_max": info.get("max_bytes", 0),
           "gates": info.get("gates", {}), "finished": bool(info), "cropped": sum(1 for e in events if e.get("crop")),
           "near": sum(1 for e in events if e.get("near_hold"))}
    if seconds:
        out["events_per_min"] = round(len(events) * 60.0 / seconds, 2)
        out["far_events_per_min"] = round((len(events) - out["near"]) * 60.0 / seconds, 2)
    if injected:
        scored, false = score(events, injected)
        out["injector"] = scored
        if seconds:
            out["false_per_min"] = round(len(false) * 60.0 / seconds, 2)
    out["worst"] = sorted(events, key=lambda e: -e.get("ratio_over_floor", 0.0))[:10]
    return out


def check_expect(expect):
    """expect.flicker_scope's fields and types; returns the error text, or ''."""
    for key, value in expect.items():
        want = EXPECT_FIELDS.get(key)
        if want is None:
            return f"unknown key 'expect.flicker_scope.{key}' (known: {', '.join(EXPECT_FIELDS)})"
        if want is list and not (isinstance(value, list) and all(isinstance(v, str) for v in value)):
            return f"expect.flicker_scope.{key} takes a list of event kinds, not {value!r}"
        if want is str and not isinstance(value, str):
            return f"expect.flicker_scope.{key} takes a string, not {value!r}"
        if want not in (list, str) and (isinstance(value, bool) or not isinstance(value, want) or value < 0):
            return f"expect.flicker_scope.{key} takes a number of at least 0, not {value!r}"
    return ""


def expected_scopes(contract):
    """The instances the config's steps start."""
    return [step["arg"].split(":")[0] for step in contract.get("steps", []) if step.get("do") == "flicker-scope"]


def check_run(contract, harness, run_dir, runs_dir=None):
    """Every instance summarised, and expect.flicker_scope checked. "failures" is empty when it held."""
    expect = dict(harness.get("flicker_scope") or {})
    result = {"scopes": {}, "expect": expect, "failures": []}
    written = scopes_in(run_dir)
    for name in expected_scopes(contract):
        if name not in written:
            result["failures"].append(f"flicker-scope {name} wrote nothing")
    for name in written:
        result["scopes"][name] = summary(Path(run_dir) / "flickerscope" / name)
    chosen = [n for n in written if not expect.get("instance") or n == expect["instance"]]
    kinds = expect.get("kinds")
    if "max_events" in expect:
        count = sum(v for n in chosen for k, v in result["scopes"][n]["kinds"].items() if not kinds or k in kinds)
        if count > expect["max_events"]:
            result["failures"].append(f"flicker-scope: {count} events{' of ' + ', '.join(kinds) if kinds else ''}, at most {expect['max_events']}")
    for name in chosen:
        found = result["scopes"][name]
        inj = found.get("injector")
        if "min_recall" in expect and inj and inj["recall"] is not None and inj["recall"] < expect["min_recall"]:
            result["failures"].append(f"flicker-scope {name}: injector recall {inj['recall']:.0%}, at least {expect['min_recall']:.0%}")
        if "max_false_per_min" in expect and found.get("false_per_min", found.get("events_per_min", 0)) > expect["max_false_per_min"]:
            result["failures"].append(f"flicker-scope {name}: {found.get('false_per_min', found.get('events_per_min'))} false events a minute, "
                                      f"at most {expect['max_false_per_min']}")
    if expect.get("deterministic_vs") and runs_dir:
        from . import flickerdiff
        other = Path(runs_dir) / expect["deterministic_vs"]
        for name in chosen:
            diff = flickerdiff.diff(other / "flickerscope" / name, Path(run_dir) / "flickerscope" / name)
            result["scopes"][name]["diff"] = {k: len(v) for k, v in diff.items() if isinstance(v, list)}
            if diff["b_only"] or diff["a_only"]:
                result["failures"].append(f"flicker-scope {name}: {len(diff['a_only'])} events only in {other.name}, {len(diff['b_only'])} only here")
    return result


def text(result):
    """The summary line's clause: one part per instance."""
    parts = []
    for name, found in result.get("scopes", {}).items():
        kinds = ", ".join(f"{v} {k}" for k, v in sorted(found["kinds"].items()))
        part = f"scope {name}: {found['events']} events" + (f" ({kinds})" if kinds else "")
        if found.get("injector"):
            part += f", injector recall {found['injector']['recall']}"
        parts.append(part)
    return "; ".join(parts)


def lines(name, found):
    """Lines for a person: counts, the injector's score and the strongest events."""
    near = f" ({found['near']} near the camera)" if found.get("near") else ""
    out = [f"flicker-scope {name}: {found['events']} events {found['kinds']} in {found['seconds']} s"
           f"{', ' + str(found['events_per_min']) + ' a minute' if 'events_per_min' in found else ''}"
           f"{near}; readback {found['bytes_avg']} bytes a frame "
           f"(max {found['bytes_max']}); {found.get('cropped', 0)} with a crop; gates {found['gates']}"]
    inj = found.get("injector")
    if inj:
        out.append(f"  injector: {inj['found']}/{inj['injected']} found (recall {inj['recall']}), precision {inj['precision']}, "
                   f"{inj['false_events']} false events, {inj.get('fragments', 0)} fragments; " + ", ".join(f"{k} {v['found']}/{v['injected']} iou {v['iou_mean']}" for k, v in inj["kinds"].items()))
    for e in found["worst"]:
        roles = {f["role"]: f["present"] for f in e.get("frames", [])}
        out.append(f"  {e['kind']} {e['id']}: hold {e['hold']}, {e.get('cells', 0)} cells at {e['rect_px']}, spike {e['spike']:.3f} "
                   f"({e['ratio_over_floor']:.2f}x floor), present {roles.get('hold1')}{', suspect' if e.get('reprojection_suspect') else ''}")
    return out


def _held_presents(event, held_role):
    return [f["present"] for f in event.get("frames", []) if f.get("role", "").startswith(held_role) and "present" in f]


def compare_watch(scope_dir, watch_dir, display, slack=2, pad_px=40):
    """FlickerScope's events against the old flicker watch's (bursts/<name>/events.jsonl) of the same run.

    Two events are the same when their held frames' presents come within slack of each other and their rects touch (pad_px of
    slack; a frame-level scope event covers the frame). Returns {"both", "scope_only", "watch_only"} lists of events.
    """
    scope_events, _, _ = load(scope_dir)
    path = Path(watch_dir) / "events.jsonl"
    watch_events = [json.loads(line) for line in path.read_text(encoding="utf-8").splitlines() if line.strip()] if path.exists() else []
    width, height = display
    used = set()
    both, scope_only = [], []
    for e in scope_events:
        presents = _held_presents(e, "hold")
        x, y, w, h = e.get("rect_px", [0, 0, width, height])
        hit = None
        for i, wv in enumerate(watch_events):
            if i in used:
                continue
            held = _held_presents(wv, "held")
            if not held or not presents or min(abs(p - q) for p in presents for q in held) > slack:
                continue
            wx, wy = wv.get("x", [0, width]), wv.get("y", [0, height])
            if e.get("kind") == "local" and not (x - pad_px < wx[1] and wx[0] - pad_px < x + w and y - pad_px < wy[1] and wy[0] - pad_px < y + h):
                continue
            hit = i
            break
        if hit is None:
            scope_only.append(e)
        else:
            used.add(hit)
            both.append((e, watch_events[hit]))
    watch_only = [wv for i, wv in enumerate(watch_events) if i not in used]
    return {"both": both, "scope_only": scope_only, "watch_only": watch_only}


def main(argv=None):
    """python -m cstest.flickerscope <run dir>... [--watch <name>]: prints each instance's summary, and with --watch its events
    against that flicker watch's (bursts/<name>) of the same run."""
    import sys

    args = list(argv if argv is not None else sys.argv[1:])
    watch = None
    if "--watch" in args:
        at = args.index("--watch")
        watch = args[at + 1]
        del args[at:at + 2]
    for target in args:
        path = Path(target)
        for name in scopes_in(path):
            scope_dir = path / "flickerscope" / name
            print("\n".join(lines(name, summary(scope_dir))))
            if watch:
                info = json.loads((scope_dir / "summary.json").read_text(encoding="utf-8")) if (scope_dir / "summary.json").exists() else {}
                display = tuple(info.get("layout", {}).get("display", [1920, 1080]))
                found = compare_watch(scope_dir, path / "bursts" / watch, display)
                print(f"  vs flicker watch {watch}: {len(found['both'])} in both, {len(found['scope_only'])} FlickerScope only, "
                      f"{len(found['watch_only'])} watch only")


if __name__ == "__main__":
    main()
