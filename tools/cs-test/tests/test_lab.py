"""The lab's layers, slot builds, homes, slot locks and shader cache, in temp folders."""

import json
import os
import time

import pytest

from cstest import lab as lab_mod, locks, runner


def entries(fake, mods=None):
    lab = lab_mod.Lab(fake)
    return lab, lab.data_entries(mods if mods is not None else lab.enabled_mods(), "CS AB p35")


def test_enabled_mods_lowest_priority_first_without_cs_mods(fake):
    assert lab_mod.Lab(fake).enabled_mods() == ["Another Mod", "Start On Save", "ImprovedCameraSE", "Skyrim Engine Telemetry", "Some Mod"]


def test_layers_follow_mo2_priority(fake):
    _, got = entries(fake)
    # Some Mod is above Another Mod in the list, so its file wins.
    assert got["textures/a.dds"].src.endswith(os.path.join("Some Mod", "textures", "a.dds"))
    # The staged build is in, the other CS mod is not; MO2's meta.ini, captures and the shader cache are left out.
    assert got["skse/plugins/communityshaders.dll"].src.endswith(os.path.join("CS AB p35", "SKSE", "Plugins", "CommunityShaders.dll"))
    assert not any(k.endswith("meta.ini") or k.endswith(".rdc") or k.startswith("shadercache/") for k in got)
    assert "skse/plugins/!cstestlab.dll" in got and got["skyrim.esm"].mode == "link"


def test_copy_rules():
    assert lab_mod.copied("skse/plugins/some.ini", "mod") and lab_mod.copied("skse/plugins/x/data.bin", "mod")
    assert not lab_mod.copied("skse/plugins/some.dll", "mod")
    assert lab_mod.copied("nahlfrod grass.ini", "game") and lab_mod.copied("interface/x.json", "mod")
    assert lab_mod.copied("textures/water/flowmap.dds", "overwrite") and not lab_mod.copied("grass/x.cgid", "overwrite")
    assert not lab_mod.copied("textures/a.dds", "mod")
    assert lab_mod.copied("shaders/common.hlsli", "stage")


def test_slot_build_never_writes_through_a_link(fake):
    lab = lab_mod.Lab(fake)
    slot = lab.slot(0)
    lab_mod.build_slot(lab, slot, lab.enabled_mods(), "CS AB p35", log=lambda *_: None)
    esm = slot.data / "Skyrim.esm"
    assert os.stat(esm).st_ino == os.stat(fake.game / "Data" / "Skyrim.esm").st_ino  # a hard link
    assert (slot.game / "steam_appid.txt").read_text() == lab_mod.SKYRIM.app_id
    assert not (slot.game / "capture.rdc").exists() and (slot.game / "dxvk.conf").exists()
    # A game writes a config: it is the slot's own copy, and the next build puts the mod's back.
    ini = slot.data / "SKSE" / "Plugins" / "Some.ini"
    ini.write_text("x=2\n")
    assert (fake.mods / "Some Mod" / "SKSE" / "Plugins" / "Some.ini").read_text() == "x=1\n"
    # A new mod file replaces the link by deleting it first: the game's own file stays as it was.
    (fake.mods / "Some Mod" / "Skyrim.esm").write_text("override")
    stray = slot.data / "SKSE" / "Plugins" / "stray.log"
    stray.write_text("left by a game")
    lab_mod.build_slot(lab, slot, lab.enabled_mods(), "CS AB p35", log=lambda *_: None)
    assert ini.read_text() == "x=1\n" and not stray.exists()
    assert esm.read_text() == "override" and (fake.game / "Data" / "Skyrim.esm").read_text() == "esm"


def test_mods_off_leave_the_slot(fake):
    lab = lab_mod.Lab(fake)
    slot = lab.slot(0)
    mods = [m for m in lab.enabled_mods() if m != "ImprovedCameraSE"]
    lab_mod.build_slot(lab, slot, lab.enabled_mods(), "CS AB p35", log=lambda *_: None)
    assert (slot.data / "SKSE" / "Plugins" / "ImprovedCameraSE.dll").exists()
    lab_mod.build_slot(lab, slot, mods, "CS AB p35", log=lambda *_: None)
    assert not (slot.data / "SKSE" / "Plugins" / "ImprovedCameraSE.dll").exists()


def test_mirrors_only_for_another_volume(fake, monkeypatch):
    lab = lab_mod.Lab(fake)
    assert lab.mod_source("Some Mod") == fake.mods / "Some Mod"
    monkeypatch.setattr(lab_mod, "same_volume", lambda a, b: False)
    lab.refresh_mirrors(["Some Mod"], log=lambda *_: None)
    assert (lab.mirrors / "Some Mod" / "SomeMod.esp").read_text() == "some"
    assert not (lab.mirrors / "_overwrite" / "ShaderCache").exists()
    assert not list((lab.mirrors / "_overwrite").rglob("*.rdc"))
    (fake.mods / "Some Mod" / "SomeMod.esp").unlink()
    lab.refresh_mirrors(["Some Mod"], log=lambda *_: None)
    assert not (lab.mirrors / "Some Mod" / "SomeMod.esp").exists()


def test_home_holds_the_runs_files(fake):
    lab = lab_mod.Lab(fake)
    slot = lab.slot(0)
    contract = {"game": {"save": "Newest"}, "run_id": "R"}
    slot.skse.mkdir(parents=True)
    (slot.skse / "CommunityShaders.log").write_text("an old run's log")
    save = lab_mod.write_home(fake, slot, contract, {"Display": {"iSize W": 1280}}, ["StartOnSave.esp"], runner.set_ini_values, log=lambda *_: None)
    assert save == "Newest" and sorted(p.name for p in slot.saves.iterdir()) == ["Newest.ess", "Newest.skse"]
    assert not (slot.skse / "CommunityShaders.log").exists()
    assert json.loads((slot.skse / "CommunityShaders-Test.json").read_text())["run_id"] == "R"
    assert "bAlwaysActive=1" in (slot.documents / "Skyrim.ini").read_text(encoding="latin-1")
    prefs = (slot.documents / "SkyrimPrefs.ini").read_text(encoding="latin-1")
    assert "iSize W=1280" in prefs and "bEnableFileSelection=1" in prefs
    plugins = (slot.local / "plugins.txt").read_text()
    assert "StartOnSave.esp" not in plugins and "*TerrainHelper.esp" in plugins
    assert b"\r\r" not in (slot.local / "plugins.txt").read_bytes()
    # The user's files are only read.
    assert (fake.game_documents / "SkyrimPrefs.ini").read_text() == "[Display]\niSize W=1920\n"


def test_autoload_loads_the_pinned_save(fake):
    saves = fake.game_documents / "Saves"
    pinned = "Save1_00000000_0_50_Tamriel_000001_1_1_1"
    (saves / f"{pinned}.ess").write_text("pinned")
    old = time.time() - 50
    os.utime(saves / f"{pinned}.ess", (old, old))
    (saves / "Save2_00000000_0_50_Tamriel_000002_2_1_1.ess").write_text("played since")
    assert lab_mod.pick_save(fake, "autoload").name == "Save2_00000000_0_50_Tamriel_000002_2_1_1.ess"
    assert lab_mod.pick_save(fake, "autoload", pinned).name == f"{pinned}.ess"
    # A named save wins over the pin, and a pin that is gone fails the run.
    assert lab_mod.pick_save(fake, "Newest", pinned).name == "Newest.ess"
    with pytest.raises(lab_mod.LabError, match="not found"):
        lab_mod.pick_save(fake, "autoload", "Gone")


def test_local_settings_and_saves_come_from_the_profile(fake):
    (fake.profile_dir / "settings.ini").write_text("[General]\nLocalSaves=true\nLocalSettings=true\n")
    (fake.profile_dir / "Skyrim.ini").write_text("[General]\nsLocal=1\n")
    (fake.profile_dir / "SkyrimPrefs.ini").write_text("[Display]\n")
    (fake.profile_dir / "saves").mkdir()
    (fake.profile_dir / "saves" / "P.ess").write_text("p")
    slot = lab_mod.Lab(fake).slot(1)
    save = lab_mod.write_home(fake, slot, {"game": {"save": "P"}}, {}, [], runner.set_ini_values, log=lambda *_: None)
    assert save == "P" and "sLocal=1" in (slot.documents / "Skyrim.ini").read_text(encoding="latin-1")


def test_slots_are_taken_one_each(fake):
    lab = lab_mod.Lab(fake)
    a = lab_mod.take_slots(lab, 2, False, 0, "a", log=lambda *_: None)
    # Another process holds slot 0 (a lock owned by this PID counts as taken).
    (fake.locks / "slot-0.lock").write_text(json.dumps({"pid": 4242, "command": "a"}))
    b = lab_mod.take_slots(lab, 2, False, 0, "b", log=lambda *_: None, alive=lambda pid: True)
    assert a.numbers == [0] and b.numbers == [1]
    (fake.locks / "slot-1.lock").write_text(json.dumps({"pid": 4243, "command": "b"}))
    with pytest.raises(locks.LockError, match="all 2 lab slots are busy"):
        lab_mod.take_slots(lab, 2, False, 0, "c", log=lambda *_: None, alive=lambda pid: True)
    # A dead owner's slot is taken over.
    c = lab_mod.take_slots(lab, 2, False, 0, "c", log=lambda *_: None, alive=lambda pid: False)
    assert c.numbers == [0]
    c.release()


def test_orphan_games_are_stopped_only_for_a_dead_lab_run(fake):
    lab = lab_mod.Lab(fake)
    slot = lab.slot(0)
    slot.dir.mkdir(parents=True, exist_ok=True)
    slot.home.mkdir(parents=True, exist_ok=True)
    stopped = []
    quiet = lambda *_: None

    def run_kill(games, alive):
        left = list(games)

        def stop(pids, log=None):
            stopped.extend(pids)
            left.clear()
            return True
        lab_mod.kill_orphans(slot, log=quiet, alive=alive, pids_of=lambda _: list(left), stop=stop)

    # A game no lab run is recorded to have started is never stopped.
    with pytest.raises(lab_mod.LabError, match="no lab run"):
        run_kill([77], alive=lambda pid: True)
    # A live owner's game is never stopped, and its slot is not taken.
    slot.set_state(owner={"pid": 4242, "run": "r", "command": "run quick"})
    with pytest.raises(lab_mod.LabError, match="live cs-test"):
        run_kill([77], alive=lambda pid: pid == 4242)
    assert not stopped
    # The owner is gone: its game is a killed run's and stops, and the record goes.
    run_kill([77], alive=lambda pid: False)
    assert stopped == [77] and not slot.state().get("owner")
    # No owner record (an older cs-test), but the lab helper's marker names the game.
    (slot.home / lab_mod.HELPER_MARKER).write_text(json.dumps({"pid": 78}))
    run_kill([78], alive=lambda pid: False)
    assert stopped == [77, 78]


def test_a_slot_whose_game_has_a_live_owner_is_skipped(fake):
    lab = lab_mod.Lab(fake)
    lab.slot(0).dir.mkdir(parents=True, exist_ok=True)
    lab.slot(0).set_state(owner={"pid": 4242, "run": "r", "command": "run quick"})
    claim = lab_mod.take_slots(lab, 2, False, 0, "b", log=lambda *_: None, alive=lambda pid: pid == 4242)
    assert claim.numbers == [1]
    claim.release()


def test_an_exclusive_run_takes_every_slot_and_others_wait(fake):
    lab = lab_mod.Lab(fake)
    claim = lab_mod.take_slots(lab, 3, True, 0, "perf", log=lambda *_: None)
    assert claim.numbers == [0, 1, 2]
    claim.release()
    # A live exclusive run (waiting for its slots) keeps others from taking new ones.
    (fake.locks / "exclusive.lock").write_text(json.dumps({"pid": 4242, "command": "perf"}))
    with pytest.raises(locks.LockError):
        lab_mod.take_slots(lab, 3, False, 0, "quick", log=lambda *_: None, alive=lambda pid: pid == 4242)


def test_one_frame_generation_run_at_a_time(fake):
    lab = lab_mod.Lab(fake)
    claim = lab_mod.take_slots(lab, 2, False, 0, "fg", log=lambda *_: None, kinds=["frame-gen"])
    assert claim.numbers == [0] and (fake.locks / "frame-gen.lock").exists()
    claim.release()
    assert not (fake.locks / "frame-gen.lock").exists()
    (fake.locks / "frame-gen.lock").write_text(json.dumps({"pid": 4242, "command": "fg"}))
    with pytest.raises(locks.LockError):
        lab_mod.take_slots(lab, 2, False, 0, "fg", log=lambda *_: None, alive=lambda pid: pid == 4242, kinds=["frame-gen"])
    # Other runs go beside it.
    claim = lab_mod.take_slots(lab, 2, False, 0, "quick", log=lambda *_: None, alive=lambda pid: pid == 4242)
    claim.release()


def test_no_free_slot_gives_the_frame_generation_lock_back(fake):
    lab = lab_mod.Lab(fake)
    fake.locks.mkdir(parents=True, exist_ok=True)
    (fake.locks / "slot-0.lock").write_text(json.dumps({"pid": 4242, "command": "a"}))
    with pytest.raises(locks.LockError):
        lab_mod.take_slots(lab, 1, False, 0, "fg", log=lambda *_: None, alive=lambda pid: pid == 4242, kinds=["frame-gen"])
    assert not (fake.locks / "frame-gen.lock").exists()


def test_one_guest_run_at_a_time(fake):
    lab = lab_mod.Lab(fake)
    fake.locks.mkdir(parents=True, exist_ok=True)
    (fake.locks / "guest.lock").write_text(json.dumps({"pid": 4242, "command": "a"}))
    live = {"log": lambda *_: None, "alive": lambda pid: pid == 4242}
    with pytest.raises(locks.LockError):
        lab_mod.take_slots(lab, 2, False, 0, "b", kinds=["guest", "frame-gen"], **live)
    assert not (fake.locks / "frame-gen.lock").exists()
    lab_mod.take_slots(lab, 2, False, 0, "native", **live).release()


def test_shader_cache_seed_merge_and_conflict(fake):
    lab = lab_mod.Lab(fake)
    a, b = lab.slot(0), lab.slot(1)
    for slot in (a, b):
        slot.data.mkdir(parents=True, exist_ok=True)
        lab_mod.prepare_cache(lab, slot, "s1", cold=False, log=lambda *_: None)
    assert (a.cache / "v3" / "index.a").read_text() == "original" and lab_mod.cache_generation(lab, "s1") == 1
    # Slot 0 compiles something and ends cleanly: its cache is the shared one now.
    (a.cache / "v3" / "packs").mkdir()
    (a.cache / "v3" / "packs" / "00000001.pack").write_text("new")
    lab_mod.merge_cache(lab, a, clean=True, log=lambda *_: None)
    assert lab_mod.cache_generation(lab, "s1") == 2 and (lab.stage_cache("s1")[0] / "v3" / "packs" / "00000001.pack").exists()
    # Slot 1 started from generation 1: its cache is not kept, and its next run starts from generation 2.
    messages = []
    lab_mod.merge_cache(lab, b, clean=True, log=messages.append)
    assert "not kept" in messages[0] and b.state()["cache"] == -1
    lab_mod.prepare_cache(lab, b, "s1", cold=False, log=lambda *_: None)
    assert (b.cache / "v3" / "packs" / "00000001.pack").read_text() == "new"
    # MO2's cache was only read.
    assert not (fake.overwrite / "ShaderCache" / "v3" / "packs").exists()


def test_stages_keep_separate_caches(fake):
    lab = lab_mod.Lab(fake)
    a, b = lab.slot(0), lab.slot(1)
    for slot in (a, b):
        slot.data.mkdir(parents=True, exist_ok=True)
    lab_mod.prepare_cache(lab, a, "s1", cold=False, log=lambda *_: None)
    lab_mod.prepare_cache(lab, b, "s2", cold=False, log=lambda *_: None)
    # Both stages start from MO2's cache; each run's work goes back to its own stage only.
    for slot, text in ((a, "one"), (b, "two")):
        (slot.cache / "v3" / "packs").mkdir()
        (slot.cache / "v3" / "packs" / "00000001.pack").write_text(text)
        lab_mod.merge_cache(lab, slot, clean=True, log=lambda *_: None)
    assert lab_mod.cache_generation(lab, "s1") == 2 and lab_mod.cache_generation(lab, "s2") == 2
    assert (lab.stage_cache("s1")[0] / "v3" / "packs" / "00000001.pack").read_text() == "one"
    assert (lab.stage_cache("s2")[0] / "v3" / "packs" / "00000001.pack").read_text() == "two"
    # A slot that moves to another stage takes that stage's cache.
    lab_mod.prepare_cache(lab, a, "s2", cold=False, log=lambda *_: None)
    assert (a.cache / "v3" / "packs" / "00000001.pack").read_text() == "two"


def test_a_new_stage_starts_from_the_newest_stage_cache(fake):
    lab = lab_mod.Lab(fake)
    a, b = lab.slot(0), lab.slot(1)
    for slot in (a, b):
        slot.data.mkdir(parents=True, exist_ok=True)
    lab_mod.prepare_cache(lab, a, "s1", cold=False, log=lambda *_: None)
    (a.cache / "v3" / "packs").mkdir()
    (a.cache / "v3" / "packs" / "00000001.pack").write_text("newest")
    lab_mod.merge_cache(lab, a, clean=True, log=lambda *_: None)
    # s2 is new: its cache is a copy of s1's, which a run put back last, not of MO2's.
    lab_mod.prepare_cache(lab, b, "s2", cold=False, log=lambda *_: None)
    assert (b.cache / "v3" / "packs" / "00000001.pack").read_text() == "newest"


def test_merge_copies_a_pack_appended_through_an_open_handle(fake):
    lab = lab_mod.Lab(fake)
    slot = lab.slot(0)
    slot.data.mkdir(parents=True)
    lab_mod.prepare_cache(lab, slot, "s1", cold=False, log=lambda *_: None)
    pack = slot.cache / "v3" / "packs" / "00000001.pack"
    pack.parent.mkdir()
    pack.write_bytes(b"a" * 1000)
    lab_mod.merge_cache(lab, slot, clean=True, log=lambda *_: None)
    shared_pack = lab.stage_cache("s1")[0] / "v3" / "packs" / "00000001.pack"
    assert shared_pack.read_bytes() == b"a" * 1000
    # A game appends to the slot's copy and writes an index that points past the old end. Its pack handle is still open, so
    # on Windows the folder listing still shows the copy's old size and time.
    with open(pack, "r+b") as handle:
        handle.seek(0, os.SEEK_END)
        handle.write(b"b" * 5000)
        handle.flush()
        (slot.cache / "v3" / "index.a").write_text("points past 1000")
        lab_mod.merge_cache(lab, slot, clean=True, log=lambda *_: None)
    assert (lab.stage_cache("s1")[0] / "v3" / "index.a").read_text() == "points past 1000"
    assert shared_pack.read_bytes() == b"a" * 1000 + b"b" * 5000


def test_a_killed_or_cold_run_keeps_nothing(fake):
    lab = lab_mod.Lab(fake)
    slot = lab.slot(0)
    slot.data.mkdir(parents=True)
    lab_mod.prepare_cache(lab, slot, "s1", cold=False, log=lambda *_: None)
    lab_mod.merge_cache(lab, slot, clean=False, log=lambda *_: None)
    assert slot.state()["cache"] == -1 and lab_mod.cache_generation(lab, "s1") == 1
    lab_mod.prepare_cache(lab, slot, "s1", cold=True, log=lambda *_: None)
    assert not slot.cache.exists()
    lab_mod.merge_cache(lab, slot, clean=True, log=lambda *_: None)
    assert lab_mod.cache_generation(lab, "s1") == 1


def test_mods_on_go_on_top_for_the_run(fake):
    lab = lab_mod.Lab(fake)
    _write(fake.mods / "LOD Output" / "meshes" / "lod.bto", "lod")
    all_mods, mods, plugins_off, plugins_on = runner.mods_for_run(lab, {"mods_off": [], "mods_on": ["LOD Output"]}, log=lambda *_: None)
    assert mods[-1] == "LOD Output" and "LOD Output" in all_mods and plugins_off == [] and plugins_on == []
    with pytest.raises(lab_mod.LabError):
        runner.mods_for_run(lab, {"mods_off": [], "mods_on": ["Missing Mod"]}, log=lambda *_: None)


def plugin(path, masters=(), flags=0):
    """A TES4 plugin header with its MAST subrecords (each followed by its DATA)."""
    body = b"HEDR" + (12).to_bytes(2, "little") + bytes(12)
    for master in masters:
        name = master.encode() + b"\0"
        body += b"MAST" + len(name).to_bytes(2, "little") + name + b"DATA" + (8).to_bytes(2, "little") + bytes(8)
    data = b"TES4" + len(body).to_bytes(4, "little") + flags.to_bytes(4, "little") + bytes(12) + body
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    return path


def test_plugin_header_reads_masters_and_flags(tmp_path):
    assert lab_mod.plugin_header(plugin(tmp_path / "A.esp", ["Skyrim.esm", "Update.esm"])) == (["Skyrim.esm", "Update.esm"], False)
    assert lab_mod.plugin_header(plugin(tmp_path / "B.esp", flags=0x200)) == ([], False)
    assert lab_mod.plugin_header(plugin(tmp_path / "C.esl")) == ([], True)
    (tmp_path / "D.esp").write_text("not a plugin")
    assert lab_mod.plugin_header(tmp_path / "D.esp") == ([], False)


def test_mods_on_plugins_follow_the_profile_in_master_order(fake):
    lab = lab_mod.Lab(fake)
    # Given in the wrong order: the .esp needs the other mod's .esp and a master-flagged .esp, which needs SkyUI's .esp.
    plugin(fake.mods / "Mod B" / "B.esp", ["Skyrim.esm", "A.esp", "Flagged.esp"])
    plugin(fake.mods / "Mod B" / "Flagged.esp", ["Skyrim.esm", "SomeMod.esp"], flags=lab_mod.ESM_FLAG)
    plugin(fake.mods / "Mod A" / "A.esp", ["Skyrim.esm"])
    plugin(fake.mods / "Mod A" / "Light.esl", ["Skyrim.esm"])
    _, mods, _, plugins_on = runner.mods_for_run(lab, {"mods_off": [], "mods_on": ["Mod B", "Mod A"]}, log=lambda *_: None)
    assert mods[-2:] == ["Mod B", "Mod A"]
    assert plugins_on == ["Flagged.esp", "Light.esl", "A.esp", "B.esp"]
    slot = lab.slot(0)
    lab_mod.write_home(fake, slot, {"game": {"save": "autoload"}}, {}, [], runner.set_ini_values, log=lambda *_: None,
                       plugins_on=plugins_on, autoload_save="CSLabCalm")
    lines = (slot.local / "plugins.txt").read_text().splitlines()
    assert lines[-5:] == ["*TerrainHelper.esp", "*Flagged.esp", "*Light.esl", "*A.esp", "*B.esp"]
    # The profile's own plugins.txt is only read.
    assert "Flagged" not in (fake.profile_dir / "plugins.txt").read_text()


def test_mods_on_plugin_needs_its_masters(fake):
    lab = lab_mod.Lab(fake)
    plugin(fake.mods / "Needs SkyUI" / "N.esp", ["Skyrim.esm", "SkyUI_SE.esp"])
    with pytest.raises(lab_mod.LabError, match="SkyUI_SE.esp"):
        runner.mods_for_run(lab, {"mods_off": [], "mods_on": ["Needs SkyUI"]}, log=lambda *_: None)
    # A master in a mod the run turns off is missing too.
    plugin(fake.mods / "Needs Some" / "S.esp", ["SomeMod.esp"])
    runner.mods_for_run(lab, {"mods_off": [], "mods_on": ["Needs Some"]}, log=lambda *_: None)
    with pytest.raises(lab_mod.LabError, match="SomeMod.esp"):
        runner.mods_for_run(lab, {"mods_off": ["Some Mod"], "mods_on": ["Needs Some"]}, log=lambda *_: None)


def test_no_stage_layer_for_a_cs_off_run(fake):
    entries = lab_mod.Lab(fake).data_entries(lab_mod.Lab(fake).enabled_mods(), None)
    assert "skse/plugins/communityshaders.dll" not in entries and "skse/plugins/!cstestlab.dll" in entries


def test_cs_off_run_keeps_the_stage_plugin_only(fake):
    # The profile's plugins.txt enables TerrainHelper.esp and the saves need it, so a cs_off slot keeps the AIO's plugin.
    lab = lab_mod.Lab(fake)
    entries = lab.data_entries(lab.enabled_mods(), "CS AB p35", plugins_only=True)
    assert entries["terrainhelper.esp"].src.endswith(os.path.join("CS AB p35", "TerrainHelper.esp"))
    assert "skse/plugins/communityshaders.dll" not in entries and not any(k.startswith("shaders/") for k in entries)
    assert "skse/plugins/!cstestlab.dll" in entries


def _write(path, text):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text)


def test_mirror_ignores_a_file_gone_since_the_listing(tmp_path, monkeypatch):
    source, target = tmp_path / "source", tmp_path / "target"
    source.mkdir(), target.mkdir()
    (target / "pack.bin.tmp").write_text("x")
    unlink = lab_mod.os.unlink

    def gone(path):
        unlink(path)
        raise FileNotFoundError(path)

    monkeypatch.setattr(lab_mod.os, "unlink", gone)
    assert lab_mod.mirror(source, target, exact=True) == (0, 1)

    def held(path):
        raise PermissionError(path)

    (target / "pack.bin.tmp").write_text("x")
    monkeypatch.setattr(lab_mod.os, "unlink", held)
    with pytest.raises(lab_mod.LabError):
        lab_mod.mirror(source, target, exact=True)
