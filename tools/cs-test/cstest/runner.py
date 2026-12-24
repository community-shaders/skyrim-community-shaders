"""cs-test run: one game session from a resolved config, in a lab slot (lab.py). Nothing outside the slot changes."""

import copy
import datetime
import json
import math
import os
import shutil
import signal
import time
from pathlib import Path

from . import capturecutout, capturedrawn, captureengine, capturesections, capturetrace, collect, cursor as cursor_mod, holders as holders_mod, cpuload, flicker, flickerscope, holds, lab as lab_mod, locks, mo2, presentmon, shotpairs, presents as presents_mod, procs, profile as profile_mod, sched as sched_mod, shotref, streaming
from .config import diff, resolve
from .outcome import Final, Watcher, frames_after, read_status, summary_line
from .paths import CONFIG_DIR, DATA_DIR, DXVK_LOG_FILES, LOG_FILE, STATUS_FILE, TEST_FILE
from .schema import ConfigError, load_schema
from .stage import load_manifest

# SSE Display Tweaks reads this file after its own ini; game.uncapped writes it into the slot for one run.
DISPLAY_TWEAKS_FILE = "SSEDisplayTweaks_custom.ini"
DISPLAY_TWEAKS_UNCAPPED = "[Render]\nEnableVSync=false\nEnableTearing=true\nFramerateLimit=0\n"
SETTINGS_USER = Path("SKSE/Plugins/CommunityShaders/SettingsUser.json")
LAB_SHADER_STORE_MB = 16384
STEAM_EXE = "steam.exe"
CRASH_DUMP_EXE = "CommunityShadersCrashDump.exe"

POLL_S = 1.0
# Log lines that fail every run, whatever its config: BasicRHI refusing a resource created without a content lifetime
# (ResourceDesc::contentLifetime), and the holder table's checks (a hold past its scope, a record without its pin, a release
# queue that stopped moving, a row past its limit), and the render thread waiting for a frame job (ThreadSide::RefuseRenderWait).
# The game goes on after each, so the run can otherwise look healthy.
ALWAYS_NO_LOG = ["was created without a content lifetime", "[HOLDERS] held past world end", "[HOLDERS] record mismatch",
                 "[HOLDERS] stuck release", "[HOLDERS] over limit", "[ThreadSide] the render thread waited for",
                 # BasicRHI's Vulkan backend clipped a pass whose render area is larger than its attachments.
                 "render area at (",
                 # A graph texture of the screen's size that a resize leaves behind (GraphResources.cpp).
                 "but is not declared on it, so it would keep it"]
EXIT_WAIT_S = 15  # how long a game that reported its outcome gets to exit by itself

# CS_TEST_BACKGROUND=1: an exclusive run, the only kind that may take the focus, never focuses the game or moves the mouse
# either. Other runs never do: several games run at once, each kept running unfocused (bAlwaysActive=1 in the slot's Skyrim.ini).
BACKGROUND = os.environ.get("CS_TEST_BACKGROUND") == "1"


class RunError(Exception):
    pass


def resolve_with_diff(spec, sets, label=None, stage=None, schema=None, config_dir=CONFIG_DIR):
    """The resolved config and its differences from base."""
    schema = schema or load_schema()
    sets = list(sets)
    if stage:
        sets.insert(0, f"build.stage={stage}")
    contract, harness = resolve(spec, sets, schema=schema, config_dir=config_dir, label=label)
    differences = []
    if (Path(config_dir) / "base.toml").exists():
        base_contract, base_harness = resolve("base", (), schema=schema, config_dir=config_dir)
        differences = diff({**base_contract, "harness": base_harness}, {**contract, "harness": harness})
    return contract, harness, differences


def _step_text(step):
    text = f"{step['at']}+{step['frames']} {step['do']} {step['arg']}".strip()
    return text + (f" await {step['await']}" if step.get("await") else "")


def format_diff(differences):
    if not differences:
        return ["  (same as base)"]
    lines = []
    for path, a, b in differences:
        if path == "harness.autoload_off":
            lines.append(f"  {path}: {json.dumps(a)} -> {json.dumps(b)} (game.save names a save, so the autoload mod is turned off)" if b else f"  {path}: {json.dumps(a)} -> {json.dumps(b)}")
        elif path == "steps":
            lines.append(f"  steps: {len(a or [])} -> {len(b or [])}: " + "; ".join(_step_text(s) for s in (b or [])))
        else:
            lines.append(f"  {path}: {json.dumps(a)} -> {json.dumps(b)}")
    return lines


def run_id_for(stage, name, label, when=None):
    when = when or datetime.datetime.now()
    safe = name.replace("+", "-")
    return f"{when.strftime('%m%d-%H%M%S')}-{stage}-{safe}" + (f"-{label}" if label else "")


def _install_signals():
    def handler(signum, frame):
        raise KeyboardInterrupt(f"signal {signum}")

    if hasattr(signal, "SIGBREAK"):
        signal.signal(signal.SIGBREAK, handler)
    signal.signal(signal.SIGINT, handler)


def watch(slot, contract, harness, gate=None, background=True, log=print, clock=time.monotonic, sleep=time.sleep):
    """Watches the slot's status file and game until the run is over. Returns (Final, last status, the game PIDs seen)."""
    watcher = Watcher(contract, harness)
    watch.cpu = cpuload.CpuLoad()
    watch.census = None
    watch.presents = None
    watch.profile = profile_mod.Window(contract, harness["profile"], log) if harness.get("profile") else None
    status_path = slot.skse / STATUS_FILE
    start = clock()
    seen = set()
    try:
        if harness.get("cs_off"):
            return _watch_cs_off(slot, contract, harness, log, clock, sleep, start, gate, seen), None, sorted(seen)
        final, status = _watch_loop(slot, contract, harness, log, clock, sleep, watcher, status_path, start, gate, background, seen)
        return final, status, sorted(seen)
    finally:
        # Stopped before the game is killed. The samples stay for the result.
        if watch.sampler:
            watch.sampler.stop()


# fg.presentmon's sampler for the run being watched.
watch.sampler = None
# The machine's CPU load during the run being watched (cpuload.py).
watch.cpu = None
# run.census's recorder for the run being watched (sched.py). It ends with the game.
watch.census = None
# run.presents' PresentMon for the run being watched (presents.py). It ends with the game.
watch.presents = None
# [profile]'s window for the run being watched (profile.py).
watch.profile = None


def _start_presentmon(contract, harness, games, log):
    """fg.presentmon: samples the game's presents per second from its first poll on."""
    if not harness.get("presentmon") or watch.sampler or not games:
        return
    pid = games[0]
    sampler = presentmon.Sampler(pid, Path(contract["run_dir"]) / "presentmon.jsonl")
    try:
        sampler.start()
        watch.sampler = sampler
        log(f"  PresentMon: sampling process {pid}")
    except presentmon.PresentMonError as error:
        log(f"  PresentMon: {error}")
        harness["presentmon"] = False


def _start_census(contract, harness, games, log):
    """run.census: the thread census of the game from its first poll on."""
    if not harness.get("census") or watch.census or not games:
        return
    watch.census = sched_mod.Recorder(games[0], Path(contract["run_dir"]))
    log(f"  census: recording process {games[0]}")


def _start_presents(contract, harness, games, log):
    """run.presents: every present of the game from its first poll on."""
    if not harness.get("presents") or watch.presents or not games:
        return
    try:
        watch.presents = presents_mod.Recorder(games[0], Path(contract["run_dir"]))
        log(f"  presents: recording process {games[0]}")
    except OSError as error:
        log(f"  presents: {error}")
        harness["presents"] = False


# build.cs_off: how often the watch looks for a message box while the game loads.
DIALOG_CHECK_S = 5


def _watch_cs_off(slot, contract, harness, log, clock, sleep, start, gate, seen, marker=None):
    """build.cs_off: no status file. Passed once the game has run build.cs_off_s seconds after the lab helper's data-loaded."""
    marker = marker or lab_mod.helper_marker
    timeouts = contract.get("timeouts", {})
    launch = timeouts.get("launch", 60)
    load = launch + timeouts.get("load", 120)
    loaded_at = None
    game_seen = False
    raised = set()
    checked_at = 0.0
    while True:
        sleep(POLL_S)
        t = clock() - start
        games = procs.pids_of(slot.exe)
        seen.update(games)
        for pid in set(games) - raised:
            raised.add(pid)
            procs.raise_priority(pid)
        if watch.cpu:
            watch.cpu.sample(games[0] if games else None, loaded_at is not None)
        game_seen = game_seen or bool(games)
        if gate:
            gate.check(games, game_seen)
        phase = (marker(slot) or {}).get("phase")
        if loaded_at is None and phase == "data-loaded":
            loaded_at = t
            log(f"  {t:6.1f} s  data-loaded (lab helper)")
        if not game_seen:
            if t > launch:
                return Final("never-launched", f"no game process within {launch} s", "harness")
            continue
        if not games:
            where = "after data-loaded" if loaded_at is not None else f"before data-loaded (helper phase {phase})"
            return Final("crashed", f"the game ended {where}, CS off", "harness")
        if loaded_at is not None and t - loaded_at >= harness.get("cs_off_s", 60):
            return Final("passed", f"CS off: the game ran {harness.get('cs_off_s', 60)} s after data-loaded", "harness")
        # A plugin that cannot load (a wrong game version, a missing dependency) often stops the game with a message box.
        if loaded_at is None and t - checked_at >= DIALOG_CHECK_S:
            checked_at = t
            dialogs = procs.dialogs_of(games[0])
            if dialogs:
                title, text = dialogs[0]
                return Final("never-loaded", f"CS off: the game shows a message box before data-loaded: {title}: {text}", "harness")
        if loaded_at is None and t > load:
            return Final("never-loaded", f"no data-loaded within {load} s, CS off (helper phase {phase})", "harness")
        if t > harness.get("timeout_s", 600):
            return Final("timeout", f"run.timeout_s {harness.get('timeout_s')} s ran out, CS off", "harness")


def _watch_loop(slot, contract, harness, log, clock, sleep, watcher, status_path, start, gate, background, seen):
    status = None
    raised = set()
    focused = False
    last_phase = None
    while True:
        sleep(POLL_S)
        t = clock() - start
        games = procs.pids_of(slot.exe)
        seen.update(games)
        # Other processes that keep every CPU busy (a build) starve the game's updates to a few a second in every
        # mode. Above normal, the game keeps its rate beside them, as a foreground game does on a player's PC.
        for pid in set(games) - raised:
            raised.add(pid)
            if procs.raise_priority(pid):
                log(f"  game {pid}: above-normal priority")
            # run.affinity: a low-core simulation. The loader started on those CPUs and the game inherited them, so the game sized
            # its pools from them (the scheduler at Main's init, before any poll here could set them).
            if harness.get("affinity"):
                log(f"  game {pid}: on {procs.cpus_of(pid)} CPUs (run.affinity {harness['affinity']})")
        if gate:
            gate.check(games, watcher.game_seen)
        _start_presentmon(contract, harness, games, log)
        _start_census(contract, harness, games, log)
        _start_presents(contract, harness, games, log)
        fresh = read_status(status_path, contract["run_id"])
        if fresh is not None:
            status = fresh
        if games and not focused and not background and procs.focus(games[0]):
            focused = True
        watch.cpu.sample(games[0] if games else None, (status or {}).get("phase") == "world")
        if watch.profile:
            try:
                watch.profile.poll(status, games)
            except profile_mod.ProfileError as error:
                log(f"  profile: {error}")
                watch.profile.errors.append(str(error))
                watch.profile.started = True
        if status is not None and status.get("phase") != last_phase:
            last_phase = status.get("phase")
            log(f"  {t:6.1f} s  phase {last_phase}, frame {status.get('frame')}")
        if not games and watcher.game_seen:
            # It may have written its outcome as it ended: read once more.
            fresh = read_status(status_path, contract["run_id"])
            status = fresh or status
        final = watcher.observe(t, status, bool(games))
        if final:
            if final.by == "game" and games:
                procs.wait_gone(games, EXIT_WAIT_S)
                status = read_status(status_path, contract["run_id"]) or status
            return final, status


def check_expectations(contract, run_dir, status, final, refs=None, bursts=None, sched=None, cpus=0, scopes=None, drawn=None, held=None, cutout=None, cursor=None, sections=None, trace=None, streamed=None, pairs=None, engine=None):
    """The harness's own checks, after a passed run: the CPUs CS's scheduler sized itself for (cpus: the run's affinity, else
    the machine's), shots on disk, forbidden and required log lines, the milestone reached, the graph frames, the reference shots (refs,
    from shotref.check_run), the bursts (from flicker.check_run), the capture's drawn objects (drawn, from
    capturedrawn.check_run), the capture's alpha-tested objects (cutout, from capturecutout.check_run),
    the capture's manifest (sections, from capturesections.check_run), what its reader traces (trace, from capturetrace.check_run), what its engine/ files hold (engine, from captureengine.check_run), the shots that must match each other (pairs, from shotpairs.check_run), the cursor and the focus (cursor, from cursor.check_run) and the census's limits (sched, from sched.evaluate:
    inconclusive when only CPU-load limits broke while other processes saturated the CPUs)."""
    if final.outcome != "passed":
        return final
    sized = collect.scheduler_cpus(Path(run_dir) / LOG_FILE)
    if cpus and sized is not None and sized != cpus:
        return Final("failed", f"CS's scheduler sized itself for {sized} CPUs, the run had {cpus} (harness)", "harness")
    expect = contract["expect"]
    shots = collect.shots_in(run_dir)
    missing = [s for s in expect.get("shots", []) if s not in shots]
    if missing:
        return Final("failed", f"shots missing: {', '.join(missing)} (harness)", "harness")
    forbidden = list(dict.fromkeys([*ALWAYS_NO_LOG, *expect.get("no_log", [])]))
    found = set().union(*(collect.log_contains(Path(run_dir) / name, forbidden) for name in (LOG_FILE, *DXVK_LOG_FILES)))
    if found:
        return Final("failed", f"logged: {', '.join(sorted(found))} (harness)", "harness")
    needed = list(dict.fromkeys(expect.get("log", [])))
    # A mod's own log can be the only one to say that it drew.
    logs = [*(Path(run_dir) / name for name in (LOG_FILE, *DXVK_LOG_FILES)), *sorted((Path(run_dir) / "skse").rglob("*.log"))]
    seen = set().union(*(collect.log_contains(path, needed) for path in logs))
    if absent := [text for text in needed if text not in seen]:
        return Final("failed", f"not logged: {', '.join(absent)} (harness)", "harness")
    reach = expect.get("reach")
    if reach and reach not in ((status or {}).get("milestones") or {}):
        return Final("failed", f"never reached {reach} (harness)", "harness")
    live = collect.live_image(run_dir, expect)
    if live.get("failure"):
        return Final("failed", f"{live['failure']} (harness)", "harness")
    graph = collect.graph_frames(contract, collect.final_status(run_dir, status))
    if graph["failures"]:
        return Final("failed", "; ".join(graph["failures"]) + " (harness)", "harness")
    if refs and refs.get("failures"):
        return Final("failed", "; ".join(refs["failures"]) + " (harness)", "harness")
    if bursts and bursts.get("failures"):
        return Final("failed", "; ".join(bursts["failures"]) + " (harness)", "harness")
    if scopes and scopes.get("failures"):
        return Final("failed", "; ".join(scopes["failures"]) + " (harness)", "harness")
    if drawn and drawn.get("failures"):
        return Final("failed", "; ".join(drawn["failures"]) + " (harness)", "harness")
    if cutout and cutout.get("failures"):
        return Final("failed", "; ".join(cutout["failures"]) + " (harness)", "harness")
    if sections and sections.get("failures"):
        return Final("failed", "; ".join(sections["failures"]) + " (harness)", "harness")
    if trace and trace.get("failures"):
        return Final("failed", "; ".join(trace["failures"]) + " (harness)", "harness")
    if engine and engine.get("failures"):
        return Final("failed", "; ".join(engine["failures"]) + " (harness)", "harness")
    if cursor and cursor.get("failures"):
        return Final("failed", "; ".join(cursor["failures"]) + " (harness)", "harness")
    if held and held.get("failures"):
        return Final("failed", "; ".join(held["failures"]) + " (harness)", "harness")
    if pairs and pairs.get("failures"):
        return Final("failed", "; ".join(pairs["failures"]) + " (harness)", "harness")
    if streamed and streamed.get("failures"):
        return Final("failed", "; ".join(streamed["failures"]) + " (harness)", "harness")
    if sched and sched.get("failures"):
        outcome = "inconclusive" if sched.get("inconclusive") else "failed"
        return Final(outcome, "; ".join(sched["failures"]) + (" while other processes saturated the CPUs" if outcome == "inconclusive" else "")
                     + " (harness)", "harness")
    return final


def census_result(run_dir, harness, cpu, log=print):
    """run.census: the census report checked against expect.sched (sched.evaluate), or {"error": ...}."""
    full, error = sched_mod.report(Path(run_dir))
    if full is None:
        log(f"census: {error}")
        result = {"error": error}
        if harness["sched"]:
            result["failures"] = [f"census: {error}"]
        return result
    return sched_mod.evaluate(full, harness["sched"], cpu)


def deep_merge(into, layer):
    """Tables merge key by key, recursively; everything else is replaced."""
    for key, value in layer.items():
        if isinstance(value, dict) and isinstance(into.get(key), dict):
            deep_merge(into[key], value)
        else:
            into[key] = value
    return into


def write_saved_settings(slot, saved, log=print):
    """[saved_settings]: merged into the slot's copy of the saved settings for this run. That copy is the one MO2 would serve
    (overwrite's, else the staged build's). The next run's slot build puts it back."""
    target = slot.data / SETTINGS_USER
    settings = {}
    if target.exists():
        try:
            settings = json.loads(target.read_text(encoding="utf-8-sig"))
        except ValueError as error:
            raise RunError(f"{target} does not parse ({error}): fix the file it comes from; saved_settings will not overwrite it") from error
        if not isinstance(settings, dict):
            raise RunError(f"{target} is not a JSON object: fix the file it comes from; saved_settings will not overwrite it")
        target.unlink()
    target.parent.mkdir(parents=True, exist_ok=True)
    deep_merge(settings, copy.deepcopy(saved))
    target.write_text(json.dumps(settings, indent=4), encoding="utf-8")
    log(f"Saved settings: {', '.join(saved)} written into slot {slot.number}'s {SETTINGS_USER.name} for this run")


def copy_data_files(slot, name, log=print):
    """game.data_files: tools/cs-test/data/<name> copied into the slot's Data for this run. The next run's slot build deletes them."""
    source = DATA_DIR / name
    if not source.is_dir() or Path(name).is_absolute() or ".." in Path(name).parts:
        raise RunError(f"game.data_files: no folder {source}")
    count = 0
    for path in source.rglob("*"):
        if path.is_file():
            target = slot.data / path.relative_to(source)
            target.parent.mkdir(parents=True, exist_ok=True)
            target.unlink(missing_ok=True)
            shutil.copy2(path, target)
            count += 1
    log(f"Data files: {count} from {name} written into slot {slot.number}'s Data for this run")


def ini_text(value):
    """A prefs_ini value as the game's INI writes it: bools as 1 and 0."""
    if isinstance(value, bool):
        return "1" if value else "0"
    return str(value)


def set_ini_values(text, values):
    """Sets key=value lines in an INI's text, by section. Names match without case, as the game reads them. A missing key goes at the
    end of its section, a missing section at the end of the file. Every other line stays as it is."""
    lines = text.splitlines()
    for section, keys in values.items():
        header = f"[{section.lower()}]"
        start = next((i for i, line in enumerate(lines) if line.strip().lower() == header), None)
        if start is None:
            if lines and lines[-1].strip():
                lines.append("")
            lines.append(f"[{section}]")
            start = len(lines) - 1
        for key, value in keys.items():
            end = next((i for i in range(start + 1, len(lines)) if lines[i].strip().startswith("[")), len(lines))
            line = f"{key}={ini_text(value)}"
            found = next((i for i in range(start + 1, end) if "=" in lines[i] and lines[i].split("=", 1)[0].strip().lower() == key.lower()), None)
            if found is not None:
                lines[found] = line
                continue
            # After the section's last line that is not blank.
            at = end
            while at > start + 1 and not lines[at - 1].strip():
                at -= 1
            lines.insert(at, line)
    return "\n".join(lines) + "\n"


def mods_for_run(lab, harness, log=print):
    """The enabled mods with the run's mods_on, those without its mods_off, the plugin files of the mods it turns off, and
    the plugins of its mods_on and data_files in load order.

    A mods_on mod goes on top of the enabled ones. Its plugins, and those at the root of a data_files folder, go into the slot's plugins.txt after the profile's own, the
    master-flagged ones first and each after its masters; a master that nothing in the run loads is an error."""
    mods = lab.enabled_mods()
    on = []
    for mod in harness.get("mods_on", []):
        folder = lab.paths.mods / mod
        if mod in mods:
            log(f"warning: mods_on names '{mod}', which the mod list already enables")
        elif not folder.is_dir():
            raise lab_mod.LabError(f"mods_on names '{mod}', but {folder} does not exist")
        else:
            mods.append(mod)
            on.append(mod)
            log(f"Mod on for this run: {mod}")
    off = []
    for mod in harness["mods_off"]:
        if mod in mods:
            off.append(mod)
        else:
            log(f"warning: no enabled mod '{mod}' in the mod list")
    plugins_off = [p for mod in off for p in lab_mod.plugins_of(lab.paths.mods / mod)]
    added = [(p, lab.paths.mods / mod / p) for mod in on if mod not in off for p in lab_mod.plugins_of(lab.paths.mods / mod)]
    added += [(p, DATA_DIR / name / p) for name in harness.get("data_files", []) for p in lab_mod.plugins_of(DATA_DIR / name)]
    plugins_on = lab_mod.order_plugins(added, lab_mod.enabled_plugins(lab.paths, plugins_off)) if added else []
    if plugins_on:
        log(f"Plugins on for this run: {', '.join(plugins_on)}")
    return mods, [m for m in mods if m not in off], plugins_off, plugins_on


def prepare_slot(paths, lab, slot, stage, stage_mod, contract, harness, command, log=print):
    """The slot's game folder, its run-only files, its shader cache and its home. Returns the save it loads."""
    all_mods, mods, plugins_off, plugins_on = mods_for_run(lab, harness, log)
    base = lab.lock("base", command)
    base.acquire(900, log=log, poll_s=0.5)
    try:
        lab.refresh_mirrors(all_mods, log=log)
        stage_lock = lab.lock(f"stage-{stage}", command)
        stage_lock.acquire(900, log=log, poll_s=0.5)
        try:
            lab_mod.build_slot(lab, slot, mods, stage_mod, log=log, plugins_only=bool(harness.get("cs_off")))
        finally:
            stage_lock.release()
    finally:
        base.release()
    # game.uncapped: SSE Display Tweaks' override file in the slot, for this run only. It turns off its vsync and its frame-rate
    # limiter, so a timing run is not held at the display's rate or at the limiter's.
    if harness["uncapped"]:
        tweaks = slot.data / "SKSE" / "Plugins" / DISPLAY_TWEAKS_FILE
        tweaks.unlink(missing_ok=True)
        tweaks.write_text(DISPLAY_TWEAKS_UNCAPPED, encoding="utf-8")
        log("Uncapped: SSE Display Tweaks' vsync and limiter off for this run")
    for name in harness.get("data_files", []):
        copy_data_files(slot, name, log)
    # The shader store's size limit: a stage's cache holds every graph mode's shaders, more than the default 4 GB. A config's
    # [saved_settings] can still set its own.
    saved = {"Advanced": {"Shader Store Max MB": LAB_SHADER_STORE_MB}}
    deep_merge(saved, copy.deepcopy(harness["saved_settings"] or {}))
    write_saved_settings(slot, saved, log)
    cache = lab_mod.prepare_cache(lab, slot, stage, harness["shader_cache"] == "cold", log=log, run=contract["run_id"],
                                  keep=harness["shader_cache"] != "private")
    lab_mod.place_pack(lab, slot, stage, log)
    lab_mod.write_cache_record(contract["run_dir"], mode=harness["shader_cache"], start=cache)
    save = lab_mod.write_home(paths, slot, contract, harness["prefs_ini"], plugins_off, set_ini_values, log=log,
                               plugins_on=plugins_on, autoload_save=harness.get("autoload_save", ""), game_ini=harness.get("game_ini"))
    log(f"Slot {slot.number}: home ready, save {save}" + (f"; plugins off: {', '.join(plugins_off)}" if plugins_off else ""))
    return save


def take_timing_hold(paths, harness, owner, wait_s, log=print):
    """A timing run's hold on the lab, for the run's length. Returns the owner to release at the end, or None.

    A hold the owner already has is the caller's: the run uses it and leaves it. Another owner's hold is waited for, up to
    wait_s. Raises HoldError when it is still held then.
    """
    held = holds.current(paths)["hold"]
    if held and held.get("owner") == owner:
        log(f"Timing hold: {owner} already holds the lab")
        return None
    if not holds.wait(paths, owner, "timing run", max_s=wait_s, log=log):
        raise holds.HoldError(f"the lab is held by {holds.describe(holds.current(paths)['hold'] or {})} (--wait S waits for it)")
    minutes = math.ceil(harness["timeout_s"] / 60) + math.ceil(wait_s / 60) + 5
    hold = holds.take(paths, owner, minutes, f"timing run {harness.get('label') or ''}".strip(), pid=os.getpid())
    log(f"Timing hold: taken by {holds.describe(hold)}")
    return owner


def _log_holds(path, text):
    try:
        return text in path.read_text(encoding="utf-8", errors="replace")
    except OSError:
        return False


def run_first(lab, slot, contract, harness, command, log=print, sleep=time.sleep, clock=time.monotonic):
    """[first]: a game before the run's own, in the same slot and home. Returns the PIDs it had, all gone. However it ended, its files
    stay for the next game to find; a copy of its log is the run's first-CommunityShaders.log."""
    first = harness["first"]
    mine = copy.deepcopy(contract)
    mine["run_id"] += "-first"
    mine["env"].update(first["env"])
    mine["steps"] = first["steps"]
    mine["expect"] = {"reach": "", "shots": [], "no_log": [], "log": [], "live_frames": 0, "graph_frames": {}}
    test_file = slot.skse / TEST_FILE
    test_file.write_text(json.dumps(mine, indent=2), encoding="utf-8")
    gate = lab_mod.LaunchGate(lab, slot, command, log=log)
    seen = set()
    try:
        log(f"{mine['run_id']}: launching slot {slot.number}")
        lab_mod.launch(slot, log=log, affinity=harness.get("affinity", 0), env_extra=mine["env"])
        start = clock()
        while True:
            sleep(POLL_S)
            games = procs.pids_of(slot.exe)
            seen.update(games)
            gate.check(games, bool(seen))
            if seen and not games:
                how = "ended by itself"
                break
            if clock() - start > first["timeout_s"]:
                raise RunError(f"the first session was not over after {first['timeout_s']} s")
            text = first["kill_at_log"]
            if games and text and _log_holds(slot.skse / LOG_FILE, text):
                procs.stop(games, log=log)
                how = f"was killed: its log holds '{text}'"
                break
    finally:
        gate.release()
    if not procs.wait_gone(seen, 60):
        raise RunError("the first session's game is still shutting down after 60 s")
    log(f"  the first session {how}")
    if (slot.skse / LOG_FILE).exists():
        shutil.copy2(slot.skse / LOG_FILE, Path(contract["run_dir"]) / f"first-{LOG_FILE}")
    (slot.skse / STATUS_FILE).unlink(missing_ok=True)
    (slot.home / lab_mod.HELPER_MARKER).unlink(missing_ok=True)
    test_file.write_text(json.dumps(contract, indent=2), encoding="utf-8")
    return seen


def run(paths, spec, sets=(), label=None, stage=None, dry_run=False, wait_lock=0, slots=None, log=print, config_dir=CONFIG_DIR,
        hold_owner=None, use_hold=True):
    """One run. Returns its result dict (or the resolved config on a dry run).

    A timing run (harness "timing") takes the lab's timing hold under hold_owner (default: the stage name), unless use_hold is off.
    """
    schema = load_schema()
    try:
        contract, harness, differences = resolve_with_diff(spec, sets, label, stage, schema, config_dir)
    except ConfigError as error:
        log(f"config-error: {error}")
        return {"outcome": "config-error", "reason": str(error)}
    log(f"{contract['name']}: difference from base")
    for line in format_diff(differences):
        log(line)
    if dry_run:
        log(json.dumps({"resolved": contract, "harness": harness}, indent=2))
        return {"outcome": "dry-run", "resolved": contract, "harness": harness}
    stage = harness["stage"]
    if not stage:
        log("config-error: no build.stage: pass --stage <name> or set it in the config")
        return {"outcome": "config-error", "reason": "no build.stage"}
    try:
        stage_mod = mo2.mod_for(paths, stage)
    except mo2.Mo2Error as error:
        log(f"config-error: {error}")
        return {"outcome": "config-error", "reason": str(error)}

    lab = lab_mod.Lab(paths)
    exclusive = harness["exclusive"]
    command = f"run {spec} {label or ''}".strip()
    hold_taken = None
    if harness["timing"] and use_hold:
        try:
            hold_taken = take_timing_hold(paths, harness, hold_owner or os.environ.get("CS_TEST_HOLD_OWNER") or stage, wait_lock, log)
        except (holds.HoldError, locks.LockError) as error:
            log(f"not-run: {error}")
            return {"outcome": "not-run", "reason": str(error)}
    try:
        claim = lab_mod.take_slots(lab, lab_mod.slot_count(paths, slots), exclusive, wait_lock, command, log=log,
                                   kinds=[kind for kind, on in (("frame-gen", harness["frame_gen"]), ("guest", harness["guest"])) if on])
    except BaseException:
        if hold_taken:
            holds.release(paths, hold_taken)
        raise
    slot = claim.slot
    # However cs-test ends, the game it started ends with it.
    procs.kill_children_with_this_process()
    _install_signals()
    background = not exclusive or BACKGROUND
    final = None
    status = None
    started = None
    run_dir = None
    active = None
    gate = None
    launched = False
    killed = False
    cache_record = {}
    pids = []
    lab_info = {"slot": slot.number, "slots": claim.numbers, "exclusive": exclusive, "home": str(slot.home), "game": str(slot.game)}
    try:
        if not procs.find(STEAM_EXE):
            raise RunError("Steam is not running: start it first (steam.exe -silent)")
        lab_mod.kill_orphans(slot, log=log)
        run_id = run_id_for(stage, contract["name"], harness["label"])
        run_dir = paths.runs / run_id
        (run_dir / "shots").mkdir(parents=True, exist_ok=True)
        contract["run_id"], contract["run_dir"] = run_id, str(run_dir)
        # Configs name folders under the lab root as <root>, so they hold no machine path.
        contract["env"] = {k: v.replace("<root>", str(paths.root)) if isinstance(v, str) else v for k, v in contract["env"].items()}
        # Frame generation and HDR's composite stop while another process has the foreground (Upscaling::IsWindowUnusable). A
        # background run never takes the foreground, so this switch keeps them. Configs that test the unfocused window set it to 0.
        # A background run leaves the focus and the mouse to the person at the machine: the game's window opens behind the others and
        # stays there until it is clicked. cursor.check_run fails a run that did otherwise.
        if background:
            contract["env"].setdefault("CS_UPSCALE_UNFOCUSED", "1")
            contract["env"].setdefault("CS_WINDOW_BACKGROUND", "1")
        # Lab runs check GPU memory use: ORG's ledger checks every use (level 2) and the run's result counts its findings. It is off
        # by default, so timing runs do not pay for it, and only builds with CS_GPU_LEDGER have it. A config sets either; ORG_GPU_LEDGER_STRICT_CREATE=1 makes a resource
        # created over bytes still in flight end the run.
        if not harness["timing"]:
            contract["env"].setdefault("ORG_GPU_LEDGER", "2")
        manifest = load_manifest(paths, stage)
        (run_dir / "resolved.json").write_text(json.dumps({**contract, "harness": harness, "stage": manifest, "lab": lab_info}, indent=2), encoding="utf-8")
        active = lab_mod.write_active(paths, run_id, harness["label"], slot, claim.numbers)
        log(f"{run_id}: lab slot {slot.number}{' (exclusive: every slot)' if exclusive else ''}")
        if harness.get("cs_off"):
            log("CS off: the slot gets only the staged build's plugins (TerrainHelper.esp); the run ends build.cs_off_s after data-loaded")
        prepare_slot(paths, lab, slot, stage, stage_mod, contract, harness, command, log)

        lab_mod.record_owner(slot, run_id, command)
        if harness["first"]:
            launched = True
            run_first(lab, slot, contract, harness, command, log)
        gate = lab_mod.LaunchGate(lab, slot, command, log=log)
        started = time.time()
        launched = True
        log(f"{run_id}: launching slot {slot.number}")
        lab_mod.launch(slot, log=log, affinity=harness.get("affinity", 0), env_extra=contract.get("env"))
        procs.keep_display_awake(True)
        if not background:
            procs.nudge_mouse()
        final, status, pids = watch(slot, contract, harness, gate=gate, background=background, log=log)
        helper_error = lab_mod.helper_error(slot)
        if final.outcome in ("crashed", "never-launched") and helper_error:
            final = Final(final.outcome, f"the lab helper stopped the game: {helper_error}", "harness")
    except KeyboardInterrupt:
        final = Final("interrupted", "cs-test was interrupted", "harness")
        log("Interrupted: stopping the game")
    except (RunError, lab_mod.LabError, locks.LockError, mo2.Mo2Error, OSError) as error:
        final = Final("not-run", str(error), "harness")
        log(f"not-run: {error}")
    finally:
        procs.keep_display_awake(False)
        if gate:
            gate.release()
        games = procs.pids_of(slot.exe)
        if games:
            # A game still running here is one the harness ends: its stacks first, beside the run's other files.
            killed = True
            if run_dir is not None:
                procs.dump_before_kill(games, slot.data / "SKSE" / "Plugins" / CRASH_DUMP_EXE, run_dir, log=log)
            procs.stop(games, log=log)
        # A game that has exited can hold its files a moment longer while it is torn down. The next run in this slot
        # deletes them, so the slot is free only once every game it saw is gone.
        if pids and not procs.wait_gone(pids, 60):
            log(f"Slot {slot.number}: game {pids} still shutting down after 60 s")
        elif launched and not procs.pids_of(slot.exe):
            lab_mod.clear_owner(slot)
        if watch.census:
            watch.census.finish()
        if watch.presents:
            watch.presents.finish()
            watch.presents = None
        if launched:
            # What a run compiled is kept however it ended, also when the harness stopped it in the middle of compiling: the cache
            # files survive a stopped game (see lab.py). A stopped game reports its exit code while it is still torn down with its
            # files open, so wait until it is gone. If it isn't, or the copy fails, the slot's next run puts the cache back.
            private = harness["shader_cache"] == "private"
            ending = procs.pids_of(slot.exe)
            if not private and ending and not procs.wait_gone(ending, 60):
                cache_end = {"kept": False, "reason": f"game {ending} still shutting down: the slot's next run puts it back"}
                log(f"Shader cache: slot {slot.number}'s not put back yet: {cache_end['reason']}")
            else:
                try:
                    cache_end = lab_mod.merge_cache(lab, slot, clean=not private, log=log, why="build.shader_cache = private")
                except (lab_mod.LabError, locks.LockError, OSError) as error:
                    cache_end = {"kept": False, "reason": f"{error}: the slot's next run puts it back"}
                    log(f"Shader cache: slot {slot.number}'s not put back yet: {cache_end['reason']}")
            cache_record = lab_mod.write_cache_record(run_dir, end=cache_end)
        if active:
            active.unlink(missing_ok=True)
        claim.release()
        if hold_taken:
            holds.release(paths, hold_taken)
            log(f"Timing hold: released by {hold_taken}")

    if run_dir is None or started is None:
        return {"outcome": final.outcome, "reason": final.reason}

    collected = collect.collect(slot.skse, run_dir, started, game_dir=slot.game, log=log)
    profiled = None
    if watch.profile:
        watch.profile.finish()
        profiled = profile_mod.finish(run_dir, harness["profile"], watch.profile, run_dir / LOG_FILE, log=log)
        watch.profile = None
    if harness.get("mods_on") or harness.get("cs_off"):
        collected["mod_logs"] = collect.collect_mod_logs(slot.skse, run_dir, started, paths.skse_documents / "SKSE" / "skse64.log",
                                                            slot.data / "SKSE" / "Plugins", log=log)
        log(f"Mod logs kept in {run_dir / 'skse'}: {len(collected['mod_logs'])}")
    status_copy = slot.skse / STATUS_FILE
    if status_copy.exists() and collect.new_since(status_copy, started):
        shutil.copy2(status_copy, run_dir / "status.json")
    refs = shotref.check_run(paths, harness["shot_refs"], contract["name"], run_dir) if final.outcome == "passed" and not harness.get("cs_off") else {"checked": False}
    for shot in refs.get("unreferenced", []):
        log(f"shot {shot}: no reference for {contract['name']}/{shot} (cs_test.py ref accept {run_dir.name})")
    bursts = flicker.check_run(contract, harness, run_dir) if final.outcome == "passed" and not harness.get("cs_off") else {"bursts": {}, "failures": []}
    for name, found in bursts["bursts"].items():
        for text_line in flicker.lines(name, found):
            log(text_line)
    # Flicker watches: whatever the outcome, since an interactive run may end any way.
    watches = {name: flicker.watch_summary(run_dir / "bursts" / name) for name in flicker.watches_in(run_dir)}
    for name, found in watches.items():
        for text_line in flicker.watch_lines(name, found):
            log(text_line)
    # FlickerScope instances: whatever the outcome, as the watches.
    scopes = flickerscope.check_run(contract, harness, run_dir, Path(run_dir).parent) if not harness.get("cs_off") else {"scopes": {}, "failures": []}
    for name, found in scopes["scopes"].items():
        for text_line in flickerscope.lines(name, found):
            log(text_line)
    drawn = capturedrawn.check_run(harness, run_dir) if final.outcome == "passed" and not harness.get("cs_off") else {"checked": False, "failures": []}
    held = holders_mod.check_run(harness, run_dir) if final.outcome == "passed" and not harness.get("cs_off") else {"checked": False, "failures": []}
    streamed = streaming.check_run(harness, run_dir, LOG_FILE) if final.outcome == "passed" and not harness.get("cs_off") else {"checked": False, "failures": []}
    pairs = shotpairs.check_run(harness, run_dir) if final.outcome == "passed" else {"checked": False, "pairs": {}, "failures": []}
    cutout = capturecutout.check_run(harness, run_dir) if final.outcome == "passed" and not harness.get("cs_off") else {"checked": False, "failures": []}
    sections = capturesections.check_run(harness, run_dir) if final.outcome == "passed" and not harness.get("cs_off") else {"checked": False, "failures": []}
    trace = capturetrace.check_run(harness, run_dir) if final.outcome == "passed" and not harness.get("cs_off") else {"checked": False, "failures": []}
    engine = captureengine.check_run(harness, run_dir) if final.outcome == "passed" and not harness.get("cs_off") else {"checked": False, "failures": []}
    # Whatever the outcome: a run that crashed can have taken the focus too.
    cursor = cursor_mod.check_run(contract, harness, run_dir, background)
    for failure in cursor["failures"]:
        log(failure)
    if not cursor["checked"]:
        log(f"cursor: {cursor['reason']}")
    cpu = watch.cpu.result() if watch.cpu else None
    sched = census_result(run_dir, harness, cpu, log) if watch.census else None
    watch.census = None
    if not harness.get("cs_off"):
        final = check_expectations(contract, run_dir, status, final, refs, bursts, sched, harness.get("affinity") or os.cpu_count() or 0, scopes, drawn, held, cutout, cursor, sections, trace, streamed, pairs, engine)
    scan = collect.scan_log(run_dir / LOG_FILE)
    fault = ((status or {}).get("fault") or {}).get("address") or scan["fault_address"]
    shots = collect.shots_in(run_dir)
    presents = None
    if watch.sampler:
        fgtest = collect.fgtest_seconds(run_dir / LOG_FILE, started)
        presents = {**presentmon.summarize(watch.sampler.samples, fgtest), **collect.fgtest_rates(run_dir / LOG_FILE)}
        log(f"PresentMon: {presents}")
        watch.sampler = None
    line = summary_line(contract["name"], harness["label"], final, status, shots, fault)
    detected = collect.detectors(collect.final_status(run_dir, status))
    if collect.detectors_text(detected):
        line += f" ({collect.detectors_text(detected)})"
    if flicker.text(bursts):
        line += f" ({flicker.text(bursts)})"
    if flicker.watch_text(watches):
        line += f" ({flicker.watch_text(watches)})"
    if flickerscope.text(scopes):
        line += f" ({flickerscope.text(scopes)})"
    if capturedrawn.text(drawn):
        line += f" ({capturedrawn.text(drawn)})"
    if capturecutout.text(cutout):
        line += f" ({capturecutout.text(cutout)})"
    if shotpairs.text(pairs):
        line += f" ({shotpairs.text(pairs)})"
    if holders_mod.text(held):
        line += f" ({holders_mod.text(held)})"
    if streaming.text(streamed):
        line += f" ({streaming.text(streamed)})"
    asked = str(contract["env"].get("ORG_GPU_LEDGER", "0")) != "0"
    # A run that ends before the game has a device (list-switches) logs nothing about the ledger, whatever the build.
    had_device = {"main-menu", "world-ready"} & set((status or {}).get("milestones") or {})
    ledger = collect.gpu_ledger(run_dir / LOG_FILE, expected=bool(asked and had_device and final.outcome == "passed"))
    if collect.gpu_ledger_text(ledger):
        line += f" ({collect.gpu_ledger_text(ledger)})"
    if cpuload.text(cpu):
        line += f"; {cpuload.text(cpu)}"
    if sched_mod.text(sched):
        line += f"; {sched_mod.text(sched)}"
    result = {
        "run_id": contract["run_id"],
        "name": contract["name"],
        "label": harness["label"],
        "outcome": final.outcome,
        "reason": final.reason,
        "outcome_by": final.by,
        "seconds": int(time.time() - started),
        "milestones": (status or {}).get("milestones", {}),
        "frames_after_world_ready": frames_after(status),
        "last_status": status,
        "stage": load_manifest(paths, stage),
        "resolved": contract,
        "harness": harness,
        "lab": {**lab_info, "game_pids": pids, "killed": killed, "helper": lab_mod.helper_marker(slot)},
        "shader_cache": cache_record,
        "shots": shots,
        "live_image": collect.live_image(run_dir, contract["expect"]),
        "graph_frames": collect.graph_frames(contract, collect.final_status(run_dir, status)),
        "shot_refs": refs,
        "flicker": bursts,
        "flicker_watch": watches,
        "flicker_scope": scopes,
        "capture_drawn": drawn,
        "capture_cutout": cutout,
        "shot_pairs": pairs,
        "capture_sections": sections,
        "capture_trace": trace,
        "capture_engine": engine,
        "cursor": cursor,
        "holders": held,
        "streaming": streamed,
        "detectors": detected,
        "gpu_ledger": ledger,
        "first_error": scan["first_error"] or (status or {}).get("last_error", ""),
        "fault": (status or {}).get("fault") or ({"address": fault} if fault else {}),
        "errors": scan["errors"],
        "warnings": scan["warnings"],
        "error_kinds": scan["error_kinds"],
        "warning_kinds": scan["warning_kinds"],
        "collected": collected,
        "presents": presents,
        "cpu_load": cpu,
        "sched": sched,
        "profile": profiled,
        "summary": line,
    }
    (run_dir / "result.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
    log(line)
    return result
