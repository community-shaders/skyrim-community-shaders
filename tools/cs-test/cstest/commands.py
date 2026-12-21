"""sweep, rate, compare, ref, status, restore, schema and check-schema."""

import json
import subprocess
import sys
import time
from collections import Counter
from pathlib import Path

from . import collect, holds, lab as lab_mod, locks, mo2, procs, rate as rate_mod, shotref
from .config import diff
from . import schema as schema_mod
from .paths import LOG_FILE, REPO_DIR, SCHEMA_PATH, SWITCHES_FILE
from .runner import resolve_with_diff, run
from .schema import ConfigError, load_schema

TOOLS = REPO_DIR / "tools" / "cs-test"


# sweep

def sweep_plan(schema, base, vary, mode):
    """The runs a sweep makes: [(label suffix, the --set list)]. The first is the base run."""
    base_sets = [b.strip() for item in base for b in item.split(",") if b.strip()]
    keys = []
    for item in vary:
        for pattern in (p.strip() for p in item.split(",") if p.strip()):
            for key in schema.expand(pattern):
                if key not in keys:
                    keys.append(key)
    if not keys:
        raise ConfigError("--vary names no keys")
    for key in keys:
        if schema.get(key).get("type") != "bool":
            raise ConfigError(f"--vary {key}: only true/false keys can be swept")
    value = "true" if mode == "on-one" else "false"
    plan = [("base", base_sets)]
    for key in keys:
        plan.append((key.split(".", 1)[1].replace("_", "-"), base_sets + [f"{key}={value}"]))
    return plan


def sweep(paths, spec, base, vary, mode="on-one", sets=(), label=None, stage=None, dry_run=False, wait_lock=0, slots=None, log=print,
          hold_owner=None, use_hold=True):
    schema = load_schema()
    plan = sweep_plan(schema, base, vary, mode)
    log(f"Sweep of {spec}: {len(plan)} runs ({mode})")
    rows = []
    for suffix, sweep_sets in plan:
        run_label = f"{label}-{suffix}" if label else suffix
        # Each run takes a lab slot of its own, and waits for one.
        result = run(paths, spec, list(sets) + sweep_sets, label=run_label, stage=stage, dry_run=dry_run, wait_lock=wait_lock, slots=slots, log=log,
                     hold_owner=hold_owner, use_hold=use_hold)
        rows.append((suffix, result))
        if result.get("outcome") == "not-run":
            log("Stopping the sweep: a run could not start")
            break
    log("")
    width = max(len(s) for s, _ in rows)
    log(f"{'run'.ljust(width)}  outcome          detail")
    for suffix, result in rows:
        detail = result.get("reason", "")
        if result.get("frames_after_world_ready") is not None:
            detail = f"{result['frames_after_world_ready']} frames after world-ready; {detail}"
        log(f"{suffix.ljust(width)}  {result.get('outcome', '?'):<15}  {detail}  {result.get('run_id', '')}")
    return rows


# rate

# Outcomes after which another run would only repeat the failure: the config does not resolve, or the lab, the hold or Steam
# refused the run (runner.run's not-run), or the person stopped cs-test.
RATE_STOP = ("config-error", "not-run", "interrupted")
RATE_MAX_VOIDS_IN_A_ROW = 3


def rate(paths, spec, condition, control="", n=10, outcome="hang", first=rate_mod.CONDITION, stop_at_p=None, sets=(), label=None,
         stage=None, dry_run=False, wait_lock=0, slots=None, log=print, hold_owner=None, use_hold=True, run_fn=run,
         busy_s=rate_mod.BUSY_S):
    """2n runs of one config, alternating a condition and a control, each scored for one outcome; prints Fisher's exact p as
    it goes and writes rate-<label>.json beside the run folders. A busy run (rate.BUSY) is left out and its side runs again,
    at most n extra times. Returns the summary dict."""
    schema = load_schema()
    try:
        kind = rate_mod.parse_outcome(outcome)
        written = {}
        side_sets = {}
        for side, text in ((rate_mod.CONDITION, condition), (rate_mod.CONTROL, control)):
            written[side], side_sets[side] = rate_mod.parse_side(text, schema)
    except ValueError as error:
        raise ConfigError(str(error)) from error
    if n < 1:
        raise ConfigError("-n must be at least 1")
    plan = rate_mod.schedule(n, first)
    base = label or "rate"
    for side in (rate_mod.CONDITION, rate_mod.CONTROL):
        log(f"{side}: {', '.join(written[side]) or '(no assignments)'}" + (f"  -> --set {' '.join(side_sets[side])}" if side_sets[side] else ""))

    if dry_run:
        resolved = {}
        for side in (rate_mod.CONDITION, rate_mod.CONTROL):
            contract, harness, _ = resolve_with_diff(spec, list(sets) + side_sets[side], f"{base}-{side}", stage, schema)
            resolved[side] = {**contract, "harness": harness}
        log("Condition against control:")
        for path, x, y in diff(resolved[rate_mod.CONTROL], resolved[rate_mod.CONDITION]):
            if path not in ("harness.label",):
                log(f"  {path}: {json.dumps(x)} -> {json.dumps(y)}")
        log(f"Rate of {spec}, outcome {outcome}: {len(plan)} runs")
        for i, side in enumerate(plan):
            log(f"  {i + 1:3}  {side:<9}  {' '.join(side_sets[side]) or '-'}")
        return {"dry_run": True, "plan": [{"index": i + 1, "side": side, "sets": side_sets[side]} for i, side in enumerate(plan)]}

    stamp = time.strftime("%Y%m%d-%H%M%S")
    summary_path = paths.runs / f"rate-{label or stamp}.json"
    counts = {rate_mod.CONDITION: [0, 0], rate_mod.CONTROL: [0, 0]}
    runs = []
    p = 1.0
    stopped = ""
    voids_in_a_row = 0
    busy_left = n
    log(f"Rate of {spec}, outcome {outcome}: up to {len(plan)} runs, {plan[0]} first")
    i = -1
    while i + 1 < len(plan):
        i += 1
        side = plan[i]
        run_label = f"{base}-{len(runs) + 1:02d}-{'cond' if side == rate_mod.CONDITION else 'ctrl'}"
        result = run_fn(paths, spec, list(sets) + side_sets[side], label=run_label, stage=stage, dry_run=False, wait_lock=wait_lock,
                        slots=slots, log=log, hold_owner=hold_owner, use_hold=use_hold)
        run_dir = paths.runs / result["run_id"] if result.get("run_id") else None
        scored, why = rate_mod.score(kind, result, run_dir, busy_s)
        if scored == rate_mod.BUSY:
            if busy_left > 0:
                busy_left -= 1
                plan.insert(i + 1, side)
        elif scored != rate_mod.VOID:
            counts[side][1] += 1
            counts[side][0] += scored == rate_mod.EVENT
            voids_in_a_row = 0
        else:
            voids_in_a_row += 1
        p = rate_mod.side_p({s: tuple(c) for s, c in counts.items()})
        runs.append({"index": len(runs) + 1, "side": side, "sets": side_sets[side], "run_dir": str(run_dir) if run_dir else None,
                     "outcome": result.get("outcome"), "reason": result.get("reason", ""), "scored": scored, "why": why})
        (k1, n1), (k2, n2) = counts[rate_mod.CONDITION], counts[rate_mod.CONTROL]
        log(f"[rate] {i + 1}/{len(plan)} {side:<9} {scored:<8} ({why})  condition {k1}/{n1}  control {k2}/{n2}  p {p:.4g}")
        if result.get("outcome") in RATE_STOP:
            stopped = f"run {i + 1} was {result.get('outcome')}: {result.get('reason', '')}"
            break
        if voids_in_a_row >= RATE_MAX_VOIDS_IN_A_ROW:
            stopped = f"{voids_in_a_row} void runs in a row"
            break
        if stop_at_p is not None and min(n1, n2) >= 2 and p < stop_at_p:
            stopped = f"p {p:.4g} < {stop_at_p}"
            break

    (k1, n1), (k2, n2) = counts[rate_mod.CONDITION], counts[rate_mod.CONTROL]
    target = rate_mod.runs_to_reach(k1, n1, k2, n2)
    log("")
    if stopped:
        log(f"Stopped early: {stopped}")
    log(f"condition {', '.join(written[rate_mod.CONDITION]) or '(none)'}: {rate_mod.rate_text(k1, n1)}")
    log(f"control   {', '.join(written[rate_mod.CONTROL]) or '(none)'}: {rate_mod.rate_text(k2, n2)}")
    voids = sum(1 for r in runs if r["scored"] == rate_mod.VOID)
    busy = {s: sum(1 for r in runs if r["scored"] == rate_mod.BUSY and r["side"] == s) for s in (rate_mod.CONDITION, rate_mod.CONTROL)}
    if any(busy.values()):
        log(f"busy (left out, CPUs saturated >= {busy_s} s): condition {busy[rate_mod.CONDITION]}, control {busy[rate_mod.CONTROL]}")
    if voids:
        log(f"void (left out): {voids} ({', '.join(sorted({r['outcome'] or '?' for r in runs if r['scored'] == rate_mod.VOID}))})")
    log(f"Fisher exact p (two-sided): {p:.4g}")
    if target is None:
        estimate = "not reachable at the observed rates"
    elif target <= max(n1, n2):
        estimate = "already below 0.01"
    else:
        estimate = f"about {target} runs per side ({target - n1} more condition, {target - n2} more control) at the observed rates"
    log(f"p < 0.01: {estimate}")
    summary = {
        "config": spec, "outcome": outcome, "first": first, "n": n, "stage": stage, "sets": list(sets),
        "condition": {"assignments": written[rate_mod.CONDITION], "sets": side_sets[rate_mod.CONDITION], "events": k1, "runs": n1},
        "control": {"assignments": written[rate_mod.CONTROL], "sets": side_sets[rate_mod.CONTROL], "events": k2, "runs": n2},
        "void": voids, "busy": busy, "busy_s": busy_s, "p": p, "runs_per_side_for_p_0_01": target, "stopped": stopped, "runs": runs,
    }
    paths.runs.mkdir(parents=True, exist_ok=True)
    summary_path.write_text(json.dumps(summary, indent=2), encoding="utf-8")
    log(f"Summary: {summary_path}")
    summary["path"] = str(summary_path)
    return summary


# compare

def find_run(paths, name):
    path = Path(name)
    if path.is_dir():
        return path
    candidate = paths.runs / name
    if candidate.is_dir():
        return candidate
    matches = sorted(p for p in paths.runs.glob(f"*{name}*") if p.is_dir())
    if len(matches) == 1:
        return matches[0]
    if not matches:
        raise SystemExit(f"no run '{name}' in {paths.runs}")
    raise SystemExit(f"'{name}' matches {len(matches)} runs: {', '.join(m.name for m in matches[:6])}")


def run_facts(folder):
    result_path = folder / "result.json"
    if result_path.exists():
        return json.loads(result_path.read_text(encoding="utf-8"))
    # An old cs-ab run: read its log.
    scan = collect.scan_log(folder / LOG_FILE)
    old = {}
    if (folder / "run.json").exists():
        old = json.loads((folder / "run.json").read_text(encoding="utf-8-sig"))
    return {"outcome": old.get("stop", "?"), "milestones": {}, "error_kinds": scan["error_kinds"], "warning_kinds": scan["warning_kinds"],
            "errors": scan["errors"], "warnings": scan["warnings"], "resolved": {}, "first_error": scan["first_error"]}


def compare(paths, a, b, log=print, shots=True, memory=True):
    run_a, run_b = find_run(paths, a), find_run(paths, b)
    fa, fb = run_facts(run_a), run_facts(run_b)
    log(f"A {run_a.name}: {fa.get('outcome')} {fa.get('reason', '')}")
    log(f"B {run_b.name}: {fb.get('outcome')} {fb.get('reason', '')}")
    if fa.get("stage") or fb.get("stage"):
        sa, sb = fa.get("stage") or {}, fb.get("stage") or {}
        log(f"  build: A {((sa.get('git') or {}).get('cs') or {}).get('sha', '?')[:10]} dll {(sa.get('dll') or {}).get('sha256', '?')[:12]}"
            f"  B {((sb.get('git') or {}).get('cs') or {}).get('sha', '?')[:10]} dll {(sb.get('dll') or {}).get('sha256', '?')[:12]}")

    differences = diff(fa.get("resolved") or {}, fb.get("resolved") or {})
    if differences:
        log("Config differences:")
        for path, x, y in differences:
            if path != "steps":
                log(f"  {path}: {json.dumps(x)} -> {json.dumps(y)}")

    ma, mb = fa.get("milestones") or {}, fb.get("milestones") or {}
    if ma or mb:
        log("Milestones (seconds, frame):")
        for name in dict.fromkeys(list(ma) + list(mb)):
            x, y = ma.get(name), mb.get(name)
            fmt = lambda m: f"{m.get('t', 0):7.1f} s {m.get('frame', 0):6}" if m else "      -        "
            delta = f"  {y['t'] - x['t']:+.1f} s" if x and y else ""
            log(f"  {name:<15} A {fmt(x)}   B {fmt(y)}{delta}")

    log(f"Errors: A {fa.get('errors', 0)}, B {fb.get('errors', 0)}; warnings: A {fa.get('warnings', 0)}, B {fb.get('warnings', 0)}")
    for title, key in (("Error kinds", "error_kinds"), ("Warning kinds", "warning_kinds")):
        ka, kb = Counter(fa.get(key) or {}), Counter(fb.get(key) or {})
        only_a = [k for k in ka if k not in kb]
        only_b = [k for k in kb if k not in ka]
        if only_a or only_b:
            log(f"{title} only in one run:")
            for k in only_a[:20]:
                log(f"  A only ({ka[k]}): {k}")
            for k in only_b[:20]:
                log(f"  B only ({kb[k]}): {k}")

    if shots:
        sa = {p.stem: p for p in (run_a / "shots").glob("*.png")} if (run_a / "shots").exists() else {}
        sb = {p.stem: p for p in (run_b / "shots").glob("*.png")} if (run_b / "shots").exists() else {}
        common = sorted(set(sa) & set(sb))
        if common:
            log("Shots:")
            for name in common:
                out = run_b / "shots" / f"{name}.diff-vs-{run_a.name}.png"
                result = subprocess.run([sys.executable, str(TOOLS / "shotdiff.py"), str(sa[name]), str(sb[name]), str(out)], capture_output=True, text=True)
                log((result.stdout or result.stderr).rstrip())
        for name in sorted(set(sa) ^ set(sb)):
            log(f"  shot {name} only in {'A' if name in sa else 'B'}")
    if memory and (run_a / "CS-AB-memory.csv").exists() and (run_b / "CS-AB-memory.csv").exists():
        log("Memory (compare.py):")
        result = subprocess.run([sys.executable, str(TOOLS / "compare.py"), str(run_a), str(run_b)], capture_output=True, text=True)
        log((result.stdout or result.stderr).rstrip())


# ref

def _ref_against(paths, against, shot_name):
    """The reference PNG that --against names: a PNG, a refs.json key, or a run's shot of the same name."""
    if Path(against).is_file():
        return Path(against)
    entry = shotref.load_manifest(paths).get(against)
    if entry:
        return shotref.reference_path(paths, entry)
    return find_run(paths, against) / "shots" / f"{shot_name}.png"


def _ref_report(label, found, log):
    log(label)
    for line in shotref.text(found):
        log(f"  {line}")
    return not found["failures"]


def ref(paths, args, log=print):
    """cs_test.py ref accept|check|list. Returns the exit code."""
    if args.ref_command == "list":
        for key, entry in shotref.load_manifest(paths).items():
            stored = "" if shotref.reference_path(paths, entry).exists() else "  (not in the store)"
            log(f"{key}: {entry['sha256'][:12]} {entry.get('size', '')} from {entry.get('run', '?')} ({entry.get('accepted', '?')}){stored}")
        return 0
    if args.ref_command == "accept":
        run_dir = find_run(paths, args.run)
        wanted = args.shot or (json.loads((run_dir / "resolved.json").read_text(encoding="utf-8")).get("harness") or {}).get("shot_refs") or None
        try:
            shotref.accept(paths, run_dir, wanted, log=log)
        except ValueError as error:
            log(f"error: {error}")
            return 2
        return 0
    target = Path(args.shot)
    if target.is_file():
        if not args.against:
            log("error: a PNG needs --against")
            return 2
        reference = _ref_against(paths, args.against, target.stem)
        return 0 if _ref_report(f"{target} against {reference}", shotref.compare(shotref.signature(reference), shotref.signature(target)), log) else 1
    run_dir = find_run(paths, args.shot)
    name = shotref.run_name(run_dir)
    manifest = shotref.load_manifest(paths)
    ok, checked = True, 0
    for shot in collect.shots_in(run_dir):
        path = run_dir / "shots" / f"{shot}.png"
        if not path.exists():
            continue
        if args.against:
            reference = _ref_against(paths, args.against, shot)
            if not reference.exists():
                continue
            found = shotref.compare(shotref.signature(reference), shotref.signature(path))
        elif shotref.ref_key(paths, name, shot) in manifest:
            reference = shotref.ref_key(paths, name, shot)
            found = shotref.check_shot(paths, manifest[reference], path)
        else:
            log(f"{shot}: no reference for {name}/{shot}")
            continue
        checked += 1
        ok = _ref_report(f"{shot} against {reference}", found, log) and ok
    if not checked:
        log(f"{run_dir.name}: nothing to compare")
    return 0 if ok and checked else 1


# status and restore

def status(paths, log=print):
    lab = lab_mod.Lab(paths)
    count = lab_mod.slot_count(paths)
    log(f"Lab: {lab.root}, {count} slots (game {paths.game})")
    for name in ["exclusive", *lab_mod.ONE_AT_A_TIME, "launch", "base", "cache"] + [f"slot-{n}" for n in range(max(count, lab_mod.existing_slots(lab)))]:
        lock = lab.lock(name)
        owner = lock.owner()
        if owner:
            live = locks.Lock.is_live(owner)
            log(f"  {name}: PID {owner.get('pid')} {owner.get('command', '')} since {owner.get('started')} ({'running' if live else 'stale'})")
        else:
            log(f"  {name}: free")
    for active in lab_mod.active_runs(paths):
        games = procs.pids_of(lab.slot(active["slot"]).exe)
        log(f"Run {active['run_id']} in slot {active['slot']} (PID {active['pid']}); game {', '.join(map(str, games)) or 'not running'}; log {active['log']}")
    for state in sorted(lab.caches.glob("*.json")):
        log(f"Shader cache of stage {state.stem}: generation {lab_mod.cache_generation(lab, state.stem)} at {lab.caches / state.stem}")
    if paths.modlist.exists():
        state = mo2.get_state(paths)
        if state["originalMod"]:
            log(f"The old MO2 harness left {mo2.enabled_cs_mod(paths.modlist)} enabled in the mod list; restore puts {state['originalMod']} back")


def restore(paths, log=print):
    """Lab runs change nothing outside the lab. This undoes what the old MO2 harness left: its variant swap in the mod list."""
    if (paths.root / "journal.json").exists():
        log(f"{paths.root / 'journal.json'} is the old MO2 harness's record of a killed run: undo it with that harness, or by hand, then delete it")
        return False
    if procs.find("ModOrganizer.exe"):
        log("MO2 is running: close it first (it rewrites the mod list as it exits)")
        return False
    restored = mo2.restore_original(paths)
    log(f"Restored {restored} in the mod list" if restored else "Nothing to restore")
    return True


# hold and roster

def hold(paths, args, log=print):
    """cs_test.py hold take|release|status|wait. Returns the exit code."""
    if args.hold_command == "take":
        if args.minutes > holds.MAX_MINUTES:
            log(f"A hold lasts at most {holds.MAX_MINUTES} minutes: taking {holds.MAX_MINUTES}")
        taken = holds.take(paths, args.owner, args.minutes, args.reason, pid=args.pid)
        log(f"Hold taken: {holds.describe(taken)}")
        return 0
    if args.hold_command == "release":
        if holds.release(paths, args.owner):
            log(f"Hold released by {args.owner}")
            return 0
        log(f"{args.owner} holds nothing")
        return 1
    if args.hold_command == "status":
        for line in holds.status_lines(paths):
            log(line)
        return 0
    holds.wait(paths, args.owner, args.why, log=log)
    return 0


def roster(paths, args, log=print):
    """cs_test.py roster [set <name> active|finished "<note>"]. Returns the exit code."""
    if args.roster_command == "set":
        holds.roster_set(paths, args.name, args.state, args.note)
    rows = holds.roster(paths)
    if not rows:
        log(f"No leads in {holds.roster_path(paths)}")
    width = max((len(r[0]) for r in rows), default=0)
    for name, state, note in rows:
        log(f"{name.ljust(width)}  {state.ljust(8)}  {note}".rstrip())
    return 0


# schema and check-schema

def newest_dump(paths):
    """The newest run folder's switch dump (a run collects it from its slot)."""
    dumps = sorted(paths.runs.glob(f"*/{SWITCHES_FILE}"), key=lambda p: p.stat().st_mtime) if paths.runs.exists() else []
    return dumps[-1] if dumps else None


def _read_dump(paths, dump, log):
    path = Path(dump) if dump else newest_dump(paths)
    if path is None or not path.exists():
        log(f"No {path or SWITCHES_FILE + ' in any run folder'}: make one with 'cs_test.py run list-switches --stage <name>' (DCLF on, for its features' switches)")
        return None
    log(f"Switch dump: {path}")
    return json.loads(path.read_text(encoding="utf-8"))


def schema_differences(old, new):
    """Lines naming what differs between two dumps: switches added or removed, fields changed, features."""
    old, new = schema_mod.normalize(old), schema_mod.normalize(new)
    lines = []
    mine = {row["name"]: row for row in old["switches"]}
    theirs = {row["name"]: row for row in new["switches"]}
    for name in sorted(set(theirs) - set(mine)):
        lines.append(f"added: {name} ({theirs[name]['family']}, {theirs[name]['kind']}){' key ' + theirs[name]['key'] if theirs[name]['key'] else ''}")
    for name in sorted(set(mine) - set(theirs)):
        lines.append(f"removed: {name}{' (key ' + mine[name]['key'] + ')' if mine[name]['key'] else ''}")
    for name in sorted(set(mine) & set(theirs)):
        for field in schema_mod.ROW_FIELDS[1:]:
            if mine[name][field] != theirs[name][field]:
                lines.append(f"{field} differs for {name}: {mine[name][field]!r} -> {theirs[name][field]!r}")
    for feature in sorted(set(new["features"]) - set(old["features"])):
        lines.append(f"feature added: {feature}")
    for feature in sorted(set(old["features"]) - set(new["features"])):
        lines.append(f"feature removed: {feature}")
    if old["prefixes"] != new["prefixes"]:
        lines.append(f"prefixes differ: {old['prefixes']} -> {new['prefixes']}")
    return lines


def write_schema(paths, dump=None, out=None, log=print):
    """Copies the game's switch dump to switches.json. Returns False when the dump cannot be the schema."""
    data = _read_dump(paths, dump, log)
    if data is None:
        return False
    problems = schema_mod.check_dump(data)
    for line in problems:
        log(f"dump: {line}")
    if problems:
        return False
    target = Path(out) if out else SCHEMA_PATH
    if target.exists():
        for line in schema_differences(json.loads(target.read_text(encoding="utf-8")), data):
            log(line)
    target.write_text(schema_mod.render(data), encoding="utf-8", newline="\n")
    typed = sum(1 for row in data["switches"] if row.get("key"))
    log(f"{len(data['switches'])} switches ({typed} typed keys) and {len(data['features'])} features -> {target}")
    return True


def check_schema(paths, dump=None, log=print):
    """Compares switches.json with the game's switch dump. Returns the number of differences, or -1 without a dump."""
    data = _read_dump(paths, dump, log)
    if data is None:
        return -1
    lines = [f"dump: {line}" for line in schema_mod.check_dump(data)]
    lines += schema_differences(json.loads(SCHEMA_PATH.read_text(encoding="utf-8")), data)
    for line in lines:
        log(line)
    log(f"{len(lines)} differences ({len(data.get('switches', []))} switches in the dump); 'cs_test.py schema' copies the dump")
    return len(lines)
