"""Replays the skinning a DCLF capture recorded: python tools/dclf-capture-poses.py <capture.zip | capture folder | poses.bin> [options]

A capture's poses/poses.bin (PoseCapture.h; the format is in docs/development/diagnostic-capture.md) holds, for every character near
the player during the window:
- once per skin: its mesh (bind transforms, vertices as CS draws them, triangles) and the skeleton bones it names;
- every pose taken: each actor record CS published (the stage that published it: actor-job, player-3d, republish, foreign) and
  the snapshot's capture after all of the update's writers, with every bone's world transform;
- every render: each recorded skin's palette block, the blend samples it drew between and the blend factor, and the uploaded rows
  whenever they are neither that blend nor a record's palette;
- with CS_CAPTURE_BONE_WATCH, every write to the watched bones with the writer's code address and callers.

It rebuilds each skin at each pose and each render and reports:
- stretch: a triangle edge longer than in the skin's previous pose (or render) by both --ratio and --units, or far past its bind length;
- seams: two skins of one actor that place a bone they share apart (from uploaded rows);
- uploads that are not their blend's samples, renders that drew one skin from an older pose than its siblings;
and for each finding the actor, skin, bones, update or render, the stage that changed those bones and what wrote them.

--obj PATH writes the posed skins of one actor (--actor) at one update (--update, its last pose, or --stage) or one render
(--render) as a Wavefront OBJ. --list prints what the file holds. Needs numpy.
"""

import argparse
import collections
import io
import os
import struct
import sys
import zipfile

import numpy as np

STAGES = ("actor-job", "player-3d", "republish", "foreign", "capture")
FLAGS = {
    "blending": 1, "first-person": 2, "turned": 4, "matches-lerp": 8, "matches-newest": 16, "rows-stored": 32, "fault": 64, "pivots": 128,
}
FAULTS = {1: "bone", 2: "palette"}


class Reader:
    def __init__(self, data):
        self.d = data
        self.p = 0

    def take(self, fmt):
        v = struct.unpack_from("<" + fmt, self.d, self.p)
        self.p += struct.calcsize("<" + fmt)
        return v if len(v) > 1 else v[0]

    def raw(self, n):
        v = self.d[self.p:self.p + n]
        self.p += n
        return v

    def string(self):
        n = self.take("H")
        return self.raw(n).decode("utf-8", "replace")

    def array(self, dtype, count):
        dt = np.dtype(dtype)
        v = np.frombuffer(self.d, dtype=dt, count=count, offset=self.p)
        self.p += dt.itemsize * count
        return v


class Capture:
    """Everything poses.bin holds, decoded."""

    def __init__(self, data):
        if data[:8] != b"CSPOSES\0":
            raise SystemExit("not a poses.bin")
        self.version = struct.unpack_from("<I", data, 8)[0]
        self.actors = {}
        self.bones = collections.defaultdict(dict)   # actor -> bone id -> dict
        self.meshes = {}
        self.skins = {}
        self.samples = []
        self.updates = {}
        self.blocks = []
        self.renders = []
        self.watch_slots = []
        self.hits = []
        self.frames = {}
        self.faults = []
        self.summary = ""
        last = {}  # actor -> (bones, 13) uint32 words, for the samples' XOR
        p = 16
        while p + 5 <= len(data):
            tag, length = struct.unpack_from("<BI", data, p)
            p += 5
            r = Reader(data[p:p + length])
            p += length
            if tag == 1:
                aid, form, player = r.take("IIB")
                self.actors[aid] = {"id": aid, "form": form, "player": bool(player), "name": r.string()}
            elif tag == 2:
                aid, bid, addr = r.take("IIQ")
                self.bones[aid][bid] = {"addr": addr, "name": "", "parent": -1, "kind": 0}
            elif tag == 3:
                aid, bid, parent, kind = r.take("IIiB")
                b = self.bones[aid].setdefault(bid, {"addr": 0})
                b.update(parent=parent, kind=kind, name=r.string())
            elif tag == 4:
                mid, nb = r.take("II")
                s2b = r.array("<f4", nb * 13).reshape(nb, 13).copy()
                desc, vcount, stride = r.take("QII")
                vbytes = r.raw(vcount * stride)
                dyn = r.take("I")
                dynamic = r.array("<f4", dyn * 4).reshape(dyn, 4)[:, :3].copy() if dyn else None
                parts = []
                for _ in range(r.take("I")):
                    tris = r.take("I")
                    idx = r.array("<u2", tris * 3).reshape(tris, 3).copy()
                    pb = r.take("H")
                    pbones = r.array("<u2", pb).copy()
                    parts.append((idx, pbones))
                self.meshes[mid] = {"id": mid, "skinToBone": s2b, "desc": desc, "count": vcount, "stride": stride, "bytes": vbytes,
                                    "dynamic": dynamic, "parts": parts}
            elif tag == 5:
                sid, aid, mid, upd, geo = r.take("IIIIQ")
                name = r.string()
                nb = r.take("I")
                self.skins[sid] = {"id": sid, "actor": aid, "mesh": mid, "update": upd, "geometry": geo, "name": name,
                                   "bones": r.array("<u4", nb).copy()}
            elif tag == 6:
                upd, stage, clock, seq, aid, ns = r.take("IBBQIQ")
                pos = r.take("fff")
                skins = []
                for _ in range(r.take("H")):
                    sid, flags, h = r.take("IBQ")
                    skins.append((sid, flags, h))
                n = r.take("I")
                ids = r.array("<u4", n).copy()
                planes = r.array("u1", n * 13 * 4).reshape(4, n * 13)
                words = (planes[0].astype(np.uint32) | (planes[1].astype(np.uint32) << 8) | (planes[2].astype(np.uint32) << 16)
                         | (planes[3].astype(np.uint32) << 24)).reshape(n, 13)
                table = last.get(aid)
                need = int(ids.max()) + 1 if n else 0
                if table is None or len(table) < need:
                    grown = np.zeros((max(need, 1), 13), np.uint32)
                    if table is not None:
                        grown[:len(table)] = table
                    table = last[aid] = grown
                words ^= table[ids]
                table[ids] = words
                self.samples.append({"index": len(self.samples), "update": upd, "stage": stage, "clock": clock, "seq": seq, "actor": aid,
                                     "ns": ns, "pos": pos, "skins": skins, "ids": ids, "worlds": words.view(np.float32)})
            elif tag == 7:
                upd, off, rows, sid = r.take("IIII")
                self.blocks.append({"update": upd, "offset": off, "rows": rows, "skin": None if sid == 0xFFFFFFFF else sid})
            elif tag == 8:
                seq, upd, ns, count = r.take("QIQI")
                blocks = []
                for _ in range(count):
                    off, sid, flags, cnt, alpha = r.take("IIBBf")
                    t0, t1, h0, h1, hup, rows = r.take("ddQQQI")
                    b = {"offset": off, "skin": sid, "flags": flags, "count": cnt, "alpha": alpha, "time": (t0, t1), "sample": (h0, h1),
                         "uploaded": hup, "rows": rows, "data": None}
                    if flags & FLAGS["rows-stored"]:
                        b["data"] = r.array("<f4", rows * 4).reshape(rows // 3, 3, 4).copy()
                    blocks.append(b)
                self.renders.append({"seq": seq, "update": upd, "ns": ns, "blocks": blocks})
            elif tag == 9:
                upd, snap, ns = r.take("IQQ")
                self.updates[upd] = {"snapshot": snap, "ns": ns}
            elif tag == 10:
                upd, slot, aid, bid, local = r.take("IIIIB")
                self.watch_slots.append({"update": upd, "slot": slot, "actor": aid, "bone": bid, "local": bool(local)})
            elif tag == 11:
                upd, slot, thread, value = r.take("IIIf")
                frames = r.take("6Q")
                self.hits.append({"update": upd, "slot": slot, "thread": thread, "value": value, "frames": [f for f in frames if f]})
            elif tag == 12:
                rip = r.take("Q")
                self.frames[rip] = r.string()
            elif tag == 13:
                upd, kind, aid, target, amount = r.take("IBIIf")
                self.faults.append({"update": upd, "kind": FAULTS.get(kind, kind), "actor": aid, "target": target, "amount": amount})
            elif tag == 14:
                self.summary = r.string()
        # Palette hash -> the samples whose record gave it, per skin.
        self.by_hash = collections.defaultdict(list)
        for s in self.samples:
            for sid, flags, h in s["skins"]:
                if h:
                    self.by_hash[(sid, h)].append(s)
        self._decoded = {}

    def actor_name(self, aid):
        a = self.actors.get(aid, {})
        return f"{a.get('name') or '?'} ({a.get('form', 0):08X})"

    def bone_name(self, aid, bid):
        b = self.bones[aid].get(int(bid))
        return (b.get("name") or f"bone {bid}") if b else f"bone {bid}"

    def mesh_geometry(self, mid):
        """(positions (V,3), weights (V,4), indices (V,4), edges (E,2)) of a mesh, decoded once."""
        if mid in self._decoded:
            return self._decoded[mid]
        m = self.meshes[mid]
        desc, stride, count = m["desc"], m["stride"], m["count"]
        flags = desc >> 44
        if not count or not (flags & (1 << 6)):
            self._decoded[mid] = None
            return None
        raw = np.frombuffer(m["bytes"], np.uint8).reshape(count, stride)
        def offset(attribute):
            return (desc >> (4 * attribute + 2)) & 0x3C
        po = offset(0)
        if m["dynamic"] is not None:
            pos = m["dynamic"]
        elif not flags & 1:
            self._decoded[mid] = None
            return None
        elif flags & 0x400 or min([offset(a) for a in range(1, 9) if flags & (1 << a)] or [16]) >= 16:
            # Full precision: float3 and a float. Skinned meshes carry it without the flag; their next attribute starts at 16.
            pos = raw[:, po:po + 12].copy().view("<f4").reshape(count, 3)
        else:
            pos = raw[:, po:po + 6].copy().view("<f2").reshape(count, 3).astype(np.float32)
        so = offset(6)
        weights = raw[:, so:so + 8].copy().view("<f2").reshape(count, 4).astype(np.float32)
        indices = raw[:, so + 8:so + 12].astype(np.int64)
        tris = np.concatenate([p[0] for p in m["parts"]]) if m["parts"] else np.zeros((0, 3), np.uint16)
        edges = np.concatenate([tris[:, [0, 1]], tris[:, [1, 2]], tris[:, [2, 0]]]).astype(np.int64)
        edges.sort(axis=1)
        edges = np.unique(edges, axis=0)
        edges = edges[(edges < count).all(axis=1)]
        bind = np.linalg.norm(pos[edges[:, 0]] - pos[edges[:, 1]], axis=1)
        keep = bind > 1e-4
        result = (pos, weights, indices, edges[keep], bind[keep], tris)
        self._decoded[mid] = result
        return result


def transforms(worlds):
    """(n,13) NiTransform floats -> rotation (n,3,3), translation (n,3), scale (n,)."""
    return worlds[:, :9].reshape(-1, 3, 3).astype(np.float64), worlds[:, 9:12].astype(np.float64), worlds[:, 12].astype(np.float64)


def palette_from_worlds(worlds, skin_to_bone):
    """A skin's palette (bones,3,4) as WriterPublish::BoneRows builds it: world * skinToBone, rotation times scale, translation in w."""
    ra, ta, sa = transforms(worlds)
    rb, tb, sb = transforms(skin_to_bone)
    rot = np.einsum("nij,njk->nik", ra, rb) * (sa * sb)[:, None, None]
    trans = np.einsum("nij,nj->ni", ra, tb) * sa[:, None] + ta
    return np.concatenate([rot, trans[:, :, None]], axis=2)


def bone_worlds_from_palette(palette, skin_to_bone):
    """The bone world transforms a palette implies: palette * inverse(skinToBone), as (rotation*scale (n,3,3), translation (n,3))."""
    rb, tb, sb = transforms(skin_to_bone)
    inv_r = np.transpose(rb, (0, 2, 1)) / sb[:, None, None]
    inv_t = -np.einsum("nij,nj->ni", inv_r, tb)
    rot = np.einsum("nij,njk->nik", palette[:, :, :3], inv_r)
    trans = np.einsum("nij,nj->ni", palette[:, :, :3], inv_t) + palette[:, :, 3]
    return rot, trans


SLERP_TURN = 1.2  # FrameValues' kSlerpTurn


def quaternion_of(m):
    """FrameValues' QuaternionOf: (x, y, z, w) of a row-major rotation."""
    trace = m[0, 0] + m[1, 1] + m[2, 2]
    if trace > 0:
        s = np.sqrt(trace + 1) * 2
        return np.array([(m[2, 1] - m[1, 2]) / s, (m[0, 2] - m[2, 0]) / s, (m[1, 0] - m[0, 1]) / s, 0.25 * s])
    if m[0, 0] > m[1, 1] and m[0, 0] > m[2, 2]:
        s = np.sqrt(1 + m[0, 0] - m[1, 1] - m[2, 2]) * 2
        return np.array([0.25 * s, (m[0, 1] + m[1, 0]) / s, (m[0, 2] + m[2, 0]) / s, (m[2, 1] - m[1, 2]) / s])
    if m[1, 1] > m[2, 2]:
        s = np.sqrt(1 + m[1, 1] - m[0, 0] - m[2, 2]) * 2
        return np.array([(m[0, 1] + m[1, 0]) / s, 0.25 * s, (m[1, 2] + m[2, 1]) / s, (m[0, 2] - m[2, 0]) / s])
    s = np.sqrt(1 + m[2, 2] - m[0, 0] - m[1, 1]) * 2
    return np.array([(m[0, 2] + m[2, 0]) / s, (m[1, 2] + m[2, 1]) / s, 0.25 * s, (m[1, 0] - m[0, 1]) / s])


def rotation_of(q):
    x, y, z, w = q
    return np.array([[1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)],
                     [2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)],
                     [2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)]])


def bone_pivots(skin_to_bone):
    """Each bone's origin in skin space, WriterPublish::PivotsOf: skin-to-bone's inverse applied to zero."""
    rb, tb, sb = transforms(skin_to_bone)
    return -np.einsum("nji,nj->ni", rb, tb) / np.where(sb != 0, sb, np.inf)[:, None]


def lerp_palette(a, b, alpha, pivots=None):
    """FrameValues' LerpMatrix per bone: element-wise with each rotation row's length lerped, or past SLERP_TURN a slerp of the
    rotation. With pivots (bones, 3) the turn is about each bone's pivot: its images lerp, and the translation follows from them.
    Returns the blend and how many bones slerped."""
    la = np.linalg.norm(a[:, :, :3], axis=2)
    lb = np.linalg.norm(b[:, :, :3], axis=2)
    out = a + (b - a) * alpha
    lo = np.linalg.norm(out[:, :, :3], axis=2)
    want = la + (lb - la) * alpha
    scale = np.where(lo > 1e-6, want / np.maximum(lo, 1e-12), 1.0)
    out[:, :, :3] *= scale[:, :, None]
    unit = (la > 1e-6).all(axis=1) & (lb > 1e-6).all(axis=1)
    ua = a[:, :, :3] / np.maximum(la, 1e-12)[:, :, None]
    ub = b[:, :, :3] / np.maximum(lb, 1e-12)[:, :, None]
    turn = np.abs(ub - ua).max(axis=(1, 2))
    slerp = unit & (turn > SLERP_TURN) & (np.linalg.det(ua) > 0) & (np.linalg.det(ub) > 0)
    for i in np.nonzero(slerp)[0]:
        qa, qb = quaternion_of(ua[i]), quaternion_of(ub[i])
        cosine = float(qa @ qb)
        if cosine < 0:
            cosine, qb = -cosine, -qb
        wa, wb = 1 - alpha, alpha
        if cosine < 0.9995:
            angle = np.arccos(min(cosine, 1.0))
            wa, wb = np.sin((1 - alpha) * angle) / np.sin(angle), np.sin(alpha * angle) / np.sin(angle)
        q = wa * qa + wb * qb
        q /= np.linalg.norm(q)
        out[i, :, :3] = rotation_of(q) * want[i][:, None]
    if pivots is None:
        out[:, :, 3] = a[:, :, 3] + (b[:, :, 3] - a[:, :, 3]) * alpha
    else:
        pa = np.einsum("nij,nj->ni", a[:, :, :3], pivots) + a[:, :, 3]
        pb = np.einsum("nij,nj->ni", b[:, :, :3], pivots) + b[:, :, 3]
        out[:, :, 3] = pa + (pb - pa) * alpha - np.einsum("nij,nj->ni", out[:, :, :3], pivots)
    return out, int(slerp.sum())


def skin_vertices(geometry, palette):
    """The skinned positions, as Skinned.hlsli blends them: each bone's rows less a pivot near the skin, since the half-precision
    weights do not sum to exactly one and world translations are tens of thousands of units. The pivot is added back."""
    pos, weights, indices, *_ = geometry
    indices = np.minimum(indices, len(palette) - 1)
    pivot = palette[:, :, 3].mean(axis=0)
    relative = palette.copy()
    relative[:, :, 3] -= pivot
    m = relative[indices]  # (V,4,3,4)
    hom = np.concatenate([pos.astype(np.float64), np.ones((len(pos), 1))], axis=1)
    posed = np.einsum("vkij,vj->vki", m, hom)
    return np.einsum("vk,vki->vi", weights.astype(np.float64), posed) + pivot


class Replay:
    def __init__(self, cap, args):
        self.cap = cap
        self.args = args
        self.findings = []
        self.blended = 0
        self.worst_growth = (0.0, 1.0, None)  # units, ratio, render
        self.worst_seam = (0.0, None)
        self._usual = {}
        # A sample's bone id -> row.
        for s in cap.samples:
            s["row"] = {int(b): i for i, b in enumerate(s["ids"])}

    def skin_palette(self, sample, sid):
        skin = self.cap.skins[sid]
        rows = [sample["row"].get(int(b)) for b in skin["bones"]]
        if any(r is None for r in rows):
            return None
        mesh = self.cap.meshes[skin["mesh"]]
        return palette_from_worlds(sample["worlds"][rows], mesh["skinToBone"])

    def edge_ratios(self, sid, palette):
        skin = self.cap.skins[sid]
        geo = self.cap.mesh_geometry(skin["mesh"])
        if geo is None:
            return None, None
        verts = skin_vertices(geo, palette)
        edges, bind = geo[3], geo[4]
        length = np.linalg.norm(verts[edges[:, 0]] - verts[edges[:, 1]], axis=1)
        return length, verts

    def lengths(self, sid, palette):
        """A pose's edge lengths for a skin, or None without a mesh."""
        geo = self.cap.mesh_geometry(self.cap.skins[sid]["mesh"])
        if geo is None or not len(geo[3]) or palette is None:
            return None
        return self.edge_ratios(sid, palette)[0]

    def usual(self, sid):
        """A skin's usual edge lengths: the median over up to 32 of its record poses spread over the window."""
        if sid not in self._usual:
            poses = [s for s in self.cap.samples if any(x[0] == sid and not x[1] & 1 for x in s["skins"])]
            got = [self.lengths(sid, self.skin_palette(s, sid)) for s in poses[:: max(1, len(poses) // 32)][:32]]
            got = [g for g in got if g is not None]
            self._usual[sid] = np.median(np.array(got), axis=0) if got else None
        return self._usual[sid]

    def stretched(self, sid, length, reference):
        """Whether edge lengths stretch a skin against reference lengths (the previous pose, or the two poses a blend drew between):
        an edge longer by both --ratio and --units. Or, against the skin's usual lengths, by --persist times and 4 --units, which a
        stretch that lasts the whole window shows. Joints bend edges a little from pose to pose; a bone put where its neighbours are
        not stretches its edges at once. Returns the finding or None."""
        if length is None:
            return None
        geo = self.cap.mesh_geometry(self.cap.skins[sid]["mesh"])
        usual = self.usual(sid)
        lasting = np.zeros(len(length), bool)
        if usual is not None and len(usual) == len(length):
            lasting = (length > usual * self.args.persist) & (length - usual > 4 * self.args.units)
        sudden = np.zeros(len(length), bool)
        over = np.ones(len(length))
        if reference is not None and len(reference) == len(length):
            over = length / np.maximum(reference, 1e-6)
            sudden = (over > self.args.ratio) & (length - reference > self.args.units)
        bad = sudden | lasting
        if not bad.any():
            return None
        base = reference if sudden.any() else usual
        worst = int(np.argmax(np.where(bad, length - base, -np.inf)))
        edges = geo[3][bad]
        # The bones that weigh most on the stretched edges' vertices.
        verts = np.unique(edges.ravel())
        weights, indices = geo[1][verts], geo[2][verts]
        skin = self.cap.skins[sid]
        tally = collections.Counter()
        for k in range(4):
            for v, w in zip(indices[:, k], weights[:, k]):
                if w > 0.05 and v < len(skin["bones"]):
                    tally[int(skin["bones"][v])] += float(w)
        return {"ratio": float(length[worst] / max(base[worst], 1e-6)), "excess": float(length[worst] - base[worst]), "edges": int(bad.sum()),
                "lasting": not sudden.any(), "bones": [b for b, _ in tally.most_common(4)]}

    def pivots_of(self, sid, flags):
        """The pivots the blend turned a block's bones about: when the capture says it did, or --pivots asks what it would have drawn."""
        if not (flags & FLAGS["pivots"] or self.args.pivots):
            return None
        return bone_pivots(self.cap.meshes[self.cap.skins[sid]["mesh"]]["skinToBone"])

    def note(self, kind, text, aid=None, bones=(), update=None):
        self.findings.append({"kind": kind, "text": text, "actor": aid, "bones": list(bones), "update": update})

    def writers(self, aid, bones, update):
        """Who changed a_bones in a_update: each pose's stage and how far each bone moved against its parent, and the watch's hits."""
        lines = []
        samples = [s for s in self.cap.samples if s["actor"] == aid and update - 1 <= s["update"] <= update]
        previous = None
        for s in samples:
            moves = []
            for b in bones:
                local = self.local_of(s, aid, b)
                if local is None:
                    continue
                if previous is not None:
                    before = self.local_of(previous, aid, b)
                    if before is not None:
                        moved = float(np.linalg.norm(local - before))
                        if moved > 0.01:
                            moves.append(f"{self.cap.bone_name(aid, b)} {moved:.2f}")
            if previous is not None:
                lines.append(f"    update {s['update']} {STAGES[s['stage']]:<9} seq {s['seq']}: "
                             + (", ".join(moves) if moves else "no change against the parent"))
            previous = s
        watched = {(w["slot"]): w for w in self.cap.watch_slots if w["actor"] == aid and w["bone"] in bones}
        for hit in self.cap.hits:
            if hit["update"] in (update - 1, update) and hit["slot"] in watched:
                w = watched[hit["slot"]]
                where = " < ".join(self.cap.frames.get(f, hex(f)) for f in hit["frames"][:4])
                lines.append(f"    write update {hit['update']} {self.cap.bone_name(aid, w['bone'])} "
                             f"{'local' if w['local'] else 'world'}.x={hit['value']:.2f} thread {hit['thread']}: {where}")
        return lines

    def local_of(self, sample, aid, bid):
        """A bone's translation in the space of its nearest ancestor that the sample holds (helper bones between are not skinned)."""
        bones = self.cap.bones[aid]
        row = sample["row"].get(int(bid))
        if row is None or int(bid) not in bones:
            return None
        parent, prow = bones[int(bid)].get("parent", -1), None
        for _ in range(64):
            if parent < 0 or parent not in bones:
                break
            prow = sample["row"].get(int(parent))
            if prow is not None:
                break
            parent = bones[parent].get("parent", -1)
        if prow is None:
            return None
        r, t, s = transforms(sample["worlds"][[prow]])
        child = sample["worlds"][row, 9:12].astype(np.float64)
        return (r[0].T @ (child - t[0])) / s[0]

    def check_samples(self):
        seen = {}
        lengths = {}
        reported = set()
        for s in self.cap.samples:
            if self.args.actor is not None and s["actor"] != self.args.actor:
                continue
            for sid, flags, h in s["skins"]:
                if flags & 1:
                    continue
                pal = self.skin_palette(s, sid)
                if pal is None:
                    continue
                key = pal.tobytes()
                if seen.get(sid) == key:
                    continue
                seen[sid] = key
                length = self.lengths(sid, pal)
                found = self.stretched(sid, length, lengths.get(sid))
                lengths[sid] = length
                if not found:
                    continue
                skin = self.cap.skins[sid]
                aid = skin["actor"]
                names = ", ".join(self.cap.bone_name(aid, b) for b in found["bones"])
                tag = (sid, s["update"])
                if tag in reported:
                    continue
                reported.add(tag)
                self.note("stretch", f"update {s['update']} {STAGES[s['stage']]} seq {s['seq']}: {self.cap.actor_name(aid)} skin "
                          f"'{skin['name']}' stretched: {found['edges']} edges, worst {found['ratio']:.2f}x "
                          f"{'its usual length' if found['lasting'] else 'its previous pose'} (+{found['excess']:.1f} units); bones {names}", aid, found["bones"], s["update"])

    def updates_of(self, sid, h, before_ns):
        """The first and last update whose records gave palette hash h for a skin, before a time: an unchanged palette repeats."""
        found = [s["update"] for s in self.cap.by_hash.get((sid, h), ()) if s["ns"] <= before_ns]
        return (min(found), max(found)) if found else None

    def record_of(self, sid, h, before_ns):
        """The newest sample whose record gave palette hash h for a skin, before a time."""
        best = None
        for s in self.cap.by_hash.get((sid, h), ()):
            if s["ns"] <= before_ns and (best is None or s["ns"] > best["ns"]):
                best = s
        return best

    def check_renders(self):
        history = collections.defaultdict(collections.deque)  # skin -> recent (render seq, palette)
        lengths = {}
        for r in self.cap.renders:
            per_actor = collections.defaultdict(list)
            for b in r["blocks"]:
                sid = b["skin"]
                if sid not in self.cap.skins:
                    continue
                skin = self.cap.skins[sid]
                aid = skin["actor"]
                if self.args.actor is not None and aid != self.args.actor:
                    continue
                mesh = self.cap.meshes[skin["mesh"]]
                flags = b["flags"]
                pal = None
                src = None
                ends = None  # the blend's two poses
                if b["data"] is not None:
                    pal = b["data"].astype(np.float64)
                else:
                    newest = b["sample"][1] if b["count"] >= 2 else b["sample"][0]
                    if not flags & FLAGS["blending"]:
                        src = self.record_of(sid, b["uploaded"], r["ns"])
                        pal = self.skin_palette(src, sid) if src else None
                    elif flags & FLAGS["matches-newest"] or b["count"] < 2:
                        src = self.record_of(sid, newest, r["ns"])
                        pal = self.skin_palette(src, sid) if src else None
                    else:
                        a = self.record_of(sid, b["sample"][0], r["ns"])
                        src = self.record_of(sid, b["sample"][1], r["ns"])
                        if a and src:
                            pa, pb = self.skin_palette(a, sid), self.skin_palette(src, sid)
                            if pa is not None and pb is not None:
                                pal, slerped = lerp_palette(pa, pb, b["alpha"], self.pivots_of(sid, flags))
                                ends = (a, src, pa, pb, slerped)
                per_actor[aid].append((b, pal, src, ends))
                if flags & FLAGS["rows-stored"] and not flags & (FLAGS["turned"] | FLAGS["first-person"]):
                    what = "the palette fault test's rows" if flags & FLAGS["fault"] else "rows that are neither its blend's samples nor a record"
                    match = ""
                    for seq, old in reversed(history[sid]):
                        # Float32 rows at world translations hold about 7 digits; the replay's lerp runs in float64.
                        if old is not None and old.shape == pal.shape and np.allclose(old, pal, rtol=1e-5, atol=1e-3):
                            match = f"; they are render {seq}'s rows, {r['seq'] - seq} renders before"
                            break
                    self.note("upload", f"render {r['seq']} (update {r['update']}): {self.cap.actor_name(aid)} skin '{skin['name']}' drew "
                              f"{what}{match}", aid, (), r["update"])
                if pal is not None and self.args.renders:
                    length = self.lengths(sid, pal)
                    if ends:
                        # A blend is judged against the two poses it drew between: an edge longer than in both is the blend's.
                        a, z, pa, pb, slerped = ends
                        la, lb = self.lengths(sid, pa), self.lengths(sid, pb)
                        if la is not None and lb is not None and length is not None and len(la) == len(length):
                            grown = length - np.maximum(la, lb)
                            k = int(np.argmax(grown))
                            self.blended += 1
                            if grown[k] > self.worst_growth[0]:
                                self.worst_growth = (float(grown[k]), float(length[k] / max(la[k], lb[k], 1e-6)), r["seq"])
                        found = self.stretched(sid, length, np.maximum(la, lb) if la is not None and lb is not None else None)
                        if found and not found["lasting"]:
                            names = ", ".join(self.cap.bone_name(aid, x) for x in found["bones"])
                            turned = self.turns(pa, pb, skin, aid)
                            self.note("blend", f"render {r['seq']} (update {r['update']}): {self.cap.actor_name(aid)} skin '{skin['name']}' "
                                      f"stretched by the presentation blend at alpha {b['alpha']:.2f} between update {a['update']}'s "
                                      f"{STAGES[a['stage']]} pose and update {z['update']}'s {STAGES[z['stage']]} pose, which do not stretch: "
                                      f"{found['edges']} edges, worst {found['ratio']:.2f}x the longer of the two (+{found['excess']:.1f} units); "
                                      f"bones {names}; {slerped} bones slerped; the largest turns {turned}", aid, (), r["update"])
                            found = None
                    else:
                        found = self.stretched(sid, length, lengths.get(sid))
                    lengths[sid] = length
                    if found:
                        names = ", ".join(self.cap.bone_name(aid, x) for x in found["bones"])
                        self.note("stretch", f"render {r['seq']} (update {r['update']}): {self.cap.actor_name(aid)} skin '{skin['name']}' "
                                  f"stretched: {found['edges']} edges, worst {found['ratio']:.2f}x "
                                  f"{'its usual length' if found['lasting'] else 'the previous render'} (+{found['excess']:.1f} units); "
                                  f"bones {names}", aid, found["bones"], r["update"])
                h = history[sid]
                h.append((r["seq"], pal))
                if len(h) > 64:
                    h.popleft()
            for aid, blocks in per_actor.items():
                self.check_seams(r, aid, blocks)
                self.check_pairs(r, aid, blocks)

    def turns(self, pa, pb, skin, aid):
        """The bones that turned most between two palettes, by the largest change of a unit rotation row's element (FrameValues'
        test for its slerp, which starts past SLERP_TURN)."""
        la = np.linalg.norm(pa[:, :, :3], axis=2)
        lb = np.linalg.norm(pb[:, :, :3], axis=2)
        turn = np.abs(pb[:, :, :3] / np.maximum(lb, 1e-12)[:, :, None] - pa[:, :, :3] / np.maximum(la, 1e-12)[:, :, None]).max(axis=(1, 2))
        top = np.argsort(-turn)[:3]
        return ", ".join(f"{self.cap.bone_name(aid, skin['bones'][i])} {turn[i]:.2f}" for i in top)

    def check_seams(self, render, aid, blocks):
        """Two skins of one actor that put a bone they share in different places."""
        def gaps(which):
            placed = collections.defaultdict(list)
            for b, pal, src, ends in blocks:
                pal = pal if which is None else (ends[2 + which] if ends else pal)
                if pal is None:
                    continue
                skin = self.cap.skins[b["skin"]]
                _, trans = bone_worlds_from_palette(pal, self.cap.meshes[skin["mesh"]]["skinToBone"])
                for i, bone in enumerate(skin["bones"]):
                    placed[int(bone)].append((b["skin"], trans[i]))
            out = {}
            for bone, at in placed.items():
                if len(at) >= 2:
                    pts = np.array([t for _, t in at])
                    out[bone] = (float(np.linalg.norm(pts.max(axis=0) - pts.min(axis=0))), [s for s, _ in at])
            return out

        drawn = gaps(None)
        if any(ends for _, _, _, ends in blocks):
            widest = max((gap for gap, _ in drawn.values()), default=0.0)
            if widest > self.worst_seam[0]:
                self.worst_seam = (widest, render["seq"])
        worst = max(((gap, bone, skins) for bone, (gap, skins) in drawn.items() if gap > self.args.seam), default=None)
        if worst:
            gap, bone, skins = worst
            names = ", ".join(f"'{self.cap.skins[s]['name']}'" for s in skins)
            cause = ""
            blended = [(b, ends) for b, pal, src, ends in blocks if ends and int(b["skin"]) in skins]
            if blended:
                # Both poses the blend drew between place the bone together: the blend of the skins' palette rows pulled it apart.
                before, after = gaps(0).get(bone, (0.0, []))[0], gaps(1).get(bone, (0.0, []))[0]
                if max(before, after) <= self.args.seam:
                    slerped = sum(1 for _, ends in blended if np.any(ends[4]))
                    cause = (f"; made by the presentation blend at alpha {blended[0][0]['alpha']:.2f}: its two poses place it "
                             f"{before:.2f} and {after:.2f} apart ({slerped} of {len(blended)} skins slerped)")
            self.note("seam", f"render {render['seq']} (update {render['update']}): {self.cap.actor_name(aid)} skins {names} place "
                      f"{self.cap.bone_name(aid, bone)} {gap:.2f} units apart{cause}", aid, [bone], render["update"])

    def check_pairs(self, render, aid, blocks):
        """A skin drawn from an older update's record than a sibling: the updates its newest sample's palette could be from all end
        before the first update the sibling's could be from. A palette that did not change between records could be from any of them."""
        spans = []
        for b, pal, src, ends in blocks:
            if b["flags"] & FLAGS["rows-stored"]:
                continue
            newest = b["sample"][1] if b["count"] >= 2 else (b["sample"][0] if b["count"] else b["uploaded"])
            span = self.updates_of(b["skin"], newest, render["ns"])
            if span:
                spans.append((b, span))
        if len(spans) < 2:
            return
        latest_first = max(span[0] for _, span in spans)
        for b, span in spans:
            if span[1] < latest_first:
                self.note("mixed", f"render {render['seq']}: {self.cap.actor_name(aid)} skin '{self.cap.skins[b['skin']]['name']}' drew "
                          f"a pose of update {span[1]} or before while a sibling drew one of update {latest_first} or after", aid, (),
                          render["update"])

    def report(self):
        if self.blended:
            growth, ratio, at = self.worst_growth
            print(f"blended skins: {self.blended}; the most an edge grew past both its poses: {growth:.2f} units ({ratio:.2f}x, render {at}); "
                  f"the widest gap between skins' copies of a bone in a blended render: {self.worst_seam[0]:.2f} units (render {self.worst_seam[1]})")
        if not self.findings:
            print("no stretch, seam, mismatched upload or mixed pose found")
            return
        by_kind = collections.Counter(f["kind"] for f in self.findings)
        print("findings: " + ", ".join(f"{k} {n}" for k, n in by_kind.items()))
        shown = 0
        for f in self.findings:
            if shown >= self.args.limit:
                print(f"... {len(self.findings) - shown} more (--limit)")
                break
            shown += 1
            print(f"{f['kind']}: {f['text']}")
            if f["bones"] and f["actor"] is not None and f["update"] is not None:
                for line in self.writers(f["actor"], f["bones"], f["update"]):
                    print(line)


def write_obj(cap, replay, args):
    aid = args.actor if args.actor is not None else next(a for a, v in cap.actors.items() if v["player"])
    out = []
    count = 0
    if args.render is not None:
        r = next(x for x in cap.renders if x["seq"] == args.render)
        parts = []
        for b in r["blocks"]:
            skin = cap.skins.get(b["skin"])
            if not skin or skin["actor"] != aid:
                continue
            pal = b["data"].astype(np.float64) if b["data"] is not None else None
            if pal is None:
                src = replay.record_of(b["skin"], b["sample"][1] if b["count"] >= 2 else (b["sample"][0] or b["uploaded"]), r["ns"])
                a = replay.record_of(b["skin"], b["sample"][0], r["ns"])
                if src is None and b["uploaded"]:
                    src = replay.record_of(b["skin"], b["uploaded"], r["ns"])
                pal = replay.skin_palette(src, b["skin"]) if src else None
                if pal is not None and a and b["count"] >= 2 and not b["flags"] & FLAGS["matches-newest"]:
                    pa = replay.skin_palette(a, b["skin"])
                    if pa is not None:
                        pal, _ = lerp_palette(pa, pal, b["alpha"], replay.pivots_of(b["skin"], b["flags"]))
            if pal is not None:
                parts.append((b["skin"], pal))
        title = f"render {args.render}"
    else:
        samples = [s for s in cap.samples if s["actor"] == aid and s["update"] == args.update and (args.stage is None or STAGES[s["stage"]] == args.stage)]
        if not samples:
            raise SystemExit(f"no pose of actor {aid} in update {args.update}")
        s = samples[-1]
        parts = [(sid, replay.skin_palette(s, sid)) for sid, flags, h in s["skins"] if not flags & 1]
        title = f"update {args.update} {STAGES[s['stage']]}"
    out.append(f"# {cap.actor_name(aid)} at {title}")
    for sid, pal in parts:
        if pal is None:
            continue
        skin = cap.skins[sid]
        geo = cap.mesh_geometry(skin["mesh"])
        if geo is None:
            continue
        verts = skin_vertices(geo, pal)
        out.append(f"o {skin['name'] or 'skin'}_{sid}")
        out.extend(f"v {x:.4f} {y:.4f} {z:.4f}" for x, y, z in verts)
        out.extend(f"f {a + 1 + count} {b + 1 + count} {c + 1 + count}" for a, b, c in geo[5] if max(a, b, c) < len(verts))
        count += len(verts)
    with open(args.obj, "w") as f:
        f.write("\n".join(out) + "\n")
    print(f"wrote {args.obj}: {count} vertices")


def load(path):
    if os.path.isdir(path):
        path = os.path.join(path, "poses", "poses.bin")
    if path.lower().endswith(".zip"):
        with zipfile.ZipFile(path) as z:
            name = next((n for n in z.namelist() if n.replace("\\", "/").endswith("poses/poses.bin")), None)
            if not name:
                raise SystemExit("the zip has no poses/poses.bin")
            return z.read(name)
    with open(path, "rb") as f:
        return f.read()


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("path")
    ap.add_argument("--list", action="store_true", help="print what the file holds")
    ap.add_argument("--actor", type=int, help="only this actor id (see --list)")
    ap.add_argument("--ratio", type=float, default=2.0, help="stretch: edge length over the previous pose's (default 2)")
    ap.add_argument("--units", type=float, default=3.0, help="stretch: and longer than the previous pose's by this many units (default 3)")
    ap.add_argument("--persist", type=float, default=3.0, help="stretch: or this many times its usual length, and 4 --units longer (default 3)")
    ap.add_argument("--seam", type=float, default=2.0, help="seam: units between two skins' copies of a bone (default 2)")
    ap.add_argument("--no-renders", dest="renders", action="store_false", help="skip rebuilding each render (faster)")
    ap.add_argument("--pivots", action="store_true", help="replay every blend about the bones, as builds with bone pivots draw, even for a capture whose build blended about the skin")
    ap.add_argument("--limit", type=int, default=40, help="findings to print")
    ap.add_argument("--obj", help="write an OBJ of one actor's skins")
    ap.add_argument("--update", type=int, help="--obj: the update")
    ap.add_argument("--stage", choices=STAGES, help="--obj: the update's pose from this stage (default its last)")
    ap.add_argument("--render", type=int, help="--obj: the render's sequence number instead of an update")
    args = ap.parse_args()
    cap = Capture(load(args.path))
    print(cap.summary)
    if args.list:
        for aid, a in cap.actors.items():
            skins = [s for s in cap.skins.values() if s["actor"] == aid]
            print(f"actor {aid}: {cap.actor_name(aid)}, {len(cap.bones[aid])} bones, skins: "
                  + ", ".join(f"{s['id']} '{s['name']}' ({len(s['bones'])} bones)" for s in skins))
        first = min(cap.updates) if cap.updates else 0
        print(f"updates {first}..{max(cap.updates) if cap.updates else 0}, samples {len(cap.samples)}, renders "
              f"{cap.renders[0]['seq'] if cap.renders else 0}..{cap.renders[-1]['seq'] if cap.renders else 0}, watch slots "
              + ", ".join(f"{w['slot']}: {cap.bone_name(w['actor'], w['bone'])} {'local' if w['local'] else 'world'}" for w in cap.watch_slots)
              + f", watch hits {len(cap.hits)}, faults {cap.faults}")
    replay = Replay(cap, args)
    if args.obj:
        write_obj(cap, replay, args)
        return
    for fault in cap.faults:
        print(f"fault test: {fault['kind']} in update {fault['update']} on {cap.actor_name(fault['actor'])} "
              + (cap.bone_name(fault["actor"], fault["target"]) if fault["kind"] == "bone" else f"skin {fault['target']}"))
    replay.check_samples()
    replay.check_renders()
    replay.report()


if __name__ == "__main__":
    main()
