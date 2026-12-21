import json
import math

import pytest
from conftest import FIXTURES

from cstest import commands, rate
from cstest.schema import load_schema

RUNS = FIXTURES / "rate"


def brute_fisher(a, b, c, d):
    """Fisher's two-sided p by enumerating every table with the table's margins, in exact fractions."""
    from fractions import Fraction

    row1, col1, n = a + b, a + c, a + b + c + d
    probs = {x: Fraction(math.comb(row1, x) * math.comb(n - row1, col1 - x), math.comb(n, col1))
             for x in range(max(0, col1 - (c + d)), min(row1, col1) + 1)}
    return float(sum(q for q in probs.values() if q <= probs[a]))


# Fisher

def test_fisher_reference_value():
    # R: fisher.test(matrix(c(1, 11, 9, 3), 2))$p.value
    assert rate.fisher_p(1, 9, 11, 3) == pytest.approx(0.002759456185220, rel=1e-12)


@pytest.mark.parametrize("table", [(0, 28, 12, 24), (3, 17, 9, 11), (0, 10, 0, 10), (5, 5, 5, 5), (10, 0, 0, 10), (1, 0, 0, 1),
                                   (2, 18, 7, 13), (0, 20, 1, 19), (4, 1, 0, 3)])
def test_fisher_matches_enumeration(table):
    assert rate.fisher_p(*table) == pytest.approx(brute_fisher(*table), rel=1e-9)


def test_fisher_known_tables():
    # [[0, 28], [12, 24]]: only the observed and more extreme tail; worked through by hand from the hypergeometric terms.
    assert rate.fisher_p(0, 28, 12, 24) == pytest.approx(brute_fisher(0, 28, 12, 24))
    assert rate.fisher_p(0, 28, 12, 24) < 0.001
    assert rate.fisher_p(10, 0, 0, 10) == pytest.approx(2 / math.comb(20, 10))


def test_fisher_symmetry():
    for a, b, c, d in [(1, 9, 11, 3), (0, 28, 12, 24), (3, 17, 9, 11)]:
        p = rate.fisher_p(a, b, c, d)
        assert rate.fisher_p(c, d, a, b) == pytest.approx(p)  # rows swapped
        assert rate.fisher_p(b, a, d, c) == pytest.approx(p)  # columns swapped
        assert rate.fisher_p(a, c, b, d) == pytest.approx(p)  # transposed


def test_fisher_extremes():
    assert rate.fisher_p(0, 0, 0, 0) == 1.0
    assert rate.fisher_p(0, 5, 0, 5) == 1.0  # no events on either side
    assert rate.fisher_p(5, 0, 5, 0) == 1.0
    assert rate.fisher_p(0, 0, 3, 4) == 1.0  # an empty side
    assert rate.fisher_p(1, 0, 0, 1) == 1.0


def test_runs_to_reach():
    assert rate.runs_to_reach(2, 10, 2, 10) is None  # equal rates
    assert rate.runs_to_reach(0, 0, 2, 10) is None  # a side with no runs
    assert rate.runs_to_reach(10, 10, 0, 10) == 10  # already there
    target = rate.runs_to_reach(3, 10, 0, 10)
    x = round(0.3 * target)
    assert rate.fisher_p(x, target - x, 0, target) < 0.01
    x = round(0.3 * (target - 1))
    assert rate.fisher_p(x, target - 1 - x, 0, target - 1) >= 0.01
    assert rate.runs_to_reach(51, 100, 50, 100, cap=200) is None  # past the cap


# Schedule and assignments

def test_schedule_alternates():
    assert rate.schedule(3) == ["condition", "control"] * 3
    assert rate.schedule(2, first="control") == ["control", "condition", "control", "condition"]
    assert rate.schedule(0) == []


def test_split_assignments():
    assert rate.split_assignments("") == []
    assert rate.split_assignments("  ") == []
    assert rate.split_assignments("A=1,b.c=2 D=x") == ["A=1", "b.c=2", "D=x"]
    assert rate.split_assignments("A=1 , B=2") == ["A=1", "B=2"]
    # A piece without "=" continues the value before it.
    assert rate.split_assignments("ORG_FRAME_PLACEMENT_EXCLUDE_NAMES=LensFlare,Bloom,ORG_FRAME_PLACEMENT_PAD=64") == [
        "ORG_FRAME_PLACEMENT_EXCLUDE_NAMES=LensFlare,Bloom", "ORG_FRAME_PLACEMENT_PAD=64"]
    with pytest.raises(ValueError):
        rate.split_assignments("justaword")
    with pytest.raises(ValueError):
        rate.split_assignments("=1")


def test_to_set_maps_switches():
    schema = load_schema()
    # A switch with a typed key goes to the key, so a config file's value for it is replaced instead of clashing.
    assert rate.to_set("ORG_FRAME_PLACEMENT=0", schema) == "org.frame_placement=false"
    assert rate.to_set("ORG_FRAME_PLACEMENT_LOG=1", schema) == "org.frame_placement_log=true"
    # Any other switch is an [env] line, its value a string.
    assert rate.to_set("ORG_FRAME_PLACEMENT_EXCLUDE_NAMES=LensFlare", schema) == 'env.ORG_FRAME_PLACEMENT_EXCLUDE_NAMES="LensFlare"'
    assert rate.to_set("ORG_FRAME_PLACEMENT_PAD=64", None) == 'env.ORG_FRAME_PLACEMENT_PAD="64"'
    # Config keys pass through.
    assert rate.to_set("dclf.cull=frustum", schema) == "dclf.cull=frustum"
    assert rate.to_set("run.timeout_s=120", schema) == "run.timeout_s=120"


def test_parse_side():
    assert rate.parse_side("", None) == ([], [])
    written, sets = rate.parse_side("ORG_FRAME_PLACEMENT_PAD=64 run.timeout_s=120", None)
    assert written == ["ORG_FRAME_PLACEMENT_PAD=64", "run.timeout_s=120"]
    assert sets == ['env.ORG_FRAME_PLACEMENT_PAD="64"', "run.timeout_s=120"]


def test_env_set_reaches_the_contract():
    from cstest.config import resolve

    schema = load_schema()
    _, sets = rate.parse_side("DXVK_HUD=fps,ORG_FRAME_PLACEMENT=0", schema)
    contract, _ = resolve("base", sets, schema=schema)
    assert contract["env"]["DXVK_HUD"] == "fps"
    assert contract["env"]["ORG_FRAME_PLACEMENT"] == "0"


# Scoring

def scored(outcome, name):
    run_dir = RUNS / name
    return rate.score(outcome, rate.read_result(run_dir), run_dir)[0]


@pytest.mark.parametrize("name,expected", [
    ("passed", rate.NO_EVENT),
    ("watchdog-armed", rate.NO_EVENT),  # the watchdog's startup [HANG] line is not a hang
    ("game-hang", rate.EVENT),
    ("harness-stall", rate.EVENT),
    ("present-stall", rate.EVENT),  # passed, but the hang watchdog wrote a report
    ("device-lost", rate.EVENT),
    ("crash-removed", rate.EVENT),  # a crash whose log names DXGI_ERROR_DEVICE_HUNG
    ("crashed", rate.NO_EVENT),
    ("inconclusive", rate.NO_EVENT),
    ("never-launched", rate.VOID),
])
def test_score_hang(name, expected):
    assert scored("hang", name) == expected


@pytest.mark.parametrize("name,expected", [
    ("passed", rate.NO_EVENT),
    ("present-stall", rate.NO_EVENT),
    ("game-hang", rate.EVENT),
    ("crashed", rate.EVENT),
    ("inconclusive", rate.VOID),
    ("never-launched", rate.VOID),
])
def test_score_fail(name, expected):
    assert scored("fail", name) == expected


def test_score_line():
    assert scored("line:887A0006", "crash-removed") == rate.EVENT
    assert scored("line:887A0006", "passed") == rate.NO_EVENT
    assert scored(r"line:\[HANG\]", "present-stall") == rate.EVENT
    assert scored("line:anything", "never-launched") == rate.VOID


def test_score_without_a_folder():
    # runner.run returns a bare dict, with no run folder, when it could not start.
    assert rate.score("hang", {"outcome": "not-run", "reason": "every lab slot is busy"})[0] == rate.VOID
    assert rate.score("hang", {"outcome": "config-error"})[0] == rate.VOID
    assert rate.score("hang", {})[0] == rate.VOID
    assert rate.score("fail", {"outcome": "crashed", "reason": "x"})[0] == rate.EVENT


def test_parse_outcome():
    assert rate.parse_outcome("hang") == ("hang", None)
    assert rate.parse_outcome("line:a+b")[1].pattern == "a+b"
    for bad in ("hung", "line:", "line:("):
        with pytest.raises(ValueError):
            rate.parse_outcome(bad)


# The command, with a fake run

def test_rate_command_alternates_and_writes_summary(fake):
    order = []
    plan = {"cond": ["game-hang", "game-hang", "never-launched", "game-hang"], "ctrl": ["passed", "passed", "passed"]}

    def fake_run(paths, spec, sets, label, **kwargs):
        side = label.rsplit("-", 1)[1]
        order.append((side, list(sets)))
        name = plan[side].pop(0)
        target = paths.runs / f"{label}-{name}"
        target.mkdir(parents=True)
        for f in (RUNS / name).iterdir():
            (target / f.name).write_bytes(f.read_bytes())
        result = rate.read_result(target)
        result["run_id"] = target.name
        return result

    lines = []
    summary = commands.rate(fake, "base", "ORG_FRAME_PLACEMENT_PAD=64", "", n=3, outcome="hang", label="t", log=lines.append, run_fn=fake_run)
    assert [side for side, _ in order] == ["cond", "ctrl", "cond", "ctrl", "cond", "ctrl"]
    assert order[0][1] == ['env.ORG_FRAME_PLACEMENT_PAD="64"'] and order[1][1] == []
    assert (summary["condition"]["events"], summary["condition"]["runs"]) == (2, 2)  # the never-launched run is void
    assert (summary["control"]["events"], summary["control"]["runs"]) == (0, 3)
    assert summary["void"] == 1
    assert summary["p"] == pytest.approx(rate.fisher_p(2, 0, 0, 3))
    saved = json.loads((fake.runs / "rate-t.json").read_text())
    assert len(saved["runs"]) == 6 and saved["runs"][4]["scored"] == "void"
    assert sum(1 for line in lines if line.startswith("[rate]")) == 6


def test_rate_command_stops_at_p_and_on_not_run(fake):
    def always(outcome):
        def fake_run(paths, spec, sets, label, **kwargs):
            side = label.rsplit("-", 1)[1]
            return {"outcome": outcome if side == "cond" else "passed", "reason": ""}
        return fake_run

    summary = commands.rate(fake, "base", "A_B=1", "", n=20, outcome="fail", stop_at_p=0.01, label="s", log=lambda *_: None,
                            run_fn=always("crashed"))
    assert summary["stopped"].startswith("p ")
    assert summary["p"] < 0.01 and summary["condition"]["runs"] < 20

    summary = commands.rate(fake, "base", "A_B=1", "", n=5, label="nr", log=lambda *_: None, run_fn=always("not-run"))
    assert summary["stopped"].startswith("run 1 was not-run") and len(summary["runs"]) == 1


def test_rate_dry_run_plans_without_running(fake):
    lines = []

    def no_run(*args, **kwargs):
        raise AssertionError("a dry run launched a game")

    summary = commands.rate(fake, "base", "DXVK_HUD=fps", "org.frame_placement=false", n=2, first="control", dry_run=True,
                            stage="x", log=lines.append, run_fn=no_run)
    assert [p["side"] for p in summary["plan"]] == ["control", "condition", "control", "condition"]
    assert any("env.DXVK_HUD" in line for line in lines)
    assert not fake.runs.exists() or not list(fake.runs.glob("rate-*.json"))


# Busy runs: other processes saturated the CPUs, so a hang run says nothing either way

def test_score_busy_hang_runs():
    busy = {"outcome": "passed", "cpu_load": {"saturated_s": 0.5}}
    quiet = {"outcome": "passed", "cpu_load": {"saturated_s": 0.4}}
    assert rate.score("hang", busy)[0] == rate.BUSY
    assert rate.score("hang", {**busy, "outcome": "hang"})[0] == rate.BUSY
    assert rate.score("hang", quiet)[0] == rate.NO_EVENT
    assert rate.score("hang", busy, busy_s=1.0)[0] == rate.NO_EVENT
    assert rate.score("hang", busy, busy_s=None)[0] == rate.NO_EVENT
    assert rate.score("fail", {**busy, "outcome": "crashed"})[0] == rate.EVENT  # only hang outcomes are judged busy
    assert rate.score("hang", {"outcome": "never-launched", "cpu_load": {"saturated_s": 9}})[0] == rate.VOID


def test_rate_command_runs_a_busy_side_again(fake):
    order = []
    loads = iter([3.0, 0.0, 0.0, 0.0, 0.0])

    def fake_run(paths, spec, sets, label, **kwargs):
        side = label.rsplit("-", 1)[1]
        order.append(side)
        return {"outcome": "passed", "reason": "", "cpu_load": {"saturated_s": next(loads)}}

    lines = []
    summary = commands.rate(fake, "base", "A_B=1", "", n=2, label="b", log=lines.append, run_fn=fake_run)
    assert order == ["cond", "cond", "ctrl", "cond", "ctrl"]
    assert summary["condition"]["runs"] == 2 and summary["control"]["runs"] == 2
    assert summary["busy"] == {"condition": 1, "control": 0}
    assert any(line.startswith("busy (left out") for line in lines)
