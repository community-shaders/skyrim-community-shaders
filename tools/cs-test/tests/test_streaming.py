from cstest import streaming

LINES = """[I] [TextureStreaming] 622 textures (584 with windows, 0 pinned, 0 full for native draws), 109 MiB resident, 102 MiB wanted, of 1239 MiB; {built} windows built ({up} upgrades, {down} downgrades, 39 under pressure asked), 1076 MiB read, 2605 notes, 33116 feedback reports (21839 finer than distance), 0 failed, 0 bound before their base, 0 needed their storage, 690 left to the engine
[I] [TextureStreaming] target 4300 of budget 5376 MiB (card 15977, driver 5376): {used} used, {spilled} of it in system memory, 2987 not windows (961 outside DXVK), 1205 allowed for windows, {wanted} wanted, 80 of that on screen; pulled back {distance} mips by distance, {visible} on screen
"""


def sample(built=100, up=10, down=10, used=4000, spilled=0, wanted=102, distance="0.00", visible="0.00"):
    return LINES.format(built=built, up=up, down=down, used=used, spilled=spilled, wanted=wanted, distance=distance, visible=visible)


def test_check_expect():
    assert streaming.check_expect({"settled": [1], "max_over": 64, "returns": [[1, 2]]}) == ""
    assert "unknown key" in streaming.check_expect({"rested": [1]})
    assert "needs one of" in streaming.check_expect({"still": [[1, 2]]})
    assert "earlier first" in streaming.check_expect({"returns": [[2, 1]]})


def test_samples():
    found = streaming.samples(sample(built=7) + "noise\n" + sample(used=4400, visible="0.50"))
    assert [s["built"] for s in found] == [7, 100]
    assert found[1]["used"] == 4400 and found[1]["visible"] == 0.5 and found[0]["target"] == 4300


def test_limits():
    found = streaming.samples(sample() + sample(built=130, up=40, down=31, used=4400, spilled=90, visible="1.25") + sample(built=131, distance="3.00", wanted=60))
    expect = {"settled": [2], "max_over": 64, "max_spilled": 64, "max_visible": 1}
    assert len(streaming.evaluate(expect, found, {})) == 3
    assert streaming.evaluate({"settled": [1], "max_over": 0, "max_visible": 0}, found, {}) == []
    assert "30 upgrades and 21 downgrades" in streaming.evaluate({"still": [[1, 2]], "still_windows": 8}, found, {})[0]
    assert streaming.evaluate({"still": [[1, 3]], "still_windows": 0}, found, {}) == []
    assert len(streaming.evaluate({"returns": [[1, 3]]}, found, {})) == 2
    assert streaming.evaluate({"tight": [2], "max_spilled": 100}, found, {}) == []
    assert "of a budget of 5376" in streaming.evaluate({"tight": [1]}, streaming.samples(sample(used=5400)), {})[0]
    assert "the run took 3" in streaming.evaluate({"settled": [4], "max_over": 0}, found, {})[0]


def test_dump(tmp_path):
    (tmp_path / "CommunityShaders.log").write_text(sample())
    (tmp_path / "texture-end.tsv").write_text("path\tvisible\tresidentSide\twantedSide\na.dds\t-8.5\t256\t1024\nb.dds\tinf\t16\t1024\nc.dds\t-9\t512\t512\n")
    result = streaming.check_run({"streaming": {"max_behind": 0}}, tmp_path, "CommunityShaders.log")
    assert result["behind"] == {"end": 1} and "a.dds 256 of 1024" in result["failures"][0]
    assert streaming.check_run({"streaming": {"max_behind": 1}}, tmp_path, "CommunityShaders.log")["failures"] == []
    assert streaming.check_run({}, tmp_path, "CommunityShaders.log") == {"checked": False, "failures": []}
