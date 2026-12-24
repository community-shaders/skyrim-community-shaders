"""Makes the shader store a package ships from the cache a cold run of that package left.

usage: python tools/make-shipped-shaders.py <run's Data/ShaderCacheORG/v3> <package folder> <name>

Copies the store's index and packs into <package>/ShaderCacheORG/pack/shaders/<name>. The driver's pipeline caches and DCLF's
manifests stay behind: they belong to one machine. docs/development/shader-cache.md ("The shipped store") has the rules.
"""
import re
import shutil
import sys
from pathlib import Path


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
    size = sum(path.stat().st_size for path in indexes + packs)
    print(f"{out}: {len(packs)} packs, {size / 2**20:.1f} MB")


if __name__ == "__main__":
    main()
