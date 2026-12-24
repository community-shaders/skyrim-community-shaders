"""Lab slots: copies of the game that run side by side, one game each (README "Lab").

The lab folder (CS_TEST_LAB, paths.DEFAULT_LAB) sits on the game's volume, so the game's files hard-link into it:

    mods/<mod>/        copies of the MO2 mods that live on another volume; mods/_overwrite/ is MO2's overwrite folder
    ShaderCache/       the first shared shader cache; it seeds each stage's cache
    ShaderCaches/<stage>/  a stage's shared shader cache; <stage>.json beside it holds its generation
    slots/<n>/game/    a slot's game folder: the game folder's own files, and Data built from the layers
    slots/<n>/home/    the slot's Documents and local AppData: INIs, plugins.txt, the save, the SKSE logs
    slots/<n>/manifest.json   what each file in the slot's Data came from
    slots/<n>/slot.json       the stage cache and generation it holds, a run's cache that is not put back yet, and its last
                              game's PID

Data is MO2's view of the game: the game's own Data, then each enabled mod by priority, then the staged build, then
overwrite. Every CS mod in the mod list is left out but the staged one. A file the game or a plugin may write is copied
into the slot; every other file is a hard link. Nothing is ever written through a hard link: a file is deleted before it
is replaced, so the installed game and the mirrors never change.
"""

import fnmatch
import json
import os
import shutil
import time
from dataclasses import dataclass
from pathlib import Path

from . import locks, mo2, procs
from .paths import GAME_EXE, LOG_FILE, SKYRIM, STATUS_FILE, TEST_FILE

LOADER = "skse64_loader.exe"
HELPER_NAME = "!CSTestLab.dll"
HELPER_ERROR = "CSTestLab-error.txt"
HELPER_MARKER = "cs-test-lab.json"
OVERWRITE = "_overwrite"
DEFAULT_SLOTS = 3

# Copied into a slot, never linked: files a game or plugin writes. Configs anywhere, every SKSE file but code, and everything in
# overwrite, which holds what the games wrote (Community Shaders rewrites its water flowmap textures there at each start). Its
# grass cache is linked: No Grass In Objects writes it only in its precache mode (PrecacheGrass.txt), which no run uses.
CONFIG_EXT = (".ini", ".json", ".toml", ".yaml", ".yml", ".txt", ".cfg", ".config", ".xml", ".log")
CODE_EXT = (".dll", ".pdb", ".exe")
# Never in a slot: RenderDoc captures (14 GB in overwrite), MO2's meta.ini, cs-ab's usvfs padding, and the shader cache,
# which has its own copy per slot (prepare_cache).
EXCLUDE_NAMES = ("*.rdc",)
EXCLUDE_ROOT = ("meta.ini", "_cs-ab-pad", "shadercache", "shadercacheorg")
# The game folder's own files: copied, but these are left out (captures, dumps, screenshots, logs) or hard-linked.
ROOT_SKIP = ("*.rdc", "*.dmp", "*.log", "*.png", "*.bak", "*.unpacked")
ROOT_LINK = ("*.pdb",)


class LabError(Exception):
    pass


@dataclass
class Entry:
    rel: str
    src: str
    size: int
    mtime: int  # ns
    mode: str  # "link" or "copy"


class Slot:
    def __init__(self, lab, number, kind=SKYRIM):
        self.number = number
        self.kind = kind
        self.dir = Path(lab) / "slots" / str(number)
        self.game = self.dir / "game"
        self.data = self.game / "Data"
        self.home = self.dir / "home"
        self.documents = self.home / "Documents" / "My Games" / kind.folder
        self.skse = self.home / "Documents" / "My Games" / kind.skse_folder / "SKSE"
        self.saves = self.home / "Documents" / "My Games" / kind.saves
        self.local = self.home / "AppData" / "Local" / kind.folder
        self.manifest = self.dir / "manifest.json"
        self.state_path = self.dir / "slot.json"
        self.exe = self.game / GAME_EXE

    @property
    def cache(self):
        """The cache folder of the build the slot holds a cache for (cache_folder): a run's put-back needs it after the stage changed."""
        return self.data / self.state().get("cache_folder", OLD_CACHE_FOLDER)

    def state(self):
        try:
            return json.loads(self.state_path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            return {}

    def set_state(self, **values):
        state = self.state()
        state.update(values)
        locks.write_json(self.state_path, state)


def same_volume(a, b):
    return os.path.splitdrive(str(Path(a).resolve()))[0].lower() == os.path.splitdrive(str(Path(b).resolve()))[0].lower()


def same_file(size_a, mtime_a, size_b, mtime_b):
    # Times in nanoseconds: a copy keeps its source's time exactly (NTFS keeps 100 ns), and a game's rewrite changes it.
    return size_a == size_b and mtime_a == mtime_b


def excluded(rel_lower):
    first = rel_lower.split("/", 1)[0]
    if first in EXCLUDE_ROOT:
        return True
    name = rel_lower.rsplit("/", 1)[-1]
    return any(fnmatch.fnmatch(name, p) for p in EXCLUDE_NAMES)


def scan(root, skip_top=(), exact=False):
    """Every file under root: lower-case relative path -> (relative path, full path, size, mtime in ns). Missing root: empty.

    By default the size and time come from the folder listing, which is fast. Windows updates a file's listing entry only when
    its last handle closes, so a file still open in another process lists its old size and time. exact reads them from each
    file instead, which is right however the file was last written."""
    out = {}
    root = Path(root)
    if not root.exists():
        return out
    stack = [("", str(root))]
    while stack:
        prefix, folder = stack.pop()
        with os.scandir(folder) as entries:
            for entry in entries:
                rel = f"{prefix}{entry.name}"
                if entry.is_dir(follow_symlinks=False):
                    if not prefix and entry.name.lower() in skip_top:
                        continue
                    stack.append((rel + "/", entry.path))
                else:
                    stat = os.stat(entry.path, follow_symlinks=False) if exact else entry.stat(follow_symlinks=False)
                    out[rel.lower()] = (rel, entry.path, stat.st_size, stat.st_mtime_ns)
    return out


def copied(rel_lower, kind):
    """Whether a file is copied into a slot rather than hard-linked."""
    if kind in ("stage", "helper"):
        return True
    if kind == "overwrite":
        return not rel_lower.startswith("grass/")
    name = rel_lower.rsplit("/", 1)[-1]
    ext = os.path.splitext(name)[1]
    if rel_lower.split("/", 1)[0] == "skse":
        return ext not in CODE_EXT
    return ext in CONFIG_EXT


def replace(src, dst, mode):
    """Puts src at dst as a hard link or a copy. An existing dst is deleted first, so nothing is written through a hard link.
    Mode "whole" copies under a .tmp name and renames, so a killed copy never leaves part of a file at dst."""
    dst = Path(dst)
    # A game that just exited can hold its files (a mapped DLL, open plugins) for a few seconds more.
    deadline = time.monotonic() + 30
    while True:
        try:
            if dst.exists() or dst.is_symlink():
                dst.unlink()
            break
        except PermissionError as error:
            if time.monotonic() >= deadline:
                raise LabError(f"cannot replace {dst} ({error}): a running game has it open") from error
            time.sleep(1)
        except OSError as error:
            raise LabError(f"cannot replace {dst} ({error})") from error
    dst.parent.mkdir(parents=True, exist_ok=True)
    if mode == "link":
        os.link(src, dst)
    elif mode == "whole":
        temporary = dst.with_name(dst.name + ".tmp")
        shutil.copy2(src, temporary)
        temporary.replace(dst)
    else:
        shutil.copy2(src, dst)


def is_store_index(rel_lower):
    return rel_lower.rsplit("/", 1)[-1] in ("index.a", "index.b")


def mirror(src_root, dst_root, exclude=excluded, log=print, exact=False, on_change=None):
    """Makes dst_root hold copies of src_root's files (only changed ones are copied). Returns (copied, deleted). on_change is
    called once before the first change, if there is one.

    A file counts as unchanged when its size and time match. exact reads them from each file (see scan), as the shader cache
    needs: a pack a game appended to can keep its old listing entry, and comparing listings then left the appended pack
    behind while the index that points into it was copied. exact also keeps dst_root readable if the copy is stopped halfway:
    each file appears whole, the store's indexes come after the packs they point into, and old files go last."""
    wanted = {k: v for k, v in scan(src_root, exact=exact).items() if not exclude(k)}
    have = scan(dst_root, exact=exact)
    old = [path for key, (_, path, _, _) in have.items() if key not in wanted]
    new = [(key, rel, path) for key, (rel, path, size, mtime) in wanted.items()
           if key not in have or not same_file(have[key][2], have[key][3], size, mtime)]
    if on_change and (old or new):
        on_change()

    def delete_old():
        for path in old:
            try:
                os.unlink(path)
            except FileNotFoundError:
                pass  # another process's temporary file, gone since the listing
            except OSError as error:
                raise LabError(f"cannot delete {path} ({error}): a running game has it open") from error

    if not exact:
        delete_old()
    for _, rel, path in sorted(new, key=lambda item: is_store_index(item[0])):
        replace(path, Path(dst_root) / rel, "whole" if exact else "copy")
    if exact:
        delete_old()
    return len(new), len(old)


class Lab:
    """The lab folder and its shared parts."""

    def __init__(self, paths):
        self.paths = paths
        self.root = Path(paths.lab)
        self.mirrors = self.root / "mods"
        self.cache = self.root / "ShaderCache"
        self.caches = self.root / "ShaderCaches"
        self.locks = paths.locks

    def slot(self, number):
        return Slot(self.root, number, self.paths.kind)

    def stage_cache(self, stage):
        """A stage's shared shader cache and the file that holds its generation."""
        return self.caches / stage, self.caches / f"{stage}.json"

    def lock(self, name, command=""):
        return locks.Lock(self.locks / f"{name}.lock", command)

    # The mod list.

    def enabled_mods(self):
        """MO2's enabled mods, lowest priority first, without the CS mods (one of them, the staged build, goes on top)."""
        lines = mo2.read_lines(self.paths.modlist)
        mods = [line[1:] for line in lines if line.startswith("+") and not mo2.CS_MOD.match(line)]
        return list(reversed(mods))

    def mod_source(self, name):
        """Where a mod's files are linked from: MO2's own folder on the lab's volume, else the lab's copy."""
        folder = self.paths.overwrite if name == OVERWRITE else self.paths.mods / name
        return folder if same_volume(folder, self.root) else self.mirrors / name

    def refresh_mirrors(self, mods, log=print):
        """Brings the lab's copies of the mods on another volume (and overwrite) up to date with MO2."""
        started = time.monotonic()
        total_copied = total_deleted = 0
        for name in list(mods) + [OVERWRITE]:
            folder = self.paths.overwrite if name == OVERWRITE else self.paths.mods / name
            if not folder.exists():
                raise LabError(f"the mod list names {name}, but {folder} does not exist")
            if same_volume(folder, self.root):
                continue
            copied_n, deleted = mirror(folder, self.mirrors / name)
            if copied_n or deleted:
                log(f"  lab copy of {name}: {copied_n} files copied, {deleted} deleted")
            total_copied += copied_n
            total_deleted += deleted
        if total_copied or total_deleted:
            log(f"Lab mod copies refreshed in {time.monotonic() - started:.1f} s")

    def data_entries(self, mods, stage_mod, plugins_only=False):
        """The slot's Data: lower-case relative path -> Entry, from the layers in MO2's order.

        plugins_only (build.cs_off) takes only the staged build's plugin files (TerrainHelper.esp), not its DLLs or shaders."""
        game_data = Path(self.paths.game) / "Data"
        layers = [(game_data, "game")]
        layers += [(self.mod_source(m), "mod") for m in mods]
        if stage_mod and not plugins_only:
            layers.append((self.paths.mods / stage_mod, "stage"))
        layers.append((self.mod_source(OVERWRITE), "overwrite"))
        entries = {}
        for root, kind in layers:
            linkable = same_volume(root, self.root)
            for key, (rel, path, size, mtime) in scan(root).items():
                if excluded(key):
                    continue
                mode = "copy" if copied(key, kind) or not linkable else "link"
                entries[key] = Entry(rel, path, size, mtime, mode)
        # A run without Community Shaders still loads the AIO's TerrainHelper.esp: the profile's plugins.txt enables it and the
        # lab saves depend on it, so without it the save never loads. Its plugin is data only; no CS code comes with it.
        if stage_mod and plugins_only:
            for plugin in plugins_of(self.paths.mods / stage_mod):
                path = self.paths.mods / stage_mod / plugin
                stat = path.stat()
                entries[plugin.lower()] = Entry(plugin, str(path), stat.st_size, stat.st_mtime_ns, "copy")
        helper = Path(self.paths.helper)
        if not helper.exists():
            raise LabError(f"no lab helper at {helper}: build it with tools/cs-test/lab/plugin/build.cmd")
        stat = helper.stat()
        rel = f"SKSE/Plugins/{HELPER_NAME}"
        entries[rel.lower()] = Entry(rel, str(helper), stat.st_size, stat.st_mtime_ns, "copy")
        return entries

    def root_entries(self):
        """The game folder's own files (not its folders), and steam_appid.txt."""
        entries = {}
        for entry in os.scandir(self.paths.game):
            if not entry.is_file() or any(fnmatch.fnmatch(entry.name.lower(), p) for p in ROOT_SKIP):
                continue
            stat = entry.stat()
            mode = "link" if any(fnmatch.fnmatch(entry.name.lower(), p) for p in ROOT_LINK) else "copy"
            entries[entry.name.lower()] = Entry(entry.name, entry.path, stat.st_size, stat.st_mtime_ns, mode)
        if not (Path(self.paths.game) / LOADER).exists():
            raise LabError(f"no {LOADER} in {self.paths.game}")
        if not self.paths.kind.app_id:
            return entries
        # Steam starts the installed game instead of this one without it.
        appid = self.root / "steam_appid.txt"
        app_id = self.paths.kind.app_id
        if not appid.exists() or appid.read_text(encoding="ascii") != app_id:
            appid.parent.mkdir(parents=True, exist_ok=True)
            appid.write_text(app_id, encoding="ascii")
        stat = appid.stat()
        entries["steam_appid.txt"] = Entry("steam_appid.txt", str(appid), stat.st_size, stat.st_mtime_ns, "copy")
        return entries


def sync(target, entries, manifest_path, skip_top=(), top_only=False, log=print):
    """Makes target hold exactly entries: unchanged files stay, changed ones are replaced, extra ones deleted.
    Returns (placed, deleted)."""
    try:
        manifest = json.loads(Path(manifest_path).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        manifest = {}
    target = Path(target)
    if top_only:
        have = {}
        if target.exists():
            for entry in os.scandir(target):
                if entry.is_file():
                    stat = entry.stat()
                    have[entry.name.lower()] = (entry.name, entry.path, stat.st_size, stat.st_mtime_ns)
    else:
        have = scan(target, skip_top)
    deleted = placed = 0
    for key, (_, path, _, _) in have.items():
        if key not in entries:
            try:
                os.unlink(path)
            except OSError as error:
                raise LabError(f"cannot delete {path} ({error})") from error
            deleted += 1
    record = {}
    for key, e in entries.items():
        old = have.get(key)
        known = manifest.get(key)
        record[key] = [e.src, e.size, e.mtime, e.mode]
        if old and known and known[0] == e.src and known[3] == e.mode and same_file(known[1], known[2], e.size, e.mtime) \
                and same_file(old[2], old[3], e.size, e.mtime):
            continue
        replace(e.src, target / e.rel, e.mode)
        placed += 1
    locks.write_json(manifest_path, record)
    return placed, deleted


def build_slot(lab, slot, mods, stage_mod, log=print, plugins_only=False):
    """Brings a slot's game folder to this run's mod list and staged build (with plugins_only, just the build's plugins)."""
    started = time.monotonic()
    root_placed, root_deleted = sync(slot.game, lab.root_entries(), slot.dir / "manifest-root.json", top_only=True)
    entries = lab.data_entries(mods, stage_mod, plugins_only)
    placed, deleted = sync(slot.data, entries, slot.manifest, skip_top=("shadercache", "shadercacheorg"))
    copies = sum(1 for e in entries.values() if e.mode == "copy")
    log(f"Slot {slot.number}: {len(entries)} files in Data ({copies} copied, the rest hard links); {placed + root_placed} placed, "
        f"{deleted + root_deleted} deleted, in {time.monotonic() - started:.1f} s")


def plugins_of(folder):
    """The plugin files at a mod's root."""
    folder = Path(folder)
    if not folder.exists():
        return []
    return sorted(p.name for p in folder.iterdir() if p.is_file() and p.suffix.lower() in (".esp", ".esm", ".esl"))


ESM_FLAG = 0x1


def plugin_header(path):
    """A plugin's masters, and whether it loads among the masters (ESM flag, or an .esm or .esl file). An .esp with only the light
    flag keeps its place among the plain plugins.

    Reads the TES4 record's MAST subrecords. A file that is not a TES4 plugin has no masters."""
    path = Path(path)
    with open(path, "rb") as file:
        data = file.read(65536)
    is_master = path.suffix.lower() in (".esm", ".esl")
    if len(data) < 24 or data[:4] != b"TES4":
        return [], is_master
    size = int.from_bytes(data[4:8], "little")
    flags = int.from_bytes(data[8:12], "little")
    masters = []
    at, end = 24, min(24 + size, len(data))
    while at + 6 <= end:
        kind = data[at:at + 4]
        length = int.from_bytes(data[at + 4:at + 6], "little")
        if kind == b"MAST":
            masters.append(data[at + 6:at + 6 + length].split(b"\0", 1)[0].decode("latin-1"))
        at += 6 + length
    return masters, is_master or bool(flags & ESM_FLAG)


def order_plugins(plugins, available):
    """The run-only plugins in load order: the master-flagged ones first, each after its masters, otherwise as given.

    plugins: (name, path) pairs. available: lower-case names the run already loads (the profile's enabled plugins and the
    game's own). Raises LabError for a master that nothing in the run loads."""
    info = {name.lower(): (name, *plugin_header(path)) for name, path in plugins}
    loaded = set(available)
    order = []
    for want_master in (True, False):
        pending = [key for key, (_, _, is_master) in info.items() if is_master == want_master]
        while pending:
            ready = [key for key in pending if all(m.lower() in loaded for m in info[key][1])]
            if not ready:
                key = pending[0]
                missing = [m for m in info[key][1] if m.lower() not in loaded and m.lower() not in info]
                if missing:
                    raise LabError(f"mods_on plugin {info[key][0]} needs {', '.join(missing)}, which this run does not load")
                raise LabError(f"mods_on plugins {', '.join(info[k][0] for k in pending)}: their masters are in a cycle "
                               "or a master-flagged plugin needs a plain one")
            for key in ready:
                order.append(info[key][0])
                loaded.add(key)
                pending.remove(key)
    return order


def enabled_plugins(paths, plugins_off=()):
    """Lower-case names of the profile's enabled plugins and the game's own Data plugins, without plugins_off.

    The game's own (Skyrim.esm, the DLC, Creation Club) load without a plugins.txt line."""
    off = {p.lower() for p in plugins_off}
    lines = (paths.profile_dir / "plugins.txt").read_text(encoding="utf-8-sig").splitlines()
    names = {line[1:].strip().lower() for line in lines if line.startswith("*")}
    data = Path(paths.game) / "Data"
    if data.exists():
        names |= {p.name.lower() for p in data.iterdir() if p.is_file() and p.suffix.lower() in (".esm", ".esl")}
    return names - off


def profile_flag(paths, name):
    settings = paths.profile_dir / "settings.ini"
    text = settings.read_text(encoding="latin-1") if settings.exists() else ""
    return any(line.strip().lower().replace(" ", "") == f"{name.lower()}=true" for line in text.splitlines())


def ini_folder(paths):
    """Where the game's INIs come from: the profile's own with LocalSettings=true, else the user's Documents."""
    return paths.profile_dir if profile_flag(paths, "LocalSettings") else paths.game_documents


def saves_folder(paths):
    return paths.profile_dir / "saves" if profile_flag(paths, "LocalSaves") else paths.game_documents / "Saves"


# The lab character's id, the second field of a save's name (Save96_00000000_0_..._Tamriel_...). A save of another character,
# such as one the user made on a new game, starts the game somewhere else and can bring up a new game's prompts (Survival Mode).
LAB_CHARACTER = "00000000"


def save_character(path):
    """The character id in a save's file name, or "" when the name has none."""
    parts = path.stem.split("_")
    return parts[1] if len(parts) > 2 else ""


def pick_save(paths, save, autoload_save="", log=print):
    """The save a run loads: for "autoload" the pinned autoload_save (game.autoload_save) when it names one, else the newest save
    of the lab character (LAB_CHARACTER); else the named one. Only the picked save is copied into the slot, so the autoload mod
    there loads it whatever else is newer."""
    folder = saves_folder(paths)
    if save == "autoload" and autoload_save:
        save = autoload_save
    elif save == "autoload":
        saves = sorted(folder.glob("*.ess"), key=lambda p: p.stat().st_mtime) if folder.exists() else []
        lab = [p for p in saves if save_character(p) == LAB_CHARACTER]
        if not lab:
            raise LabError(f"no saves of the lab character {LAB_CHARACTER} in {folder} for the autoload mod to load")
        others = [p.name for p in saves if p.stat().st_mtime > lab[-1].stat().st_mtime and save_character(p) != LAB_CHARACTER]
        if others:
            log(f"autoload: {len(others)} newer save(s) of another character left out ({others[-1]}); loading {lab[-1].name}")
        return lab[-1]
    path = folder / f"{save}.ess"
    if not path.exists():
        raise LabError(f"save '{save}' not found in {folder}")
    return path


def empty_folder(folder, wait_s=30):
    """Deletes a folder's contents and makes it again. A game's last handles can outlive it briefly, so it retries for a while."""
    deadline = time.monotonic() + wait_s
    while True:
        try:
            if folder.exists():
                shutil.rmtree(folder)
            folder.mkdir(parents=True)
            return
        except PermissionError as error:
            if time.monotonic() >= deadline:
                raise LabError(f"cannot empty {folder} ({error}): something still has a file in it open") from error
            time.sleep(1)


def write_home(paths, slot, contract, prefs, plugins_off, set_ini_values, log=print, plugins_on=(), autoload_save="", game_ini=None):
    """The slot's Documents and local AppData for one run: INIs (kept running unfocused), the one save it loads, plugins.txt and
    the test file. The SKSE folder starts empty, so the run's logs are its own.

    plugins.txt is the profile's without plugins_off, then plugins_on (already in load order) enabled after the profile's own."""
    for folder in (slot.skse, slot.saves):
        empty_folder(folder)
    source = ini_folder(paths)
    prefix = slot.kind.ini_prefix
    for name in (f"{prefix}.ini", f"{prefix}Prefs.ini", f"{prefix}Custom.ini"):
        src = source / name
        dst = slot.documents / name
        dst.unlink(missing_ok=True)
        if src.exists():
            shutil.copy2(src, dst)
    skyrim = slot.documents / f"{prefix}.ini"
    if not skyrim.exists():
        raise LabError(f"no {prefix}.ini in {source}")
    # Several games run at once and none has the focus.
    values = {"General": {"bAlwaysActive": True}}
    for section, keys in (game_ini or {}).items():
        values.setdefault(section, {}).update(keys)
    skyrim.write_text(set_ini_values(skyrim.read_text(encoding="latin-1"), values), encoding="latin-1", newline="\r\n")
    if game_ini:
        log(f"Game INI: {', '.join(f'{s}.{k}' for s, keys in game_ini.items() for k in keys)} written into the slot's {prefix}.ini")
    target = slot.documents / f"{prefix}Prefs.ini"
    if not target.exists():
        raise LabError(f"no {prefix}Prefs.ini in {source}")
    # The game loads plugins.txt's plugins only with bEnableFileSelection=1 in SkyrimPrefs.ini's [Launcher]. MO2 does not need
    # it, so the user's file may lack it.
    values = {"Launcher": {"bEnableFileSelection": True}}
    for section, keys in prefs.items():
        values.setdefault(section, {}).update(keys)
    target.write_text(set_ini_values(target.read_text(encoding="latin-1"), values), encoding="latin-1", newline="\r\n")
    if prefs:
        log(f"Prefs INI: {', '.join(f'{s}.{k}' for s, keys in prefs.items() for k in keys)} written into the slot's SkyrimPrefs.ini")
    save = None
    if contract["game"]["save"]:  # empty: game.save = "none"
        save = pick_save(paths, contract["game"]["save"], autoload_save, log=log)
        shutil.copy2(save, slot.saves / save.name)
        if save.with_suffix(".skse").exists():
            shutil.copy2(save.with_suffix(".skse"), slot.saves / save.with_suffix(".skse").name)
    slot.local.mkdir(parents=True, exist_ok=True)
    off = {p.lower() for p in plugins_off}
    lines = (paths.profile_dir / "plugins.txt").read_text(encoding="utf-8-sig").splitlines()
    kept = [line for line in lines if line.lstrip("*").strip().lower() not in off]
    if plugins_on:
        added = {p.lower() for p in plugins_on}
        kept = [line for line in kept if line.lstrip("*").strip().lower() not in added] + [f"*{p}" for p in plugins_on]
    # Bytes, not text: text mode would turn each \r\n into \r\r\n, and the game would find no plugin by those names.
    (slot.local / "plugins.txt").write_bytes(("\r\n".join(kept) + "\r\n").encode("utf-8"))
    order = paths.profile_dir / "loadorder.txt"
    if order.exists():
        shutil.copy2(order, slot.local / "loadorder.txt")
    (slot.home / HELPER_MARKER).unlink(missing_ok=True)
    (slot.data / "SKSE" / "Plugins" / HELPER_ERROR).unlink(missing_ok=True)
    (slot.skse / TEST_FILE).write_text(json.dumps(contract, indent=2), encoding="utf-8")
    return save.stem if save else "(none)"


# The shader cache. The store keeps one writer per folder (a named mutex from the folder's path), and every game rewrites its
# pipeline cache whole, so two games never share a folder. Each slot has its own copy. Each stage has its own shared cache:
# stages built from different sources compile different shaders, and one shared cache made their runs replace each other's
# work. A stage's shared cache is the newest a run on that stage finished with: a run starts from it and puts its copy back when
# no other run on the stage did so meanwhile. A new stage's cache starts as a copy of the stage cache a run put back last (stages
# are mostly built from the newest sources, so it holds the newest shaders), else the first shared cache (ShaderCache), else
# MO2's; only the new stage's own changes compile.
#
# A run's copy is put back however the run ended, once its game is gone. A game stopped at any moment leaves a cache the next one
# can read: the store appends shaders to packs, where each record has a hash and a start drops a torn last one; it saves its
# index over the older of two copies, each with a hash; and the other caches are written to a .tmp file and renamed.
#
# <stage>.json holds the generation and the run that put it there. slot.json's cache_pending names the run whose copy is still to
# be put back. A run leaves it when its cs-test was killed too, and the slot's next run then puts that copy back first.
#
# Both functions return what they decided and why, for the run folder's cache.json.

CACHE_RECORD = "cache.json"


CACHE_FOLDER = "ShaderCacheORG"
OLD_CACHE_FOLDER = "ShaderCache"  # builds without the render graph, and ours from before it had its own folder


def cache_folder(lab, stage):
    """The folder in Data that a stage's build caches in: the one its package ships its lists in."""
    mod = lab.paths.mods / f"CS AB {stage}"
    return CACHE_FOLDER if (mod / CACHE_FOLDER / "pack").is_dir() else OLD_CACHE_FOLDER


def foreign_build(lab, stage):
    """Whether a stage is a build without the render graph (upstream's). It ships no lists, and it deletes our store."""
    mod = lab.paths.mods / f"CS AB {stage}"
    return mod.is_dir() and not any((mod / name / "pack").is_dir() for name in (CACHE_FOLDER, OLD_CACHE_FOLDER))


def cache_state(lab, stage):
    try:
        state = json.loads(lab.stage_cache(stage)[1].read_text(encoding="utf-8"))
        return state if isinstance(state.get("generation"), int) else {}
    except (OSError, ValueError, AttributeError):
        return {}


def cache_generation(lab, stage):
    return cache_state(lab, stage).get("generation", 0)


def newest_stage_cache(lab, exclude):
    """The stage cache a run put back last (its generation file is the newest), other than exclude's, of the same kind of build
    (only ours has a v3 store); None without one."""
    ours = not foreign_build(lab, exclude)
    states = [state for state in lab.caches.glob("*.json")
              if state.stem != exclude and (lab.caches / state.stem).is_dir() and (lab.caches / state.stem / "v3").is_dir() == ours]
    if not states:
        return None
    return lab.caches / max(states, key=lambda state: state.stat().st_mtime).stem


def cache_seed(lab, stage):
    """The folder a new stage's cache is copied from, and why that one."""
    newest = newest_stage_cache(lab, stage)
    if newest:
        put_back = time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(lab.stage_cache(newest.name)[1].stat().st_mtime))
        return newest, f"the stage cache put back last ({put_back}, generation {cache_generation(lab, newest.name)})"
    if foreign_build(lab, stage):
        return None, "a build without the render graph, and no other stage has a cache of that kind: empty"
    if lab.cache.exists():
        return lab.cache, "no other stage has a cache: the first shared one"
    return lab.paths.overwrite / "ShaderCache", "the lab has no cache yet: MO2's"


def write_cache_record(run_dir, **parts):
    """Adds parts to a run folder's record of its cache decisions."""
    path = Path(run_dir) / CACHE_RECORD
    try:
        record = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        record = {}
    record.update(parts)
    locks.write_json(path, record)
    return record


def recover_cache(lab, slot, log=print):
    """Puts back the cache of the slot's last run when that run's cs-test was killed before it could. Returns the decision, or
    None when nothing was left."""
    pending = slot.state().get("cache_pending")
    if not pending:
        return None
    held = slot.state()
    if (pending.get("stage"), pending.get("generation")) != (held.get("cache_stage"), held.get("cache")):
        # An older cs-test, which knows no pending caches, has used the slot since.
        slot.set_state(cache=-1, cache_pending=None)
        return None
    run = pending.get("run") or "a run"
    if not pending.get("keep"):
        why = "a private cache"
    elif procs.pids_of(slot.exe):
        why = "its game is still running"
    else:
        why = None
        log(f"Slot {slot.number}: {run} ended without putting its shader cache back: doing that first")
    end = merge_cache(lab, slot, clean=why is None, log=log, why=why)
    folder = lab.paths.runs / run
    if folder.is_dir():
        write_cache_record(folder, end={**end, "by": "the slot's next run"})
    return {"run": run, **end}


def prepare_cache(lab, slot, stage, cold, log=print, run=None, keep=True):
    """Before a run: the slot's cache from the stage's shared one (or empty for a cold run). run names the run, and keep says
    whether its copy goes back afterwards."""
    record = {"stage": stage, "slot": slot.number}
    recovered = recover_cache(lab, slot, log)
    if recovered:
        record["recovered"] = recovered
    slot.set_state(cache_folder=cache_folder(lab, stage))
    if cold:
        slot.set_state(cache=-1, cache_stage=None, cache_run=None, cache_pending=None)
        if slot.cache.exists():
            shutil.rmtree(slot.cache)
        log(f"Slot {slot.number}: empty shader cache for this run (build.shader_cache = cold)")
        return {**record, "action": "empty", "reason": "build.shader_cache = cold"}
    shared, state = lab.stage_cache(stage)
    lock = lab.lock("cache", f"slot {slot.number} cache")
    lock.acquire(600, log=log)
    try:
        if cache_generation(lab, stage) == 0:
            seed, reason = cache_seed(lab, stage)
            log(f"Making stage {stage}'s shared shader cache from {seed or 'nothing'}: {reason}")
            started = time.monotonic()
            shared.mkdir(parents=True, exist_ok=True)
            copied_n, deleted = mirror(seed, shared, exclude=lambda _: False, exact=True) if seed else (0, 0)
            seconds = round(time.monotonic() - started, 1)
            record["seed"] = {"from": str(seed or ""), "reason": reason, "copied": copied_n, "deleted": deleted, "seconds": seconds}
            locks.write_json(state, {"generation": 1, "run": run, "seed": {"from": str(seed or ""), "reason": reason}})
            log(f"  {seconds} s")
        current = cache_state(lab, stage)
        generation, put_back_by = current["generation"], current.get("run")
        record.update(generation=generation, put_back_by=put_back_by)
        if put_back_by is None:
            record["note"] = "the generation file names no run: an older cs-test or a person wrote it"
        held = slot.state()
        if held.get("cache_stage") == stage and held.get("cache") == generation and held.get("cache_run") == put_back_by:
            record.update(action="reused", reason="the slot already holds this generation", copied=0, deleted=0)
            log(f"Slot {slot.number}: already holds stage {stage}'s shared shader cache (generation {generation})")
        else:
            if held.get("cache_stage") != stage:
                reason = f"the slot held stage {held.get('cache_stage')}'s"
            elif held.get("cache", -1) < 0:
                reason = "the slot's own was not kept"
            else:
                reason = f"the slot held generation {held['cache']} from {held.get('cache_run')}"
            started = time.monotonic()
            # Nothing valid while files change: a copy that is stopped halfway starts over.
            slot.set_state(cache=-1, cache_stage=None, cache_run=None)
            copied_n, deleted = mirror(shared, slot.cache, exclude=lambda _: False, exact=True)
            seconds = round(time.monotonic() - started, 1)
            record.update(action="copied", reason=reason, copied=copied_n, deleted=deleted, seconds=seconds)
            log(f"Slot {slot.number}: shader cache from stage {stage}'s shared one (generation {generation}): {copied_n} files copied, "
                f"{deleted} deleted, in {seconds} s")
        slot.set_state(cache=generation, cache_stage=stage, cache_run=put_back_by,
                       cache_pending={"run": run, "keep": keep, "stage": stage, "generation": generation})
    finally:
        lock.release()
    return record


def place_pack(lab, slot, stage, log=print):
    """Before a run, after prepare_cache: the files the staged build ships for its cache folder (<folder>/pack, read-only to the
    game), which build_slot leaves out with the rest of that folder. They never go into the stage's shared cache."""
    mod = lab.paths.mods / f"CS AB {stage}"
    source = mod / cache_folder(lab, stage) / "pack"
    target = slot.cache / "pack"
    if not source.is_dir():
        if target.exists():
            shutil.rmtree(target)
        return
    target.mkdir(parents=True, exist_ok=True)
    copied_n, deleted = mirror(source, target, exclude=lambda _: False, exact=True)
    if copied_n or deleted:
        log(f"Slot {slot.number}: the build's shipped cache files: {copied_n} copied, {deleted} deleted")


def merge_cache(lab, slot, clean, log=print, why=None):
    """After a run: the slot's cache becomes its stage's shared one, unless the caller says it can't be kept (clean false, and why:
    a private cache, or a game still running) or another run on the stage put its cache back since this one started. A slot
    whose cache is not kept starts from the shared one next time."""
    held_state = slot.state()
    held = held_state.get("cache")
    stage = held_state.get("cache_stage")
    run = (held_state.get("cache_pending") or {}).get("run")

    def not_kept(reason, **more):
        slot.set_state(cache=-1, cache_pending=None)
        return {"kept": False, "reason": reason, **more}

    if held is None or held < 0 or not stage:
        return not_kept("a cold cache is not shared")
    before = {"stage": stage, "generation_before": held}
    if not clean:
        log(f"Shader cache: slot {slot.number}'s not kept: {why or 'the run asked for that'}")
        return not_kept(why or "the run asked for that", **before)
    shared, state = lab.stage_cache(stage)
    lock = lab.lock("cache", f"slot {slot.number} cache")
    lock.acquire(600, log=log)
    try:
        current = cache_state(lab, stage)
        generation = current.get("generation", 0)
        # A put-back that was stopped halfway has this run's name in the generation file already: it goes on from there.
        started_here = held == generation and held_state.get("cache_run") == current.get("run")
        if not started_here and not (run and current.get("run") == run):
            reason = (f"another run on stage {stage} (generation {generation}, {current.get('run') or 'no run named'}) went in after "
                      f"this run started from {held}")
            log(f"Shader cache: slot {slot.number}'s not kept: {reason}")
            return not_kept(reason, **before, generation_after=generation)
        started = time.monotonic()
        # The generation goes up before the files change, so no run that started from the old ones takes them for its own.
        take = lambda: locks.write_json(state, {**current, "generation": generation + 1, "run": run})  # noqa: E731
        # A .tmp file is a save the game did not finish (its pipeline caches write one and rename it into place). pack/ is the
        # build's own (place_pack).
        copied_n, deleted = mirror(slot.cache, shared, exclude=lambda rel: rel.endswith(".tmp") or rel.replace("\\", "/").startswith("pack/"),
                                  exact=True, on_change=take)
        seconds = round(time.monotonic() - started, 1)
        reason = "no file changed"
        if copied_n or deleted:
            generation += 1
            reason = "the stage's shared one now"
            log(f"Shader cache: slot {slot.number}'s is stage {stage}'s shared one now (generation {generation}): {copied_n} files copied, "
                f"{deleted} deleted, in {seconds} s")
        slot.set_state(cache=generation, cache_run=cache_state(lab, stage).get("run"), cache_pending=None)
        return {"kept": True, "reason": reason, **before, "generation_after": generation, "copied": copied_n, "deleted": deleted,
                "seconds": seconds}
    finally:
        lock.release()


# Slots.

def slot_count(paths, override=None):
    """--slots, else CS_TEST_SLOTS, else <root>\\lab\\settings.json's "slots", else 3."""
    if override:
        return override
    if os.environ.get("CS_TEST_SLOTS"):
        return int(os.environ["CS_TEST_SLOTS"])
    try:
        return int(json.loads((paths.locks / "settings.json").read_text(encoding="utf-8"))["slots"])
    except (OSError, ValueError, KeyError):
        return DEFAULT_SLOTS


class Claim:
    """The slots a run holds. An exclusive run holds all of them, so no other game runs beside it."""

    def __init__(self, lab, numbers, held, exclusive_lock=None):
        self.lab = lab
        self.numbers = numbers
        self.held = held
        self.exclusive_lock = exclusive_lock

    @property
    def slot(self):
        return self.lab.slot(self.numbers[0])

    def release(self):
        for lock in self.held:
            lock.release()
        if self.exclusive_lock:
            self.exclusive_lock.release()


def existing_slots(lab):
    folder = lab.root / "slots"
    numbers = [int(p.name) for p in folder.iterdir() if p.is_dir() and p.name.isdigit()] if folder.exists() else []
    return max(numbers) + 1 if numbers else 0


# Kinds of run whose games hang the GPU when two go side by side on AMD's driver: two that present generated frames, and two
# guest games (DXVK sharing its device with the render graph), even without frame generation.
ONE_AT_A_TIME = ("frame-gen", "guest")


def take_slots(lab, count, exclusive, wait_s, command, log=print, poll_s=2, alive=procs.alive, kinds=()):
    """A free slot (or, exclusive, every slot). Waits up to wait_s; raises LockError when it runs out. A run of a kind in
    ONE_AT_A_TIME first waits for any other of that kind to end."""
    if kinds and not exclusive:
        deadline = time.monotonic() + wait_s
        held = []
        try:
            # Always in this order, so two runs of both kinds can't each hold what the other waits for.
            for kind in (k for k in ONE_AT_A_TIME if k in kinds):
                lock = lab.lock(kind, command)
                lock.acquire(max(0, deadline - time.monotonic()), alive=alive, log=log, poll_s=poll_s)
                held.append(lock)
            claim = take_slots(lab, count, False, max(0, deadline - time.monotonic()), command, log, poll_s, alive)
        except BaseException:
            for lock in held:
                lock.release()
            raise
        claim.held.extend(held)
        return claim
    deadline = time.monotonic() + wait_s
    exclusive_lock = lab.lock("exclusive", command)
    if exclusive:
        exclusive_lock.acquire(wait_s, alive=alive, log=log, poll_s=poll_s)
        held = []
        try:
            for number in range(max(count, existing_slots(lab))):
                lock = lab.lock(f"slot-{number}", command)
                lock.acquire(max(0, deadline - time.monotonic()), alive=alive, log=log, poll_s=poll_s)
                held.append(lock)
        except BaseException:
            for lock in held:
                lock.release()
            exclusive_lock.release()
            raise
        return Claim(lab, list(range(len(held))), held, exclusive_lock)
    announced = False
    while True:
        owner = exclusive_lock.owner()
        if not (owner and locks.Lock.is_live(owner, alive)):
            for number in range(count):
                lock = lab.lock(f"slot-{number}", command)
                if lock.try_acquire(alive, log):
                    # A stale lock but a live owner: another run's game still runs here. Leave the slot to it.
                    if live_owner(lab.slot(number), alive):
                        lock.release()
                        continue
                    return Claim(lab, [number], [lock])
        if time.monotonic() >= deadline:
            raise locks.LockError(f"all {count} lab slots are busy (cs_test.py status shows them); pass --wait S to queue")
        if not announced:
            log(f"Waiting for a free lab slot ({count} slots)")
            announced = True
        time.sleep(poll_s)


def record_owner(slot, run_id, command):
    """Notes in the slot's state which cs-test launches its game. kill_orphans stops a leftover game only when that owner is gone."""
    slot.set_state(owner={"pid": os.getpid(), "run": run_id, "command": command})


def clear_owner(slot):
    """The run's game is gone: the slot has no owner."""
    if slot.state().get("owner"):
        slot.set_state(owner=None)


def live_owner(slot, alive=procs.alive):
    """The live cs-test (not this one) that launched the slot's game, or None."""
    owner = slot.state().get("owner") or {}
    pid = owner.get("pid")
    return owner if pid and pid != os.getpid() and alive(pid) else None


def kill_orphans(slot, log=print, alive=procs.alive, pids_of=procs.pids_of, stop=procs.stop):
    """Stops a game a killed cs-test left in this slot. Only a game a lab run started here: its owner (record_owner) is gone, and
    the owner's record or the lab helper's marker names it. Any other game in the slot is left alone and the run does not start:
    it may be another run's game."""
    games = pids_of(slot.exe)
    if not games:
        return
    owner = live_owner(slot, alive)
    if owner:
        raise LabError(f"slot {slot.number} has a game ({', '.join(map(str, games))}) of a live cs-test: PID {owner['pid']}, "
                       f"{owner.get('command', '')}")
    state = slot.state().get("owner") or {}
    marker = helper_marker(slot) or {}
    ours = [pid for pid in games if marker.get("pid") == pid]
    if not ours and not state:
        raise LabError(f"slot {slot.number} has a game ({', '.join(map(str, games))}) that no lab run is recorded to have started; "
                       f"stop it by hand if it is a leftover")
    orphans = games
    log(f"Slot {slot.number}: stopping a game left by a killed run ({state.get('run') or 'run unknown'}, cs-test PID "
        f"{state.get('pid') or '?'} gone): {', '.join(map(str, orphans))}")
    if not stop(orphans, log=log):
        raise LabError(f"slot {slot.number}'s old game {orphans} does not stop")
    # A killed game reads as exited before Windows has released its process and files: wait until it is gone from the list.
    deadline = time.monotonic() + 60
    while pids_of(slot.exe):
        if time.monotonic() >= deadline:
            raise LabError(f"slot {slot.number}'s old game {orphans} still listed 60 s after it stopped")
        time.sleep(1)
    clear_owner(slot)


def launch(slot, log=print, affinity=0, env_extra=None):
    """Starts skse64_loader.exe in the slot, with the slot's home, on its first affinity CPUs (0: every CPU) from its start, so
    the game it starts inherits the limit before any of its code runs. env_extra (the config's [env]) goes into the game's
    environment too: a build without the test harness (Release) never reads the contract, and a variable read before the
    plugin loads (the Vulkan loader's, a driver's) is only seen there. Returns the loader's process."""
    import subprocess

    env = dict(os.environ)
    env.update({k: str(v) for k, v in (env_extra or {}).items()})
    env["CS_TEST_LAB_HOME"] = str(slot.home)
    if slot.kind.app_id:
        env["SteamAppId"] = slot.kind.app_id
        env["SteamGameId"] = slot.kind.app_id
    return procs.start_on_cpus([str(slot.game / LOADER)], affinity, cwd=str(slot.game), env=env, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL)


def helper_marker(slot):
    try:
        return json.loads((slot.home / HELPER_MARKER).read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return None


def helper_error(slot):
    path = slot.data / "SKSE" / "Plugins" / HELPER_ERROR
    try:
        return path.read_text(encoding="utf-8", errors="replace").strip()
    except OSError:
        return None


class LaunchGate:
    """One game starts at a time: CommonLib's shared Address Library table fails when two games fill it at once. The lock is
    held from the launch until the helper reports kPostLoad (every plugin's SKSEPlugin_Load has returned, so each CommonLib
    has filled its table) or the game is gone."""

    def __init__(self, lab, slot, command, wait_s=900, log=print):
        self.slot = slot
        self.lock = lab.lock("launch", command)
        self.lock.acquire(wait_s, log=log, poll_s=0.5)
        self.started = time.monotonic()

    def check(self, games, game_seen):
        if not self.lock.held:
            return
        marker = helper_marker(self.slot)
        if marker and marker.get("phase") in ("plugins-loaded", "data-loaded") and (not games or marker.get("pid") in games):
            self.release()
        elif game_seen and not games:
            self.release()

    def release(self):
        self.lock.release()


def write_active(paths, run_id, label, slot, numbers):
    """<root>\\lab\\active\\<run id>.json: which slot a run uses and where its files are (perf-tools' trun.sh reads it)."""
    path = paths.locks / "active" / f"{run_id}.json"
    locks.write_json(path, {"pid": os.getpid(), "run_id": run_id, "label": label, "slot": slot.number, "slots": numbers,
                            "home": str(slot.home), "skse": str(slot.skse), "log": str(slot.skse / LOG_FILE),
                            "status": str(slot.skse / STATUS_FILE), "game": str(slot.game)})
    return path


def active_runs(paths, alive=procs.alive):
    out = []
    folder = paths.locks / "active"
    if folder.exists():
        for path in sorted(folder.glob("*.json")):
            try:
                data = json.loads(path.read_text(encoding="utf-8"))
            except (OSError, ValueError):
                continue
            if alive(data.get("pid")):
                out.append(data)
            else:
                path.unlink(missing_ok=True)
    return out
