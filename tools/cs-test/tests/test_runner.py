"""run() end to end against a fake game in a temp lab: no MO2, no game, temp folders only."""

import json
import struct
import zlib

import pytest
from conftest import FIXTURES

from cstest import collect, lab as lab_mod, procs, runner, sched
from cstest.paths import STATUS_FILE, TEST_FILE


def tiny_png(value):
    """A 2x1 grey PNG whose pixels are value."""
    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body))
    header = struct.pack(">IIBBBBB", 2, 1, 8, 0, 0, 0, 0)
    return bytes([0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A]) + chunk(b"IHDR", header) + chunk(b"IDAT", zlib.compress(bytes([0, value, value]))) + chunk(b"IEND", b"")


class FakeGame:
    def __init__(self, paths, status_name="passed", shots=("start",), exit_after_outcome=True, die=False, live=(10, 20)):
        self.paths = paths
        self.live = live  # the two live-image shots' pixel values; None: not written
        self.running = False
        self.slot = None
        self.status_name = status_name
        self.shots = shots
        self.exit_after_outcome = exit_after_outcome
        self.die = die
        self.helper_error = None
        self.seen_test_file = None
        self.seen_plugins = None
        self.seen_data = None
        self.seen_ini = None
        self.seen_saves = None
        self.report = None  # the status file's exit report, when set
        self.seen_settings = None
        self.stopped = []
        self.log_extra = ""  # more lines for the game's log

    def launch(self, slot, log=print, affinity=0, env_extra=None):
        self.slot = slot
        self.affinity = affinity
        contract = json.loads((slot.skse / TEST_FILE).read_text())
        self.seen_test_file = contract
        self.seen_plugins = (slot.local / "plugins.txt").read_text()
        self.seen_data = sorted(p.relative_to(slot.data).as_posix() for p in slot.data.rglob("*") if p.is_file())
        self.seen_ini = (slot.documents / "Skyrim.ini").read_text(encoding="latin-1")
        self.seen_saves = sorted(p.name for p in slot.saves.iterdir())
        settings = slot.data / runner.SETTINGS_USER
        self.seen_settings = json.loads(settings.read_text(encoding="utf-8-sig")) if settings.exists() else None
        self.running = True
        if self.helper_error:
            (slot.data / "SKSE" / "Plugins" / lab_mod.HELPER_ERROR).write_text(self.helper_error)
        (slot.home / "cs-test-lab.json").write_text(json.dumps({"pid": 111, "phase": "data-loaded"}))
        status = json.loads((FIXTURES / f"status-{self.status_name}.json").read_text())
        status["run_id"] = contract["run_id"]
        if self.report is not None:
            status["report"] = self.report
        if not self.die:
            (slot.skse / STATUS_FILE).write_text(json.dumps(status))
        (slot.skse / "CommunityShaders.log").write_text("[15:22:16.927] [1] [I] CommunityShaders v1-9-0-0\n" + self.log_extra)
        for shot in self.shots:
            (self.paths.runs / contract["run_id"] / "shots" / f"{shot}.png").write_bytes(b"png")
        if self.live:
            for name, value in zip(("_live-a", "_live-b"), self.live):
                (self.paths.runs / contract["run_id"] / "shots" / f"{name}.png").write_bytes(tiny_png(value))

    def pids_of(self, exe):
        found = [111] if self.running and self.slot and exe == self.slot.exe else []
        if self.die and found:
            self.running = False  # seen once, then gone
        return found

    def find(self, image):
        return [1] if image == runner.STEAM_EXE else []

    def wait_gone(self, pids, seconds):
        if self.exit_after_outcome:
            self.running = False
        return not self.running

    def stop(self, pids, log=print, wait_s=15):
        self.stopped += list(pids)
        self.running = False
        return True


@pytest.fixture
def game(fake, monkeypatch):
    g = FakeGame(fake)
    monkeypatch.setattr(lab_mod, "launch", g.launch)
    monkeypatch.setattr(runner, "POLL_S", 0.001)
    monkeypatch.setattr(procs, "pids_of", g.pids_of)
    monkeypatch.setattr(procs, "find", g.find)
    monkeypatch.setattr(procs, "wait_gone", g.wait_gone)
    monkeypatch.setattr(procs, "stop", g.stop)
    monkeypatch.setattr(procs, "dump_before_kill", lambda *a, **k: [])
    for name in ("focus", "keep_display_awake", "nudge_mouse", "kill_children_with_this_process"):
        monkeypatch.setattr(procs, name, lambda *a, **k: False)
    return g


def test_run_passed_in_a_slot(fake, game):
    before = fake.modlist.read_text()
    result = runner.run(fake, "native-vulkan+quick", ["dclf.plain_snow_sparkle=false"], label="t", stage="p35", log=lambda *_: None)
    assert result["outcome"] == "passed", result["reason"]
    # What the game saw while it ran.
    assert game.seen_test_file["env"]["CS_DCLF_PLAIN_SNOW_SPARKLE"] == "0"
    assert game.seen_test_file["env"]["CS_UPSCALE_UNFOCUSED"] == "1"  # a lab run is a background run
    assert game.seen_test_file["env"]["CS_WINDOW_BACKGROUND"] == "1"
    assert game.seen_test_file["expect"]["live_frames"] == 0  # the frozen-image check is off by default
    # base turns Telemetry off. The staged build, not the other CS mod.
    assert "SKSE/Plugins/ImprovedCameraSE.dll" in game.seen_data and "SKSE/Plugins/Telemetry.dll" not in game.seen_data
    assert "SKSE/Plugins/!CSTestLab.dll" in game.seen_data and "TerrainHelper.esp" in game.seen_data
    assert "bAlwaysActive=1" in game.seen_ini
    # The save base.toml pins, not the newest.
    assert len(game.seen_saves) == 1 and game.seen_saves[0] == "CSLabCalm.ess"
    assert "*StartOnSave.esp" in game.seen_plugins  # autoload: Start On Save stays on
    # MO2 and Documents unchanged; the slot is free again.
    assert fake.modlist.read_text() == before
    assert (fake.game_documents / "Skyrim.ini").read_text() == "[General]\nsLanguage=ENGLISH\n"
    assert not list((fake.root / "lab").glob("slot-*.lock")) and not list((fake.root / "lab" / "active").glob("*.json"))
    run_dir = fake.runs / result["run_id"]
    saved = json.loads((run_dir / "result.json").read_text())
    assert saved["shots"] == ["start"] and saved["milestones"]["world-ready"]["frame"] == 352
    assert saved["lab"]["slot"] == 0 and saved["lab"]["game_pids"] == [111] and not saved["lab"]["killed"]
    assert not saved["live_image"]["checked"]
    assert (run_dir / "resolved.json").exists() and (run_dir / "CommunityShaders.log").exists()
    assert result["summary"] == "native-vulkan+quick [t]: passed; shots: start (no GPU ledger in this build (CS_GPU_LEDGER is off))"


def test_named_save_turns_the_autoload_mod_off(fake, game):
    result = runner.run(fake, "guest+quick", ["game.save=Old"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "passed", result["reason"]
    assert game.seen_saves == ["Old.ess"] and "StartOnSave.esp" not in game.seen_plugins


def test_missing_save_is_not_run(fake, game):
    result = runner.run(fake, "guest+quick", ["game.save=Nope"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "not-run" and "save 'Nope' not found" in result["reason"]
    assert game.seen_test_file is None


def test_a_game_still_running_is_killed_by_pid(fake, game):
    game.exit_after_outcome = False
    result = runner.run(fake, "guest+quick", [], stage="p35", log=lambda *_: None)
    assert game.stopped == [111] and result["lab"]["killed"]


def test_steam_must_run(fake, game, monkeypatch):
    monkeypatch.setattr(procs, "find", lambda image: [])
    result = runner.run(fake, "guest+quick", [], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "not-run" and "Steam is not running" in result["reason"]


def test_missing_shot_fails(fake, game):
    game.shots = ()
    result = runner.run(fake, "guest+quick", [], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "failed" and "start" in result["reason"]


def test_frozen_image_fails(fake, game):
    game.live = (10, 10)
    result = runner.run(fake, "guest+quick", ["expect.live_frames=30"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "failed" and "frozen final target" in result["reason"]
    assert result["live_image"]["same"]


def test_reference_shots_are_checked(fake, game):
    fake.refs.mkdir()
    (fake.refs / "abc.png").write_bytes(tiny_png(10))
    fake.refs_manifest.write_text(json.dumps({"guest+quick/start": {"sha256": "abc", "run": "r"}}))
    result = runner.run(fake, "guest+quick", [], stage="p35", log=lambda *_: None)
    # The fake game's shot is not a PNG: the check fails the run and says which shot.
    assert result["outcome"] == "failed" and "shot start: unreadable" in result["reason"]
    assert result["shot_refs"]["checked"]
    result = runner.run(fake, "guest+quick", ["expect.shot_refs=[]"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "passed" and not result["shot_refs"]["checked"]


def test_missing_live_shots_fail(fake, game):
    game.live = None
    result = runner.run(fake, "guest+quick", ["expect.live_frames=30"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "failed" and "live-image shots missing" in result["reason"]


def test_live_check_off(fake, game):
    game.live = None
    result = runner.run(fake, "guest+quick", ["expect.live_frames=0"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "passed", result["reason"]


def test_device_lost(fake, game):
    game.status_name = "device-lost"
    game.shots = ()
    result = runner.run(fake, "guest+quick", [], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "device-lost"
    assert result["fault"]["address"] == "0x1f0380000"
    assert "3 frames after world-ready" in result["summary"]


def test_crash_before_status(fake, game):
    game.die = True
    game.shots = ()
    result = runner.run(fake, "guest+quick", [], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "crashed" and "before it wrote a status file" in result["reason"]


def test_helper_error_names_the_reason(fake, game):
    game.die = True
    game.shots = ()
    game.helper_error = "CS_TEST_LAB_HOME is not set"
    result = runner.run(fake, "guest+quick", [], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "crashed" and "lab helper stopped the game: CS_TEST_LAB_HOME is not set" in result["reason"]


def test_config_error_touches_nothing(fake, game):
    result = runner.run(fake, "guest+quick", ["dclf.shadowz=false"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "config-error"
    assert not fake.lab.exists() and not fake.runs.exists()


def test_dry_run_touches_nothing(fake, game):
    result = runner.run(fake, "native-d3d12-quick", [], stage="p35", dry_run=True, log=lambda *_: None)
    assert result["outcome"] == "dry-run" and result["resolved"]["env"]["CS_ORG_NATIVE_BACKEND"] == "d3d12"
    assert not fake.runs.exists() and not fake.lab.exists()


def test_no_stage(fake, game):
    result = runner.run(fake, "guest+quick", [], log=lambda *_: None)
    assert result["outcome"] == "config-error"


GRAPH_REPORT = {"graph_frames": {"frames": 900, "clients": {
    "cs.ssgi": {"graph": 812, "first_graph_frame": 4100},
    "cs.e11-rays": {"graph": 400, "first_graph_frame": 4000},
}}}


def test_graph_frames_held(fake, game):
    game.report = GRAPH_REPORT
    result = runner.run(fake, "guest+quick", ['expect.graph_frames={min={"cs.ssgi"=300}}'], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "passed", result["reason"]
    assert result["graph_frames"]["failures"] == [] and result["graph_frames"]["report"] == GRAPH_REPORT["graph_frames"]
    # The copy of the final status in the run folder is what the check read.
    assert json.loads((fake.runs / result["run_id"] / "status.json").read_text())["report"] == GRAPH_REPORT


def test_graph_frames_fail(fake, game):
    game.report = GRAPH_REPORT
    sets = ['expect.graph_frames={min={"cs.ssgi"=1000, "cs.fog"=1}}']
    result = runner.run(fake, "guest+quick", sets, stage="p35", log=lambda *_: None)
    assert result["outcome"] == "failed" and result["outcome_by"] == "harness"
    assert result["reason"] == ("cs.ssgi ran on the graph in 812 frames, at least 1000 expected; cs.fog ran on the graph in 0 frames, at least 1 expected "
                                "(harness)")
    saved = json.loads((fake.runs / result["run_id"] / "result.json").read_text())
    assert len(saved["graph_frames"]["failures"]) == 2


def test_graph_frames_missing_report(fake, game):
    result = runner.run(fake, "guest+quick", ['expect.graph_frames={min={"cs.ssgi"=1}}'], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "failed"
    assert result["reason"] == "no graph_frames report in the status file (a Release build or an older build) (harness)"


def test_graph_frames_skipped_in_d3d11_mode(fake, game):
    result = runner.run(fake, "d3d11+quick", ['expect.graph_frames={min={"cs.ssgi"=300}}'], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "passed", result["reason"]
    assert result["graph_frames"]["skipped"] == "skipped (CS_ORG=0)"


def test_graph_frames_unit():
    contract = {"env": {}, "expect": {"graph_frames": {"min": {"cs.e11-rays": 500}}}}
    status = {"report": GRAPH_REPORT}
    got = collect.graph_frames(contract, status)
    assert got["failures"] == ["cs.e11-rays ran on the graph in 400 frames, at least 500 expected"] and got["skipped"] == ""
    assert collect.graph_frames({"env": {}, "expect": {"graph_frames": {}}}, status)["failures"] == []


def test_set_ini_values():
    text = "[Display]\nbFoo=0\n\n[Imagespace]\nbDoDepthOfField=1\n"
    got = runner.set_ini_values(text, {"display": {"BFOO": True, "bSAO_CS_Enable": 1}, "Extra": {"x": "y"}})
    assert got == "[Display]\nBFOO=1\nbSAO_CS_Enable=1\n\n[Imagespace]\nbDoDepthOfField=1\n\n[Extra]\nx=y\n"


def test_saved_settings_over_overwrite_copy(fake, game):
    # base.toml turns the performance overlay off in every run.
    target = fake.overwrite / runner.SETTINGS_USER
    target.parent.mkdir(parents=True, exist_ok=True)
    original = b'\xef\xbb\xbf{\r\n "Screen Space GI": {"Enabled": false, "Settings": {"Quality": 1, "Blur": 2}},\r\n "Other": 5\r\n}'
    target.write_bytes(original)
    messages = []
    sets = ['saved_settings.Screen Space GI={Enabled=true, Settings={Quality=3}}']
    result = runner.run(fake, "guest+quick", sets, stage="p35", log=messages.append)
    assert result["outcome"] == "passed", result["reason"]
    assert game.seen_settings == {"Advanced": {"Shader Store Max MB": runner.LAB_SHADER_STORE_MB}, "Screen Space GI": {"Enabled": True, "Settings": {"Quality": 3, "Blur": 2}}, "Other": 5, "Menu": {"ShowPerformanceOverlay": False, "FirstTimeSetupCompleted": True}}
    assert any(m.startswith("Saved settings: ") and "Screen Space GI" in m and "written into slot 0" in m for m in messages)
    # MO2's file is never touched.
    assert target.read_bytes() == original


def test_saved_settings_from_the_staged_mod(fake, game):
    staged = fake.mods / "CS AB p35" / runner.SETTINGS_USER
    staged.parent.mkdir(parents=True, exist_ok=True)
    staged.write_text('{"Screen Space GI": {"Enabled": false, "Settings": {"Blur": 2}}}', encoding="utf-8")
    result = runner.run(fake, "guest+quick", ['saved_settings.Screen Space GI={Enabled=true, Settings={Quality=3}}'], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "passed", result["reason"]
    assert game.seen_settings == {"Advanced": {"Shader Store Max MB": runner.LAB_SHADER_STORE_MB}, "Screen Space GI": {"Enabled": True, "Settings": {"Blur": 2, "Quality": 3}}, "Menu": {"ShowPerformanceOverlay": False, "FirstTimeSetupCompleted": True}}
    assert staged.read_text(encoding="utf-8") == '{"Screen Space GI": {"Enabled": false, "Settings": {"Blur": 2}}}'
    # The next run's slot build puts the staged copy back.
    runner.run(fake, "guest+quick", [], stage="p35", log=lambda *_: None)
    assert game.seen_settings == {"Advanced": {"Shader Store Max MB": runner.LAB_SHADER_STORE_MB}, "Screen Space GI": {"Enabled": False, "Settings": {"Blur": 2}}, "Menu": {"ShowPerformanceOverlay": False, "FirstTimeSetupCompleted": True}}


def test_saved_settings_from_nothing(fake, game):
    result = runner.run(fake, "guest+quick", ['saved_settings.Disable at Boot={"Light Limit Fix"=true}'], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "passed", result["reason"]
    assert game.seen_settings == {"Advanced": {"Shader Store Max MB": runner.LAB_SHADER_STORE_MB}, "Disable at Boot": {"Light Limit Fix": True}, "Menu": {"ShowPerformanceOverlay": False, "FirstTimeSetupCompleted": True}}


def test_saved_settings_unreadable_file_is_left_alone(fake, game):
    target = fake.overwrite / runner.SETTINGS_USER
    target.parent.mkdir(parents=True, exist_ok=True)
    target.write_text("{ not json", encoding="utf-8")
    result = runner.run(fake, "guest+quick", ['saved_settings.Screen Space GI={Enabled=true}'], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "not-run" and "does not parse" in result["reason"]
    assert target.read_text(encoding="utf-8") == "{ not json"
    assert game.seen_test_file is None


def test_game_ini_goes_into_the_slot(fake, game):
    runner.run(fake, "guest+quick", ['game_ini.Bethesda.net={bEnablePlatform=false}'], stage="p35", log=lambda *_: None)
    text = (game.slot.documents / "Skyrim.ini").read_text(encoding="latin-1")
    assert "[Bethesda.net]\nbEnablePlatform=0" in text and "bAlwaysActive=1" in text
    assert (fake.game_documents / "Skyrim.ini").read_text() == "[General]\nsLanguage=ENGLISH\n"


def test_prefs_ini_goes_into_the_slot(fake, game):
    result = runner.run(fake, "guest+quick", ["prefs_ini.Display={bSAO_CS_Enable=true}"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "passed", result["reason"]
    assert "bSAO_CS_Enable=1" in (game.slot.documents / "SkyrimPrefs.ini").read_text(encoding="latin-1")
    assert (fake.game_documents / "SkyrimPrefs.ini").read_text() == "[Display]\niSize W=1920\n"


def test_uncapped_is_exclusive_and_takes_every_slot(fake, game):
    result = runner.run(fake, "guest+quick", ["game.uncapped=true"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "passed", result["reason"]
    assert result["lab"]["exclusive"] and result["lab"]["slots"] == [0, 1, 2]
    assert "SKSE/Plugins/SSEDisplayTweaks_custom.ini" in game.seen_data


def test_format_diff_shows_await():
    steps = [{"at": "world-ready", "frames": 5, "do": "call", "arg": "org.rebuild", "await": "adopted"}]
    assert runner.format_diff([("steps", [], steps)]) == ["  steps: 0 -> 1: world-ready+5 call org.rebuild await adopted"]


def test_run_with_the_census(fake, game, monkeypatch):
    started = []

    class FakeRecorder:
        def __init__(self, pid, run_dir):
            started.append(pid)

        def finish(self):
            return 0

    report = {"segments": {}, "i3": {"min_cores": 0.01, "unknown": [{"label": "CS thread: Foo", "cores": 0.1}], "unidentified": []}}
    monkeypatch.setattr(sched, "Recorder", FakeRecorder)
    monkeypatch.setattr(sched, "report", lambda run_dir: (report, ""))
    result = runner.run(fake, "guest+quick", ["run.census=true", "run.affinity=4", "expect.sched={unknown_threads=true}"], stage="p35",
                        log=lambda *_: None)
    # The affinity is set at launch, so the game's scheduler sizes itself from it.
    assert started == [111] and game.affinity == 4
    assert result["outcome"] == "failed" and "I-3" in result["reason"]
    assert result["sched"]["i3"]["unknown"][0]["label"] == "CS thread: Foo"
    assert "sched: " in result["summary"]


def test_scheduler_sized_for_the_run_cpus(fake, game):
    # The scheduler's line names the CPUs it sized itself for: the run's affinity, else the machine's.
    game.log_extra = "[15:22:17.000] [1] [I] [Scheduler] oneTBB: 16 CPUs, 8 workers (2 hot threads); at once: ...\n"
    result = runner.run(fake, "guest+quick", ["run.affinity=4"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "failed" and "sized itself for 16 CPUs, the run had 4" in result["reason"]
    assert game.affinity == 4
    game.log_extra = "[15:22:17.000] [1] [I] [Scheduler] oneTBB: 4 CPUs, 2 workers (2 hot threads); at once: ...\n"
    result = runner.run(fake, "guest+quick", ["run.affinity=4"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "passed", result["reason"]


def test_cs_off_run_has_no_staged_build_and_keeps_mod_logs(fake, game, monkeypatch):
    plain = game.launch

    def launch(slot, log=print, affinity=0, env_extra=None):
        plain(slot, log, affinity)
        (slot.skse / "TrueHUD.log").write_text("TrueHUD loaded")
        (slot.skse / "Sub").mkdir(exist_ok=True)
        (slot.skse / "Sub" / "Deep.log").write_text("deep")
        (slot.data / "SKSE" / "Plugins" / "ActorLimitFix.log").write_text("beside the dll")

    monkeypatch.setattr(lab_mod, "launch", launch)
    game.exit_after_outcome = False
    (fake.mods / "Some HUD").mkdir()
    (fake.mods / "Some HUD" / "HUD.esl").write_text("not a real plugin")
    result = runner.run(fake, "quick", ["build.cs_off=true", "build.cs_off_s=0", 'game.mods_on=["Some HUD"]'], stage="p35",
                        log=lambda *_: None)
    assert result["outcome"] == "passed", result["reason"]
    assert "SKSE/Plugins/CommunityShaders.dll" not in game.seen_data and "SKSE/Plugins/!CSTestLab.dll" in game.seen_data
    assert game.seen_plugins.splitlines()[-1] == "*HUD.esl"
    run_dir = fake.runs / result["run_id"]
    assert (run_dir / "skse" / "TrueHUD.log").read_text() == "TrueHUD loaded" and (run_dir / "skse" / "Sub" / "Deep.log").exists()
    assert not (run_dir / "skse" / "CommunityShaders.log").exists()
    assert (run_dir / "skse" / "Data" / "ActorLimitFix.log").read_text() == "beside the dll"
    assert game.stopped == [111]


def test_cs_off_run_crash_before_data_loaded(fake, game, monkeypatch):
    game.die = True
    monkeypatch.setattr(lab_mod, "helper_marker", lambda slot: None)
    result = runner.run(fake, "quick", ["build.cs_off=true"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "crashed" and "before data-loaded" in result["reason"]


def test_cs_off_run_names_a_message_box(fake, game, monkeypatch):
    monkeypatch.setattr(lab_mod, "helper_marker", lambda slot: {"phase": "loaded"})
    monkeypatch.setattr(runner, "DIALOG_CHECK_S", 0)
    monkeypatch.setattr(procs, "dialogs_of", lambda pid: [("SmoothCam.dll", "Unsupported address library format: 2")])
    result = runner.run(fake, "quick", ["build.cs_off=true"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "never-loaded" and "SmoothCam.dll: Unsupported address library format" in result["reason"]


def test_refused_creation_fails_any_run(tmp_path):
    """BasicRHI's refusal of a resource without a content lifetime fails a run whose config forbids nothing."""
    from cstest.outcome import Final
    from cstest.paths import LOG_FILE
    (tmp_path / LOG_FILE).write_text("[E] BasicRHI: 'x.dds' was created without a content lifetime (ResourceDesc::contentLifetime)\n")
    final = runner.check_expectations({"expect": {}}, tmp_path, {"milestones": {}}, Final("passed", "", "game"))
    assert final.outcome == "failed"
    assert "content lifetime" in final.reason


def test_forbidden_lines_in_dxvks_log_fail_the_run(tmp_path):
    """Guest: DXVK owns the Vulkan instance, so the validation layer's messages are in its log, not in CS's."""
    from cstest.outcome import Final
    from cstest.paths import LOG_FILE
    (tmp_path / LOG_FILE).write_text("[I] clean\n")
    (tmp_path / "SkyrimSE_dxgi.log").write_text("err:   VUID-vkCmdDraw-None-09600 (0x46582f7b)\n")
    contract = {"expect": {"no_log": ["err:   VUID-"]}}
    final = runner.check_expectations(contract, tmp_path, {"milestones": {}}, Final("passed", "", "game"))
    assert final.outcome == "failed" and "VUID-" in final.reason


def test_a_required_line_missing_from_the_logs_fails_the_run(tmp_path):
    """A check that never ran logs no failure either, so a config names the line its success writes."""
    from cstest.outcome import Final
    from cstest.paths import LOG_FILE
    (tmp_path / LOG_FILE).write_text("[I] [Feature] VERIFY PASS one\n")
    passed = Final("passed", "", "game")
    assert runner.check_expectations({"expect": {"log": ["VERIFY PASS one"]}}, tmp_path, {"milestones": {}}, passed) == passed
    final = runner.check_expectations({"expect": {"log": ["VERIFY PASS one", "VERIFY PASS two"]}}, tmp_path, {"milestones": {}}, passed)
    assert final.outcome == "failed"
    assert "not logged: VERIFY PASS two" in final.reason and "VERIFY PASS one" not in final.reason
    (tmp_path / "skse").mkdir()
    (tmp_path / "skse" / "SomeMod.log").write_text("VERIFY PASS two\n")
    assert runner.check_expectations({"expect": {"log": ["VERIFY PASS one", "VERIFY PASS two"]}}, tmp_path, {"milestones": {}}, passed) == passed


class TwoGames(FakeGame):
    """The first game leaves a line in its log; it ends by itself or is killed. The second is FakeGame's."""

    def __init__(self, paths, ends=True, **kwargs):
        super().__init__(paths, **kwargs)
        self.ends = ends
        self.contracts = []
        self.first_left = None

    def launch(self, slot, log=print, affinity=0, env_extra=None):
        if len(self.contracts) == 1:
            self.first_left = (slot.skse / "left-by-the-first.txt").exists()
        # FakeGame puts its shots under the contract's run id.
        run_id = json.loads((slot.skse / TEST_FILE).read_text())["run_id"]
        (self.paths.runs / run_id / "shots").mkdir(parents=True, exist_ok=True)
        super().launch(slot, log, affinity, env_extra)
        self.contracts.append((self.seen_test_file, dict(env_extra or {})))
        if len(self.contracts) == 1:
            (slot.skse / "left-by-the-first.txt").write_text("x")
            (slot.skse / "CommunityShaders.log").write_text("[HANG] wrote a report\n")

    def pids_of(self, exe):
        found = super().pids_of(exe)
        if len(self.contracts) == 1 and self.ends:
            self.running = False
        return found

    def wait_gone(self, pids, seconds):
        self.running = False
        return True


@pytest.fixture
def two_games(fake, game, monkeypatch):
    def make(**kwargs):
        g = TwoGames(fake, **kwargs)
        for name in ("pids_of", "wait_gone", "stop"):
            monkeypatch.setattr(procs, name, getattr(g, name))
        monkeypatch.setattr(lab_mod, "launch", g.launch)
        return g
    return make


def test_a_first_session_leaves_its_files_for_the_second(fake, two_games):
    g = two_games()
    result = runner.run(fake, "native-vulkan+quick", ["first.env={CS_TEST_CRASH=\"5\"}"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "passed", result["reason"]
    (first, first_env), (second, second_env) = g.contracts
    assert first["env"]["CS_TEST_CRASH"] == "5" and first_env["CS_TEST_CRASH"] == "5"
    assert first["run_id"] == second["run_id"] + "-first" and not first["steps"] and second["steps"]
    assert "CS_TEST_CRASH" not in second["env"] and "CS_TEST_CRASH" not in second_env
    assert g.first_left and "wrote a report" in (fake.runs / result["run_id"] / "first-CommunityShaders.log").read_text()


def test_a_first_session_is_killed_once_its_log_says_so(fake, two_games):
    g = two_games(ends=False)
    result = runner.run(fake, "native-vulkan+quick", ["first.kill_at_log=[HANG] wrote"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "passed", result["reason"]
    assert g.stopped[:1] == [111] and len(g.contracts) == 2


def test_a_first_session_that_does_not_end_is_not_a_run(fake, two_games):
    g = two_games(ends=False)
    result = runner.run(fake, "native-vulkan+quick", ["first.timeout_s=0"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "not-run" and "first session" in result["reason"] and len(g.contracts) == 1


def test_first_takes_known_keys_only(fake):
    for bad in ("first.when=1", "first.kill_at_log=1", "first.env={NOT_A_SWITCH=1}"):
        assert runner.run(fake, "native-vulkan+quick", [bad], stage="p35", log=lambda *_: None)["outcome"] == "config-error"
