import functools
import os
import subprocess
import re
import json
import configparser
from pathlib import Path
import datetime
import sys
import argparse

# =====================
# Path Resolution for Project Root
# =====================
SCRIPT_DIR = Path(__file__).resolve().parent
PROJECT_ROOT = SCRIPT_DIR.parent

# =====================
# Configuration Constants
# =====================
DEFAULT_PR_BASE_REF = "origin/dev"
DEFAULT_FEATURES_DIR = PROJECT_ROOT / "features"
DEFAULT_FEATURE_HEADERS_DIR = PROJECT_ROOT / "src/Features"
DEFAULT_NEXUS_BASE_URL = "https://www.nexusmods.com/skyrimspecialedition/mods/"
DEFAULT_SHADER_TYPES = (".ini", ".hlsl", ".hlsli")
# Core shaders can call into these, so a stale feature archive breaks compilation.
SHADER_SOURCE_TYPES = (".hlsl", ".hlsli")

# Regex patterns for feature metadata extraction (all DRY, only here)
RE_MOD_ID = re.compile(r'MOD_ID\s*=\s*"([^"]+)"')
RE_FEATURE_MOD_LINK_DIRECT = re.compile(r'GetFeatureModLink\s*\([^)]*\)\s*\{\s*return\s*"(https?://[^"]+)";\s*\}')
RE_FEATURE_MOD_LINK_NEXUS = re.compile(r'GetFeatureModLink\s*\([^)]*\)\s*\{\s*return\s*MakeNexusModURL\(MOD_ID\);')
RE_FEATURE_SUMMARY_DIRECT = re.compile(r'GetFeatureSummary\s*\([^)]*\)\s*(?:override)?\s*\{\s*return \{\s*"([^"]+)"\s*,\s*\{([^}]*)\}', re.DOTALL)
RE_FEATURE_SUMMARY_MULTILINE = re.compile(r'GetFeatureSummary\s*\([^)]*\)\s*(?:override)?\s*\{\s*return \{\s*((?:"[^"]*"\s*)+),\s*\{([^}]*)\}', re.DOTALL)
RE_FEATURE_SUMMARY_CPP = re.compile(r'GetFeatureSummary\s*\([^)]*\)\s*\{[^}]*?std::string description\s*=\s*"([^"]+)";\s*std::vector<std::string> keyFeatures\s*=\s*\{([^}]*)\}', re.DOTALL)
RE_FEATURE_SUMMARY_CPP_MULTILINE = re.compile(r'GetFeatureSummary\s*\([^)]*\)\s*\{[^}]*?std::string description\s*=\s*((?:"[^"]*"\s*)+);\s*std::vector<std::string> keyFeatures\s*=\s*\{([^}]*)\}', re.DOTALL)
RE_FEATURE_DESCRIPTION_DIRECT = re.compile(r'GetFeatureDescription\s*\([^)]*\)\s*\{\s*return\s*"([^"]+)";\s*\}')
RE_IS_CORE = re.compile(r"IsCore\s*\(.*\)\s*const\s*override\s*\{\s*return true;\s*\}")
RE_INFO = re.compile(r"(?ims)^\ufeff?[ \t]*\[info\][^\r\n]*\r?\n(.*?)(?=^[ \t]*\[|\Z)")
RE_VERSION = re.compile(r"(?im)^[ \t]*version[ \t]*=[ \t]*([0-9]+)-([0-9]+)-([0-9]+)")
RE_BUMP_SUGGESTION = re.compile(r"- \*\*(.+?)\.ini\*\*: bump to `([\d-]+)`.*\[link\]\([^)]+\) ?(?:\(([^)]+)\))?")

# Release-stage flags (parsed from the feature .ini [Info] section). Alpha wins over Beta.
RE_STAGE = re.compile(r"^[ \t]*(alpha|beta)[ \t]*=[ \t]*([a-z0-9]+)[ \t]*(?:[;#].*)?$", re.IGNORECASE)
STAGE_TRUTHY = {"true", "1", "yes", "on"}
STAGE_RELEASE = "release"
STAGE_BETA = "beta"
STAGE_ALPHA = "alpha"

# Commit type regexes
RE_COMMIT_FEAT = re.compile(r"^feat(\(|:|\s)", re.IGNORECASE)
RE_COMMIT_FIX = re.compile(r"^fix(\(|:|\s)", re.IGNORECASE)
RE_COMMIT_REFACTOR = re.compile(r"^refactor(\(|:|\s)", re.IGNORECASE)
RE_COMMIT_PERF = re.compile(r"^perf(\(|:|\s)", re.IGNORECASE)
RE_COMMIT_BREAKING = re.compile(
    r"\A[\w-]+(?:\([^\r\n)]*\))?![ \t]*:|^BREAKING[ -]CHANGE:", re.IGNORECASE | re.MULTILINE
)
RE_COMMIT_NONFUNCTIONAL = re.compile(r"^(chore|docs|style|ci|test|build|refactor|perf)(\(|:|\s)", re.IGNORECASE)

# =====================
# End Configuration
# =====================

# Global state (set in main)
RELEASE_TAG = None
FEATURES_DIR = DEFAULT_FEATURES_DIR
SHADER_TYPES = DEFAULT_SHADER_TYPES
HEAD_REF = "HEAD"

def extract_regex(pattern, content, group=1):
    m = pattern.search(content)
    return m.group(group) if m else None

def extract_multiline_strings(multiline):
    return [d.replace("\n", " ").strip() for d in re.findall(r'"([^\"]*)"', multiline) if d.strip()]

def normalize_feature_key(name):
    return ''.join(str(name or '').lower().replace('-', ' ').split())

def load_nexus_metadata_file(path):
    try:
        raw = json.loads(Path(path).read_text(encoding='utf-8'))
    except Exception as e:
        raise RuntimeError(f"Failed to load Nexus metadata file {path}: {e}")

    if isinstance(raw, dict):
        if 'mods' in raw and isinstance(raw['mods'], list):
            raw = raw['mods']
        elif 'data' in raw and isinstance(raw['data'], list):
            raw = raw['data']
        elif 'features' in raw and isinstance(raw['features'], list):
            raw = raw['features']
        else:
            candidates = []
            for key, value in raw.items():
                if isinstance(value, dict):
                    value = dict(value)
                    if 'name' not in value:
                        value['name'] = key
                    candidates.append(value)
            if candidates:
                raw = candidates

    if not isinstance(raw, list):
        raise RuntimeError(f"Expected JSON list or object containing a feature list in {path}")

    nexus_metadata = {}
    for item in raw:
        if not isinstance(item, dict):
            continue
        name = item.get('name') or item.get('mod_name') or item.get('modFilename') or item.get('mod_filename') or item.get('file_name')
        if not name:
            continue
        key = normalize_feature_key(name)
        mod_id = item.get('nexus_mod_id') or item.get('mod_id') or item.get('modId') or item.get('id')
        if isinstance(mod_id, int):
            mod_id = str(mod_id)
        mod_filename = item.get('mod_filename') or item.get('modFilename') or item.get('file_name') or item.get('fileName')
        mod_link = item.get('mod_link') or item.get('modLink') or item.get('url') or item.get('link')
        description = item.get('description') or item.get('summary') or item.get('details') or ""
        key_features = item.get('key_features') or item.get('keyFeatures') or item.get('features') or []
        if isinstance(key_features, str):
            key_features = [k.strip() for k in key_features.split(',') if k.strip()]
        elif not isinstance(key_features, list):
            key_features = []
        artifact_pattern = item.get('artifact_pattern') or item.get('artifactPattern')
        short_name = item.get('short_name') or item.get('shortName')

        nexus_metadata[key] = {
            'name': name,
            'mod_id': mod_id,
            'mod_filename': mod_filename,
            'mod_link': mod_link,
            'description': description,
            'key_features': key_features,
            'artifact_pattern': artifact_pattern,
            'short_name': short_name,
        }
    return nexus_metadata

def find_feature_dir(feature_name):
    """Find the feature directory matching the given name, with fuzzy matching support."""
    base_dir = FEATURES_DIR / feature_name
    if base_dir.exists():
        return base_dir

    # Fuzzy search: try removing spaces/hyphens and matching case-insensitively
    normalized_name = normalize_feature_key(feature_name)
    for entry in FEATURES_DIR.iterdir():
        if entry.is_dir() and normalize_feature_key(entry.name) == normalized_name:
            return entry

    return None

def get_feature_ini(feature_path):
    # Support both direct paths and feature names (strings)
    if isinstance(feature_path, str):
        feature_path = find_feature_dir(feature_path)
        if not feature_path:
            return None

    ini_dir = feature_path / "Shaders" / "Features"
    if ini_dir.exists():
        for f in ini_dir.glob("*.ini"):
            return f
    return None

def get_feature_mod_id_from_ini(feature_dir):
    ini_path = get_feature_ini(feature_dir)
    if not ini_path:
        return None
    try:
        content = ini_path.read_text(encoding='utf-8')
    except Exception:
        return None
    m = RE_MOD_ID.search(content)
    return m.group(1) if m else None

def read_ini_at_head(ini_path):
    try:
        if HEAD_REF == "HEAD":
            return Path(ini_path).read_text(encoding="utf-8-sig")
        rel_path = os.path.relpath(ini_path, PROJECT_ROOT).replace("\\", "/")
        return subprocess.check_output(
            ["git", "show", f"{HEAD_REF}:{rel_path}"], cwd=PROJECT_ROOT, stderr=subprocess.DEVNULL
        ).decode("utf-8-sig")
    except (OSError, subprocess.CalledProcessError, UnicodeError):
        return None

def get_feature_ini_metadata(feature_dir_or_ini_path, content=None):
    # Accept both directory and direct INI path
    if isinstance(feature_dir_or_ini_path, (str, Path)):
        path = Path(feature_dir_or_ini_path)
        if path.suffix == '.ini':
            ini_path = path
        else:
            ini_path = get_feature_ini(feature_dir_or_ini_path)
    else:
        ini_path = get_feature_ini(feature_dir_or_ini_path)

    if not ini_path:
        return {}
    if content is None:
        content = read_ini_at_head(ini_path)
        if content is None:
            return {}
    parser = configparser.ConfigParser(interpolation=None)
    try:
        parser.read_string(content.lstrip('\ufeff'))
    except configparser.Error:
        return {}

    sections = [s for s in parser.sections() if s.lower() in {'info', 'nexus'}]
    if not sections:
        sections = ['Info'] if parser.has_section('Info') else []

    metadata = {'auto_upload': False, 'audit_version': True}
    for section in sections:
        if not parser.has_section(section):
            continue
        section_items = dict(parser.items(section))
        # ConfigParser converts keys to lowercase, so look for both variants
        auto_upload_str = section_items.get('autoupload') or section_items.get('auto_upload')
        if auto_upload_str is not None:
            metadata['auto_upload'] = str(auto_upload_str).strip().lower() not in ('false', '0', 'no', 'off', '')

        # Activation-only features keep all code in the core mod; their toggle
        # .ini opts out of version auditing/bumping with `AuditVersion = false`.
        # Auditing is on by default, so a blank value must NOT exclude the ini:
        # only explicit falsy values opt out (unlike auto_upload, which is opt-in
        # and treats blank as off).
        audit_version_str = section_items.get('auditversion') or section_items.get('audit_version')
        if audit_version_str is not None:
            metadata['audit_version'] = str(audit_version_str).strip().lower() not in ('false', '0', 'no', 'off')

        section_metadata = {
            'mod_id': section_items.get('nexusmodid') or section_items.get('nexus_mod_id') or section_items.get('mod_id'),
            'mod_filename': section_items.get('nexusfilename') or section_items.get('nexus_filename') or section_items.get('nexusmodfilename') or section_items.get('nexus_mod_filename') or section_items.get('mod_filename') or section_items.get('modname') or section_items.get('name'),
            'mod_link': section_items.get('nexusmodlink') or section_items.get('nexus_mod_link') or section_items.get('mod_link') or section_items.get('link'),
            'description': section_items.get('nexusdescription') or section_items.get('nexus_description') or section_items.get('description'),
            'artifact_pattern': section_items.get('nexusartifactpattern') or section_items.get('nexus_artifact_pattern') or section_items.get('artifact_pattern'),
            'short_name': section_items.get('shortname') or section_items.get('short_name') or section_items.get('nexusshortname') or section_items.get('nexus_short_name'),
        }
        metadata.update({k: v for k, v in section_metadata.items() if v is not None and v != ""})
        key_features = section_items.get('nexuskeyfeatures') or section_items.get('nexus_key_features') or section_items.get('key_features') or section_items.get('keyfeatures')
        if key_features:
            parsed_kf = [k.strip() for k in re.split(r'[;,]', key_features) if k.strip()]
            existing_kf = metadata.get('key_features', [])
            for kf in parsed_kf:
                if kf not in existing_kf:
                    existing_kf.append(kf)
            metadata['key_features'] = existing_kf

    return {k: v for k, v in metadata.items() if v is not None and v != ""}

def find_version(content):
    for info in RE_INFO.finditer(content):
        match = RE_VERSION.search(content, *info.span(1))
        if match:
            return match
    return None

def get_version_from_ini(ini_path, content=None):
    if content is None:
        content = read_ini_at_head(ini_path)
        if content is None:
            return None
    m = find_version(content)
    if m:
        return tuple(map(int, m.groups()))
    return None

def get_prior_version(ini_path, base_ref):
    # Always use path relative to project root for git show
    rel_path = os.path.relpath(ini_path, PROJECT_ROOT).replace("\\", "/")
    try:
        content = subprocess.check_output(
            ["git", "show", f"{base_ref}:{rel_path}"], stderr=subprocess.DEVNULL
        ).decode("utf-8")
        return get_version_from_ini(ini_path, content)
    except Exception:
        return None

def stage_flags(lines):
    in_info = False
    for index, line in enumerate(lines):
        text = line.lstrip("\ufeff").rstrip("\r\n")
        section = re.match(r"^\s*\[([^]]+)\]", text)
        if section:
            in_info = section.group(1).lower() == "info"
        elif in_info:
            flag = RE_STAGE.match(text)
            if flag:
                yield index, flag.group(1).lower(), flag.group(2).lower()

def stage_from_content(content):
    """Resolve release flags from [Info]. Alpha wins over Beta."""
    flags = {key: value for _, key, value in stage_flags(content.splitlines())}
    for stage in (STAGE_ALPHA, STAGE_BETA):
        if flags.get(stage) in STAGE_TRUTHY:
            return stage
    return STAGE_RELEASE

def get_stage_from_ini(ini_path, content=None):
    if content is None:
        if HEAD_REF != "HEAD":
            rel_path = os.path.relpath(ini_path, PROJECT_ROOT).replace("\\", "/")
            try:
                content = subprocess.check_output(
                    ["git", "show", f"{HEAD_REF}:{rel_path}"], stderr=subprocess.DEVNULL
                ).decode("utf-8")
            except Exception:
                return STAGE_RELEASE
        else:
            try:
                with open(ini_path, "r", encoding="utf-8") as f:
                    content = f.read()
            except Exception:
                return STAGE_RELEASE
    return stage_from_content(content)

def get_prior_stage(ini_path, base_ref):
    rel_path = os.path.relpath(ini_path, PROJECT_ROOT).replace("\\", "/")
    try:
        content = subprocess.check_output(
            ["git", "show", f"{base_ref}:{rel_path}"], stderr=subprocess.DEVNULL
        ).decode("utf-8")
        return stage_from_content(content)
    except Exception:
        return STAGE_RELEASE

def remove_stage_flag(ini_path):
    """Strip the Alpha/Beta flag line(s) from an .ini (used on release promotion)."""
    try:
        with open(ini_path, "r", encoding="utf-8", newline="") as f:
            lines = f.readlines()
        remove = {i for i, _, _ in stage_flags(lines)}
        if remove:
            with open(ini_path, "w", encoding="utf-8", newline="") as f:
                f.writelines(line for i, line in enumerate(lines) if i not in remove)
            return True
    except Exception as e:
        print(f"Error removing stage flag from {ini_path}: {e}", file=sys.stderr)
    return False

def get_changed_files(feature_path, base_ref, file_types=None):
    if file_types is None:
        file_types = SHADER_TYPES
    rel_path = str(feature_path).replace("\\", "/")
    try:
        output = subprocess.check_output(
            ["git", "diff", "--no-renames", "--name-status", "-z", f"{base_ref}...{HEAD_REF}", "--", rel_path],
            stderr=subprocess.DEVNULL,
        ).decode("utf-8")
        changes = []
        # NUL delimiters keep non-ASCII paths unquoted. Treat moves as a
        # deletion and an addition so both affected packages are checked.
        fields = output.split("\0")
        for status, file in zip(fields[::2], fields[1::2]):
            ext = os.path.splitext(file)[1].lower()
            if ext in file_types:
                changes.append((status, file))
        return changes
    except (OSError, subprocess.CalledProcessError, UnicodeError) as exc:
        sys.exit(f"Could not compare {base_ref}...{HEAD_REF} for {rel_path}: {exc}")

@functools.lru_cache(maxsize=None)
def get_stable_tags():
    """Every stable release tag, oldest first. Hotfix lines count too: Nexus has one version list per feature."""
    output = subprocess.check_output(["git", "tag", "--list", "v*.*.*", "--sort=creatordate"]).decode("utf-8")
    return [tag for tag in output.split() if re.fullmatch(r"v\d+\.\d+\.\d+", tag)]

def package_differs(feature_dir, revisions):
    """Whether the feature's packaged files, its version .ini aside, differ across a git diff revision range."""
    rel_path = os.path.relpath(feature_dir, PROJECT_ROOT).replace("\\", "/")
    output = subprocess.check_output(
        ["git", "diff", "--no-renames", "--name-only", "-z", revisions, "--", rel_path]
    ).decode("utf-8")
    for file in filter(None, output.split("\0")):
        parts = file.removeprefix(rel_path + "/").split("/")
        is_version_ini = parts[:2] == ["Shaders", "Features"] and file.endswith(".ini")
        if not is_version_ini and "Tests" not in parts and parts != ["CORE"]:
            return True
    return False

def get_version_conflict(feature_dir, ini_path, version):
    """The release that first shipped this version, if its files differ from HEAD_REF; else None.

    Nexus keeps that first archive, because the upload skips versions it already has.
    """
    first_tag = next((tag for tag in get_stable_tags() if get_prior_version(ini_path, tag) == version), None)
    return first_tag if first_tag and package_differs(feature_dir, f"{first_tag}..{HEAD_REF}") else None

def next_unpublished_version(ini_path, version):
    """The patch after the highest one any stable release shipped in this version's major.minor line."""
    published = [get_prior_version(ini_path, tag) for tag in get_stable_tags()]
    return (*version[:2], max(v[2] for v in (*published, version) if v and v[:2] == version[:2]) + 1)

def find_stale_packages(features_dir):
    """List (feature, version, tag) for auto-uploaded features whose version already shipped with other files."""
    stale = []
    for feature_dir, ini_path in feature_configs(features_dir):
        version = get_version_from_ini(ini_path) if ini_path else None
        if version and get_feature_ini_metadata(ini_path).get('auto_upload'):
            tag = get_version_conflict(feature_dir, ini_path, version)
            if tag:
                stale.append((feature_dir.name, "-".join(map(str, version)), tag))
    return stale

def get_commits_for_file(file_path, base_ref):
    try:
        output = subprocess.check_output(
            ["git", "log", f"{base_ref}..{HEAD_REF}", "--pretty=%B%x1e", "--", file_path],
            stderr=subprocess.DEVNULL,
        ).decode("utf-8")
        return [msg.strip() for msg in output.split("\x1e") if msg.strip()]
    except Exception:
        return []

def get_bump_commit(file_path, base_ref):
    try:
        output = subprocess.check_output(
            ["git", "log", f"{base_ref}..{HEAD_REF}", "--pretty=%H%x1f%B%x1e", "--", file_path],
            stderr=subprocess.DEVNULL,
        ).decode("utf-8")
        for entry in output.split("\x1e"):
            if not entry.strip():
                continue
            parts = entry.strip().split("\x1f", 1)
            if len(parts) < 2:
                continue
            commit_hash, msg = parts
            if RE_COMMIT_FEAT.match(msg) or RE_COMMIT_FIX.match(msg) or RE_COMMIT_BREAKING.search(msg):
                return commit_hash.strip()
    except Exception:
        pass
    return None

def get_latest_commit(file_paths, base_ref):
    try:
        output = subprocess.check_output(
            ["git", "log", f"{base_ref}..{HEAD_REF}", "-1", "--pretty=%H", "--", *sorted(file_paths)],
            stderr=subprocess.DEVNULL,
        ).decode("utf-8").strip()
        return output or None
    except Exception:
        pass
    return None

def get_commit_author(commit_hash):
    try:
        output = subprocess.check_output(
            ["git", "show", "-s", "--format=%an", commit_hash],
            stderr=subprocess.DEVNULL,
        ).decode("utf-8").strip()
        return output
    except Exception:
        return None

def get_feature_changelog(feature_dir, feature_info, base_ref):
    """Return bullet-point changelog of user-facing commits since base_ref.

    Includes feat, fix, perf, and breaking-change commits only.
    Deduplicates by subject line and preserves commit order (newest first).
    """
    if not base_ref:
        return ""
    paths = [str(feature_dir).replace("\\", "/")]
    try:
        # Use ASCII unit-separator (0x1f) between subject and body so BREAKING
        # CHANGE footers are detected even when the subject lacks the '!' marker.
        # Null bytes are not used because Windows subprocess rejects them.
        raw = subprocess.check_output(
            ["git", "log", f"{base_ref}..{HEAD_REF}", "--pretty=format:%s\x1f%b\x1f", "--"] + paths,
            cwd=str(PROJECT_ROOT),
            stderr=subprocess.DEVNULL,
        ).decode("utf-8", errors="replace")
    except Exception:
        return ""
    parts = raw.split("\x1f")
    seen = set()
    lines = []
    for subject, body in zip(parts[::2], parts[1::2]):
        subject = subject.strip()
        if not subject or subject in seen:
            continue
        seen.add(subject)
        full = subject + "\n" + body
        if (RE_COMMIT_FEAT.match(subject) or RE_COMMIT_FIX.match(subject) or
                RE_COMMIT_PERF.match(subject) or RE_COMMIT_BREAKING.search(full)):
            lines.append(f"- {subject}")
    return "\n".join(lines)

def apply_version_bump(ini_path, proposed_ver_str):
    try:
        with open(ini_path, "r", encoding="utf-8") as f:
            content = f.read()

        # Replace version = X-X-X preserving original key casing
        match = find_version(content)
        if not match:
            return False
        new_content = content[:match.start(1)] + proposed_ver_str + content[match.end(3):]

        if new_content != content:
            with open(ini_path, "w", encoding="utf-8") as f:
                f.write(new_content)
            return True
    except Exception as e:
        print(f"Error applying bump to {ini_path}: {e}", file=sys.stderr)
    return False

def parse_feature_metadata_file(path, mod_id=None, is_core=False):
    mod_link = ""
    description = ""
    key_features = []
    with open(path, encoding="utf-8") as f:
        content = f.read()
        # modId
        if not mod_id:
            mod_id = extract_regex(RE_MOD_ID, content)
        # GetFeatureModLink
        mod_link = extract_regex(RE_FEATURE_MOD_LINK_DIRECT, content) or mod_link
        if RE_FEATURE_MOD_LINK_NEXUS.search(content) and mod_id:
            mod_link = DEFAULT_NEXUS_BASE_URL + mod_id
        if not mod_link and not is_core and mod_id:
            mod_link = DEFAULT_NEXUS_BASE_URL + mod_id
        # GetFeatureSummary
        m = RE_FEATURE_SUMMARY_DIRECT.search(content)
        if m:
            description = m.group(1).replace("\n", " ").strip()
            key_features = [k.strip().strip('"') for k in m.group(2).split(',') if k.strip()]
        m = RE_FEATURE_SUMMARY_MULTILINE.search(content)
        if m:
            description = " ".join(extract_multiline_strings(m.group(1)))
            key_features = [k.strip().strip('"') for k in m.group(2).split(',') if k.strip()]
        m = RE_FEATURE_SUMMARY_CPP.search(content)
        if m:
            description = m.group(1).replace("\n", " ").strip()
            key_features = [k.strip().strip('"') for k in m.group(2).split(',') if k.strip()]
        m = RE_FEATURE_SUMMARY_CPP_MULTILINE.search(content)
        if m:
            description = " ".join(extract_multiline_strings(m.group(1)))
            key_features = [k.strip().strip('"') for k in m.group(2).split(',') if k.strip()]
        desc_direct = extract_regex(RE_FEATURE_DESCRIPTION_DIRECT, content)
        if desc_direct and not description:
            description = desc_direct.strip()
    return {
        "mod_id": mod_id,
        "mod_link": mod_link,
        "description": description,
        "key_features": key_features
    }

def extract_feature_metadata(feature_headers_dir, nexus_metadata=None):
    nexus_metadata = nexus_metadata or {}
    feature_info = []
    for header in sorted(feature_headers_dir.glob("*.h")):
        name = header.stem
        short_name = None
        is_core = False
        mod_id = None
        # --- Extract from .h ---
        with open(header, encoding="utf-8") as f:
            content = f.read()
            # IsCore
            if RE_IS_CORE.search(content):
                is_core = True
            m = RE_MOD_ID.search(content)
            if m:
                mod_id = m.group(1)
        h_meta = parse_feature_metadata_file(header, mod_id=mod_id, is_core=is_core)
        # --- If missing, try .cpp ---
        cpp_path = header.with_suffix('.cpp')
        cpp_meta = {"mod_link": "", "description": "", "key_features": []}
        if cpp_path.exists() and (not h_meta["mod_link"] or not h_meta["description"] or not h_meta["key_features"]):
            cpp_meta = parse_feature_metadata_file(cpp_path, mod_id=h_meta["mod_id"], is_core=is_core)
        # Merge, preferring .h values
        mod_link = h_meta["mod_link"] or cpp_meta["mod_link"]
        description = h_meta["description"] or cpp_meta["description"]
        key_features = h_meta["key_features"] or cpp_meta["key_features"]
        feature_dir = FEATURES_DIR / name
        ini_meta = get_feature_ini_metadata(feature_dir) if feature_dir.exists() else {}
        if not mod_id:
            mod_id = ini_meta.get('mod_id')

        if ini_meta.get('mod_link'):
            mod_link = ini_meta['mod_link']
        if ini_meta.get('description') and not description:
            description = ini_meta['description']
        if ini_meta.get('key_features') and not key_features:
            key_features = ini_meta['key_features']
        if ini_meta.get('short_name'):
            short_name = ini_meta['short_name']
        if ini_meta.get('artifact_pattern'):
            artifact_pattern = ini_meta['artifact_pattern']
        else:
            artifact_pattern = None
        if ini_meta.get('mod_filename'):
            mod_filename = ini_meta['mod_filename']
        else:
            mod_filename = None

        # Fallback: if exact match failed, try fuzzy matching
        if not feature_dir.exists():
            # Try to find directory by normalizing names (ScreenSpaceGI -> screen space gi)
            normalized_name = normalize_feature_key(name)
            for candidate_dir in FEATURES_DIR.iterdir():
                if candidate_dir.is_dir() and normalize_feature_key(candidate_dir.name) == normalized_name:
                    feature_dir = candidate_dir
                    ini_meta = get_feature_ini_metadata(candidate_dir)
                    break

        # Update mod_id from INI if still missing
        if not mod_id:
            mod_id = ini_meta.get('mod_id')
        if ini_meta.get('mod_link'):
            mod_link = ini_meta['mod_link']
        if ini_meta.get('description') and not description:
            description = ini_meta['description']
        if ini_meta.get('key_features') and not key_features:
            key_features = ini_meta['key_features']
        if ini_meta.get('short_name'):
            short_name = ini_meta['short_name']
        if ini_meta.get('artifact_pattern'):
            artifact_pattern = ini_meta['artifact_pattern']
        if ini_meta.get('mod_filename'):
            mod_filename = ini_meta['mod_filename']

        key = normalize_feature_key(name)
        nexus_meta = nexus_metadata.get(key, {})
        if nexus_meta:
            mod_id = nexus_meta.get('mod_id') or mod_id
            mod_filename = nexus_meta.get('mod_filename') or mod_filename
            artifact_pattern = nexus_meta.get('artifact_pattern') or artifact_pattern
            mod_link = nexus_meta.get('mod_link') or mod_link
            description = nexus_meta.get('description') or description
            if nexus_meta.get('key_features'):
                key_features = nexus_meta.get('key_features')
            if nexus_meta.get('short_name'):
                short_name = nexus_meta.get('short_name')

        if not mod_link and not is_core and mod_id:
            mod_link = DEFAULT_NEXUS_BASE_URL + mod_id

        if not mod_filename:
            mod_filename = name

        # Only include if a feature directory exists (or will be found by fuzzy match)
        if feature_dir.exists() or ini_meta.get('mod_id'):
            feature_info.append({
                "name": name,
                "short_name": short_name,
                "is_core": is_core,
                "mod_id": mod_id,
                "mod_link": mod_link,
                "description": description,
                "key_features": key_features,
                "artifact_pattern": artifact_pattern,
                "mod_filename": mod_filename,
            })
    return feature_info

def get_latest_release_tag(ref="HEAD"):
    try:
        output = subprocess.check_output(
            ["git", "tag", "--merged", ref, "--list", "v*.*.*"],
            stderr=subprocess.DEVNULL,
        ).decode("utf-8")
        tags = [t.strip() for t in output.splitlines() if re.match(r"^v\d+\.\d+\.\d+$", t.strip())]
        if not tags:
            return None
        # Sort tags by version
        def tag_key(tag):
            return tuple(map(int, tag.lstrip('v').split('.')))
        tags.sort(key=tag_key, reverse=True)
        return tags[0]
    except Exception:
        return None

def detect_pr_base():
    # 1. Use GITHUB_BASE_REF if set (GitHub Actions)
    env_base_ref = os.environ.get("GITHUB_BASE_REF")
    if env_base_ref:
        print(f"Detected PR base from GITHUB_BASE_REF: origin/{env_base_ref}", file=sys.stderr)
        return f"origin/{env_base_ref}"
    # 2. Fallback
    print(f"Falling back to {DEFAULT_PR_BASE_REF} for PR base.", file=sys.stderr)
    return DEFAULT_PR_BASE_REF

def propose_new_version(prior_version, commits, prior_stage=STAGE_RELEASE, current_stage=STAGE_RELEASE, shaders_changed=False):
    """Propose the next version; shaders_changed (feature .hlsl/.hlsli touched) forces at least a patch."""
    has_breaking = any(RE_COMMIT_BREAKING.search(c) for c in commits) if commits else False

    # Promotion to release: either the flag was removed (prior pre-release, now
    # release) or a breaking commit auto-promotes a still-pre-release feature.
    promoted_by_flag = prior_stage in (STAGE_ALPHA, STAGE_BETA) and current_stage == STAGE_RELEASE
    promoted_by_breaking = current_stage in (STAGE_ALPHA, STAGE_BETA) and has_breaking
    if promoted_by_flag or promoted_by_breaking:
        return (1, 0, 0)

    if not prior_version:
        return None
    major, minor, patch = prior_version

    # Pre-release stage transitions take precedence over commit-based bumps.
    if current_stage in (STAGE_ALPHA, STAGE_BETA):
        if prior_stage == STAGE_RELEASE:
            # Entering pre-release from release/fresh: fixed baselines.
            return (0, 1, 0) if current_stage == STAGE_ALPHA else (0, 2, 0)
        if prior_stage == STAGE_ALPHA and current_stage == STAGE_BETA:
            # alpha -> beta: extra minor bump, patch reset.
            return (0, minor + 1, 0)
        # Same stage (alpha->alpha / beta->beta): fall through to normal semver within 0.x.

    if not commits and not shaders_changed:
        return None

    is_minor = any(RE_COMMIT_FEAT.match(c) or RE_COMMIT_BREAKING.search(c) for c in commits)
    is_patch = any(RE_COMMIT_FIX.match(c) for c in commits)
    is_nonfunctional_only = all(RE_COMMIT_NONFUNCTIONAL.match(c) for c in commits)

    if is_minor:
        return (major, minor + 1, 0)
    elif is_patch:
        return (major, minor, patch + 1)
    elif is_nonfunctional_only and not shaders_changed:
        # Nexus republishes a feature only when its version changes.
        return None
    else:
        return (major, minor, patch + 1)

def feature_configs(features_dir):
    # The PR workflow runs trusted tooling on the base checkout. The feature
    # directories and their INIs must come from the revision being audited.
    if HEAD_REF == "HEAD":
        for folder in features_dir.iterdir():
            if folder.is_dir():
                yield folder, get_feature_ini(folder)
        return

    prefix = features_dir.relative_to(PROJECT_ROOT).as_posix()
    try:
        paths = subprocess.check_output(
            ["git", "ls-tree", "-rz", "--name-only", HEAD_REF, "--", prefix],
            cwd=PROJECT_ROOT,
        ).decode("utf-8").split("\0")
    except (OSError, subprocess.CalledProcessError, UnicodeError) as exc:
        sys.exit(f"Could not list {prefix} at {HEAD_REF}: {exc}")

    configs = {}
    for path in paths:
        parts = path.split("/")
        if len(parts) < 3 or parts[0] != prefix:
            continue
        folder = features_dir / parts[1]
        configs.setdefault(folder, None)
        if len(parts) == 5 and parts[2:4] == ["Shaders", "Features"] and parts[4].endswith(".ini"):
            configs[folder] = PROJECT_ROOT / path
    yield from configs.items()


def analyze_features(FEATURES_DIR, feature_meta_map, base_ref, only_changed=False, release_ref=None):
    bump_suggestions = []
    new_features = []
    new_code_features = []  # Features with new code added (not entirely new)
    actionable = False
    feature_actions = {}
    feature_analysis = []
    # version_ref: base for version comparison (last release tag in PR mode; otherwise same as base_ref)
    version_ref = release_ref if release_ref else base_ref
    # If only_changed, build a set of changed feature names
    changed_features = set()
    if only_changed:
        # Only packaged feature content should affect feature-version auditing.
        target_dirs = [str(FEATURES_DIR)]
        cmd = ["git", "diff", "--no-renames", "--name-only", "-z", f"{base_ref}...{HEAD_REF}", "--"] + target_dirs
        try:
            all_changes = subprocess.check_output(cmd, stderr=subprocess.DEVNULL).decode("utf-8").split("\0")
        except (OSError, subprocess.CalledProcessError, UnicodeError) as exc:
            sys.exit(f"Could not compare {base_ref}...{HEAD_REF}: {exc}")

        for file in all_changes:
            file_parts = Path(file).parts

            # Case 1: features/[Feature Name]/...
            if FEATURES_DIR.name in file_parts:
                try:
                    idx = file_parts.index(FEATURES_DIR.name)
                    feature_name = file_parts[idx+1]
                    changed_features.add(feature_name)
                    continue
                except (ValueError, IndexError):
                    pass

    # Always use GetShortName() for feature key normalization if available
    def get_feature_key(feature_dir, feature_meta_map):
        # Try to use GetShortName from metadata if present
        meta = feature_meta_map.get(''.join(feature_dir.name.lower().split()))
        if meta and 'short_name' in meta and meta['short_name']:
            return ''.join(meta['short_name'].lower().split())
        # Fallback to directory name
        return ''.join(feature_dir.name.lower().split())

    for feature_dir, ini_path in feature_configs(FEATURES_DIR):
        feature_key = get_feature_key(feature_dir, feature_meta_map)

        # membership check
        normalized_name = ''.join(feature_dir.name.lower().split())
        if only_changed and feature_dir.name not in changed_features and feature_key not in changed_features and normalized_name not in changed_features:
            continue

        meta = feature_meta_map.get(feature_key)
        content = None
        if ini_path and HEAD_REF != "HEAD":
            rel = ini_path.relative_to(PROJECT_ROOT).as_posix()
            try:
                content = subprocess.check_output(
                    ["git", "cat-file", "blob", f"{HEAD_REF}:{rel}"], cwd=PROJECT_ROOT,
                ).decode("utf-8-sig")
            except (OSError, subprocess.CalledProcessError, UnicodeError) as exc:
                sys.exit(f"Could not read {rel} at {HEAD_REF}: {exc}")
        # Activation-only features (e.g. Terrain Helper) opt out of version
        # auditing via `AuditVersion = false` in their .ini: all their code lives
        # in the core mod, so bumping the toggle .ini on every edit is meaningless
        # churn. Skip them entirely from bump suggestions and PR-check failures.
        ini_metadata = get_feature_ini_metadata(ini_path, content) if ini_path else {}
        if not ini_metadata.get('audit_version', True):
            continue
        # Use last release tag (version_ref) as the baseline for version proposals so that
        # multiple PRs between releases don't accumulate spurious bumps.
        prior_ver = get_prior_version(ini_path, version_ref) if ini_path else None
        # PR-scoped prior version: used for new-feature detection and as the effective
        # current version when the PR branch is behind base_ref (non-rebased PRs).
        pr_prior_ver = get_prior_version(ini_path, base_ref) if (ini_path and version_ref != base_ref) else prior_ver
        new_ver = get_version_from_ini(ini_path, content) if ini_path else None

        # PR-scoped changes: used for change-type display and new-feature detection.
        # Only packaged files under features/ participate in feature versioning.
        changes = get_changed_files(feature_dir, base_ref)
        changes = list(set(changes))

        # Release-scoped changes: all changes since last release, used to propose the correct
        # version so that a bump already applied by a prior PR satisfies this check.
        release_changes = get_changed_files(feature_dir, version_ref)
        release_changes = list(set(release_changes))

        change_types = set(os.path.splitext(f)[1].lower() for _, f in changes)
        all_commits = []
        bump_commit = None
        bump_author = None
        for status, f in release_changes:
            all_commits.extend(get_commits_for_file(f, version_ref))
        for status, f in changes:
            if not bump_commit:
                bump_commit = get_bump_commit(f, base_ref)
                if bump_commit:
                    bump_author = get_commit_author(bump_commit)
        if not bump_commit and changes:
            any_commit = get_latest_commit([f for _, f in changes], base_ref)
            if any_commit:
                bump_commit = any_commit
                bump_author = get_commit_author(any_commit)

        # Release stage at the version baseline vs. at HEAD; drives stage-aware proposals.
        prior_stage = get_prior_stage(ini_path, version_ref) if ini_path else STAGE_RELEASE
        current_stage = get_stage_from_ini(ini_path, content) if ini_path else STAGE_RELEASE
        has_breaking = any(RE_COMMIT_BREAKING.search(c) for c in all_commits)
        # A transition is a change of stage between the baseline and HEAD.
        stage_transition = prior_stage != current_stage
        # A breaking commit on a still-pre-release feature must also strip the flag.
        needs_flag_removal = current_stage != STAGE_RELEASE and has_breaking

        shaders_changed = any(os.path.splitext(f)[1].lower() in SHADER_SOURCE_TYPES for _, f in release_changes)
        proposed_ver = propose_new_version(prior_ver, all_commits, prior_stage, current_stage, shaders_changed) if ini_path else None
        # Use max(new_ver, pr_prior_ver) as the effective current version so that a version
        # bump already on base_ref (e.g. from a parallel PR) satisfies the check even when
        # the PR branch has not been rebased.
        effective_new_ver = max(new_ver, pr_prior_ver) if (new_ver and pr_prior_ver) else (new_ver or pr_prior_ver)
        conflict_tag = None
        target_ver = proposed_ver if stage_transition else max(filter(None, (proposed_ver, effective_new_ver)), default=None)
        # A PR behind base_ref lacks the files of a version taken from there, so only its own changes count.
        behind_base = not stage_transition and effective_new_ver != new_ver
        if ini_metadata.get('auto_upload') and target_ver and (
                not behind_base or package_differs(feature_dir, f"{base_ref}...{HEAD_REF}")):
            conflict_tag = get_version_conflict(feature_dir, ini_path, target_ver)
            if conflict_tag:
                conflict_ver_str = "-".join(map(str, target_ver))
                proposed_ver = next_unpublished_version(ini_path, target_ver)
        if stage_transition:
            # Transitions are exact-match enforced because they may legitimately lower the
            # version (e.g. release 1.x -> beta 0.2.0), which the lenient '>' check below
            # would never apply. Compare against the HEAD ini directly.
            needs_bump = (proposed_ver is not None and new_ver is not None and proposed_ver != new_ver)
        else:
            # Within-stage (release OR pre-release) mirrors existing release handling:
            # lenient, so --apply-bumps at release time never downgrades a feature.
            needs_bump = (proposed_ver is not None and effective_new_ver is not None and proposed_ver > effective_new_ver)
        proposed_ver_str = "-".join(map(str, proposed_ver)) if proposed_ver else "-"
        prior_ver_str = "-".join(map(str, prior_ver)) if prior_ver else "-"
        new_ver_str = "-".join(map(str, new_ver)) if new_ver else "-"
        note = ""
        is_attention = False

        # A PR that only adds shaders to an existing feature also has all-A
        # changes. Check the base INI before classifying the feature itself.
        if ini_path and new_ver is None and changes:
            note = "Missing or invalid INI version"
            if pr_prior_ver is None:
                new_features.append((feature_dir.name, "-", bump_commit))
            is_attention = True
        elif ini_path and pr_prior_ver is None and new_ver is not None:
            note = f"New ini added (v{new_ver_str})"
            new_features.append((feature_dir.name, new_ver_str, bump_commit))
            is_attention = True
        elif not ini_path and any(
            status == "D" and Path(path).match("Shaders/Features/*.ini") for status, path in changes
        ):
            note = "Missing INI for an existing feature"
            is_attention = True
        elif not ini_path and any(s == "A" for s, _ in changes):
            note = "Files added, ini missing!"
            new_features.append((feature_dir.name, "-", bump_commit))
            is_attention = True

        # Detect new code added to existing feature (not entirely new since last release)
        if prior_ver is not None and any(s == "A" for s, _ in release_changes):
            # Find author of the commit that added the file (first commit touching it since version_ref)
            for status, f in release_changes:
                if status == "A":
                    # Get the commit that added this file (not the latest commit)
                    try:
                        add_commits = subprocess.check_output(
                            ["git", "log", "--follow", "--diff-filter=A", "--format=%H", f"{version_ref}..{HEAD_REF}", "--", f],
                            stderr=subprocess.DEVNULL
                        ).decode("utf-8").splitlines()
                        add_commit = add_commits[-1].strip() if add_commits else None
                        if add_commit:
                            new_code_author = get_commit_author(add_commit)
                            if new_code_author:
                                new_code_features.append((feature_dir.name, new_code_author))
                                break
                    except Exception:
                        pass

        if needs_bump or needs_flag_removal:
            is_attention = True
        if is_attention:
            actionable = True

        commit_link = ""
        if bump_commit:
            author_str = f" ({bump_author})" if bump_author else ""
            commit_link = f"[link](https://github.com/community-shaders/skyrim-community-shaders/commit/{bump_commit}){author_str}"

        def bold(val):
            return f"**{val}**" if is_attention and val != '' and val != '-' else val

        feature_analysis.append({
            'name': feature_dir.name,
            'prior_ver_str': prior_ver_str,
            'proposed_ver_str': proposed_ver_str,
            'needs_bump': needs_bump,
            'change_types': ', '.join(sorted(change_types)),
            'note': note,
            'commit_link': commit_link,
            'is_attention': is_attention,
            'ini_path': str(ini_path) if ini_path else None,
            'needs_flag_removal': needs_flag_removal,
            'author': bump_author
        })
        if needs_bump:
            bump_suggestions.append(f"- **{os.path.basename(ini_path)}**: bump to `{proposed_ver_str}` {commit_link}")
        if is_attention:
            feat_act = feature_actions.setdefault(feature_dir.name, {"actions": [], "author": bump_author})
            if note:
                feat_act["actions"].append(note)
            if needs_bump:
                reason = f" ({conflict_tag} already shipped {conflict_ver_str} with different files)" if conflict_tag else ""
                feat_act["actions"].append(f"Needs version bump to {proposed_ver_str}{reason}")
            if needs_flag_removal:
                feat_act["actions"].append(f"Breaking change: promote to release (set {proposed_ver_str}, remove Alpha/Beta flag)")

    return feature_analysis, bump_suggestions, new_features, new_code_features, actionable, feature_actions

def print_actionable_suggestions(feature_actions):
    if feature_actions:
        print("## Actionable Suggestions\n")
        for fname, info in sorted(feature_actions.items()):
            author = f" ({info['author']})" if info.get('author') else ""
            print(f"- **{fname}**{author}: " + "; ".join(info["actions"]))
    else:
        print("No actionable suggestions for changed features.")

def format_author_stats(author_stats):
    lines = []
    if author_stats:
        lines.append("\n### Author Stats\n")
        lines.append("| Author | Changed Features | New Features | Version Bumps | Metadata Issues | Total Actionable |")
        lines.append("|--------|------------------|--------------|---------------|-----------------|------------------|")
        for author, stat in sorted(author_stats.items(), key=lambda x: (-(x[1].get('total_changed',0)), x[0])):
            total_actionable = stat.get('new',0) + stat.get('bump',0) + stat.get('meta',0)
            lines.append(f"| {author} | {stat.get('total_changed',0)} | {stat.get('new',0)} | {stat.get('bump',0)} | {stat.get('meta',0)} | {total_actionable} |")
    return lines

def format_actionable_lines(feature_actions):
    lines = []
    if feature_actions:
        lines.append("\n## Actionable Suggestions\n")
        for fname, info in sorted(feature_actions.items()):
            author = f" ({info['author']})" if info['author'] else ""
            lines.append(f"- **{fname}**{author}: " + "; ".join(info["actions"]))
    return lines

def format_feature_table(feature_analysis):
    lines = []
    lines.append("| Feature | Prior Ver | Proposed Ver | Needs Bump | Change Types | Note | Commit |")
    lines.append("|---------|-----------|--------------|------------|--------------|------|--------|")
    def bold(val, is_attention):
        return f"**{val}**" if is_attention and val != '' and val != '-' else val
    for fa in feature_analysis:
        lines.append(f"| {bold(fa['name'], fa['is_attention'])} | {bold(fa['prior_ver_str'], fa['is_attention'])} | {bold(fa['proposed_ver_str'], fa['is_attention'])} | {bold(str(fa['needs_bump']), fa['is_attention'])} | {bold(fa['change_types'], fa['is_attention'])} | {bold(fa['note'], fa['is_attention'])} | {fa['commit_link']} |")
    return lines

def format_new_features_table(new_features, feature_meta_map, get_commit_author, normalize_name):
    lines = []
    if new_features:
        lines.append(f"### New Features Added ({len(set((n[0], n[1], n[2]) for n in new_features))})\n")
        lines.append("| Feature | INI Version | Nexus | Commit |")
        lines.append("|---------|-------------|-------|--------|")
        seen = set()
        for name, ver, commit in new_features:
            key = (name, ver, commit)
            if key in seen:
                continue
            seen.add(key)
            meta = feature_meta_map.get(normalize_name(name))
            missing = False
            if not meta or (not meta['mod_link'] and not (meta and meta['is_core'])) or not meta['description'] or not meta['key_features']:
                missing = True
            def boldmeta(val, missing=missing):
                return f"**{val}**" if missing and val != '' and val != '-' else val
            nexus_link = f"[Nexus]({meta['mod_link']})" if meta and meta['mod_link'] else ("**Missing metadata**" if not meta else "")
            author = get_commit_author(commit) if commit else None
            author_str = f" ({author})" if author else ""
            commit_link = f"[link](https://github.com/community-shaders/skyrim-community-shaders/commit/{commit}){author_str}" if commit else ""
            lines.append(f"| {boldmeta(name)} | {boldmeta(ver)} | {nexus_link} | {commit_link} |")
    return lines

def format_new_code_table(new_code_features):
    lines = []
    if new_code_features:
        lines.append(f"### New Code Added to Existing Features ({len(new_code_features)})\n")
        lines.append("| Feature | Author |")
        lines.append("|---------|--------|")
        for name, author in new_code_features:
            lines.append(f"| {name} | {author} |")
    return lines

def format_metadata_summary(feature_metadata):
    lines = []
    lines.append("\n## Feature Metadata Summary\n")
    lines.append("| Feature | Is Core | Mod Link | Description | Key Features |")
    lines.append("|---------|---------|----------|-------------|--------------|")
    metadata_issues = []
    for info in feature_metadata:
        missing = False
        missing_fields = []
        if not info['is_core'] and not info['mod_link']:
            missing = True
            missing_fields.append('mod link')
        if not info['description']:
            missing = True
            missing_fields.append('description')
        if not info['key_features']:
            missing = True
            missing_fields.append('key features')
        def boldmeta(val, missing=missing):
            return f"**{val}**" if missing else val
        link = f"[Nexus]({info['mod_link']})" if info['mod_link'] else ""
        desc = info['description'][:80] + ("..." if len(info['description']) > 80 else "")
        keys = ", ".join(info['key_features'][:3]) + (", ..." if len(info['key_features']) > 3 else "") if info['key_features'] else ""
        lines.append(f"| {boldmeta(info['name'])} | {info['is_core']} | {link} | {desc} | {keys} |")
        if missing:
            metadata_issues.append((info['name'], missing_fields))
    return lines, metadata_issues


def _build_compat_bullets(feature_metadata, base_ref):
    """Compatibility bullets for the core changelog.

    Lists every Nexus auto_upload feature with its current mod_version,
    annotating rows whose version is unchanged from `base_ref` so users
    can see at a glance which features moved and which carried over.
    Sorted by display name for stable diff-friendly output.

    Returns a list of strings like:
        ['• Cloud Shadows 1.4.0',
         '• HDR 1.0.1',
         '• Upscaling 1.3.1',
         '• Wetness Effects 1.0.0 (unchanged)']
    Returns [] if there are no auto_upload features.
    """
    bullets = []
    for info in sorted(feature_metadata, key=lambda x: (x.get('mod_filename') or x['name']).lower()):
        if info.get('is_core') or not info.get('mod_id'):
            continue
        ini_path = get_feature_ini(info['name'])
        if not ini_path:
            continue
        ini_meta = get_feature_ini_metadata(ini_path)
        if not ini_meta.get('auto_upload', False):
            continue
        cur_tuple = get_version_from_ini(ini_path)
        if not cur_tuple:
            continue
        cur_ver = '.'.join(str(v) for v in cur_tuple)
        display = ini_meta.get('mod_filename') or info.get('mod_filename') or info['name']
        suffix = ''
        if base_ref:
            prior = get_prior_version(ini_path, base_ref)
            if prior is not None and prior == cur_tuple:
                suffix = ' (unchanged)'
        bullets.append(f'• {display} {cur_ver}{suffix}')
    return bullets


def build_nexus_upload_matrix(feature_metadata, core_mod_id, core_filename, core_artifact_pattern, base_ref=None,
                              release_version=None, *, all_features=None):
    """Build the Nexus upload matrix.

    `release_version` is the Community Shaders version being released
    (e.g. "1.5.2"). When provided, each row gets a `file_description`
    that anchors the upload to this CS release — replacing the upstream
    "See mod description for details." default. Empty when omitted so
    the upstream default is preserved.

    The core feature-version list goes in the core changelog, because Nexus
    caps file descriptions at 255 characters.
    """
    # Only changed archives are uploaded, but the core changelog lists the full compatible set.
    versions = feature_metadata if all_features is None else all_features
    compat_bullets = _build_compat_bullets(versions, base_ref) if release_version else []
    core_changelog = 'Feature versions in this release:\n' + '\n'.join(compat_bullets) if compat_bullets else ''

    rows = [
        {
            'name': 'core',
            'artifact_pattern': core_artifact_pattern,
            'artifact_name': 'nexus-upload-core',
            'nexus_mod_id': core_mod_id,
            'mod_filename': core_filename,
            'changelog': core_changelog,  # workflow appends the GitHub release body
            'file_description': f'Community Shaders {release_version}.' if release_version else '',
        }
    ]
    def sanitize_name(name):
        return re.sub(r'[^A-Za-z0-9_-]+', '_', name.strip())

    for info in sorted(feature_metadata, key=lambda x: x['name']):
        if info.get('is_core'):
            continue
        mod_id = info.get('mod_id')
        if not mod_id:
            continue
        name = info['name']

        # Read INI metadata first — mod_filename is needed to derive artifact_pattern.
        ini_path = get_feature_ini(name)  # Pass name as string for fuzzy matching
        ini_metadata = {}
        mod_version = None
        if ini_path:
            ini_metadata = get_feature_ini_metadata(ini_path)
            version_tuple = get_version_from_ini(ini_path)
            if version_tuple:
                mod_version = '.'.join(str(v) for v in version_tuple)

        # Use mod_filename from INI if available, else from feature metadata, else use name
        mod_filename = ini_metadata.get('mod_filename') or info.get('mod_filename') or name

        # artifact_pattern: explicit INI value takes precedence; fallback derives the
        # pattern from the display name using the cmake convention of replacing spaces
        # with dots — e.g. "Cloud Shadows" → "Cloud.Shadows-*.zip".
        artifact_pattern = (ini_metadata.get('artifact_pattern')
                            or info.get('artifact_pattern')
                            or f"{mod_filename.replace(' ', '.')}-*.zip")

        # Auto-upload is opt-in; missing metadata should not enable uploads.
        auto_upload = ini_metadata.get('auto_upload', False)

        # Per-feature file_description anchors this .zip to the CS release
        # it shipped with. We don't know forward compatibility (the next CS
        # may or may not re-bundle this version), so the description is a
        # single-CS-version stamp and never gets revised — Nexus uploads
        # are skipped via check_existing once a version is on file.
        file_description = ''
        if release_version and mod_version:
            file_description = f'{mod_filename} {mod_version} — released for Community Shaders {release_version}.'

        row = {
            'name': name,
            'artifact_pattern': artifact_pattern,
            'artifact_name': f'nexus-upload-{sanitize_name(name)}',
            'nexus_mod_id': mod_id,
            'mod_filename': mod_filename,
            'auto_upload': auto_upload,
            'file_description': file_description,
        }
        if mod_version:
            row['mod_version'] = mod_version
        if base_ref:
            feature_dir = find_feature_dir(name) or FEATURES_DIR / name
            changelog = get_feature_changelog(feature_dir, info, base_ref)
            if changelog:
                row['changelog'] = changelog

        rows.append(row)
    return rows


def build_feature_actions(bump_suggestions, metadata_issues, new_features, get_commit_author, normalize_name):
    consolidated = {}
    display_name_map = {}

    for suggestion in bump_suggestions:
        m = RE_BUMP_SUGGESTION.match(suggestion)
        if m:
            fname, ver, author = m.group(1), m.group(2), m.group(3)
            norm = normalize_name(fname)
            display_name_map.setdefault(norm, fname)
            if ' ' in fname and ' ' not in display_name_map[norm]:
                display_name_map[norm] = fname
            if norm not in consolidated:
                consolidated[norm] = {"actions": [], "author": author}
            consolidated[norm]["actions"].append(f"Bump INI version to `{ver}`")
            if author and not consolidated[norm]["author"]:
                consolidated[norm]["author"] = author

    for name, fields in metadata_issues:
        norm = normalize_name(name)
        display_name_map.setdefault(norm, name)
        if ' ' in name and ' ' not in display_name_map[norm]:
            display_name_map[norm] = name
        if norm not in consolidated:
            consolidated[norm] = {"actions": [], "author": None}
        consolidated[norm]["actions"].append(f"Update INI: add {', '.join(fields)}")

    # Add new features with authors
    for feat_name, _, commit in new_features:
        norm = normalize_name(feat_name)
        display_name_map.setdefault(norm, feat_name)
        if ' ' in feat_name and ' ' not in display_name_map[norm]:
            display_name_map[norm] = feat_name
        author = get_commit_author(commit) if commit else None
        if norm not in consolidated:
            consolidated[norm] = {"actions": [], "author": author}
        if "New feature" not in "".join(consolidated[norm]["actions"]):
            consolidated[norm]["actions"].append("New feature")
        if author and not consolidated[norm]["author"]:
            consolidated[norm]["author"] = author

    feature_actions = {}
    for norm, info in consolidated.items():
        feature_actions[display_name_map[norm]] = info

    # Also assign authors to existing entries if not already set
    new_features_map = {normalize_name(n): (commit, get_commit_author(commit) if commit else None) for n, _, commit in new_features}
    for disp, info in feature_actions.items():
        if not info["author"]:
            norm = normalize_name(disp)
            if norm in new_features_map:
                commit, author = new_features_map[norm]
                if author:
                    info["author"] = author
    return feature_actions

def build_author_stats(feature_analysis, feature_actions):
    # Count all features per author from feature_analysis
    author_stats = {}
    for fa in feature_analysis:
        author = fa.get('author')
        if not author:
            continue
        if author not in author_stats:
            author_stats[author] = {'new': 0, 'bump': 0, 'meta': 0, 'total_changed': 0}
        # Count each feature once per author
        author_stats[author]['total_changed'] += 1

    # Then, count actionable items for authors who have them (from feature_actions)
    for fname, info in feature_actions.items():
        author = info["author"]
        if not author:
            continue
        if author not in author_stats:
            author_stats[author] = {'new': 0, 'bump': 0, 'meta': 0, 'total_changed': 0}
        for action in info["actions"]:
            if action.startswith("Bump INI version"):
                author_stats[author]['bump'] += 1
            elif action.startswith("Update INI"):
                author_stats[author]['meta'] += 1
            elif "new feature" in action.lower() or "new ini" in action.lower():
                author_stats[author]['new'] += 1

    return author_stats

def generate_audit_report(
    base_ref,
    base_date_iso,
    base_date_human,
    now,
    feature_analysis,
    new_features,
    new_code_features,
    feature_meta_map,
    get_commit_author,
    normalize_name,
    feature_metadata,
    bump_suggestions
):
    lines = []
    lines.append("# Feature Version Audit\n")
    lines.append(f"_Compared to base:_ `{base_ref}`  ")
    if base_date_iso and base_date_human:
        lines.append(f"_Base commit date:_ `{base_date_iso}` ({base_date_human})  ")
    lines.append(f"_Generated:_ `{now}`\n")
    lines.extend(format_feature_table(feature_analysis))
    lines.append("\n## Critical Information Summary\n")
    lines.extend(format_new_features_table(new_features, feature_meta_map, get_commit_author, normalize_name))
    lines.extend(format_new_code_table(new_code_features))
    metadata_lines, metadata_issues = format_metadata_summary(feature_metadata)
    lines.extend(metadata_lines)
    feature_actions = build_feature_actions(bump_suggestions, metadata_issues, new_features, get_commit_author, normalize_name)
    author_stats = build_author_stats(feature_analysis, feature_actions)
    author_stats_lines = format_author_stats(author_stats)
    actionable_lines = format_actionable_lines(feature_actions)
    output = "\n".join(lines)
    output += "\n" + "\n".join(author_stats_lines)
    output += "\n" + "\n".join(actionable_lines)
    return output

def main():
    parser = argparse.ArgumentParser(description="Feature version audit for Skyrim Community Shaders.")
    parser.add_argument('--output', type=str, help='Output markdown filename')
    parser.add_argument('--ci', action='store_true', help='Exit 1 if actionable items found (alias for --fail-on-actionable)')
    parser.add_argument('--base', type=str, default=None, help='Base tag/branch/commit to compare against')
    parser.add_argument('--head', type=str, default=None, help='Head commit/SHA to compare against (defaults to HEAD). Use to compare against a specific revision without checking it out.')
    parser.add_argument('--fail-on-actionable', action='store_true', help='Exit 1 if actionable items found (alias for --ci)')
    parser.add_argument('--pr-check', action='store_true', help='Only show actionable items for changes since base')
    parser.add_argument('--apply-bumps', action='store_true', help='Automatically apply suggested version bumps')
    parser.add_argument('--check-published', action='store_true', help='Exit 1 if an auto-uploaded feature reuses a released version with different files')
    parser.add_argument('--export-nexus-matrix', action='store_true', help='Export a JSON Nexus upload matrix and exit')
    parser.add_argument('--matrix-output', type=str, default='nexus-matrix.json', help='Output filename for Nexus matrix JSON')
    parser.add_argument('--nexus-metadata-file', type=str, help='Optional Nexus metadata JSON file exported from nexus_mods_api')
    parser.add_argument('--all-features', action='store_true', help='Include all Nexus-capable features in export, not just version-changed ones')
    parser.add_argument('--core-mod-id', type=str, default='86492', help='Core Nexus mod ID for the generated upload matrix')
    parser.add_argument('--core-filename', type=str, default='Community Shaders', help='Core Nexus filename for the generated upload matrix')
    parser.add_argument('--core-artifact-pattern', type=str, default='CommunityShaders-*.zip', help='Core artifact pattern for the generated upload matrix')
    parser.add_argument('--release-version', type=str, default=None, help='Community Shaders release version (e.g. "1.5.2") used to anchor file_description on each upload row. When omitted, file_description is empty and the upstream Nexus action default ("See mod description for details.") is preserved.')
    args = parser.parse_args()

    global HEAD_REF
    if args.head:
        HEAD_REF = args.head
        if args.apply_bumps and HEAD_REF != "HEAD":
            parser.error("--apply-bumps writes the working tree and requires HEAD")

    if args.check_published:
        stale = find_stale_packages(FEATURES_DIR)
        for name, version, tag in stale:
            print(f"::error title=Stale Nexus package::{name} {version} already shipped in {tag} with different files, "
                  "so Nexus keeps the old archive. Bump its .ini version and release again.")
        sys.exit(1 if stale else 0)

    if args.base:
        base_ref = args.base
    else:
        detected_base = detect_pr_base() if args.pr_check else get_latest_release_tag(HEAD_REF)
        if detected_base:
            base_ref = detected_base
        else:
            print("No valid base ref found.", file=sys.stderr)
            sys.exit(1)

    # In PR check mode, determine the last release tag so version proposals are anchored
    # to the release baseline rather than to the tip of the target branch.  This prevents
    # multiple PRs between releases from each requiring an additional version bump.
    # Use --merged base_ref so only tags reachable from the target branch are considered;
    # hotfix tags on unrelated branches cannot skew the baseline.
    release_ref = None
    if args.pr_check:
        release_ref = get_latest_release_tag(base_ref)
        if release_ref:
            print(f"Using release tag for version baseline: {release_ref}", file=sys.stderr)
        else:
            print("No release tag found; falling back to base_ref for version baseline.", file=sys.stderr)

    for ref in (base_ref, HEAD_REF):
        if subprocess.run(["git", "rev-parse", "--verify", "--quiet", "--end-of-options",
                           f"{ref}^{{commit}}"], stdout=subprocess.DEVNULL).returncode:
            parser.error(f"unknown commit: {ref}")

    base_date_iso = None
    base_date_human = None
    try:
        base_date_iso = subprocess.check_output([
            "git", "log", "-1", "--format=%cI", base_ref
        ], stderr=subprocess.DEVNULL).decode("utf-8").strip()
        base_date_human = datetime.datetime.fromisoformat(base_date_iso.replace('Z', '+00:00')).strftime('%A, %B %d, %Y %I:%M %p')
    except Exception:
        pass

    print(f"Using base ref: {base_ref}", file=sys.stderr)
    if base_date_iso:
        print(f"Base commit date: {base_date_iso} ({base_date_human})", file=sys.stderr)

    nexus_metadata = load_nexus_metadata_file(args.nexus_metadata_file) if args.nexus_metadata_file else None
    feature_metadata = extract_feature_metadata(DEFAULT_FEATURE_HEADERS_DIR, nexus_metadata=nexus_metadata)
    def normalize_name(name): return normalize_feature_key(name)
    feature_meta_map = {normalize_name(f['name']): f for f in feature_metadata}

    def feature_changed_versions(metadata_item):
        ini_path = get_feature_ini(metadata_item['name'])  # Use fuzzy matching
        if not ini_path:
            return False
        prior_ver = get_prior_version(ini_path, base_ref)
        new_ver = get_version_from_ini(ini_path)
        return new_ver is not None and prior_ver != new_ver

    if args.export_nexus_matrix:
        export_features = feature_metadata
        if not args.all_features:
            export_features = [f for f in feature_metadata if f.get('is_core') or feature_changed_versions(f)]
        matrix = build_nexus_upload_matrix(
            export_features,
            args.core_mod_id,
            args.core_filename,
            args.core_artifact_pattern,
            base_ref=base_ref,
            release_version=args.release_version,
            all_features=feature_metadata,
        )
        output_path = args.matrix_output
        with open(output_path, 'w', encoding='utf-8') as f:
            json.dump(matrix, f, indent=2)
        visibility = 'all features' if args.all_features else 'version-changed only'
        print(f'Wrote Nexus matrix to {output_path} ({visibility})')
        sys.exit(0)

    feature_analysis, bump_suggestions, new_features, new_code_features, actionable, feature_actions = analyze_features(
        FEATURES_DIR, feature_meta_map, base_ref, only_changed=args.pr_check, release_ref=release_ref)

    now = datetime.datetime.now().strftime('%Y-%m-%d %H:%M:%S')
    date_tag = datetime.datetime.now().strftime('%Y-%m-%d')
    output_file = args.output if args.output else (None if args.pr_check else f"feature-version-audit-{date_tag}.md")

    if args.apply_bumps:
        applied_count = 0
        for fa in feature_analysis:
            if fa['needs_bump'] and fa['ini_path']:
                if apply_version_bump(fa['ini_path'], fa['proposed_ver_str']):
                    print(f"Applied bump to {fa['name']}: {fa['prior_ver_str']} -> {fa['proposed_ver_str']}", file=sys.stderr)
                    applied_count += 1

                    fa['needs_bump'] = False
                else:
                    sys.exit(f"Could not update the version in {fa['ini_path']}")

            # Breaking-change auto-promotion: strip the Alpha/Beta flag from the ini.
            if fa.get('needs_flag_removal') and fa['ini_path']:
                version = get_version_from_ini(fa['ini_path'])
                if fa['needs_bump'] or not version or version < (1, 0, 0):
                    sys.exit(f"Cannot promote {fa['name']} without a release version")
                if remove_stage_flag(fa['ini_path']):
                    print(f"Removed Alpha/Beta flag from {fa['name']} (promoted to release)", file=sys.stderr)
                    fa['needs_flag_removal'] = False
                else:
                    sys.exit(f"Could not remove the release stage flag from {fa['ini_path']}")

        print(f"\nSuccessfully applied {applied_count} version bumps." if applied_count > 0 else "\nNo version bumps applied.", file=sys.stderr)

        # Remove stale bump actions from feature_actions
        for fname in list(feature_actions.keys()):
            info = feature_actions[fname]
            info["actions"] = [a for a in info["actions"] if not a.startswith("Needs version bump") and not a.startswith("Breaking change: promote")]
            if not info["actions"]:
                del feature_actions[fname]

        # Filter bump_suggestions for the full-report path
        bumped_ini_names = {
            os.path.basename(fa['ini_path'])
            for fa in feature_analysis
            if not fa['needs_bump'] and fa.get('ini_path')
        }
        bump_suggestions = [
            s for s in bump_suggestions
            if not any(f"**{name}**" in s for name in bumped_ini_names)
        ]

        # Recompute actionable after applying bumps
        actionable = any(fa.get('needs_bump') or fa.get('needs_flag_removal') or "missing" in fa.get('note', '').lower() for fa in feature_analysis)
        if new_features:
            actionable = True

    if args.pr_check:
        print_actionable_suggestions(feature_actions)
    else:
        output = generate_audit_report(base_ref, base_date_iso, base_date_human, now,
                                      feature_analysis, new_features, new_code_features, feature_meta_map,
                                      get_commit_author, normalize_name, feature_metadata, bump_suggestions)
        if output_file:
            with open(output_file, "w", encoding="utf-8") as f: f.write(output)
        else:
            print(output)

    if actionable and (args.ci or args.fail_on_actionable):
        sys.exit(1)
    sys.exit(0)

if __name__ == "__main__":
    main()
