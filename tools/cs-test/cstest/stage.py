"""cs-test stage: a build into MO2 as the mod "CS AB <name>", mirrored (stale files deleted), with stage.json.

From a worktree: build/<preset>/CommunityShaders.dll, .pdb and CommunityShadersCrashDump.exe into
SKSE/Plugins, build/<preset>/D3D12Agility into SKSE/Plugins/CommunityShaders/D3D12, package/Shaders plus every features/*/Shaders into Shaders, and every features/*/SKSE (the
default presets) into SKSE, and the cache lists package/ ships into the folder the build caches in. The rest of the mod (the AIO's meshes, interface files and so on) comes from a
base AIO folder the first time.
From an AIO folder: the whole folder, as cs-ab.ps1 stage did (PDBs left out unless --pdb).
"""

import datetime
import fnmatch
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

PLUGIN_FILES = ["CommunityShaders.dll", "CommunityShaders.pdb", "CommunityShadersCrashDump.exe"]
# The folders in Data a build of ours caches in: its own, and the one before it, shared with builds without the render graph.
CACHE_FOLDERS = ("ShaderCacheORG", "ShaderCache")
ADDRESS_LIBRARY = Path("Address Library for SKSE Plugins") / "SKSE" / "Plugins"


class StageError(Exception):
    pass


def sha256(path):
    digest = hashlib.sha256()
    with open(path, "rb") as f:
        while chunk := f.read(4 * 1024 * 1024):
            digest.update(chunk)
    return digest.hexdigest()


def git_info(folder):
    folder = Path(folder)
    if not folder.exists():
        return None

    def git(*args):
        try:
            result = subprocess.run(["git", "-C", str(folder), *args], capture_output=True, text=True, timeout=60)
        except (OSError, subprocess.TimeoutExpired):
            return None
        return result.stdout.strip() if result.returncode == 0 else None

    sha = git("rev-parse", "HEAD")
    if not sha:
        return None
    return {
        "sha": sha,
        "branch": git("rev-parse", "--abbrev-ref", "HEAD") or "",
        "dirty": bool(git("status", "--porcelain", "--untracked-files=no")),
    }


def same(src, dst):
    try:
        a, b = src.stat(), dst.stat()
    except OSError:
        return False
    return a.st_size == b.st_size and int(a.st_mtime) == int(b.st_mtime)


def mirror_map(files, dest, exclude=()):
    """Makes dest hold exactly files (relative path -> source path). Files matching exclude are neither copied nor deleted.
    Returns (copied, deleted)."""
    dest = Path(dest)
    copied = deleted = 0
    wanted = {Path(rel).as_posix().lower(): (Path(rel), Path(src)) for rel, src in files.items()}
    for key, (rel, src) in wanted.items():
        target = dest / rel
        if not same(src, target):
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, target)
            copied += 1
    if dest.exists():
        for root, dirs, names in os.walk(dest, topdown=False):
            for name in names:
                path = Path(root) / name
                rel = path.relative_to(dest).as_posix()
                if any(fnmatch.fnmatch(name, p) for p in exclude):
                    continue
                if rel.lower() not in wanted:
                    path.unlink()
                    deleted += 1
            for name in dirs:
                folder = Path(root) / name
                try:
                    folder.rmdir()  # only when empty
                except OSError:
                    pass
    return copied, deleted


def tree(folder, exclude=()):
    folder = Path(folder)
    out = {}
    for root, _, names in os.walk(folder):
        for name in names:
            if any(fnmatch.fnmatch(name, p) for p in exclude):
                continue
            path = Path(root) / name
            out[path.relative_to(folder).as_posix()] = path
    return out


def shader_files(worktree, log=print):
    """package/Shaders, then each features/<Name>/Shaders over it, as relative path -> source."""
    worktree = Path(worktree)
    files = tree(worktree / "package" / "Shaders")
    if not (worktree / "package" / "Shaders" / "ORGModuleServices").exists():
        log("warning: package/Shaders/ORGModuleServices is missing (CMake copies it at configure time); the GenerateMips and resolve shaders will be missing")
    features = worktree / "features"
    if features.exists():
        for feature in sorted(p for p in features.iterdir() if p.is_dir()):
            for rel, src in tree(feature / "Shaders").items():
                if rel in files and not same(files[rel], src) and files[rel].read_bytes() != src.read_bytes():
                    log(f"warning: {rel} differs between {files[rel]} and {src}; the feature's copy wins")
                files[rel] = src
    return files


def feature_skse_files(worktree):
    """Each features/<Name>/SKSE (the default presets the AIO ships), as relative path under the mod -> source."""
    files = {}
    features = Path(worktree) / "features"
    if features.exists():
        for feature in sorted(p for p in features.iterdir() if p.is_dir()):
            for rel, src in tree(feature / "SKSE").items():
                files["SKSE/" + rel] = src
    return files


def stage_cache_lists(worktree, mod):
    """The lists package/<cache folder>/pack ships. The folder a stage has them in says where its build caches (lab.cache_folder),
    so a restage from another revision takes the other folder's away."""
    for folder in CACHE_FOLDERS:
        source, dest = Path(worktree) / "package" / folder / "pack", Path(mod) / folder / "pack"
        if source.is_dir():
            mirror_map(tree(source), dest)
        elif dest.is_dir():
            shutil.rmtree(dest)


def copy_map(files, dest):
    """Copies files (relative path -> source path) into dest where they differ, deleting nothing. Returns the count copied."""
    copied = 0
    for rel, src in files.items():
        target = Path(dest) / rel
        if not same(src, target):
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(src, target)
            copied += 1
    return copied


def pad(mod, count):
    # usvfs crashes the game when its file table grows while the game reads it, which a cold V1 shader cache
    # does. Empty files make MO2 grow the table before the game starts (cs-ab.ps1 -Pad).
    folder = Path(mod) / "_cs-ab-pad"
    folder.mkdir(parents=True, exist_ok=True)
    for i in range(1, count + 1):
        (folder / f"pad{i}").touch()


def address_audit(paths, source, log=print):
    """The worktree's Address Library audit (tools/re/address_audit.py) against the MO2 instance's libraries. An id a runtime's
    library lacks stops the game at its lookup, so a miss refuses the stage. A worktree without the tool, or an instance without
    the Address Library mod, is staged with a note."""
    tool = Path(source) / "tools" / "re" / "address_audit.py"
    libraries = paths.mods / ADDRESS_LIBRARY
    if not tool.exists():
        log("Address audit: the worktree has no tools/re/address_audit.py; not checked")
        return None
    if not libraries.is_dir():
        log(f"Address audit: no {libraries}; not checked")
        return None
    result = subprocess.run([sys.executable, str(tool), "--source", str(source), "--library-dir", str(libraries)], capture_output=True,
                            text=True)
    lines = [line for line in result.stdout.splitlines() if line.strip()]
    if result.returncode == 1:
        raise StageError("the Address Library audit failed (an id a runtime's library lacks stops the game; --no-address-audit "
                         "skips the check):\n" + "\n".join(line for line in lines if not line.startswith("address_audit: ")) +
                         ("\n" + lines[-1] if lines else ""))
    if result.returncode != 0:
        log(f"Address audit: not checked ({(result.stderr or result.stdout).strip()})")
        return None
    log(f"Address audit: {lines[-1].removeprefix('address_audit: ') if lines else 'passed'}")
    return lines[-1] if lines else ""


def stage(paths, source, name, preset="Dev-Fast", base_aio=None, pad_count=0, pdb=False, log=print, audit=True):
    source = Path(source).resolve()
    mod = paths.mods / f"CS AB {name}"
    manifest = {"name": name, "source": str(source), "staged_at": datetime.datetime.now().isoformat(timespec="seconds"), "mod": str(mod)}
    if (source / "SKSE" / "Plugins" / "CommunityShaders.dll").exists():
        manifest["mode"] = "aio"
        exclude = () if pdb else ("*.pdb",)
        copied, deleted = mirror_map(tree(source, exclude), mod, exclude)
        manifest["files"] = {"copied": copied, "deleted": deleted}
        dll = mod / "SKSE" / "Plugins" / "CommunityShaders.dll"
    elif (source / "src").exists() and (source / "package").exists():
        manifest["mode"] = "worktree"
        build = source / "build" / preset
        if not (build / "CommunityShaders.dll").exists():
            raise StageError(f"no {build / 'CommunityShaders.dll'}: build it first (BuildDevFast.bat), or pass --preset")
        if audit:
            manifest["address_audit"] = address_audit(paths, source, log)
        if not mod.exists():
            base = Path(base_aio) if base_aio else paths.root / "aio" / name
            if not (base / "SKSE" / "Plugins").exists():
                raise StageError(f"{mod} does not exist yet: pass --base-aio <an AIO folder> for the files a DLL build lacks")
            log(f"First stage of {name}: mirroring the base AIO {base}")
            mirror_map(tree(base, ("*.pdb",)), mod, ("*.pdb",))
            manifest["base_aio"] = str(base)
        # Without the AIO's plugin MO2 turns TerrainHelper.esp off in the shared profile, and every tester's loads hang.
        if not any(mod.glob("*TerrainHelper.esp")):
            raise StageError(f"{mod} has no TerrainHelper.esp: its base AIO lacks the AIO's plugin. Pass --base-aio with a full AIO "
                             f"(for example <MO2>/mods/CS AB nfg), or copy the plugin in")
        plugins = mod / "SKSE" / "Plugins"
        plugins.mkdir(parents=True, exist_ok=True)
        for file in PLUGIN_FILES:
            if (build / file).exists():
                shutil.copy2(build / file, plugins / file)
            else:
                log(f"warning: no {build / file}")
        # The D3D12 Agility SDK's runtime that native DirectX 12 loads on Windows 10 (cmake/RenderGraph.cmake puts it there).
        agility = build / "D3D12Agility"
        if agility.is_dir():
            manifest["d3d12_agility"] = {"copied": copy_map({f.name: f for f in agility.iterdir() if f.is_file()},
                                                            plugins / "CommunityShaders" / "D3D12")}
        else:
            log(f"warning: no {agility}; native DirectX 12 cannot load the Agility SDK in this stage")
        copied, deleted = mirror_map(shader_files(source, log), mod / "Shaders")
        manifest["shaders"] = {"copied": copied, "deleted": deleted}
        # Without the default presets the game starts on other lighting features, and every reference shot differs.
        manifest["feature_files"] = {"copied": copy_map(feature_skse_files(source), mod)}
        stage_cache_lists(source, mod)
        manifest["preset"] = preset
        manifest["git"] = {
            "cs": git_info(source),
            "OpenRenderGraph": git_info(source / "extern" / "OpenRenderGraph"),
            "BasicRHI": git_info(source / "extern" / "BasicRHI"),
        }
        dll = plugins / "CommunityShaders.dll"
    else:
        raise StageError(f"{source} is neither a worktree (src, package, build) nor an AIO folder (SKSE/Plugins/CommunityShaders.dll)")
    if pad_count:
        pad(mod, pad_count)
    stat = dll.stat()
    manifest["dll"] = {
        "sha256": sha256(dll),
        "size": stat.st_size,
        "mtime": datetime.datetime.fromtimestamp(stat.st_mtime).isoformat(timespec="seconds"),
    }
    paths.stages.mkdir(parents=True, exist_ok=True)
    (paths.stages / f"{name}.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    return manifest


def load_manifest(paths, name):
    path = paths.stages / f"{name}.json"
    if path.exists():
        return json.loads(path.read_text(encoding="utf-8"))
    return None
