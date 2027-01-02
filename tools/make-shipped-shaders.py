"""Makes the shader store a package ships from the cache a cold run of that package left.

usage: python tools/make-shipped-shaders.py <run's Data/ShaderCacheORG/v3> <package folder> <name>

Copies the store's index and packs into <package>/ShaderCacheORG/pack/shaders/<name>, and the lists of pipelines and engine draw
programs the run used into <package>/ShaderCacheORG/pack, where a first start reads what to build ahead. A build reads only lists of its
own key layout, so they are made again for each package. The driver's pipeline caches stay behind: they belong to one machine.

Rules:
- Take the cache of a run with the package's own build, shader files, dxcompiler.dll and default settings. A store made from others never hits.
- Make the Vulkan one first, then run D3D12 with it installed: that run saves only what the first lacks.
- Never ship a player's own compiled files. Take their lists with tools/collect-shader-variants.py, and only what several players share,
  because a first start builds every listed pipeline.
"""
import re
import shutil
import sys
from pathlib import Path


def add_list(source, target):
    """Adds a run's list to the shipped one, or replaces that when it has another key layout. Returns the lines it then has."""
    lines = source.read_text(encoding="utf-8").splitlines()
    head = lines[:1] if lines and lines[0].startswith("#") else []
    known = target.read_text(encoding="utf-8").splitlines() if target.is_file() else []
    if (known[:1] if known and known[0].startswith("#") else []) != head:
        known = head
    seen = {line.rstrip() for line in known}
    known += [line for line in lines if line.rstrip() not in seen]
    target.write_text("\n".join(known) + "\n", encoding="utf-8", newline="\n")
    return len(known)


def main():
    if len(sys.argv) != 4 or not re.fullmatch(r"[\w-]+", sys.argv[3]):
        sys.exit(__doc__)
    store, package = Path(sys.argv[1]), Path(sys.argv[2])
    indexes = [store / name for name in ("index.a", "index.b") if (store / name).is_file()]
    packs = sorted((store / "packs").glob("*.pack"))
    if not indexes or not packs:
        sys.exit(f"no shader store in {store}")
    if not (package / "SKSE" / "Plugins" / "CommunityShaders.dll").is_file():
        sys.exit(f"{package} is not a package folder")
    out = package / "ShaderCacheORG" / "pack" / "shaders" / sys.argv[3]
    if out.exists():
        shutil.rmtree(out)
    (out / "packs").mkdir(parents=True)
    for path in indexes:
        shutil.copyfile(path, out / path.name)
    for path in packs:
        shutil.copyfile(path, out / "packs" / path.name)
    for path in (*store.glob("dclf-pipelines-*.txt"), store / "engine-draw-programs.txt"):
        if path.is_file() and not path.stem.endswith("-unbuildable"):
            print(f"{path.name}: {add_list(path, out.parent.parent / path.name)} lines")
    size = sum(path.stat().st_size for path in indexes + packs)
    print(f"{out}: {len(packs)} packs, {size / 2**20:.1f} MB")


if __name__ == "__main__":
    main()
