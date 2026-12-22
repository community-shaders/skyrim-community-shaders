#!/usr/bin/env python3
"""Checks frame/contents against a RenderDoc capture of the same run.

    python tools/capture/renderdoc_contents.py <CS-Capture zip> <rdc file> [--work DIR]

Make both with the cs-test config frame-contents-renderdoc. RenderDoc replays the capture and reads every texture that frame/contents
copied in full, after the last draw or dispatch of the pass that wrote it and before the copy. The bytes must be the same, and the replay's own copy must be too. The reduced
pictures of the same textures are checked against those bytes too: range, NaN and infinite counts, for the formats this tool can read.

RenderDoc is its own judge of what a pass wrote: it replays the run up to the pass's last command, before the copies of that pass.

It needs RenderDoc's qrenderdoc.exe, which has the Python module. It runs on a desktop of its own, so no window shows. Set RENDERDOC
to its folder when it is not in Program Files. Exit code: 0 all the same, 1 a copy that is not what the pass
wrote, 2 the check could not be made, 3 the copies are exact in the replay but RenderDoc replays other texels than the game had.
"""

import argparse
import json
import os
import pathlib
import sys

HOST_BUFFER, SCRATCH_BUFFER = "org.capture.contents.host", "org.capture.contents.scratch"

# --- inside qrenderdoc -----------------------------------------------------------------------------------------------------------


def replay(request):
    """Reads the textures from RenderDoc. Runs inside qrenderdoc, whose embedded Python has the renderdoc module."""
    import renderdoc as rd

    folder = pathlib.Path(request["work"])
    capture = rd.OpenCaptureFile()
    status = capture.OpenFile(request["rdc"], "", None)
    if status != rd.ResultCode.Succeeded:
        raise RuntimeError(f"RenderDoc can't open the capture: {status}")
    status, controller = capture.OpenCapture(rd.ReplayOptions(), None)
    if status != rd.ResultCode.Succeeded:
        raise RuntimeError(f"RenderDoc can't replay the capture: {status}")
    names = {str(r.resourceId): r.name for r in controller.GetResources()}
    textures = {str(t.resourceId): t for t in controller.GetTextures()}
    structured = controller.GetStructuredFile()
    hosts = {i for i, name in names.items() if name.startswith(HOST_BUFFER)}

    def walk(actions):
        for action in actions:
            yield action
            yield from walk(action.children)

    def find(item, names):
        if item.name in names:
            return item.AsInt()
        found = (find(item.GetChild(i), names) for i in range(item.NumChildren()))
        return next((value for value in found if value is not None), None)

    work = rd.ActionFlags.Drawcall | rd.ActionFlags.Dispatch | rd.ActionFlags.MeshDispatch | rd.ActionFlags.Clear | rd.ActionFlags.Copy | rd.ActionFlags.Resolve
    actions = [action for action in walk(controller.GetRootActions()) if action.flags & work]
    copies = [bool(action.flags & rd.ActionFlags.Copy) and str(action.copyDestination) in hosts for action in actions]
    rows, before, index = [], 0, 0
    for i, action in enumerate(actions):
        source = str(action.copySource)
        if not copies[i]:
            # The dispatch before a copy from the scratch buffer makes a reduced picture: it is not the pass's.
            reduces = i + 1 < len(actions) and copies[i + 1] and names.get(str(actions[i + 1].copySource), "").startswith(SCRATCH_BUFFER)
            before = before if reduces else action.eventId
            continue
        if source not in textures:
            continue
        texture, wanted = textures[source], request["copies"][index] if index < len(request["copies"]) else None
        row = {"event": action.eventId, "after": before, "name": names.get(source, ""), "width": texture.width, "height": texture.height,
               "action": action.GetName(structured)}
        if wanted:
            controller.SetFrameEvent(before, True)
            data = bytes(controller.GetTextureData(action.copySource, rd.Subresource(wanted["mip"], wanted["slice"], 0)))
            row["file"] = f"{index:03}.bin"
            (folder / row["file"]).write_bytes(data)
            # The same copy, made by the replay.
            controller.SetFrameEvent(action.eventId, True)
            line = len(data) // max(1, wanted["rows"])
            at = find(structured.chunks[action.events[-1].chunkIndex], ("bufferOffset", "Offset"))
            if at is None:
                raise RuntimeError(f"RenderDoc does not say where {names.get(source)} was copied to")
            copied = bytes(controller.GetBufferData(action.copyDestination, at, wanted["rowPitch"] * (wanted["rows"] - 1) + line))
            row["exact"] = b"".join(copied[y * wanted["rowPitch"]:y * wanted["rowPitch"] + line] for y in range(wanted["rows"])) == data
        rows.append(row)
        index += 1
    controller.Shutdown()
    capture.Shutdown()
    return {"hosts": len(hosts), "copies": rows}


def inside():
    work = pathlib.Path(os.environ["CS_RENDERDOC_CONTENTS"])
    try:
        result = replay(json.loads((work / "request.json").read_text(encoding="utf-8")))
    except BaseException as error:  # The caller reads what went wrong from the file: this process has no console.
        result = {"error": f"{type(error).__name__}: {error}"}
    (work / "result.json").write_text(json.dumps(result), encoding="utf-8")
    os._exit(0)


# --- outside ---------------------------------------------------------------------------------------------------------------------


def run_hidden(command, environment):
    """Runs a program on a desktop of its own and waits for it: its windows never reach the user's desktop."""
    import ctypes
    from ctypes import wintypes

    class StartupInfo(ctypes.Structure):
        _fields_ = [("cb", wintypes.DWORD), ("reserved", wintypes.LPWSTR), ("desktop", wintypes.LPWSTR), ("title", wintypes.LPWSTR)] + [
            (n, wintypes.DWORD) for n in ("x", "y", "xs", "ys", "xc", "yc", "fill", "flags")] + [
            ("show", wintypes.WORD), ("reserved2", wintypes.WORD), ("reserved3", ctypes.c_void_p)] + [
            (n, wintypes.HANDLE) for n in ("stdin", "stdout", "stderr")]

    class ProcessInformation(ctypes.Structure):
        _fields_ = [("process", wintypes.HANDLE), ("thread", wintypes.HANDLE), ("pid", wintypes.DWORD), ("tid", wintypes.DWORD)]

    user, kernel = ctypes.WinDLL("user32", use_last_error=True), ctypes.WinDLL("kernel32", use_last_error=True)
    user.CreateDesktopW.restype = wintypes.HANDLE
    user.CreateDesktopW.argtypes = [wintypes.LPCWSTR, ctypes.c_void_p, ctypes.c_void_p, wintypes.DWORD, wintypes.DWORD, ctypes.c_void_p]
    user.CloseDesktop.argtypes = [wintypes.HANDLE]
    kernel.WaitForSingleObject.argtypes = [wintypes.HANDLE, wintypes.DWORD]
    kernel.CloseHandle.argtypes = [wintypes.HANDLE]
    kernel.CreateJobObjectW.restype = wintypes.HANDLE
    kernel.CreateJobObjectW.argtypes = [ctypes.c_void_p, wintypes.LPCWSTR]
    kernel.SetInformationJobObject.argtypes = [wintypes.HANDLE, ctypes.c_int, ctypes.c_void_p, wintypes.DWORD]
    kernel.AssignProcessToJobObject.argtypes = [wintypes.HANDLE, wintypes.HANDLE]
    kernel.TerminateProcess.argtypes = [wintypes.HANDLE, wintypes.UINT]
    kernel.ResumeThread.argtypes = [wintypes.HANDLE]
    kernel.CreateProcessW.argtypes = [wintypes.LPCWSTR, wintypes.LPWSTR, ctypes.c_void_p, ctypes.c_void_p, wintypes.BOOL, wintypes.DWORD,
                                      ctypes.c_void_p, wintypes.LPCWSTR, ctypes.c_void_p, ctypes.c_void_p]
    name = f"cs-renderdoc-{os.getpid()}"
    desktop = user.CreateDesktopW(name, None, None, 0, 0x10000000, None)
    if not desktop:
        raise ctypes.WinError(ctypes.get_last_error())
    block = ctypes.create_unicode_buffer("".join(f"{k}={v}\0" for k, v in sorted(environment.items(), key=lambda i: i[0].upper())) + "\0")
    startup, process = StartupInfo(desktop=name), ProcessInformation()
    startup.cb = ctypes.sizeof(startup)
    line = ctypes.create_unicode_buffer(" ".join(f'"{part}"' for part in command))
    # A job that ends with its handle: RenderDoc's crash reporter outlives a replay that crashed.
    job = kernel.CreateJobObjectW(None, None)
    limits = (ctypes.c_uint64 * 18)()
    limits[2] = 0x2000  # LimitFlags: kill on job close
    try:
        if not job or not kernel.SetInformationJobObject(job, 9, limits, ctypes.sizeof(limits)):
            raise ctypes.WinError(ctypes.get_last_error())
        suspended = 0x4
        if not kernel.CreateProcessW(None, line, None, None, False, 0x400 | suspended, block, None, ctypes.byref(startup), ctypes.byref(process)):
            raise ctypes.WinError(ctypes.get_last_error())
        if not kernel.AssignProcessToJobObject(job, process.process):
            kernel.TerminateProcess(process.process, 1)
            raise ctypes.WinError(ctypes.get_last_error())
        kernel.ResumeThread(process.thread)
        kernel.WaitForSingleObject(process.process, 0xFFFFFFFF)
        kernel.CloseHandle(process.process)
        kernel.CloseHandle(process.thread)
    finally:
        kernel.CloseHandle(job)
        user.CloseDesktop(desktop)


def small_float(bits, mantissa):
    """An unsigned float of 5 exponent bits, as R11G11B10_Float has."""
    exponent, fraction = bits >> mantissa, bits & ((1 << mantissa) - 1)
    if exponent == 31:
        return float("nan") if fraction else float("inf")
    if exponent == 0:
        return fraction / (1 << mantissa) * 2.0**-14
    return (1 + fraction / (1 << mantissa)) * 2.0 ** (exponent - 15)


def channels_of(layout, data):
    """The channels of tightly packed texels, as numpy arrays of floats. None for a format this tool can't read."""
    import numpy as np

    kinds = {"Float": {16: "<f2", 32: "<f4"}, "UNorm": {8: "u1", 16: "<u2"}}
    if layout == "R11G11B10_Float":
        words = np.frombuffer(data, "<u4")
        table11 = np.array([small_float(i, 6) for i in range(2048)])
        table10 = np.array([small_float(i, 5) for i in range(1024)])
        return [table11[words & 2047], table11[(words >> 11) & 2047], table10[words >> 22]]
    if layout == "R10G10B10A2_UNorm":
        words = np.frombuffer(data, "<u4")
        return [(words & 1023) / 1023, ((words >> 10) & 1023) / 1023, ((words >> 20) & 1023) / 1023, (words >> 30) / 3]
    for name, sizes in kinds.items():
        for bits, dtype in sizes.items():
            for count, prefix in ((1, f"R{bits}"), (2, f"R{bits}G{bits}"), (4, f"R{bits}G{bits}B{bits}A{bits}")):
                if layout == f"{prefix}_{name}":
                    values = np.frombuffer(data, dtype).astype("f8").reshape(-1, count)
                    return [values[:, c] / ((1 << bits) - 1 if name == "UNorm" else 1) for c in range(count)]
    return None


def check_range(row, data):
    """What a reduced copy's range says that the texels do not. Empty when they agree, None when the format can't be read."""
    import numpy as np

    channels = channels_of(row["format"], data)
    if channels is None:
        return None
    wrong = []
    values = np.stack(channels, 1)
    if int(np.isnan(values).any(1).sum()) != row["nan"]:
        wrong.append(f"{int(np.isnan(values).any(1).sum())} texels with NaN, the capture says {row['nan']}")
    infinite = (np.isinf(values).any(1) & ~np.isnan(values).any(1)).sum()
    if int(infinite) != row["inf"] and int(np.isinf(values).any(1).sum()) != row["inf"]:
        wrong.append(f"{int(infinite)} infinite texels, the capture says {row['inf']}")
    for channel in range(len(channels)):
        finite = channels[channel][np.isfinite(channels[channel])]
        if not finite.size or row["min"] is None:
            continue
        for what, value, said in (("min", finite.min(), row["min"][channel]), ("max", finite.max(), row["max"][channel])):
            if abs(value - said) > 1e-5 * max(1.0, abs(value)):
                wrong.append(f"channel {channel} {what} is {value:.7g}, the capture says {said:.7g}")
    return wrong


def different_bytes(ours, theirs):
    import numpy as np

    if len(ours) != len(theirs):
        return f"{len(ours)} bytes, RenderDoc has {len(theirs)}"
    at = np.flatnonzero(np.frombuffer(ours, "u1") != np.frombuffer(theirs, "u1"))
    return f"{len(at)} of {len(theirs)} bytes, the first at {at[0]}"


def tight(row, blob):
    """A full copy's rows without the padding between them."""
    texel = row["bytesPerTexel"]
    line, starts = row["width"] * texel, (row["offset"] + y * row["rowPitch"] for y in range(row["rows"]))
    return b"".join(blob[at:at + line] for at in starts)


def main():
    sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
    from frame import Capture, CaptureError

    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("capture")
    parser.add_argument("rdc")
    parser.add_argument("--work", help="folder for RenderDoc's texels; default: next to the rdc")
    args = parser.parse_args()
    rdc = pathlib.Path(args.rdc).resolve()
    work = pathlib.Path(args.work).resolve() if args.work else rdc.with_suffix(".contents")
    program = pathlib.Path(os.environ.get("RENDERDOC", r"C:\Program Files\RenderDoc")) / "qrenderdoc.exe"
    try:
        capture = Capture.open(args.capture)
        rows = [r for r in capture.lines("frame/contents.jsonl") if r["kind"] == "copy"]
        blob = capture.bytes("frame/contents.bin")
    except CaptureError as error:
        print(error, file=sys.stderr)
        return 2
    full = [r for r in rows if r["what"] == "full"]
    if not full or not program.exists() or not rdc.exists():
        print("The capture has no texture in full." if not full else f"Not found: {program if not program.exists() else rdc}", file=sys.stderr)
        return 2
    work.mkdir(parents=True, exist_ok=True)
    (work / "result.json").unlink(missing_ok=True)
    (work / "request.json").write_text(json.dumps({"rdc": str(rdc), "work": str(work), "copies": full}), encoding="utf-8")
    # Vulkan's implicit layers (overlays, profilers) crash the replay.
    run_hidden([str(program), "--python", str(pathlib.Path(__file__).resolve())], {**os.environ, "CS_RENDERDOC_CONTENTS": str(work), "VK_LOADER_LAYERS_DISABLE": "~implicit~"})
    if not (work / "result.json").exists():
        print("RenderDoc ended without a result.", file=sys.stderr)
        return 2
    result = json.loads((work / "result.json").read_text(encoding="utf-8"))
    if "error" in result:
        print(result["error"], file=sys.stderr)
        return 2
    seen = result["copies"]
    if len(seen) != len(full):
        print(f"RenderDoc has {len(seen)} texture copies, frame/contents has {len(full)}: not the same run.", file=sys.stderr)
        return 2

    reduced = {(r["epoch"], r["batch"], r["pass"], r["name"], r["mip"], r["slice"]): r for r in rows if r["what"] == "reduced"}
    different = aliased = ranges = replays = skipped = 0
    for row, theirs in zip(full, seen):
        if "_S8_" in row["format"]:
            # The copy holds the depth plane; RenderDoc gives depth and stencil together.
            skipped += 1
            print(f"skipped   {row['name']} {row['format']}: a depth and stencil format")
            continue
        theirs_bytes = (work / theirs["file"]).read_bytes()
        row["bytesPerTexel"] = max(1, len(theirs_bytes) // (row["width"] * row["height"]))
        ours = tight(row, blob)
        name = f"{row['name']} {row['format']} {row['width']}x{row['height']} after event {theirs['after']}"
        aliased += bool(row.get("aliasBytes"))
        if not theirs["exact"]:
            different += 1
            print(f"DIFFERENT {name}: the replay's copy is not what its texture holds")
            continue
        if ours != theirs_bytes:
            # The replay copies right, so its texture is not the game's: what the pass read was not the same.
            replays += 1
            print(f"replay    {name}: the replay's copy is exact, but its texture is not the game's ({different_bytes(ours, theirs_bytes)})")
            continue
        text = f"{len(ours)} bytes the same, {len(set(ours))} byte values"
        picture = reduced.get((row["epoch"], row["batch"], row["pass"], row["name"], row["mip"], row["slice"]))
        wrong = check_range(picture, theirs_bytes) if picture else None
        if wrong:
            different += 1
            print(f"DIFFERENT {name}: " + "; ".join(wrong))
            continue
        ranges += wrong is not None
        print(f"same      {name}: {text}" + (", its reduced picture's range too" if wrong is not None else ""))
    compared = len(full) - skipped
    print(f"{compared - different} of {compared} copies are exact in the replay, {aliased} of them aliased transients. "
          f"{compared - different - replays} are the game's texels too; {ranges} ranges checked.")
    return 1 if different else 3 if replays else 0


if __name__ == "__main__" and "CS_RENDERDOC_CONTENTS" in os.environ:
    inside()
elif __name__ == "__main__" or "pyrenderdoc" in globals():
    sys.exit(main())
