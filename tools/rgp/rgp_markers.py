"""Decode the driver's RGP SQTT markers from an OpenRGP register dump (`openrgp regs` / `openrgp trace`).

The driver writes its markers (command-buffer start/end, draw and dispatch events, barriers, pipeline binds, debug-label
push/pop) as user-data register writes, 0xC342/0xC343, into the SQTT stream. Layouts follow Mesa's ac_sqtt.h
(rgp_sqtt_marker_*). Times are the stream's own clock (shader-clock cycles); they are when the command processor
reached the marker, which can be well before (or, behind a stall, well after) the GPU executed the work around it.

usage: rgp_markers.py <se.regs> [--csv]     prints the timeline with each marker's debug-label path
"""
import csv
import sys

# rgp_sqtt_marker_event_type. 44 and 45 are not in Mesa's table; in AMD's Windows driver captures they are the counted
# indirect draws (DCLF's buckets are 45 = indexed, grass is 44 = non-indexed), so they are named from that.
EVENT_API = {
    0: "Draw", 1: "DrawIndexed", 2: "DrawIndirect", 3: "DrawIndexedIndirect", 4: "DrawIndirectCountAMD",
    5: "DrawIndexedIndirectCountAMD", 6: "Dispatch", 7: "DispatchIndirect", 8: "CopyBuffer", 9: "CopyImage", 10: "BlitImage",
    11: "CopyBufferToImage", 12: "CopyImageToBuffer", 13: "UpdateBuffer", 14: "FillBuffer", 15: "ClearColorImage",
    16: "ClearDepthStencilImage", 17: "ClearAttachments", 18: "ResolveImage", 19: "WaitEvents", 20: "PipelineBarrier",
    21: "ResetQueryPool", 22: "CopyQueryPoolResults", 23: "RenderPassColorClear", 24: "RenderPassDepthStencilClear",
    25: "RenderPassResolve", 26: "InternalUnknown", 27: "DrawIndirectCount", 28: "DrawIndexedIndirectCount",
    44: "DrawIndirectCount(44)", 45: "DrawIndexedIndirectCount(45)",
}
USERDATA_REGS = ("c342", "c343")


def bits(v, lo, n):
    return (v >> lo) & ((1 << n) - 1)


def load_regs(path):
    """(time, dword) of every user-data register write, in stream order."""
    out = []
    with open(path) as f:
        for line in f:
            p = line.split()
            if len(p) >= 6 and p[1] in USERDATA_REGS:
                out.append((int(p[0]), int(p[5], 16)))
    return out


def decode(dw):
    """Markers as dicts: time, kind, detail, label (the '/'-joined debug-label stack when the marker was written)."""
    i, res, stack = 0, [], []

    def emit(t, kind, detail=""):
        res.append({"time": t, "kind": kind, "detail": detail, "label": "/".join(stack)})

    def word(k):
        return dw[k][1] if k < len(dw) else 0

    while i < len(dw):
        t, d0 = dw[i]
        ident, ext = d0 & 0xF, bits(d0, 4, 3)
        if ident == 0:  # event
            api, dims = bits(d0, 7, 24), bits(d0, 31, 1)
            emit(t, "EVENT", f"{EVENT_API.get(api, api)} cb={bits(word(i + 1), 0, 20)}")
            i += 3 + (3 if dims else 0) + ext
        elif ident == 1:
            emit(t, "CB_START", f"cb={bits(d0, 7, 20)} queue={bits(d0, 27, 5)}")
            i += 4 + ext
        elif ident == 2:
            emit(t, "CB_END", f"cb={bits(d0, 7, 20)}")
            i += 3 + ext
        elif ident == 3:
            reason = word(i + 1)
            emit(t, "BARRIER_START", f"cb={bits(d0, 7, 20)} reason={reason & 0x7FFFFFFF:#x} internal={reason >> 31}")
            i += 2 + ext
        elif ident == 4:
            d1 = word(i + 1)
            f0 = [n for n, b in (("waitEopTs", 27), ("vsPartial", 28), ("psPartial", 29), ("csPartial", 30), ("pfpSyncMe", 31)) if bits(d0, b, 1)]
            f1 = [n for n, b in (("syncCpDma", 0), ("invTcp", 1), ("invSqI", 2), ("invSqK", 3), ("flushTcc", 4), ("invTcc", 5), ("flushCb", 6),
                                 ("invCb", 7), ("flushDb", 8), ("invDb", 9), ("invGl1", 26), ("waitTs", 27), ("eopTsBop", 28), ("eosPsDone", 29),
                                 ("eosCsDone", 30)) if bits(d1, b, 1)]
            emit(t, "BARRIER_END", f"layoutTransitions={bits(d1, 10, 16)} " + " ".join(f0 + f1))
            i += 2 + ext
        elif ident == 5:  # user event: debug labels
            dtype = bits(d0, 12, 8)
            if dtype in (0, 2):  # trigger, push: a byte length, then the string
                length = word(i + 1)
                nd = (length + 3) // 4
                raw = b"".join(word(i + 2 + k).to_bytes(4, "little") for k in range(nd))
                s = raw[:length].split(b"\0")[0].decode("latin1", "replace")
                if dtype == 2:
                    stack.append(s)
                    emit(t, "PUSH", s)
                else:
                    emit(t, "TRIGGER", s)
                i += 2 + nd
            else:
                if dtype == 1:
                    emit(t, "POP", stack[-1] if stack else "")
                    if stack:
                        stack.pop()
                else:
                    emit(t, {3: "OBJNAME"}.get(dtype, f"USER{dtype}"))
                i += 1
        elif ident == 6:
            emit(t, "API", f"type={bits(d0, 7, 20)} end={bits(d0, 27, 1)}")
            i += 1 + ext
        elif ident == 7:
            emit(t, "SYNC")
            i += 1 + ext
        elif ident == 8:
            emit(t, "PRESENT")
            i += 1 + ext
        elif ident == 9:
            fl = [n for n, b in (("dsExpand", 7), ("htileHiZ", 8), ("dsResummarize", 9), ("dccDecompress", 10), ("fmaskDecompress", 11),
                                 ("fastClearEliminate", 12), ("fmaskColorExpand", 13), ("initMaskRam", 14)) if bits(d0, b, 1)]
            emit(t, "LAYOUT_TRANSITION", " ".join(fl))
            i += 2 + ext
        elif ident == 0xC:
            emit(t, "BIND_PIPELINE", f"point={bits(d0, 7, 1)}")
            i += 3 + ext
        else:
            emit(t, f"ID{ident}", f"{d0:#x}")
            i += 1
    return res


def write_csv(markers, f):
    w = csv.DictWriter(f, fieldnames=["time", "kind", "detail", "label"])
    w.writeheader()
    w.writerows(markers)


def read_csv(path):
    with open(path, newline="") as f:
        return [dict(r, time=int(r["time"])) for r in csv.DictReader(f)]


if __name__ == "__main__":
    ms = decode(load_regs(sys.argv[1]))
    if "--csv" in sys.argv:
        write_csv(ms, sys.stdout)
    else:
        for m in ms:
            print(m["time"], m["kind"], m["detail"], f"[{m['label']}]" if m["label"] else "")
