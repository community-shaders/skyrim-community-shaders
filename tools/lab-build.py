"""The build that lab-build.cmd runs, once it has set up the compiler's environment.

    python tools/lab-build.py <worktree> [--build-dir build/Opt] [--jobs 4] [--configure] [--fresh] --cs-test <cs_test.py>

1. Takes the build folder's lock (build_lock.py). It waits while another build uses the folder, and says who does.
2. Waits while a timing run holds the lab.
3. Repairs the folder's dependency log if it is damaged (ninja_deps.py).
4. Configures, if asked, and builds. Configuring keeps what the folder has built, such as a seed-build.py copy: only what changed is
   compiled. cmake's --fresh deletes CMakeFiles, where the plugin's objects are, so it is used only with --fresh or for a folder
   that can't be kept (fresh_reason).

The build ends with this process: it runs in a job that Windows closes, however this process ends. If only the shell or
lab-build.cmd is killed, this process and the build go on and keep the lock.
"""

import argparse
import importlib.util
import os
import subprocess
import sys

import build_lock
import ninja_deps

HERE = os.path.dirname(os.path.abspath(__file__))
CONFIGURE = ["cmake", "--preset=Dev-Fast"]
OPTIONS = ["-DSC_DEVFAST_OPTS=OFF", "-DCMAKE_CXX_FLAGS_RELEASE=/O2 /Ob3 /DNDEBUG", "-DAFTERMATH=OFF", "-DTRACY_SUPPORT=OFF"]


def load_build_root():
    spec = importlib.util.spec_from_file_location("build_root", os.path.join(HERE, "build-root.py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def say(text):
    # Flushed, so it keeps its place among the build's own lines in a log file.
    print(f"lab-build: {text}", flush=True)


def under_drive(build, drive):
    """Whether the folder was configured with its worktree at the drive."""
    try:
        with open(os.path.join(build, "CMakeCache.txt"), encoding="utf-8", errors="replace") as cache:
            return any(line.upper().startswith(f"CMAKE_HOME_DIRECTORY:INTERNAL={drive}") for line in cache)
    except OSError:
        return False


def fresh_reason(build, drive):
    """Why configuring can't keep the build folder, or None when it can."""
    try:
        with open(os.path.join(build, "CMakeCache.txt"), encoding="utf-8", errors="replace") as cache:
            lines = cache.read().splitlines()
    except OSError:
        return None  # nothing configured yet
    if not any(line.upper().startswith(f"CMAKE_HOME_DIRECTORY:INTERNAL={drive}") for line in lines):
        return f"it was not configured under {drive}"
    # A cache keeps its compiler, whatever the toolchain file finds now.
    for line in lines:
        if line.startswith("CMAKE_CXX_COMPILER:"):
            compiler = line.split("=", 1)[1]
            if "clang-cl" not in os.path.basename(compiler).lower() or not os.path.isfile(compiler):
                return f"its compiler was {compiler}"
    return None


def objects(build):
    return sum(name.endswith(".obj") for _, _, names in os.walk(os.path.join(build, "CMakeFiles")) for name in names)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("worktree")
    parser.add_argument("--build-dir", default="build/Opt")
    parser.add_argument("--jobs", default="4")
    parser.add_argument("--configure", action="store_true", help="run cmake first; what is built already is kept")
    parser.add_argument("--fresh", action="store_true", help="configure from nothing and compile everything again")
    parser.add_argument("--cs-test", required=True)
    args = parser.parse_args()
    root = load_build_root()
    worktree = os.path.abspath(args.worktree)
    build = os.path.join(worktree, args.build_dir)

    root.end_children_with_this_process()
    lock = build_lock.BuildLock(build)
    lock.acquire(f"lab-build {worktree}", log=say)
    handle = lock.inherit()

    # After the lock: a timing run can start while this build waits for the folder.
    name = os.path.basename(worktree)
    if subprocess.call([sys.executable, args.cs_test, "hold", "wait", "--owner", name, "--why", "build"], cwd=worktree):
        say("hold wait failed")
        return 2

    # Before configuring too: cmake runs ninja's tools, which read the log and cut it at a bad record.
    ninja_deps.repair(build, log=say)

    if args.configure or args.fresh:
        reason = "--fresh was given" if args.fresh else fresh_reason(build, root.DRIVE)
        if reason:
            say(f"configuring {args.build_dir} from nothing: {reason}. Its {objects(build)} objects are compiled again")
        else:
            say(f"configuring {args.build_dir}, keeping its {objects(build)} objects")
        if root.run(worktree, [*CONFIGURE, *(["--fresh"] if reason else []), "-B", args.build_dir, *OPTIONS], inherit=[handle]):
            say("configure failed")
            return 1

    say(f"building {build} with {args.jobs} jobs at below-normal priority")
    command = ["cmake", "--build", args.build_dir, "-j", args.jobs, "--", "-k", "0"]
    # An older build folder was configured at its real path and only builds there.
    if under_drive(build, root.DRIVE):
        return root.run(worktree, command, inherit=[handle])
    return subprocess.call(command, cwd=worktree, close_fds=False)


if __name__ == "__main__":
    sys.exit(main())
