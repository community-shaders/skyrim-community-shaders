"""Finds the shaders and pipelines players met that a package does not ship, from their diagnostic captures.

usage: python tools/collect-shader-variants.py <package folder> <capture.zip or folder>... [--shared N] [--same-keys OLD NEW] [--write]
       [--out FILE]

Each capture has the lists in shader-variants/; a folder with the files of a player's Data/ShaderCacheORG/v3 works too. Prints how many
pipelines, engine draw programs and compiled shaders are new, with the number of players who met each shader. --write adds the new pipelines
and programs to the package's lists in ShaderCacheORG/pack: the next cold run builds them, and tools/make-shipped-shaders.py then ships
their shaders. --shared adds a pipeline only when at least N captures have it, and adds it for both graphics APIs, whose keys are the same. A
capture counts once, with its Vulkan list if it has one. The world map's pipelines are added from any capture, because few players open the
map before they send one, and it asks for all of them at once. The engine draw programs then stay as they are.

A list belongs to one key layout, and the game ignores a list of another. When only the layout's number changed or the text after a line's
" |" was dropped, --same-keys OLD NEW reads lists of the layout OLD, the package's own too, as lists of NEW. The game's log and the first
line of any list it saved name its layout.

--out writes every compiled shader and its count to FILE.

The captures come from strangers: only text of the lists' own form is read, and nothing is unpacked or run.
"""
import argparse
import re
import sys
import zipfile
import zlib
from collections import Counter
from pathlib import Path

PIPELINES = ("dclf-pipelines-vulkan.txt", "dclf-pipelines-d3d12.txt")
PROGRAMS = "engine-draw-programs.txt"
SHADERS = "compiled-shaders.txt"
FORMS = {
    **dict.fromkeys(PIPELINES, re.compile(r"[\w()-]{1,64}\t[0-9 ]{1,1000}(?:\|[0-9A-Fa-f ]{0,2000})?")),
    PROGRAMS: re.compile(r"[\w()-]{1,64}\t[0-9 ]{1,2000}"),
    SHADERS: re.compile(r"(?:spirv|dxil)(?:\t[\w ./()+-]{1,200}){3}\t[\w =.,()+-]{0,4000}"),
}
LAYOUT = re.compile(r"# key layout [0-9A-F]{1,16}")
MOST_BYTES = 32 << 20
# LightingShaderFlags::WorldMap. The fourth word of a "lighting" and of a "forward" line has it.
WORLD_MAP = 1 << 18


def split(data, name):
    """A list's version line (or empty) and its valid lines, in order, and how many lines were not of the list's form."""
    lines = data.decode("utf-8", errors="replace").splitlines()
    head = lines.pop(0) if lines and lines[0].startswith("#") else ""
    # A shader without defines ends in the tab before them, so only spaces go.
    good = [line.rstrip(" ") for line in lines if FORMS[name].fullmatch(line.rstrip(" "))]
    return head, list(dict.fromkeys(good)), sum(1 for line in lines if line.strip()) - len(good)


def read_report(path):
    """The lists of one player's capture, by file name."""
    found = {}
    if path.is_dir():
        for name in FORMS:
            for file in (path / name, path / "shader-variants" / name):
                if file.is_file() and file.stat().st_size <= MOST_BYTES:
                    found[name] = file.read_bytes()
    else:
        with zipfile.ZipFile(path) as archive:
            for info in archive.infolist():
                folder, _, name = info.filename.replace("\\", "/").rpartition("/")
                if name in FORMS and folder.rpartition("/")[2] == "shader-variants" and info.file_size <= MOST_BYTES:
                    found[name] = archive.read(info)
    return {name: split(data, name) for name, data in found.items()}


def with_layout(entry, same_keys):
    """A pipeline list as one of the layout same_keys[1], if it is of the layout same_keys[0]."""
    head, lines, bad = entry
    if not same_keys or head != f"# key layout {same_keys[0]}":
        return entry
    return f"# key layout {same_keys[1]}", list(dict.fromkeys(line.partition(" |")[0] for line in lines)), bad


def draws_world_map(line):
    tag, _, words = line.partition("\t")
    words = words.partition("|")[0].split()
    return tag in ("lighting", "forward") and len(words) > 3 and bool(int(words[3]) & WORLD_MAP)


def shared_pipelines(reports, head, least):
    """One report with both APIs' pipeline lists: the lines that at least that many reports have, and the world map's of any."""
    count, chosen = Counter(), set()
    for report in reports:
        lists = [set(report[name][1]) for name in PIPELINES if head and name in report and report[name][0] == head]
        count.update(lists[0] if lists else ())
        chosen.update(line for lines in lists for line in lines if draws_world_map(line))
    chosen.update(line for line, reports_with in count.items() if reports_with >= least)
    return {name: (head, sorted(chosen), 0) for name in PIPELINES}


def new_lines(package_list, reports, name, same_keys=None):
    """The list's version line, the lines of the reports' lists that the package's lacks, and how many lists of another key layout were left
    out. A package without the list gets the key layout of the first report that has one. A pipeline list without a layout is left out too."""
    head, known, _ = with_layout(split(package_list.read_bytes(), name), same_keys) if package_list.is_file() else ("", [], 0)
    seen, new, skipped = set(known), [], 0
    for report in reports:
        if name not in report:
            continue
        their_head, lines, _ = report[name]
        if not head and not known and LAYOUT.fullmatch(their_head):
            head = their_head
        if their_head != head or name in PIPELINES and not LAYOUT.fullmatch(head):
            skipped += 1
            continue
        new += [line for line in lines if line not in seen]
        seen.update(lines)
    return head, new, skipped


def main(arguments=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("package", type=Path)
    parser.add_argument("captures", type=Path, nargs="+")
    parser.add_argument("--shared", type=int, metavar="N")
    parser.add_argument("--same-keys", nargs=2, metavar=("OLD", "NEW"))
    parser.add_argument("--write", action="store_true")
    parser.add_argument("--out", type=Path)
    options = parser.parse_args(arguments)
    for layout in options.same_keys or ():
        if not LAYOUT.fullmatch(f"# key layout {layout}"):
            parser.error(f"{layout} is no key layout")
    pack = options.package / "ShaderCacheORG" / "pack"
    if not pack.is_dir():
        sys.exit(f"{options.package} has no ShaderCacheORG/pack")

    reports = []
    for index, path in enumerate(options.captures, 1):
        try:
            report = read_report(path)
        except (OSError, zipfile.BadZipFile, zlib.error, NotImplementedError, RuntimeError) as error:
            print(f"capture {index}: left out, it cannot be read ({type(error).__name__})")
            continue
        bad = sum(entry[2] for entry in report.values())
        print(f"capture {index}: {len(report)} lists" + (f", {bad} lines of another form left out" if bad else ""))
        reports.append({name: with_layout(entry, options.same_keys) if name in PIPELINES else entry for name, entry in report.items()})

    asking = {name: reports for name in (*PIPELINES, PROGRAMS)}
    if options.shared:
        # Players with only D3D12 lists, and a package without a Vulkan list, still have a layout.
        head = next(filter(None, (new_lines(pack / name, reports, name, options.same_keys)[0] for name in PIPELINES)), "")
        shared = shared_pipelines(reports, head, options.shared)
        asking = {**dict.fromkeys(PIPELINES, [shared]), PROGRAMS: []}
        others = sum(name in report and report[name][0] != head for report in reports for name in PIPELINES)
        print(f"{len(shared[PIPELINES[0]][1])} pipelines that {options.shared} captures share or that draw the world map"
              + (f", {others} lists of another key layout left out" if others else ""))
    for name in (*PIPELINES, PROGRAMS):
        same_keys = options.same_keys if name in PIPELINES else None
        head, new, skipped = new_lines(pack / name, asking[name], name, same_keys)
        print(f"{name}: {len(new)} new" + (f", {skipped} lists of another key layout left out" if skipped else ""))
        text = (pack / name).read_text(encoding="utf-8").rstrip("\n") if (pack / name).is_file() else ""
        if same_keys and text:
            text = "\n".join([head, *with_layout(split(text.encode(), name), same_keys)[1]])
        if options.write and (new or same_keys and text):
            (pack / name).write_text("\n".join(filter(None, [text or head, *new])) + "\n", encoding="utf-8", newline="\n")

    # Shaders of different versions are counted apart: a newer package may ship what an older one lacked.
    shaders = Counter((report[SHADERS][0], line) for report in reports if SHADERS in report for line in report[SHADERS][1])
    files = Counter()
    for (_, line), count in shaders.items():
        files[line.split("\t")[1]] += 1
    print(f"compiled shaders: {len(shaders)} different ones in {len(files)} files")
    for file, count in files.most_common(15):
        print(f"  {count:5} {file}")
    if options.out:
        rows = sorted(shaders.items(), key=lambda item: (-item[1], item[0]))
        options.out.write_text("".join(f"{count}\t{head.lstrip('# ')}\t{line}\n" for (head, line), count in rows), encoding="utf-8", newline="\n")


if __name__ == "__main__":
    main()
