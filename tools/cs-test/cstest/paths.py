"""Where things are. Every path can be moved with an environment variable, which the tests use."""

import json
import os
import re
from dataclasses import dataclass, field
from pathlib import Path

TOOL_DIR = Path(__file__).resolve().parents[1]
REPO_DIR = TOOL_DIR.parents[1]
CONFIG_DIR = TOOL_DIR / "configs"
DATA_DIR = TOOL_DIR / "data"
SCHEMA_PATH = TOOL_DIR / "switches.json"  # the game's switch dump, copied by "cs_test.py schema"
REFS_MANIFEST = TOOL_DIR / "refs.json"  # the reference shots' manifest (shotref.py); the PNGs are in <root>/refs
HELPER_BUILD = TOOL_DIR / "lab" / "plugin" / "build" / "Release" / "!CSTestLab.dll"

TEST_FILE = "CommunityShaders-Test.json"
STATUS_FILE = "CommunityShaders-Test.status.json"
SWITCHES_FILE = "CommunityShaders-Switches.json"
LOG_FILE = "CommunityShaders.log"
DXVK_LOG_FILES = ("SkyrimSE_d3d11.log", "SkyrimSE_dxgi.log")

GAME_EXE = "SkyrimSE.exe"


def _documents():
    try:
        import ctypes
        from ctypes import wintypes

        buffer = ctypes.create_unicode_buffer(wintypes.MAX_PATH)
        # CSIDL_PERSONAL = 5: the Documents folder, wherever it was moved.
        if ctypes.windll.shell32.SHGetFolderPathW(None, 5, None, 0, buffer) == 0:
            return Path(buffer.value)
    except (AttributeError, OSError):
        pass
    return Path.home() / "Documents"


def game_from_mo2(mo2):
    """The game folder MO2 runs (ModOrganizer.ini's gamePath)."""
    ini = Path(mo2) / "ModOrganizer.ini"
    text = ini.read_text(encoding="utf-8", errors="replace") if ini.exists() else ""
    match = re.search(r"^gamePath=@ByteArray\((.*)\)\s*$", text, re.MULTILINE)
    if not match:
        raise FileNotFoundError(f"no gamePath in {ini}: set CS_TEST_GAME to the game folder")
    return Path(match.group(1).replace("\\\\", "\\"))


@dataclass(frozen=True)
class GameKind:
    """The game MO2 manages: its My Games and local AppData folder name and its INI files' prefix. Enderal SE runs SkyrimSE.exe
    with its own folder and INI names (its SkyrimRedirector plugin); SKSE and CommonLib plugins still log under Skyrim's folder.
    The GOG build uses "Skyrim Special Edition GOG" for all of them, SKSE's and CommonLib's logs too, and has no Steam app id."""

    folder: str = "Skyrim Special Edition"
    ini_prefix: str = "Skyrim"
    app_id: str = "489830"  # empty: not a Steam game (no steam_appid.txt, no SteamAppId)
    saves: str = "Skyrim Special Edition/Saves"  # under My Games: Enderal's INI sets sLocalSavePath=EnderalSaves\, under Skyrim's folder
    skse_folder: str = "Skyrim Special Edition"  # under My Games: where SKSE and CommonLib plugins write


SKYRIM = GameKind()
ENDERAL = GameKind("Enderal Special Edition", "Enderal", "976620", "Skyrim Special Edition/EnderalSaves")
SKYRIM_GOG = GameKind("Skyrim Special Edition GOG", "Skyrim", "", "Skyrim Special Edition GOG/Saves", "Skyrim Special Edition GOG")


def game_kind_from_mo2(mo2):
    """ModOrganizer.ini's gameName and game_edition: Enderal Special Edition, Skyrim's GOG edition, else Skyrim."""
    ini = Path(mo2) / "ModOrganizer.ini"
    text = ini.read_text(encoding="utf-8", errors="replace") if ini.exists() else ""
    match = re.search(r"^gameName=(.*?)\s*$", text, re.MULTILINE)
    if match and "enderal" in match.group(1).lower():
        return ENDERAL
    edition = re.search(r"^game_edition=(.*?)\s*$", text, re.MULTILINE)
    return SKYRIM_GOG if edition and edition.group(1).strip().lower() == "gog" else SKYRIM


@dataclass
class Paths:
    root: Path  # runs, stages, locks (DEFAULT_ROOT)
    mo2: Path
    profile: str
    documents: Path  # the user's Documents: the game's INIs and saves are read from here, never written
    game: Path = None  # the installed game: only read and hard-linked
    lab: Path = None  # the slots, on the game's volume (DEFAULT_LAB)
    helper: Path = field(default=HELPER_BUILD)
    refs_manifest: Path = field(default=REFS_MANIFEST)
    kind: GameKind = field(default=SKYRIM)

    @property
    def modlist(self):
        return self.mo2 / "profiles" / self.profile / "modlist.txt"

    @property
    def profile_dir(self):
        return self.mo2 / "profiles" / self.profile

    @property
    def overwrite(self):
        return self.mo2 / "overwrite"

    @property
    def mods(self):
        return self.mo2 / "mods"

    @property
    def state(self):
        # The old MO2 harness's record of its variant swap; restore puts the mod from before it back.
        return self.root / "state.json"

    @property
    def runs(self):
        return self.root / "runs"

    @property
    def refs(self):
        return self.root / "refs"

    @property
    def stages(self):
        return self.root / "stages"

    @property
    def locks(self):
        return self.root / "lab"

    @property
    def game_documents(self):
        return self.documents / "My Games" / self.kind.folder

    @property
    def skse_documents(self):
        return self.documents / "My Games" / self.kind.skse_folder


# The lab machine's defaults. Each has an environment override (CS_TEST_MO2, CS_TEST_ROOT, CS_TEST_LAB); other machines
# set those rather than edit these.
DEFAULT_MO2 = Path(r"C:\Modding\MO2")  # the AE instance; others (SE) key their reference shots apart (shotref.ref_key)
DEFAULT_ROOT = Path(r"C:\Modding\CS-AB")
DEFAULT_LAB = Path(r"D:\CSLab")


def default_paths():
    mo2 = Path(os.environ.get("CS_TEST_MO2", str(DEFAULT_MO2)))
    game = os.environ.get("CS_TEST_GAME")
    documents = os.environ.get("CS_TEST_DOCUMENTS")
    return Paths(
        root=Path(os.environ.get("CS_TEST_ROOT", str(DEFAULT_ROOT))),
        mo2=mo2,
        profile=os.environ.get("CS_TEST_PROFILE", "Default"),
        documents=Path(documents) if documents else _documents(),
        game=Path(game) if game else game_from_mo2(mo2),
        lab=Path(os.environ.get("CS_TEST_LAB", str(DEFAULT_LAB))),
        helper=Path(os.environ.get("CS_TEST_LAB_HELPER", str(HELPER_BUILD))),
        refs_manifest=Path(os.environ.get("CS_TEST_REFS", str(REFS_MANIFEST))),
        kind=game_kind_from_mo2(mo2),
    )


def lab_setting(key, root=None):
    """A machine setting from <root>\\lab\\settings.json (slot count, tool folders), or None when it is not set."""
    root = Path(root) if root else Path(os.environ.get("CS_TEST_ROOT", str(DEFAULT_ROOT)))
    try:
        return json.loads((root / "lab" / "settings.json").read_text(encoding="utf-8")).get(key)
    except (OSError, ValueError, AttributeError):
        return None
