"""collect.gpu_ledger: the ledger's findings in a run's log."""
from cstest import collect


def write(tmp_path, lines):
    path = tmp_path / "CommunityShaders.log"
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return path


def test_counts_come_from_the_last_stats_line(tmp_path):
    log = write(tmp_path, [
        "[17:37:05.068] [1] [I] [GPULEDGER] level 2 (checks on), history 64 submissions per queue",
        "[17:37:15.982] [2] [C] [GPULEDGER] created over in-flight bytes #1: 'A' 0x1 placed at 0x2 [0, 256) over bytes ...",
        "[17:37:15.990] [2] [I] [GPULEDGER] stats: 9 submissions, 18 stamps, 12 uses checked, 1 findings [1,0,0,0,0,0,0], 0 stale bakes; tap 1.0 ms, checks 1.0 ms in total",
        "[17:37:16.000] [2] [C] [GPULEDGER] created over in-flight bytes #2: 'B' 0x3 placed at 0x2 [0, 256) over bytes ...",
        "[17:37:16.500] [2] [I] [GPULEDGER] stats: 9 submissions, 18 stamps, 12 uses checked, 3 findings [2,0,0,0,0,1,0], 0 stale bakes; tap 1.0 ms, checks 1.0 ms in total",
    ])
    found = collect.gpu_ledger(log)
    assert found["total"] == 3
    assert found["counts"]["created-in-flight"] == 2 and found["counts"]["freed-in-flight"] == 1
    assert len(found["findings"]) == 2
    assert collect.gpu_ledger_text(found) == "GPU ledger: 2 created-in-flight, 1 freed-in-flight"


def test_finding_lines_count_without_stats(tmp_path):
    log = write(tmp_path, [
        "[17:37:05.068] [1] [I] [GPULEDGER] level 2 (checks on), history 64 submissions per queue",
        "[17:37:15.982] [2] [C] [GPULEDGER] freed while in flight #4: heap 0x4 freed while ...",
        "[17:37:15.983] [2] [C] [GPULEDGER] finding: freed while in flight report written to X (0 stuck lists)",
    ])
    found = collect.gpu_ledger(log)
    assert found["total"] == 4 and found["logged"] == {"freed while in flight": 4}


def test_quiet_ledger_and_no_ledger(tmp_path):
    quiet = collect.gpu_ledger(write(tmp_path, ["[1] [I] [GPULEDGER] level 1, history 64 submissions per queue"]))
    assert quiet["total"] == 0 and collect.gpu_ledger_text(quiet) == ""
    assert collect.gpu_ledger(write(tmp_path, ["[1] [I] nothing"])) == {}


def test_a_build_without_the_ledger_says_so(tmp_path):
    log = write(tmp_path, ["[1] [I] nothing"])
    assert collect.gpu_ledger_text(collect.gpu_ledger(log, expected=True)) == "no GPU ledger in this build (CS_GPU_LEDGER is off)"
    assert collect.gpu_ledger_text(collect.gpu_ledger(log)) == ""


def test_the_self_test_is_named(tmp_path):
    found = collect.gpu_ledger(write(tmp_path, [
        "[1] [C] [GPULEDGER] stale bake #1: list 'GpuLedger self-test' ...",
        "[1] [C] [GPULEDGER] the self-test found 6 of 7 kinds of mistakes; missed: stale contents",
    ]))
    assert found["total"] == 1
    assert collect.gpu_ledger_text(found) == "GPU ledger: the self-test found 6 of 7 kinds of mistakes; missed: stale contents"
