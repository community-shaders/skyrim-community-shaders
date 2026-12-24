"""The shader cache around a run: what a stopped run leaves, which cache a slot starts from, and the record of both."""

import json

import pytest
from test_runner import game  # noqa: F401  (a fixture)

from cstest import lab as lab_mod, runner, stage as stage_mod

QUIET = {"log": lambda *_: None}


def compile_shader(slot, name="00000001.pack", text="new"):
    pack = slot.cache / "v3" / "packs" / name
    pack.parent.mkdir(exist_ok=True)
    pack.write_text(text)
    (slot.cache / "v3" / "index.a").write_text(f"points at {name}")


def shared_pack(lab, stage, name="00000001.pack"):
    return lab.stage_cache(stage)[0] / "v3" / "packs" / name


@pytest.fixture
def lab(fake):
    made = lab_mod.Lab(fake)
    for number in (0, 1):
        made.slot(number).data.mkdir(parents=True)
    return made


def record(lab, run):
    return json.loads((lab.paths.runs / run / lab_mod.CACHE_RECORD).read_text())


def test_the_next_run_puts_back_what_a_killed_cs_test_left(lab):
    slot = lab.slot(0)
    (lab.paths.runs / "r1").mkdir(parents=True)
    lab_mod.prepare_cache(lab, slot, "s1", cold=False, run="r1", **QUIET)
    compile_shader(slot)
    (slot.cache / "v3" / "pipelines.bin.tmp").write_text("half")
    # Its cs-test is killed here. The slot's next run is on another stage, which is seeded from what was put back.
    start = lab_mod.prepare_cache(lab, slot, "s2", cold=False, run="r2", **QUIET)
    assert start["recovered"]["run"] == "r1" and start["recovered"]["kept"]
    assert shared_pack(lab, "s1").read_text() == "new" and shared_pack(lab, "s2").exists()
    assert not list(lab.caches.rglob("*.tmp"))
    assert record(lab, "r1")["end"]["generation_after"] == 2


def test_a_killed_cs_tests_cache_follows_the_generation_rule(lab):
    a, b = lab.slot(0), lab.slot(1)
    lab_mod.prepare_cache(lab, a, "s1", cold=False, run="r1", **QUIET)
    lab_mod.prepare_cache(lab, b, "s1", cold=False, run="r2", **QUIET)
    compile_shader(a, text="killed")
    compile_shader(b, text="finished")
    lab_mod.merge_cache(lab, b, clean=True, **QUIET)
    start = lab_mod.prepare_cache(lab, a, "s1", cold=False, run="r3", **QUIET)
    assert not start["recovered"]["kept"] and "r2" in start["recovered"]["reason"]
    assert shared_pack(lab, "s1").read_text() == "finished" == (a.cache / "v3" / "packs" / "00000001.pack").read_text()


def test_a_killed_private_run_leaves_nothing(lab):
    slot = lab.slot(0)
    lab_mod.prepare_cache(lab, slot, "s1", cold=False, run="r1", keep=False, **QUIET)
    compile_shader(slot)
    start = lab_mod.prepare_cache(lab, slot, "s1", cold=False, run="r2", **QUIET)
    assert start["action"] == "copied" and not (slot.cache / "v3" / "packs" / "00000001.pack").exists()
    assert not shared_pack(lab, "s1").exists()


def test_a_put_back_stopped_halfway_stays_readable_and_is_finished_later(lab, monkeypatch):
    a, b = lab.slot(0), lab.slot(1)
    lab_mod.prepare_cache(lab, a, "s1", cold=False, run="r1", **QUIET)
    lab_mod.prepare_cache(lab, b, "s1", cold=False, run="r2", **QUIET)
    compile_shader(a)
    real = lab_mod.replace

    def stopped(src, dst, mode):
        if lab_mod.is_store_index(str(dst).replace("\\", "/").lower()):
            raise KeyboardInterrupt
        real(src, dst, mode)

    monkeypatch.setattr(lab_mod, "replace", stopped)
    with pytest.raises(KeyboardInterrupt):
        lab_mod.merge_cache(lab, a, clean=True, **QUIET)
    monkeypatch.setattr(lab_mod, "replace", real)
    # The pack is there, and the index is still the old one, which does not need it.
    index = lab.stage_cache("s1")[0] / "v3" / "index.a"
    assert shared_pack(lab, "s1").read_text() == "new" and index.read_text() == "original"
    # A run that started from the old cache does not put its own over it.
    assert not lab_mod.merge_cache(lab, b, clean=True, **QUIET)["kept"]
    assert lab_mod.prepare_cache(lab, a, "s1", cold=False, run="r3", **QUIET)["recovered"]["kept"]
    assert index.read_text() == "points at 00000001.pack"


def test_a_cache_written_by_hand_is_noticed(lab):
    slot = lab.slot(0)
    lab_mod.prepare_cache(lab, slot, "s1", cold=False, run="r1", **QUIET)
    compile_shader(slot)
    lab_mod.merge_cache(lab, slot, clean=True, **QUIET)
    shared, state = lab.stage_cache("s1")
    # Someone copies another cache over the stage's and writes the generation the slot happens to hold.
    shared_pack(lab, "s1").write_text("by hand")
    state.write_text('{"generation": 2}')
    start = lab_mod.prepare_cache(lab, slot, "s1", cold=False, run="r2", **QUIET)
    assert start["action"] == "copied" and "names no run" in start["note"]
    assert (slot.cache / "v3" / "packs" / "00000001.pack").read_text() == "by hand"


def test_the_record_names_the_seed_and_the_reuse(lab):
    slot = lab.slot(0)
    first = lab_mod.prepare_cache(lab, slot, "s1", cold=False, run="r1", **QUIET)
    assert first["seed"]["from"].endswith("ShaderCache") and "MO2" in first["seed"]["reason"] and first["seed"]["copied"] == 1
    end = lab_mod.merge_cache(lab, slot, clean=True, **QUIET)
    assert end["kept"] and end["generation_before"] == end["generation_after"] == 1
    assert lab_mod.prepare_cache(lab, slot, "s1", cold=False, run="r2", **QUIET)["action"] == "reused"
    lab_mod.merge_cache(lab, slot, clean=True, **QUIET)
    second = lab_mod.prepare_cache(lab, slot, "s2", cold=False, run="r3", **QUIET)
    assert second["seed"]["from"].endswith("s1") and "put back last" in second["seed"]["reason"]
    assert second["reason"] == "the slot held stage s1's"


@pytest.mark.parametrize("mode", ["warm", "private", "cold"])
def test_a_run_stopped_while_compiling(fake, game, monkeypatch, mode):  # noqa: F811
    game.status_name = "compiling"
    game.exit_after_outcome = False
    launch = game.launch

    def launch_and_compile(slot, **more):
        launch(slot, **more)
        (slot.cache / "v3").mkdir(parents=True, exist_ok=True)
        compile_shader(slot)

    monkeypatch.setattr(lab_mod, "launch", launch_and_compile)
    sets = ["run.timeout_s=0", f"build.shader_cache={mode}"]
    result = runner.run(fake, "native-vulkan+quick", sets, stage="p35", **QUIET)
    assert result["outcome"] == "timeout", result["reason"]
    assert game.stopped == [111]
    saved = record(lab_mod.Lab(fake), result["run_id"])
    assert saved == result["shader_cache"] and saved["mode"] == mode
    assert saved["end"]["kept"] == (mode == "warm") and saved["end"]["reason"]
    assert shared_pack(lab_mod.Lab(fake), "p35").exists() == (mode == "warm")


def upstream_stage(lab, stage):
    plugins = lab.paths.mods / f"CS AB {stage}" / "SKSE" / "Plugins"
    plugins.mkdir(parents=True)
    (plugins / "CommunityShaders.dll").write_text("upstream")


def our_stage(lab, stage):
    (lab.paths.mods / f"CS AB {stage}" / lab_mod.CACHE_FOLDER / "pack").mkdir(parents=True)


def test_an_upstream_build_and_ours_keep_their_own_caches(lab):
    """One slot switches between the two. Upstream's deletes what it does not know in Data/ShaderCache."""
    slot = lab.slot(0)
    our_stage(lab, "ours")
    our_stage(lab, "later")
    upstream_stage(lab, "up")
    lab_mod.prepare_cache(lab, slot, "ours", cold=False, run="r1", **QUIET)
    assert slot.cache.name == "ShaderCacheORG"
    compile_shader(slot, text="ours")
    lab_mod.merge_cache(lab, slot, clean=True, **QUIET)

    start = lab_mod.prepare_cache(lab, slot, "up", cold=False, run="r2", **QUIET)
    assert start["seed"]["from"] == "" and slot.cache.name == "ShaderCache"
    assert not (slot.cache / "v3").exists()
    (slot.cache / "ContentStore").mkdir(parents=True)
    (slot.cache / "ContentStore" / "a.bin").write_text("upstream's")
    assert (slot.data / "ShaderCacheORG" / "v3" / "packs" / "00000001.pack").read_text() == "ours"
    lab_mod.merge_cache(lab, slot, clean=True, **QUIET)

    # Upstream's was put back last, and a new stage of ours still starts from ours.
    start = lab_mod.prepare_cache(lab, slot, "later", cold=False, run="r3", **QUIET)
    assert start["seed"]["from"].endswith("ours") and shared_pack(lab, "later").read_text() == "ours"
    assert (lab.stage_cache("up")[0] / "ContentStore" / "a.bin").read_text() == "upstream's"


def test_a_killed_runs_cache_goes_back_from_its_own_folder(lab):
    slot = lab.slot(0)
    our_stage(lab, "ours")
    lab_mod.prepare_cache(lab, slot, "ours", cold=False, run="r1", **QUIET)
    compile_shader(slot, text="killed")
    # The next stage caches in the other folder.
    start = lab_mod.prepare_cache(lab, slot, "s2", cold=False, run="r2", **QUIET)
    assert start["recovered"]["kept"] and shared_pack(lab, "ours").read_text() == "killed"


def test_a_restage_from_another_revision_changes_the_cache_folder(lab, tmp_path):
    mod = lab.paths.mods / "CS AB s"
    for revision, folder in (("old", "ShaderCache"), ("new", "ShaderCacheORG")):
        pack = tmp_path / revision / "package" / folder / "pack"
        pack.mkdir(parents=True)
        (pack / "list.txt").write_text(revision)
    for revision, folder in (("old", "ShaderCache"), ("new", "ShaderCacheORG"), ("old", "ShaderCache")):
        stage_mod.stage_cache_lists(tmp_path / revision, mod)
        assert lab_mod.cache_folder(lab, "s") == folder and not lab_mod.foreign_build(lab, "s")


@pytest.mark.parametrize("cold", [False, True])
def test_a_builds_shipped_cache_files_reach_the_slot_and_stay_out_of_the_shared_cache(lab, cold):
    slot = lab.slot(0)
    pack = lab.paths.mods / "CS AB s1" / lab_mod.CACHE_FOLDER / "pack"
    (pack / "shaders" / "1").mkdir(parents=True)
    (pack / "shaders" / "1" / "index.a").write_text("shipped")
    lab_mod.prepare_cache(lab, slot, "s1", cold=cold, run="r1", **QUIET)
    lab_mod.place_pack(lab, slot, "s1", **QUIET)
    assert (slot.cache / "pack" / "shaders" / "1" / "index.a").read_text() == "shipped"
    (slot.cache / "v3" / "packs").mkdir(parents=True, exist_ok=True)
    compile_shader(slot)
    lab_mod.merge_cache(lab, slot, clean=True, **QUIET)
    assert not list(lab.caches.rglob("pack"))
    assert shared_pack(lab, "s1").exists() is not cold
