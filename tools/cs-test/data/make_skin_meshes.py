"""Writes the skin-meshes data folder (skin-partitions.toml): the game's iron cuirass, its skin cut up in ways the game's own meshes
are not, and a plugin with an armour for each. Every variant has the original's vertices, triangles and bones, so all of them must
look the same. With them go the game's own trees with a partition per LOD level, over whatever a mod puts in their place.

The folder holds copies of the game's meshes: it is not kept in the repository, make it before a run.
Run: python -I tools/cs-test/data/make_skin_meshes.py "<game>/Data"
"""

import struct
import sys
import zlib
from pathlib import Path

import lz4.frame

ROOT = Path(__file__).resolve().parent / "skin-meshes"
PLUGIN = "CSTestSkins.esp"
SOURCES = {"male": r"meshes\armor\iron\male\cuirassheavy_{}.nif", "female": r"meshes\armor\iron\f\cuirassheavy_{}.nif"}
TREES = "meshes\\landscape\\trees\\"
ARMOUR, ADDON = b"ArmorIronCuirass", b"IronCuirassAA"
FIRST_FORM = 0x800
OWN = 0x01000000  # the plugin's own forms come after its one master's
COMPRESSED = 0x40000
MESH_LOD = 1 << 27  # RE::NiAVObject::Flag::kMeshLOD
# name: (partitions, a dismember skin, a LOD byte per partition, bones). None keeps the original's.
VARIANTS = {
    "original": (None, None, False, None),
    "plain12": (12, False, False, None),
    "dismember12": (12, True, False, None),
    "plain25": (25, False, False, None),
    "dismember25": (25, True, False, None),
    "lod12": (12, True, True, None),
    "bones100": (None, None, False, 100),
}


# ---- The game's archives and meshes


def archive_files(path, wanted):
    """{name: bytes} of the files a version 105 BSA has whose name (lower case, backslashes) is wanted."""
    found = {}
    with open(path, "rb") as file:
        _, version, _, flags, folder_count, _, folder_names, file_names, _ = struct.unpack("<4s8I", file.read(36))
        if version != 105:
            sys.exit(f"{path}: BSA version {version}")
        folders = [struct.unpack("<QIIQ", file.read(24)) for _ in range(folder_count)]
        entries = []
        for _, count, _, _ in folders:
            folder = file.read(file.read(1)[0])[:-1].decode("cp1252").lower()
            entries += [(folder, *struct.unpack("<QII", file.read(16))) for _ in range(count)]
        names = file.read(file_names).split(b"\0")
        for (folder, _, size, offset), name in zip(entries, names):
            full = folder + "\\" + name.decode("cp1252").lower()
            if not wanted(full):
                continue
            file.seek(offset)
            data = file.read(size & 0x3FFFFFFF)
            if flags & 0x100:  # the name comes first
                data = data[1 + data[0]:]
            if bool(flags & 4) != bool(size & 0x40000000):
                data = lz4.frame.decompress(data[4:])
            found[full] = data
    return found


class Reader:
    def __init__(self, data):
        self.data, self.at = data, 0

    def take(self, form):
        values = struct.unpack_from("<" + form, self.data, self.at)
        self.at += struct.calcsize("<" + form)
        return values if len(values) > 1 else values[0]

    def array(self, form, count):
        values = struct.unpack_from(f"<{count}{form}", self.data, self.at)
        self.skip(struct.calcsize(f"<{count}{form}"))
        return list(values)

    def bytes(self, count):
        self.skip(count)
        return self.data[self.at - count:self.at]

    def skip(self, count):
        self.at += count


class Mesh:
    """A Skyrim SE NIF as its blocks' bytes."""

    def __init__(self, data):
        r = Reader(data)
        r.at = data.index(b"\n") + 1
        r.skip(4 + 1 + 4)  # version, endian, user version
        count = r.take("I")
        r.skip(4)
        for _ in range(3):
            r.skip(r.take("B"))
        self.head = data[:r.at]
        self.types = [r.bytes(r.take("I")) for _ in range(r.take("H"))]
        self.type_of = r.array("H", count)
        sizes = r.array("I", count)
        self.strings_at = r.at
        strings = r.take("I")
        r.skip(4)
        for _ in range(strings):
            r.skip(r.take("I"))
        r.skip(4 * r.take("I"))
        self.strings = data[self.strings_at:r.at]
        self.blocks = [r.bytes(size) for size in sizes]
        self.foot = data[r.at:]

    def kind(self, block):
        return self.types[self.type_of[block]].decode()

    def set_kind(self, block, kind):
        if kind.encode() not in self.types:
            self.types.append(kind.encode())
        self.type_of[block] = self.types.index(kind.encode())

    def write(self):
        # A type no block has any more would be harmless, so none is taken out.
        out = self.head + struct.pack("<H", len(self.types)) + b"".join(struct.pack("<I", len(t)) + t for t in self.types)
        out += struct.pack(f"<{len(self.type_of)}H", *self.type_of) + struct.pack(f"<{len(self.blocks)}I", *map(len, self.blocks))
        return out + self.strings + b"".join(self.blocks) + self.foot


class Skin:
    """A skin instance: what it names, and its dismember parts (flags, body part) or None."""

    def __init__(self, mesh, block):
        r = Reader(mesh.blocks[block])
        self.data, self.partition, self.root = r.take("3i")
        self.bones = r.array("i", r.take("I"))
        self.parts = [r.take("HH") for _ in range(r.take("I"))] if mesh.kind(block) == "BSDismemberSkinInstance" else None

    def store(self, mesh, block):
        out = struct.pack("<3iI", self.data, self.partition, self.root, len(self.bones)) + struct.pack(f"<{len(self.bones)}i", *self.bones)
        if self.parts is not None:
            out += struct.pack("<I", len(self.parts)) + b"".join(struct.pack("<HH", *part) for part in self.parts)
        mesh.set_kind(block, "NiSkinInstance" if self.parts is None else "BSDismemberSkinInstance")
        mesh.blocks[block] = out


class Partitions:
    """A NiSkinPartition: the skin's one vertex array and each partition's triangles in it and LOD byte."""

    def __init__(self, data):
        r = Reader(data)
        count, size, self.stride, self.desc = r.take("IIIQ")
        self.vertices = bytearray(r.bytes(size))
        self.parts = []
        for _ in range(count):
            vertices, triangles, bones, strips, weights = r.take("5H")
            assert not strips
            r.skip(2 * bones)
            if r.take("B"):
                r.skip(2 * vertices)
            if r.take("B"):
                r.skip(4 * vertices * weights)
            if r.take("B"):
                r.skip(6 * triangles)
            if r.take("B"):
                r.skip(vertices * weights)
            lod, _, _ = r.take("BBQ")
            corners = r.array("H", 3 * triangles)
            self.parts.append(([tuple(corners[i:i + 3]) for i in range(0, len(corners), 3)], lod))
        assert r.at == len(data), "an unknown NiSkinPartition layout"
        self.skin_at = (self.desc >> 28 & 0xF) * 4

    def influences(self, vertex):
        at = vertex * self.stride + self.skin_at
        return struct.unpack_from("<4e", self.vertices, at), struct.unpack_from("<4B", self.vertices, at + 8)

    def store(self):
        out = struct.pack("<IIIQ", len(self.parts), len(self.vertices), self.stride, self.desc) + self.vertices
        for triangles, lod in self.parts:
            used = sorted({v for t in triangles for v in t})
            local = {v: i for i, v in enumerate(used)}
            skinned = [self.influences(v) for v in used]
            bones = sorted({b for weights, indices in skinned for w, b in zip(weights, indices) if w})
            slot = {b: i for i, b in enumerate(bones)}
            out += struct.pack("<5H", len(used), len(triangles), len(bones), 0, 4) + struct.pack(f"<{len(bones)}H", *bones)
            out += b"\1" + struct.pack(f"<{len(used)}H", *used)
            out += b"\1" + b"".join(struct.pack("<4f", *weights) for weights, _ in skinned)
            out += b"\1" + b"".join(struct.pack("<3H", *(local[v] for v in t)) for t in triangles)
            out += b"\1" + b"".join(bytes(slot.get(b, 0) for b in indices) for _, indices in skinned)
            out += struct.pack("<BBQ", lod, 1, self.desc) + b"".join(struct.pack("<3H", *t) for t in triangles)
        return bytes(out)


def split(skin, parts, count, dismember, lods):
    """Deals each partition's triangles into its share of count partitions."""
    old, flags = parts.parts, skin.parts or [(0x101, 32)] * len(parts.parts)
    share = [count // len(old) + (i < count % len(old)) for i in range(len(old))]
    parts.parts, skin.parts = [], []
    for (triangles, lod), flag, n in zip(old, flags, share):
        for k in range(n):
            parts.parts.append((triangles[k::n], len(parts.parts) % 3 if lods else lod))
            skin.parts.append(flag)
    if not dismember:
        skin.parts = None


def spread_bones(mesh, skin, parts, count):
    """Gives the skin count bones by naming the same ones again, and deals the vertices over the copies."""
    data = Reader(mesh.blocks[skin.data])
    overall = data.bytes(52)
    bones, weighted = data.take("IB")
    records = []
    for _ in range(bones):
        begin = data.at
        data.skip(52 + 16)
        vertices = data.take("H")
        data.skip(6 * vertices if weighted else 0)
        records.append(data.data[begin:data.at])
    copies = [[b for b in range(count) if b % bones == bone] for bone in range(bones)]
    for vertex in range(len(parts.vertices) // parts.stride):
        weights, indices = parts.influences(vertex)
        moved = [copies[b][vertex % len(copies[b])] if w else 0 for w, b in zip(weights, indices)]
        struct.pack_into("<4B", parts.vertices, vertex * parts.stride + parts.skin_at + 8, *moved)
    skin.bones = [skin.bones[b % bones] for b in range(count)]
    mesh.blocks[skin.data] = overall + struct.pack("<IB", count, weighted) + b"".join(records[b % bones] for b in range(count))


def has_lod(data):
    mesh = Mesh(data)
    skins = [Skin(mesh, b) for b in range(len(mesh.blocks)) if mesh.kind(b) in ("NiSkinInstance", "BSDismemberSkinInstance")]
    return any(lod for skin in skins for _, lod in Partitions(mesh.blocks[skin.partition]).parts)


def variant(data, count, dismember, lods, bones):
    mesh = Mesh(data)
    for block in range(len(mesh.blocks)):
        if mesh.kind(block) not in ("NiSkinInstance", "BSDismemberSkinInstance"):
            continue
        skin = Skin(mesh, block)
        parts = Partitions(mesh.blocks[skin.partition])
        if count:
            split(skin, parts, count, dismember, lods)
        if bones:
            spread_bones(mesh, skin, parts, bones)
        skin.store(mesh, block)
        mesh.blocks[skin.partition] = parts.store()
    if lods:
        for block in range(len(mesh.blocks)):
            if mesh.kind(block) == "BSTriShape":
                body = bytearray(mesh.blocks[block])
                at = 8 + 4 * struct.unpack_from("<I", body, 4)[0] + 4  # past the name, extra data and controller
                struct.pack_into("<I", body, at, struct.unpack_from("<I", body, at)[0] | MESH_LOD)
                mesh.blocks[block] = bytes(body)
    return mesh.write()


# ---- The plugin


def records(data, kind):
    """The form id, version words and fields of each record of a kind in the game's plugin."""
    at = 24 + struct.unpack_from("<I", data, 4)[0]
    while at < len(data):
        size, label = struct.unpack_from("<I4s", data, at + 4)
        if label == kind:
            break
        at += size
    end, at = at + size, at + 24
    while at < end:
        size, flags, form = struct.unpack_from("<III", data, at + 4)
        body = data[at + 24:at + 24 + size]
        if flags & COMPRESSED:
            body = zlib.decompress(body[4:])
        fields, i = [], 0
        while i < len(body):
            length = struct.unpack_from("<H", body, i + 4)[0]
            fields.append((body[i:i + 4], body[i + 6:i + 6 + length]))
            i += 6 + length
        yield form, data[at + 16:at + 24], fields
        at += 24 + size


def named(data, kind, name):
    return next(found for found in records(data, kind) if (b"EDID", name + b"\0") in found[2])


def field(kind, value):
    return kind + struct.pack("<H", len(value)) + value


def record(kind, form, versions, fields):
    body = b"".join(field(*f) for f in fields)
    return kind + struct.pack("<III", len(body), 0, form) + versions + body


def group(label, content):
    return b"GRUP" + struct.pack("<I", len(content) + 24) + label + bytes(12) + content


def plugin(master, trees):
    """An armour for each variant, and the game's records of the trees (lower case model paths), over what a mod makes of them."""
    addon_form, addon_versions, addon = named(master, b"ARMA", ADDON)
    _, armour_versions, armour = named(master, b"ARMO", ARMOUR)
    armours = addons = b""
    for i, name in enumerate(VARIANTS):
        form = FIRST_FORM + i
        worn = {b"MOD2": "male", b"MOD3": "female"}
        fields = []
        for kind, value in addon:
            if kind == b"EDID":
                value = f"CSTestSkin{name}AA".encode() + b"\0"
            elif kind in worn:
                value = rf"CSTest\Skins\{worn[kind]}\{name}_1.nif".encode() + b"\0"
            elif kind in (b"MO2T", b"MO3T"):
                continue
            fields.append((kind, value))
        addons += record(b"ARMA", OWN | form + 0x100, addon_versions, fields)
        fields = []
        for kind, value in armour:
            if kind == b"EDID":
                value = f"CSTestSkin{name}".encode() + b"\0"
            elif kind == b"FULL":
                value = f"Test {name}".encode() + b"\0"
            elif kind == b"DESC":
                value = b"\0"
            elif kind == b"MODL" and struct.unpack("<I", value)[0] == addon_form:
                value = struct.pack("<I", OWN | form + 0x100)
            elif kind in (b"MOD2", b"MOD4"):  # the inventory's model: the worn one, so a skin is drawn there too
                value = rf"CSTest\Skins\male\{name}_1.nif".encode() + b"\0"
            elif kind in (b"MO2T", b"MO4T", b"VMAD"):
                continue
            fields.append((kind, value))
        armours += record(b"ARMO", OWN | form, armour_versions, fields)
    kept = [found for found in records(master, b"TREE") if dict(found[2]).get(b"MODL", b"").decode().lower().rstrip("\0") in trees]
    forest = b"".join(record(b"TREE", form, versions, [f for f in fields if f[0] != b"FULL"]) for form, versions, fields in kept)
    count = 2 * len(VARIANTS) + len(kept) + 3
    header = field(b"HEDR", struct.pack("<fII", 1.7, count, 0xA00)) + field(b"MAST", b"Skyrim.esm\0") + field(b"DATA", bytes(8))
    return b"TES4" + struct.pack("<IIIIHH", len(header), 0, 0, 0, 44, 0) + header + group(b"ARMO", armours) + group(b"ARMA", addons) + group(b"TREE", forest)


def main():
    game = Path(sys.argv[1])
    paths = {pattern.format(weight): (sex, weight) for sex, pattern in SOURCES.items() for weight in (0, 1)}
    meshes = {}
    for archive in ("Skyrim - Meshes0.bsa", "Skyrim - Meshes1.bsa"):
        meshes |= archive_files(game / archive, lambda name: name in paths or name.startswith(TREES) and name.endswith(".nif"))
    if missing := paths.keys() - meshes.keys():
        sys.exit(f"not in the game's archives: {', '.join(sorted(missing))}")
    for path, (sex, weight) in paths.items():
        folder = ROOT / "meshes" / "CSTest" / "Skins" / sex
        folder.mkdir(parents=True, exist_ok=True)
        for name, (count, dismember, lods, bones) in VARIANTS.items():
            (folder / f"{name}_{weight}.nif").write_bytes(variant(meshes[path], count, dismember, lods, bones))
    trees = {path: data for path, data in meshes.items() if path.startswith(TREES) and has_lod(data)}
    folder = ROOT / TREES.replace("\\", "/")
    folder.mkdir(parents=True, exist_ok=True)
    for path, data in trees.items():
        (folder / path[len(TREES):]).write_bytes(data)
    (ROOT / PLUGIN).write_bytes(plugin((game / "Skyrim.esm").read_bytes(), {path.removeprefix("meshes\\") for path in trees}))
    for i, name in enumerate(VARIANTS):
        print(f"{PLUGIN}|{FIRST_FORM + i:x}: {name}")


if __name__ == "__main__":
    main()
