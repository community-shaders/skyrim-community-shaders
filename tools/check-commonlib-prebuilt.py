#!/usr/bin/env python3
"""Fail when CommonLib's prebuilt bundle would be rejected: submodule off a release tag, or spdlog differing from CommonLib's."""

import json
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SUBMODULE = ROOT / "extern" / "CommonLibSSE-NG"


def dependency_lists(manifest):
    """Yield every dependency list in a vcpkg manifest: top level and per-feature."""
    yield manifest.get("dependencies", [])
    for feature in manifest.get("features", {}).values():
        yield feature.get("dependencies", [])


def spdlog_dependency(manifest):
    """Return (default_features, sorted feature names) merged over every spdlog declaration, or None."""
    default_features = None
    features = set()
    for dependencies in dependency_lists(manifest):
        for dependency in dependencies:
            if dependency == "spdlog":
                dependency = {"name": "spdlog"}
            if isinstance(dependency, dict) and dependency.get("name") == "spdlog":
                wants_default = dependency.get("default-features", True)
                default_features = wants_default if default_features is None else default_features or wants_default
                features.update(
                    feature if isinstance(feature, str) else feature["name"]
                    for feature in dependency.get("features", [])
                )
    if default_features is None:
        return None
    return default_features, sorted(features)


def spdlog_mismatch(ours, theirs):
    """Return an error message when the two spdlog dependencies would build different backends."""
    if theirs is None or ours == theirs:
        return None
    if ours is None:
        return (
            f"vcpkg.json declares no spdlog dependency, but CommonLib declares default-features={theirs[0]} "
            f"features={theirs[1]}. Add a matching spdlog entry to vcpkg.json."
        )
    return (
        f"spdlog differs from CommonLib's: ours default-features={ours[0]} features={ours[1]}, "
        f"CommonLib default-features={theirs[0]} features={theirs[1]}. Set our spdlog entry in "
        f"vcpkg.json to match, or CommonLib's prebuilt bundle is rejected and rebuilt from source."
    )


GIT_REPOSITORY_VARIABLES = (
    "GIT_DIR", "GIT_COMMON_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE",
    "GIT_OBJECT_DIRECTORY", "GIT_ALTERNATE_OBJECT_DIRECTORIES",
)


def git_env():
    """Return the environment without the variables that make Git ignore cwd."""
    return {name: value for name, value in os.environ.items() if name not in GIT_REPOSITORY_VARIABLES}


def git(*args, cwd=SUBMODULE):
    result = subprocess.run(["git", *args], cwd=cwd, env=git_env(), capture_output=True, text=True)
    return result.returncode, result.stdout.strip()


UNKNOWN = object()
NO_HEAD = object()
RELEASE_TAG = re.compile(r"^v[0-9]")


def tree_is_dirty(cwd=SUBMODULE):
    """Return True when tracked files differ from HEAD, which makes Prebuilt.cmake's `git describe --dirty` reject the tag, or UNKNOWN when `git status` fails."""
    code, status = git("status", "--porcelain", "--untracked-files=no", cwd=cwd)
    return bool(status) if code == 0 else UNKNOWN


def release_tag_at_head():
    """Return a release tag at the submodule's HEAD, None when there is none, NO_HEAD for an invalid checkout or UNKNOWN if offline."""
    code, tag = git("describe", "--tags", "--exact-match")
    if code == 0 and RELEASE_TAG.match(tag):
        return tag
    code, head = git("rev-parse", "HEAD")
    if code != 0:
        return NO_HEAD
    code, refs = git("ls-remote", "--tags", "origin")
    if code != 0:
        return UNKNOWN
    for line in refs.splitlines():
        sha, _, ref = line.partition("\t")
        name = ref[len("refs/tags/"):].removesuffix("^{}")
        if sha == head and ref.startswith("refs/tags/") and RELEASE_TAG.match(name):
            return name
    return None


def main():
    errors = []
    if not (SUBMODULE / "vcpkg.json").exists():
        print("extern/CommonLibSSE-NG is not checked out; nothing to verify.")
        return 0

    ours = json.loads((ROOT / "vcpkg.json").read_text(encoding="utf-8"))
    theirs = json.loads((SUBMODULE / "vcpkg.json").read_text(encoding="utf-8"))
    mismatch = spdlog_mismatch(spdlog_dependency(ours), spdlog_dependency(theirs))
    if mismatch:
        errors.append(mismatch)

    # A source archive inside another checkout inherits the parent repository.
    code, prefix = git("rev-parse", "--show-prefix", cwd=SUBMODULE)
    if code or prefix:
        errors.append("Cannot verify CommonLib. Initialise extern/CommonLibSSE-NG as a submodule.")
        for error in errors:
            print(f"::error::{error}")
        return 1

    dirty = tree_is_dirty()
    if dirty is UNKNOWN:
        errors.append("git status failed in extern/CommonLibSSE-NG, so local changes cannot be ruled out. Run it there to see why.")
    elif dirty:
        errors.append(
            "extern/CommonLibSSE-NG has local changes to tracked files, so CMake rejects the prebuilt bundle "
            "and builds CommonLib from source. Commit or discard them in the submodule."
        )

    tag = release_tag_at_head()
    if tag is NO_HEAD:
        errors.append("Cannot resolve HEAD in extern/CommonLibSSE-NG. Check the submodule checkout.")
    elif tag is UNKNOWN:
        print("::warning::Could not determine the CommonLib submodule's release tag (no network?); skipping the tag check.")
    elif tag is None:
        errors.append(
            "extern/CommonLibSSE-NG is not at a v<number> release tag, so CMake cannot use the prebuilt bundle. "
            "Pin the submodule to a published CommonLib release tag."
        )

    for error in errors:
        print(f"::error::{error}")
    if not errors and tag is not UNKNOWN:
        print(f"CommonLib prebuilt prerequisites hold (tag {tag}).")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
