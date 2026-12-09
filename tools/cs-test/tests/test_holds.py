"""The timing hold and the roster (holds.py), and a timing run's own hold (runner.py)."""

import json

import pytest
from test_runner import game  # noqa: F401 - the fake game fixture

from cstest import cli, holds, runner


class Clock:
    def __init__(self, t=1_800_000_000.0):
        self.t = t

    def __call__(self):
        return self.t

    def sleep(self, seconds):
        self.t += seconds


def live(pid):
    return True


def dead(pid):
    return False


def test_take_refuses_another_owner_and_renews_its_own(fake):
    clock = Clock()
    hold = holds.take(fake, "lead-a", 10, "perf-taa x3", clock=clock)
    assert hold["owner"] == "lead-a" and holds.hold_path(fake) == fake.root / "lab" / "hold.json"
    with pytest.raises(holds.HoldError, match="held by lead-a until"):
        holds.take(fake, "lead-b", 10, clock=clock)
    clock.t += 300
    renewed = holds.take(fake, "lead-a", 10, clock=clock)
    assert renewed["started"] == hold["started"] and renewed["expires"] > hold["expires"]


def test_minutes_are_capped_at_an_hour(fake):
    clock = Clock()
    hold = holds.take(fake, "lead-a", 500, clock=clock)
    assert holds._seconds(hold["expires"]) - clock() == 60 * 60


def test_an_expired_hold_counts_as_released(fake):
    clock = Clock()
    holds.take(fake, "lead-a", 5, clock=clock)
    clock.t += 5 * 60
    assert holds.current(fake, clock=clock)["hold"] is None
    assert holds.take(fake, "lead-b", 5, clock=clock)["owner"] == "lead-b"


def test_a_dead_owner_process_releases_the_hold(fake):
    clock = Clock()
    holds.take(fake, "lead-a", 30, pid=4242, alive=live, clock=clock)
    assert holds.current(fake, alive=live, clock=clock)["hold"]["owner"] == "lead-a"
    assert holds.current(fake, alive=dead, clock=clock)["hold"] is None
    assert holds.take(fake, "lead-b", 5, alive=dead, clock=clock)["owner"] == "lead-b"


def test_release(fake):
    holds.take(fake, "lead-a", 5)
    assert not holds.release(fake, "lead-b")
    assert holds.current(fake)["hold"]["owner"] == "lead-a"
    assert holds.release(fake, "lead-a")
    assert holds.current(fake)["hold"] is None


def test_a_broken_hold_file_is_no_hold(fake):
    holds.hold_path(fake).parent.mkdir(parents=True)
    holds.hold_path(fake).write_text("{not json")
    assert holds.current(fake)["hold"] is None
    assert holds.take(fake, "lead-a", 5)["owner"] == "lead-a"


def test_wait_returns_when_the_hold_ends_and_queues_meanwhile(fake):
    clock = Clock()
    holds.take(fake, "lead-a", 3, "timing", clock=clock)
    said, queues = [], []

    def sleep(seconds):
        queues.append([w["owner"] for w in holds.current(fake, clock=clock)["queue"]])
        clock.sleep(seconds)

    assert holds.wait(fake, "builder", "build", log=said.append, clock=clock, sleep=sleep, poll_s=30, say_every_s=60)
    # Three minutes of waiting at 30 s polls: said once a minute, queued the whole time, gone from the queue after.
    assert len(said) == 3 and all("held by lead-a" in line for line in said)
    assert queues and all(q == ["builder"] for q in queues)
    assert holds.current(fake, clock=clock)["queue"] == []


def test_wait_gives_up_after_max_s_and_its_own_hold_does_not_block(fake):
    clock = Clock()
    holds.take(fake, "lead-a", 30, clock=clock)
    assert not holds.wait(fake, "builder", max_s=60, log=lambda *_: None, clock=clock, sleep=clock.sleep, poll_s=10)
    assert holds.wait(fake, "lead-a", max_s=0, log=lambda *_: None, clock=clock, sleep=clock.sleep)


def test_roster_and_a_finished_lead_takes_no_hold(fake):
    holds.roster_set(fake, "lead-a", "active", "perf of the fog pass")
    holds.roster_set(fake, "lead-b", "finished", "done 11-30")
    holds.roster_set(fake, "lead-a", "active", "fog, round 2")
    assert holds.roster(fake) == [("lead-b", "finished", "done 11-30"), ("lead-a", "active", "fog, round 2")]
    assert holds.roster_path(fake) == fake.root / "lab" / "active-leads.txt"
    with pytest.raises(holds.HoldError, match="finished"):
        holds.take(fake, "lead-b", 5)
    assert holds.take(fake, "lead-a", 5)["owner"] == "lead-a"
    with pytest.raises(holds.HoldError):
        holds.roster_set(fake, "lead-c", "sleeping")


def test_cli_hold_and_roster(fake, monkeypatch, capsys):
    monkeypatch.setattr(cli, "default_paths", lambda: fake)
    assert cli.main(["hold", "take", "--owner", "lead-a", "--minutes", "90", "--reason", "perf"]) == 0
    assert cli.main(["hold", "take", "--owner", "lead-b", "--minutes", "5"]) == 2
    assert "held by lead-a" in capsys.readouterr().out
    assert cli.main(["hold", "status"]) == 0
    assert "Hold: lead-a" in capsys.readouterr().out
    assert cli.main(["hold", "release", "--owner", "lead-a"]) == 0
    assert cli.main(["hold", "release", "--owner", "lead-a"]) == 1
    assert cli.main(["roster", "set", "lead-b", "finished", "merged"]) == 0
    assert cli.main(["hold", "take", "--owner", "lead-b", "--minutes", "5"]) == 2
    capsys.readouterr()
    assert cli.main(["roster"]) == 0
    assert "lead-b  finished  merged" in capsys.readouterr().out


# A timing run's own hold.

def test_a_timing_run_takes_and_releases_a_hold(fake, game, monkeypatch):  # noqa: F811
    seen = []
    real_launch = game.launch

    def launch(slot, log=print, affinity=0, env_extra=None):
        seen.append(holds.current(fake)["hold"])
        real_launch(slot, log, affinity)

    monkeypatch.setattr(runner.lab_mod, "launch", launch)
    result = runner.run(fake, "guest+quick", ["run.timing=true"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "passed", result["reason"]
    assert seen[0]["owner"] == "p35" and seen[0]["pid"]
    assert holds.current(fake)["hold"] is None


def test_a_timing_run_uses_the_callers_hold(fake, game):  # noqa: F811
    holds.take(fake, "lead-a", 30, "perf block")
    result = runner.run(fake, "guest+quick", ["run.timing=true"], stage="p35", log=lambda *_: None, hold_owner="lead-a")
    assert result["outcome"] == "passed", result["reason"]
    # The caller's hold stays.
    assert holds.current(fake)["hold"]["reason"] == "perf block"


def test_a_timing_run_waits_for_another_owner(fake, game):  # noqa: F811
    holds.take(fake, "lead-a", 30)
    result = runner.run(fake, "guest+quick", ["run.timing=true"], stage="p35", log=lambda *_: None)
    assert result["outcome"] == "not-run" and "held by lead-a" in result["reason"]
    assert game.seen_test_file is None
    # Non-timing runs and --no-hold ignore holds.
    assert runner.run(fake, "guest+quick", [], stage="p35", log=lambda *_: None)["outcome"] == "passed"
    assert runner.run(fake, "guest+quick", ["run.timing=true"], stage="p35", log=lambda *_: None, use_hold=False)["outcome"] == "passed"
    assert holds.current(fake)["hold"]["owner"] == "lead-a"


def test_the_timing_configs_are_timing_runs():
    for name in ("perf-taa", "native-perf-taa", "pacing", "sched-census", "crowd-anim", "judder-walk", "cadence-still", "stall-walk"):
        _, harness, _ = runner.resolve_with_diff(name, [], stage="x")
        assert harness["timing"], name
    _, harness, _ = runner.resolve_with_diff("guest+quick", [], stage="x")
    assert not harness["timing"]


def test_the_hold_file_is_json(fake):
    holds.take(fake, "lead-a", 5, "r")
    data = json.loads(holds.hold_path(fake).read_text())
    assert set(data) == {"hold", "queue"} and data["hold"]["reason"] == "r"
