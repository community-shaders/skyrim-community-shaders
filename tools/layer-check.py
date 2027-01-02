#!/usr/bin/env python3
"""The include layers of src/ (tools/layer-rules.txt): fails on an include that goes the wrong way.

    python tools/layer-check.py            check; exit 1 on a forbidden include or an exception that no longer applies
    python tools/layer-check.py --list     also print every allowed edge between layers, with its include count

Each file under src/ belongs to the first layer whose pattern matches its path. A file may include files of its own layer and of
the layers its "allow" line names. An include the rules forbid fails, unless the rules file lists it as an exception, under a
"because" line with the reason it stays. An exception the tree no longer needs fails too, so the list only shrinks.
"""
import fnmatch
import os
import re
import sys
from collections import Counter
from pathlib import Path

from cpp_code import strip_code

ROOT = Path(__file__).resolve().parent.parent
SRC = ROOT / "src"
RULES = ROOT / "tools" / "layer-rules.txt"
# src/ and src/Features are on the include path, so a project header can stand in either form.
INCLUDE = re.compile(r'^\s*#\s*include\s*(?:"([^"]+)"|<([^>]+)>)')
DIRECTIVE = re.compile(r"\s*#\s*include\b")


def read_rules():
    layers, allow, exceptions = [], {}, {}
    reason = ""
    for number, raw in enumerate(RULES.read_text(encoding="utf-8").splitlines(), 1):
        line = raw.split("#", 1)[0].strip()
        if not line:
            if not raw.strip():
                reason = ""
            continue
        kind, _, rest = line.partition(" ")
        if kind == "layer":
            name, *patterns = rest.split()
            layers.append((name, patterns))
        elif kind == "allow":
            source, _, targets = rest.partition("->")
            allow[source.strip()] = set(targets.split())
        elif kind == "because":
            reason = rest.strip()
        elif kind == "except":
            source, _, target = rest.partition("->")
            if not reason:
                sys.exit(f"{RULES.name}:{number}: an exception needs a 'because <reason>' line above it, in the same block")
            exceptions[(source.strip(), target.strip())] = number
        else:
            sys.exit(f"{RULES.name}:{number}: unknown line '{kind}'")
    names = {name for name, _ in layers}
    for source, targets in allow.items():
        for name in {source} | targets:
            if name not in names:
                sys.exit(f"{RULES.name}: allow names an unknown layer '{name}'")
    return layers, allow, exceptions


def layer_of(layers, rel):
    for name, patterns in layers:
        if any(fnmatch.fnmatchcase(rel, pattern) for pattern in patterns):
            return name
    return None


def includes(text):
    """The line number, the name and whether it is quoted, of each include outside comments and string literals."""
    for number, (line, code) in enumerate(zip(text.split("\n"), strip_code(text).split("\n")), 1):
        if DIRECTIVE.match(code) and (m := INCLUDE.match(line)):
            yield number, m[1] or m[2], bool(m[1])


def resolve(path, target, quoted):
    """The src/-relative file an include names, or None outside src/ (system and library headers)."""
    for candidate in (*([path.parent / target] if quoted else []), SRC / target, SRC / "Features" / target):
        if candidate.is_file():
            resolved = candidate.resolve()
            if SRC in resolved.parents:
                return resolved.relative_to(SRC).as_posix()
    return None


def main():
    layers, allow, exceptions = read_rules()
    errors, used, edges = [], set(), Counter()
    for dirpath, _, files in os.walk(SRC):
        for name in files:
            if not name.endswith((".h", ".hpp", ".cpp", ".inl")):
                continue
            path = Path(dirpath) / name
            rel = path.relative_to(SRC).as_posix()
            source = layer_of(layers, rel)
            if source is None:
                errors.append(f"src/{rel}: in no layer ({RULES.name} needs a pattern for it)")
                continue
            for number, name_in_file, quoted in includes(path.read_text(encoding="utf-8-sig", errors="replace")):
                target = resolve(path, name_in_file, quoted)
                if target is None:
                    continue
                destination = layer_of(layers, target)
                if destination is None or destination == source:
                    continue
                if destination in allow.get(source, ()):
                    edges[(source, destination)] += 1
                    continue
                if (rel, target) in exceptions:
                    used.add((rel, target))
                    continue
                errors.append(f"src/{rel}:{number}: {source} includes {destination} ({target})")
    for pair, number in sorted(exceptions.items(), key=lambda item: item[1]):
        if pair not in used:
            errors.append(f"{RULES.name}:{number}: the exception {pair[0]} -> {pair[1]} no longer applies; remove it")
    if "--list" in sys.argv:
        for (source, destination), count in sorted(edges.items()):
            print(f"{source} -> {destination}: {count}")
    for error in errors:
        print("ERROR", error)
    print(f"layer-check: {len(errors)} errors, {len(used)} exceptions in use")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
