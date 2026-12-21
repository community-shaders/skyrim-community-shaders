"""The build scripts beside cs-test: ninja_deps.py, build_lock.py, lab-build.cmd and seed-build.py. The builds here are of a tiny
project whose steps are Python lines."""

import importlib
import os
import shutil
import struct
import subprocess
import sys
import time
from pathlib import Path

import pytest

TOOLS = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(TOOLS))

import build_lock  # noqa: E402
import ninja_deps  # noqa: E402

lab_build = importlib.import_module("lab-build")

needs_ninja = pytest.mark.skipif(not (shutil.which("ninja") and shutil.which("cmake")), reason="needs cmake and ninja")


# A log's records, as ninja writes them.

def path_record(name, path_id):
    body = name.encode() + b"\0" * (-len(name) % 4) + struct.pack("<I", ~path_id & 0xFFFFFFFF)
    return struct.pack("<I", len(body)) + body


def deps_record(out, *inputs):
    body = struct.pack(f"<{3 + len(inputs)}I", out, 1, 0, *inputs)
    return struct.pack("<I", 0x80000000 | len(body)) + body


START = ninja_deps.HEADER + path_record("a.obj", 0) + path_record("a.h", 1) + deps_record(0, 1)
# A second ninja read START, and the first one took id 2 before it.
FIRST = path_record("b.obj", 2) + deps_record(2, 1)
BAD = path_record("c.obj", 2)


def test_a_healthy_log_is_left_alone(tmp_path):
    log = tmp_path / ".ninja_deps"
    log.write_bytes(START + FIRST)
    before = log.stat().st_mtime_ns
    messages = []
    assert ninja_deps.repair(tmp_path, messages.append) == "ok" and messages == []
    assert log.read_bytes() == START + FIRST and log.stat().st_mtime_ns == before
    assert ninja_deps.repair(tmp_path / "none", messages.append) == "ok"


def test_only_the_bad_record_goes_when_nothing_used_its_id(tmp_path):
    later = path_record("d.obj", 3) + deps_record(3, 1)
    (tmp_path / ".ninja_deps").write_bytes(START + FIRST + BAD + later)
    messages = []
    assert ninja_deps.repair(tmp_path, messages.append) == "repaired"
    assert (tmp_path / ".ninja_deps").read_bytes() == START + FIRST + later
    assert len(messages) == 1 and "c.obj" in messages[0]


def test_deps_that_may_mean_the_bad_path_go_too():
    # The second ninja's record for c.obj reads as one for b.obj.
    found = ninja_deps.scan(START + FIRST + BAD + deps_record(2, 1))
    assert found.data == START + FIRST and found.dropped_deps == ["b.obj"]
    # As an input: kept only in a record that also names c.obj by its own id.
    known = path_record("c.obj", 3) + path_record("d.obj", 4)
    found = ninja_deps.scan(START + FIRST + BAD + known + deps_record(4, 2) + deps_record(4, 2, 3))
    assert found.data == START + FIRST + known + deps_record(4, 2, 3)


def test_a_path_written_twice_and_an_unknown_id():
    twice = path_record("b.obj", 3)
    found = ninja_deps.scan(START + FIRST + twice + deps_record(3, 1) + deps_record(0, 9))
    assert found.data == START + FIRST and len(found.dropped_deps) == 2


def test_a_torn_last_record_goes():
    for cut in (1, 3, 6):
        found = ninja_deps.scan((START + FIRST)[:-cut])
        assert found.torn and not found.unsafe and ninja_deps.scan(found.data).healthy


@pytest.mark.parametrize("data", [b"# ninjadeps\n\3\0\0\0", START + struct.pack("<I", 0x7FFFFFF0) + b"xxxx" * 9, START + b"\1\0\0\0abcd"])
def test_a_log_that_cannot_be_read_is_deleted(tmp_path, data):
    (tmp_path / ".ninja_deps").write_bytes(data)
    messages = []
    assert ninja_deps.repair(tmp_path, messages.append) == "deleted"
    assert not (tmp_path / ".ninja_deps").exists() and "can't be repaired safely" in messages[0]


# The lock, with real processes.

HOLD = f"""
import subprocess, sys, time
sys.path.insert(0, {str(TOOLS)!r})
import build_lock
lock = build_lock.BuildLock(sys.argv[1])
assert lock.try_acquire("the holder")
if sys.argv[2] == "child":
    lock.inherit()
    child = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(60)"], close_fds=False, stdout=subprocess.DEVNULL)
    print(child.pid, flush=True)
else:
    print("held", flush=True)
time.sleep(60)
"""


def until(what, seconds=30):
    deadline = time.monotonic() + seconds
    while not what():
        assert time.monotonic() < deadline, "did not happen in time"
        time.sleep(0.05)


def test_a_killed_holder_leaves_the_lock_free(tmp_path):
    holder = subprocess.Popen([sys.executable, "-c", HOLD, str(tmp_path / "b"), "alone"], stdout=subprocess.PIPE, text=True)
    assert holder.stdout.readline() == "held\n"
    lock = build_lock.BuildLock(tmp_path / "x" / ".." / "b")
    assert f"the holder (PID {holder.pid}" in lock.busy("me")
    holder.kill()
    holder.wait()
    until(lambda: lock.busy("me") is None)
    # Its file is still there, and a second lock in the folder is refused.
    assert "me (PID" in build_lock.BuildLock(tmp_path / "b").busy("other")
    lock.release()
    assert Path(lock.path).exists() and build_lock.BuildLock(tmp_path / "b").try_acquire("other")


def test_a_child_that_outlives_the_holder_keeps_the_lock(tmp_path):
    holder = subprocess.Popen([sys.executable, "-c", HOLD, str(tmp_path / "b"), "child"], stdout=subprocess.PIPE, text=True)
    child = int(holder.stdout.readline())
    holder.kill()
    holder.wait()
    lock = build_lock.BuildLock(tmp_path / "b")
    assert lock.busy("me")
    os.kill(child, 9)
    until(lambda: lock.busy("me") is None)
    lock.release()


def test_a_process_that_writes_the_log_without_the_lock_is_seen(tmp_path):
    lock = build_lock.BuildLock(tmp_path)
    with open(tmp_path / ".ninja_deps", "ab"):
        assert "outside lab-build" in lock.busy("me")
    assert lock.busy("me") is None
    lock.release()


# lab-build and seed-build on a tiny project.

CMAKE = """cmake_minimum_required(VERSION 3.25)
project(Tiny LANGUAGES NONE)
foreach(name a b c d)
  add_custom_command(OUTPUT ${name}.out COMMAND "@PYTHON@" "${CMAKE_SOURCE_DIR}/step.py" ${name} DEPENDS ${name}.in DEPFILE ${name}.d)
  list(APPEND outs ${name}.out)
endforeach()
add_custom_target(all_outs ALL DEPENDS ${outs})
"""
# Waits while the file "gate" exists, so a test decides when a build goes on.
STEP = """import os, sys, time
name, root = sys.argv[1], os.path.dirname(os.path.abspath(__file__))
open(os.path.join(root, "started"), "a").write(name)
while os.path.exists(os.path.join(root, "gate")):
    time.sleep(0.05)
open(name + ".out", "w").write(name)
open(name + ".d", "w").write(f"{name}.out: ../../{name}.in ../../common.txt\\n")
"""


class Project:
    def __init__(self, folder, stub):
        self.root, self.build, self.stub = folder, folder / "build" / "Opt", stub
        folder.mkdir()
        (folder / "CMakeLists.txt").write_text(CMAKE.replace("@PYTHON@", Path(sys.executable).as_posix()))
        (folder / "step.py").write_text(STEP)
        for name in ("a.in", "b.in", "c.in", "d.in", "common.txt"):
            (folder / name).write_text(name)
        (folder / ".gitignore").write_text("build/\nstarted\ngate\n")
        subprocess.run(["git", "init", "-q", str(folder)], check=True)
        subprocess.run(["git", "-C", str(folder), "add", "."], check=True, capture_output=True)

    def configure(self):
        subprocess.run([sys.executable, str(TOOLS / "build-root.py"), str(self.root), "cmake", "-G", "Ninja", "-B", "build/Opt"], check=True,
                       capture_output=True, stdin=subprocess.DEVNULL)

    def start(self, script="cmd", options=()):
        """lab-build, with a stand-in for cs-test and for the compiler it looks for. Its output goes to log.txt."""
        env = dict(os.environ, CS_TEST_MAIN=str(self.stub), PATH=f"{self.stub}{os.pathsep}{os.environ['PATH']}")
        command = [str(TOOLS / "lab-build.cmd"), *options, str(self.root)]
        if script == "py":
            command = [sys.executable, str(TOOLS / "lab-build.py"), str(self.root), "--cs-test", str(self.stub / "tools" / "cs-test" / "cs_test.py")]
        out = open(self.root.parent / f"log-{time.monotonic_ns()}.txt", "w+")
        process = subprocess.Popen(command, env=env, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT)
        process.text = lambda: Path(out.name).read_text()
        return process

    def built(self):
        process = self.start()
        assert process.wait(60) == 0, process.text()
        return process.text()

    def running(self):
        return (self.root / "started").exists()


@pytest.fixture
def stub(tmp_path):
    folder = tmp_path / "stub"
    (folder / "tools" / "cs-test").mkdir(parents=True)
    (folder / "tools" / "cs-test" / "cs_test.py").write_text("import sys\nassert sys.argv[1:3] == ['hold', 'wait']\n")
    (folder / "cl.bat").write_text("")
    return folder


@pytest.fixture
def project(tmp_path, stub):
    made = Project(tmp_path / "one", stub)
    made.configure()
    return made


@needs_ninja
def test_lab_build_repairs_a_damaged_log(project):
    assert "a.out" in project.built()
    log = project.build / ".ninja_deps"
    good = log.read_bytes()
    count = sum(1 for _ in ninja_paths(good))
    # Damage in the middle: ninja would lose the records after it at every build.
    second = [at for at, _ in ninja_paths(good)][-1]
    log.write_bytes(good[:second] + path_record("other", count + 5) + good[second:])
    text = project.built()
    assert "lab-build: repaired" in text and "premature end" not in text and "Generating" not in text
    assert log.read_bytes() == good
    assert "repaired" not in project.built()


def ninja_paths(data):
    at = 16
    while at < len(data):
        size = struct.unpack_from("<I", data, at)[0]
        if not size >> 31:
            yield at, data[at + 4 : at + size]
        at += 4 + (size & 0x7FFFFFFF)


@needs_ninja
def test_a_second_build_waits_for_one_whose_script_was_killed(project):
    (project.root / "gate").write_text("")
    first = project.start()
    until(project.running)
    # Only the script goes: its build is an orphan and keeps the folder.
    first.kill()
    first.wait()
    second = project.start()
    until(lambda: "waiting:" in second.text())
    assert "is in use by lab-build" in second.text() and "building" not in second.text()
    (project.root / "gate").unlink()
    assert second.wait(60) == 0, second.text()
    # The orphan built everything: nothing was left to do, and the log is whole.
    assert "no work to do" in second.text()
    assert ninja_deps.scan((project.build / ".ninja_deps").read_bytes()).healthy


@needs_ninja
def test_a_killed_build_takes_its_ninja_along(project):
    (project.root / "gate").write_text("")
    first = project.start("py")
    until(project.running)
    lock = build_lock.BuildLock(project.build)
    assert lock.busy("test")
    first.kill()
    first.wait()
    # The gate is still closed: had a step or ninja lived on, the lock would stay taken.
    until(lambda: lock.busy("test") is None)
    lock.release()


@needs_ninja
def test_seed_build_gives_every_checked_out_submodule_its_times(project, tmp_path, stub):
    # A clone in a submodule's place that its parent's config does not name, as BasicRHI's SPIRV-Tools is.
    target = Project(tmp_path / "two", stub)
    for made in (project, target):
        inside = made.root / "extern" / "inner"
        inside.mkdir(parents=True)
        (inside / "f.txt").write_text("same")
        (inside / "ends.txt").write_bytes(b"one\r\ntwo\r\n" if made is project else b"one\ntwo\n")
        git = ["git", "-c", "user.name=t", "-c", "user.email=t@t", "-C"]
        for where, command in ((inside, "init -q"), (inside, "add ."), (inside, "commit -qm one"), (made.root, "add .")):
            subprocess.run([*git, str(where), *command.split()], check=True, capture_output=True)
    source_file = project.root / "extern" / "inner" / "f.txt"
    os.utime(source_file, (1_000_000_000, 1_000_000_000))
    project.built()
    subprocess.run([sys.executable, str(TOOLS / "seed-build.py"), str(project.root), str(target.root)], check=True, capture_output=True)
    assert (target.root / "extern" / "inner" / "f.txt").stat().st_mtime == 1_000_000_000
    # With the seed's time a file has the seed's size too: a precompiled header checks both.
    assert (target.root / "extern" / "inner" / "ends.txt").read_bytes() == b"one\r\ntwo\r\n"


@needs_ninja
def test_configuring_keeps_what_is_built(project):
    (project.root / "CMakePresets.json").write_text('{"version": 6, "configurePresets": [{"name": "Dev-Fast", "generator": "Ninja"}]}')
    project.built()
    built = project.build / "CMakeFiles" / "plugin.obj"
    built.write_text("")
    process = project.start(options=["--configure"])
    assert process.wait(60) == 0, process.text()
    assert "keeping its 1 objects" in process.text() and "no work to do" in process.text() and built.exists()
    process = project.start(options=["--fresh"])
    assert process.wait(60) == 0, process.text()
    assert "from nothing: --fresh was given. Its 1 objects" in process.text() and not built.exists()


def test_a_folder_of_another_compiler_or_place_is_configured_fresh(tmp_path):
    cache = tmp_path / "CMakeCache.txt"
    compiler = tmp_path / "clang-cl.exe"
    assert lab_build.fresh_reason(tmp_path, "W:") is None
    cache.write_text(f"CMAKE_HOME_DIRECTORY:INTERNAL=W:/\nCMAKE_CXX_COMPILER:FILEPATH={compiler}\n")
    assert "compiler" in lab_build.fresh_reason(tmp_path, "W:")
    compiler.write_text("")
    assert lab_build.fresh_reason(tmp_path, "W:") is None
    cache.write_text(cache.read_text().replace("W:/", "C:/tree"))
    assert "W:" in lab_build.fresh_reason(tmp_path, "W:")


@needs_ninja
def test_seed_build_refuses_a_target_without_its_submodule_files(project, tmp_path, stub):
    target = Project(tmp_path / "two", stub)
    git = ["git", "-c", "user.name=t", "-c", "user.email=t@t", "-C"]
    for made in (project, target):
        inside = made.root / "extern" / "inner"
        inside.mkdir(parents=True)
        (inside / "f.txt").write_text("same")
        for where, command in ((inside, "init -q"), (inside, "add ."), (inside, "commit -qm one"), (made.root, "add .")):
            subprocess.run([*git, str(where), *command.split()], check=True, capture_output=True)
    project.built()
    seed = [sys.executable, str(TOOLS / "seed-build.py"), str(project.root), str(target.root)]
    (target.root / "extern" / "inner" / "f.txt").unlink()
    refused = subprocess.run(seed, capture_output=True, text=True)
    assert refused.returncode == 1 and "extern/inner: 1 files" in refused.stderr and not target.build.exists()
    subprocess.run([*git, str(target.root / "extern" / "inner"), "checkout", "-f", "HEAD"], check=True, capture_output=True)
    subprocess.run(seed, check=True, capture_output=True)


@needs_ninja
def test_seed_build_refuses_a_folder_in_use_and_repairs_the_copy(project, tmp_path, stub):
    project.built()
    log = project.build / ".ninja_deps"
    good = log.read_bytes()
    damaged = good + path_record("other", 99)
    log.write_bytes(damaged)
    target = Project(tmp_path / "two", stub)
    seed = [sys.executable, str(TOOLS / "seed-build.py"), str(project.root), str(target.root)]
    lock = build_lock.BuildLock(project.build)
    assert lock.try_acquire("a build")
    refused = subprocess.run(seed, capture_output=True, text=True)
    assert refused.returncode == 1 and "in use by a build" in refused.stderr and not target.build.exists()
    lock.release()
    with open(log, "ab"):
        assert "has .ninja_deps open" in subprocess.run(seed, capture_output=True, text=True).stderr
    done = subprocess.run(seed, capture_output=True, text=True)
    assert done.returncode == 0 and "seed-build: repaired" in done.stdout, done.stderr
    assert (target.build / ".ninja_deps").read_bytes() == good and log.read_bytes() == damaged
    # The copy is complete: the target's first build has nothing to do.
    assert "no work to do" in target.built()
