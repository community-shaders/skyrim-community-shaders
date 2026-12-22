"""Give a worktree another worktree's finished build, so it compiles only what differs between them.

    python tools/seed-build.py <from worktree> <to worktree> [--build-dir build/Opt] [--replace]

Both build folders must be made under W: (tools/build-root.py, which lab-build.cmd uses). Check out the target's commit and its
submodules first. The build folder is copied with its file times. ninja compares times, not contents, so each source file that
is the same in both worktrees gets the time it has in the first, and each one that differs gets the current time.

It refuses a target whose submodules lack files the source has: a file checked out after the seed is newer than the seed's objects,
and everything that includes it would be compiled again. Build the seeded worktree with lab-build.cmd as usual; --configure keeps
the copied objects.

It holds the build locks of both folders (build_lock.py) for the whole copy. It refuses when a build uses either folder: a copy
of a folder that is being written fits no moment of it. A damaged .ninja_deps is repaired in the copy (ninja_deps.py).
"""

import argparse
import filecmp
import os
import shutil
import subprocess
import sys
import time

import build_lock
import ninja_deps


def files(worktree):
    """Every tracked file, also in the submodules. git's own --recurse-submodules leaves out a submodule that is checked out but
    not active in its parent's config, as BasicRHI's SPIRV-Tools is, so each one with a checkout is asked by itself."""
    entries = subprocess.check_output(["git", "-C", worktree, "ls-files", "-s", "-z"]).decode("utf-8").split("\0")
    names = []
    for entry in filter(None, entries):
        kind, name = entry.split("\t", 1)
        if not kind.startswith("160000 "):
            names.append(name)
        elif os.path.exists(os.path.join(worktree, name, ".git")):
            names += [f"{name}/{inside}" for inside in files(os.path.join(worktree, name))]
    return names


def same_text(one, other):
    """Whether two files hold the same text. Worktrees can have the same commit with other line endings."""
    if filecmp.cmp(one, other, shallow=False):
        return True
    with open(one, "rb") as a, open(other, "rb") as b:
        return a.read().replace(b"\r\n", b"\n") == b.read().replace(b"\r\n", b"\n")


def committed(worktree):
    """The files of a worktree's commit. A clone that was never checked out has an empty index, so git ls-files names none."""
    return set(subprocess.check_output(["git", "-C", worktree, "ls-tree", "-r", "-z", "--name-only", "HEAD"]).decode("utf-8").split("\0"))


def missing(source, target):
    """Files in submodules that the source has on disk and the target doesn't, as (submodule, number of files)."""
    out = []
    entries = subprocess.check_output(["git", "-C", source, "ls-files", "-s", "-z"]).decode("utf-8").split("\0")
    for entry in filter(None, entries):
        kind, name = entry.split("\t", 1)
        theirs, ours = os.path.join(source, name), os.path.join(target, name)
        if not kind.startswith("160000 ") or not os.path.exists(os.path.join(theirs, ".git")):
            continue
        lost = [file for file in files(theirs) if os.path.isfile(os.path.join(theirs, file)) and not os.path.isfile(os.path.join(ours, file))]
        # Files another commit of the submodule doesn't have are not missing. Without a checkout, all of them are.
        if lost and os.path.exists(os.path.join(ours, ".git")):
            lost = set(lost) & committed(ours)
        if lost:
            out.append((name, len(lost)))
        # The commit names a nested submodule but not its files, so each one is compared by itself.
        if os.path.exists(os.path.join(ours, ".git")):
            out += [(f"{name}/{inside}", count) for inside, count in missing(theirs, ours)]
    return out


def cache_home(build):
    try:
        with open(os.path.join(build, "CMakeCache.txt"), encoding="utf-8") as cache:
            for line in cache:
                if line.startswith("CMAKE_HOME_DIRECTORY:"):
                    return line.split("=", 1)[1].strip()
    except OSError:
        pass
    return None


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("source")
    parser.add_argument("target")
    parser.add_argument("--build-dir", default="build/Opt")
    parser.add_argument("--replace", action="store_true", help="replace the target's build folder if it has one")
    args = parser.parse_args()
    source, target = os.path.abspath(args.source), os.path.abspath(args.target)
    if os.path.normcase(source) == os.path.normcase(target):
        return "seed-build: the two worktrees are the same"
    for worktree in (source, target):
        if not os.path.isfile(os.path.join(worktree, "CMakeLists.txt")):
            return f"seed-build: {worktree} is not a Community Shaders worktree"
    build, seeded = os.path.join(source, args.build_dir), os.path.join(target, args.build_dir)
    home = cache_home(build)
    if not home or home.rstrip("/\\").upper() != "W:":
        return f"seed-build: {build} was not configured under W: (it has {home}); configure it with lab-build.cmd --configure"
    if os.path.exists(seeded) and not args.replace:
        return f"seed-build: {seeded} exists; pass --replace to replace it"

    if lacking := missing(source, target):
        listed = "\n".join(f"  {name}: {count} files" for name, count in lacking)
        return (f"seed-build: {target} is not checked out completely, so nothing was copied. Missing in:\n{listed}\n"
                "Check the submodules out at their pins first (git submodule update --init --recursive; a submodule with files\n"
                "missing at the right commit needs git -C <submodule> checkout -f HEAD), then seed.")

    locks = [build_lock.BuildLock(folder) for folder in (build, seeded)]
    try:
        for lock in locks:
            if who := lock.busy(f"seed-build {source} -> {target}"):
                return f"seed-build: {lock.build} is in use by {who}; nothing was copied, try again when it is done"
        return copy(source, target, build, seeded)
    finally:
        for lock in locks:
            lock.release()


def copy(source, target, build, seeded):
    started = time.time()
    code = subprocess.call(
        ["robocopy", os.path.normpath(build), os.path.normpath(seeded), "/MIR", "/COPY:DAT", "/DCOPY:DAT", "/MT:16", "/R:2", "/W:1",
         "/XJ", "/NFL", "/NDL", "/NJH", "/NJS", "/NP"], stdout=subprocess.DEVNULL
    )  # fmt: skip
    if code >= 8:
        return f"seed-build: robocopy failed ({code}); the target's build folder is incomplete"

    # A build started without the lock can begin during the copy.
    if name := build_lock.writer(build):
        return f"seed-build: something opened {name} in {build} during the copy; the target's build folder is not usable, seed it again"

    ninja_deps.repair(seeded, log=lambda text: print(f"seed-build: {text}"))

    same = changed = 0
    for name in files(target):
        ours, theirs = os.path.join(target, name), os.path.join(source, name)
        if not os.path.isfile(ours):
            continue
        if os.path.isfile(theirs) and same_text(theirs, ours):
            stat = os.stat(theirs)
            if stat.st_size != os.path.getsize(ours):
                # The seed's precompiled headers check each header's size too, so ours takes the seed's line endings with its time.
                shutil.copyfile(theirs, ours)
            os.utime(ours, ns=(stat.st_atime_ns, stat.st_mtime_ns))
            same += 1
        else:
            os.utime(ours)
            changed += 1
    print(f"seed-build: {same} files the same, {changed} differ, {time.time() - started:.0f} s")
    return 0


if __name__ == "__main__":
    sys.exit(main())
