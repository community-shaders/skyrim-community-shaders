#!/usr/bin/env python3
"""Checks that no shader needs a file of a feature that is a separate download.

The core download holds package/ and the features with a CORE file. The other features are downloads of their own, and a player may have
any of them or none. An include of such a feature's file from anywhere else must be behind a condition, normally the feature's define.
A file several features need belongs in package/Shaders/Common. The complete package has every file, so it never shows this.

Nor may the core download put a file into a folder of a separate feature. An older download of that feature can stay installed. Its files
then win over the core download's, though the version check refuses the feature.

Nor may a separate feature have a file of the same path as another download. Which of the two a player gets then depends on the install order.

Exit code 0 when every include is right.
"""

import posixpath
import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def shader_files():
    """Every shader by its path in the game's shader folder: (the separate feature it belongs to or None, the file). And the errors: the files
    of two downloads with one path."""
    files, errors = {}, []
    owners = [(None, ROOT / "package/Shaders")]
    owners += [(None if (f / "CORE").exists() else f.name, f / "Shaders") for f in sorted((ROOT / "features").iterdir())]
    for owner, folder in owners:
        for path in folder.rglob("*.hlsl*"):
            name = path.relative_to(folder).as_posix().lower()
            other_owner, other = files.setdefault(name, (owner, path))
            if other_owner != owner:
                errors.append(f"{path.relative_to(ROOT).as_posix()}: has the path of {other.relative_to(ROOT).as_posix()}, which is in another download")
    return files, errors


def unguarded_includes(text):
    """The line number and name of each include outside every #if and #ifdef. An #ifndef is an include guard, so its #else is a condition. The
    #else of an #if or #ifdef is what a player without the feature gets."""
    conditions = []  # of each open block: whether its first branch is a condition, and whether the current one is
    for number, line in enumerate(text.splitlines(), 1):
        directive = re.match(r"\s*#\s*(ifndef|ifdef|if|elif|else|endif|include)\b(.*)", line)
        if not directive:
            continue
        kind, rest = directive.groups()
        if kind == "endif":
            if conditions:
                conditions.pop()
        elif kind == "include":
            name = re.search(r'["<](.+?)[">]', rest)
            if name and not any(current for _, current in conditions):
                yield number, name[1].replace("\\", "/").lower()
        elif kind in ("elif", "else"):
            if conditions:
                first = conditions[-1][0]
                conditions[-1] = (first, kind == "elif" or not first)
        else:
            conditions.append((kind != "ifndef",) * 2)


def main():
    files, errors = shader_files()
    for name, (owner, path) in files.items():
        for number, included in unguarded_includes(path.read_text(encoding="utf-8", errors="replace")):
            target = files.get(posixpath.normpath(posixpath.join(posixpath.dirname(name), included))) or files.get(posixpath.normpath(included))
            if target and target[0] not in (None, owner):
                errors.append(f"{path.relative_to(ROOT).as_posix()}:{number}: includes {included} of the separate feature {target[0]}")
    separate_folders = {Path(name).parts[0] for name, (owner, _) in files.items() if owner and len(Path(name).parts) > 1} - {"common"}
    for name, (owner, path) in files.items():
        if not owner and Path(name).parts[0] in separate_folders:
            errors.append(f"{path.relative_to(ROOT).as_posix()}: is in the folder of a separate feature")
    # A shader that core code names must be in the core download. A separate feature's code names only its own.
    for source in sorted((ROOT / "src").rglob("*.cpp")):
        if "Features" in source.relative_to(ROOT / "src").parts[:1]:
            continue
        for number, line in enumerate(source.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            for shader in re.findall(r'"([\w /.-]+\.hlsl)"', line):
                target = files.get(shader.lower())
                if target and target[0]:
                    errors.append(f"{source.relative_to(ROOT).as_posix()}:{number}: uses {shader} of the separate feature {target[0]}")
    for error in errors:
        print(error)
    print(f"check-separate-shaders: {len(errors)} errors")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
