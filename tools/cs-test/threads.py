"""Thread census of a running game: what runs, how often it waits for a CPU, and whether the machine is
over-scheduled. No admin rights, no code in the game.

Usage:
  threads.py record <out.jsonl> [--exe SkyrimSE.exe] [--interval-ms 40] [--wait-s 900] [--identify-at-s 90] [--affinity N]
  threads.py report <out.jsonl> [--run <cs-test run folder>] [--top N] [--json out.json]

record waits for the process, then samples every thread of the machine with NtQuerySystemInformation (extended process
information) until the process exits. Per sample it counts the runnable threads of the whole machine (running, ready,
standby, deferred ready; the idle process and this sampler left out) and of the game. Per game thread it counts the samples
in each state, and every second it writes one line: per thread its CPU time, context switches and state counts in that second,
and the histogram of machine-wide runnable counts. Thread names come from GetThreadDescription, start addresses from the
extended information. At --identify-at-s (seconds after the process appears) it takes one stack of every game thread
(suspended only to copy its registers and stack, walked after resuming, as perf-tools/sampler.py does) and keeps the outermost
symbolized frames, which name the code that created the thread.
--affinity N limits the game process to its first N logical CPUs when it appears (a low-core simulation).

report splits the lines into segments at the test marks when --run names a run folder with the stall probe's
stall-updates.csv (CS_STALL_PROBE=1; both use the QPC clock), and prints per segment:
- the machine: mean runnable threads, the share of samples with more runnable threads than CPUs, and the 95th percentile;
- per thread (busiest first): CPU in cores, the share of samples running and ready (ready = runnable but waiting for a CPU),
  context switches a second, priority, name or start module, and the identified creator frames.
The invariant is checked on the named roles: ready share of the main, render and submission threads.
"""
import argparse
import bisect
import csv
import ctypes as C
import fnmatch
import ctypes.wintypes as W
import json
import os
import random
import subprocess
import sys
import time
from pathlib import Path

import numpy as np

ntdll = C.WinDLL("ntdll")
k32 = C.WinDLL("kernel32", use_last_error=True)
psapi = C.WinDLL("psapi", use_last_error=True)
k32.OpenProcess.restype = W.HANDLE
k32.OpenThread.restype = W.HANDLE
k32.GetCurrentProcess.restype = W.HANDLE
k32.GetCurrentThread.restype = W.HANDLE

SYSTEM_EXTENDED_PROCESS_INFORMATION = 57
STATUS_INFO_LENGTH_MISMATCH = 0xC0000004
# SYSTEM_PROCESS_INFORMATION (x64): next at 0, thread count at 4, image name UNICODE_STRING at 56, pid at 80; threads at 256.
PROC_HEADER = 256
# SYSTEM_EXTENDED_THREAD_INFORMATION: SYSTEM_THREAD_INFORMATION (80 bytes) then stack base, limit, Win32 start address, TEB...
THREAD_DTYPE = np.dtype({
    "names": ["kernel", "user", "create", "pid", "tid", "priority", "base_priority", "switches", "state", "wait_reason", "start"],
    "formats": ["<i8", "<i8", "<i8", "<u8", "<u8", "<i4", "<i4", "<u4", "<u4", "<u4", "<u8"],
    "offsets": [0, 8, 16, 40, 48, 56, 60, 64, 68, 72, 96],
    "itemsize": 136,
})
RUNNABLE = (1, 2, 3, 7)  # ready, running, standby, deferred ready
READY = (1, 3, 7)
STATE_NAMES = {0: "init", 1: "ready", 2: "running", 3: "standby", 4: "terminated", 5: "waiting", 6: "transition", 7: "deferred"}


class Snapshot:
    """One NtQuerySystemInformation call, reused buffer."""

    def __init__(self):
        self.size = 4 << 20
        self.buf = C.create_string_buffer(self.size)

    def take(self):
        need = C.c_ulong()
        while True:
            status = ntdll.NtQuerySystemInformation(SYSTEM_EXTENDED_PROCESS_INFORMATION, self.buf, self.size, C.byref(need)) & 0xFFFFFFFF
            if status != STATUS_INFO_LENGTH_MISMATCH:
                break
            self.size = max(self.size * 2, need.value + (1 << 20))
            self.buf = C.create_string_buffer(self.size)
        if status != 0:
            raise OSError(f"NtQuerySystemInformation 0x{status:08x}")
        return memoryview(self.buf)  # the ctypes buffer itself, no copy

    def runnable(self, pid, skip):
        """(runnable threads of the machine without the idle process and `skip`, the same at priority 8 and above, the thread
        records of `pid` or None, `pid`'s base priority)."""
        self.take()
        raw = self.buf
        words = np.frombuffer(raw, dtype="<u4")
        offset = 0
        starts, counts = [], []
        game = None
        game_base = 0
        while True:
            head = words[offset // 4: offset // 4 + 22]
            next_off, count = int(head[0]), int(head[1])
            p = int(head[20]) | (int(head[21]) << 32)
            if p not in (0, skip) and count:
                starts.append(offset + PROC_HEADER)
                counts.append(count)
            if p == pid and count:
                game = np.frombuffer(raw, dtype=THREAD_DTYPE, count=count, offset=offset + PROC_HEADER).copy()
                game_base = int(head[18])  # BasePriority: the process's class
            if not next_off:
                break
            offset += next_off
        starts = np.asarray(starts, dtype=np.int64)
        counts = np.asarray(counts, dtype=np.int64)
        firsts = np.repeat(np.cumsum(counts) - counts, counts)
        index = np.repeat(starts, counts) + (np.arange(int(counts.sum())) - firsts) * 136 + 68
        states = words[index // 4]
        priorities = words[(index - 12) // 4].view("<i4")
        runnable = (states == 1) | (states == 2) | (states == 3) | (states == 7)
        # The band that competes with normal-priority work: priority 8 (normal in a normal class) and above.
        return int(runnable.sum()), int((runnable & (priorities >= 8)).sum()), game, game_base

    def processes(self):
        """(pid, image name, numpy thread records) for every process."""
        mv = self.take()
        raw = self.buf
        offset = 0
        base = C.addressof(raw)
        while True:
            next_off = int.from_bytes(mv[offset:offset + 4], "little")
            count = int.from_bytes(mv[offset + 4:offset + 8], "little")
            name_len = int.from_bytes(mv[offset + 56:offset + 58], "little")
            name_ptr = int.from_bytes(mv[offset + 64:offset + 72], "little")
            pid = int.from_bytes(mv[offset + 80:offset + 88], "little")
            name = C.wstring_at(name_ptr, name_len // 2) if name_ptr and base <= name_ptr < base + self.size else ""
            threads = np.frombuffer(raw, dtype=THREAD_DTYPE, count=count, offset=offset + PROC_HEADER)
            yield pid, name, threads
            if not next_off:
                break
            offset += next_off


def affinity_cpus(pid):
    """How many CPUs the process may run on (its affinity mask), or 0."""
    h = k32.OpenProcess(0x1000, False, pid)  # PROCESS_QUERY_LIMITED_INFORMATION
    if not h:
        return 0
    try:
        mask, system = C.c_size_t(), C.c_size_t()
        if not k32.GetProcessAffinityMask(W.HANDLE(h), C.byref(mask), C.byref(system)):
            return 0
        return bin(mask.value).count("1")
    finally:
        k32.CloseHandle(W.HANDLE(h))


def thread_name(tid):
    """(description, Win32 start address). The system information hides start addresses without admin rights."""
    h = k32.OpenThread(0x0040 | 0x1000, False, tid)  # THREAD_QUERY_INFORMATION | THREAD_QUERY_LIMITED_INFORMATION
    if not h:
        return "", 0
    try:
        start = C.c_void_p()
        ntdll.NtQueryInformationThread(W.HANDLE(h), 9, C.byref(start), C.sizeof(start), None)  # ThreadQuerySetWin32StartAddress
        p = C.c_wchar_p()
        text = ""
        if k32.GetThreadDescription(W.HANDLE(h), C.byref(p)) >= 0 and p.value:
            text = p.value
            k32.LocalFree(p)
        return text, start.value or 0
    finally:
        k32.CloseHandle(W.HANDLE(h))


class Modules:
    """The game's module list, for start addresses."""

    def __init__(self, pid):
        self.pid = pid
        self.ranges = []
        self.refresh()

    def refresh(self):
        h = k32.OpenProcess(0x0400 | 0x0010, False, self.pid)
        if not h:
            return
        try:
            mods = (C.c_void_p * 2048)()
            need = W.DWORD()
            if not psapi.EnumProcessModulesEx(W.HANDLE(h), mods, C.sizeof(mods), C.byref(need), 3):
                return
            class MODULEINFO(C.Structure):
                _fields_ = [("base", C.c_void_p), ("size", W.DWORD), ("entry", C.c_void_p)]
            ranges = []
            for m in mods[: need.value // C.sizeof(C.c_void_p)]:
                info = MODULEINFO()
                name = C.create_unicode_buffer(260)
                psapi.GetModuleInformation(W.HANDLE(h), C.c_void_p(m), C.byref(info), C.sizeof(info))
                psapi.GetModuleBaseNameW(W.HANDLE(h), C.c_void_p(m), name, 260)
                ranges.append((info.base or 0, (info.base or 0) + info.size, name.value))
            self.ranges = sorted(ranges)
        finally:
            k32.CloseHandle(W.HANDLE(h))

    def name(self, address):
        i = bisect.bisect_right(self.ranges, (address, float("inf"), "")) - 1
        if 0 <= i and self.ranges[i][0] <= address < self.ranges[i][1]:
            return f"{self.ranges[i][2]}+0x{address - self.ranges[i][0]:x}"
        return f"0x{address:x}"


def identify(pid, tids, frames_kept=8):
    """One stack per thread: the outermost symbolized frames (thread entry first). Suspends each thread only to copy its
    registers and stack."""
    dbg = C.WinDLL("dbghelp", use_last_error=True)
    hproc = k32.OpenProcess(0x0010 | 0x0400, False, pid)
    if not hproc:
        return {}
    dbg.SymSetOptions(0x2 | 0x4)
    dbg.SymInitializeW.argtypes = [W.HANDLE, W.LPCWSTR, W.BOOL]
    if not dbg.SymInitializeW(W.HANDLE(hproc), None, True):
        return {}

    class ADDRESS64(C.Structure):
        _fields_ = [("Offset", C.c_uint64), ("Segment", W.WORD), ("Mode", C.c_int)]

    class STACKFRAME64(C.Structure):
        _fields_ = [("AddrPC", ADDRESS64), ("AddrReturn", ADDRESS64), ("AddrFrame", ADDRESS64), ("AddrStack", ADDRESS64),
                    ("AddrBStore", ADDRESS64), ("FuncTableEntry", C.c_void_p), ("Params", C.c_uint64 * 4), ("Far", W.BOOL),
                    ("Virtual", W.BOOL), ("Reserved", C.c_uint64 * 3), ("KdHelp", C.c_ubyte * 512)]

    class SYMBOL_INFOW(C.Structure):
        _fields_ = [("SizeOfStruct", W.ULONG), ("TypeIndex", W.ULONG), ("Reserved", C.c_uint64 * 2), ("Index", W.ULONG),
                    ("Size", W.ULONG), ("ModBase", C.c_uint64), ("Flags", W.ULONG), ("Value", C.c_uint64), ("Address", C.c_uint64),
                    ("Register", W.ULONG), ("Scope", W.ULONG), ("Tag", W.ULONG), ("NameLen", W.ULONG), ("MaxNameLen", W.ULONG),
                    ("Name", W.WCHAR * 512)]

    dbg.StackWalk64.argtypes = [W.DWORD, W.HANDLE, W.HANDLE, C.POINTER(STACKFRAME64), C.c_void_p, C.c_void_p, C.c_void_p, C.c_void_p,
                                C.c_void_p]
    dbg.SymFromAddrW.argtypes = [W.HANDLE, C.c_uint64, C.POINTER(C.c_uint64), C.POINTER(SYMBOL_INFOW)]
    dbg.SymGetModuleBase64.restype = C.c_uint64
    dbg.SymGetModuleBase64.argtypes = [W.HANDLE, C.c_uint64]
    k32.ReadProcessMemory.argtypes = [W.HANDLE, C.c_void_p, C.c_void_p, C.c_size_t, C.POINTER(C.c_size_t)]
    fta = C.cast(dbg.SymFunctionTableAccess64, C.c_void_p)
    gmb = C.cast(dbg.SymGetModuleBase64, C.c_void_p)
    raw = C.create_string_buffer(1232 + 16)
    ctx = (C.addressof(raw) + 15) & ~15
    stack_copy = 512 * 1024
    stackbuf = C.create_string_buffer(stack_copy)
    copy = {"base": 0, "len": 0}
    READMEM = C.WINFUNCTYPE(W.BOOL, W.HANDLE, C.c_uint64, C.c_void_p, W.DWORD, C.POINTER(W.DWORD))

    def readmem(_h, addr, buf, size, nread):
        off = addr - copy["base"]
        if 0 <= off and off + size <= copy["len"]:
            C.memmove(buf, C.addressof(stackbuf) + off, size)
            if nread:
                nread[0] = size
            return True
        got = C.c_size_t()
        ok = k32.ReadProcessMemory(W.HANDLE(hproc), C.c_void_p(addr), buf, size, C.byref(got))
        if nread:
            nread[0] = got.value
        return bool(ok)

    readmem_cb = READMEM(readmem)
    module_names = {}
    out = {}
    for tid in tids:
        ht = k32.OpenThread(0x0002 | 0x0008 | 0x0040, False, tid)
        if not ht:
            continue
        ok = False
        if k32.SuspendThread(W.HANDLE(ht)) != 0xFFFFFFFF:
            try:
                C.memset(ctx, 0, 1232)
                C.c_uint32.from_address(ctx + 0x30).value = 0x10000B
                if k32.GetThreadContext(W.HANDLE(ht), C.c_void_p(ctx)):
                    rsp = C.c_uint64.from_address(ctx + 0x98).value
                    n = stack_copy
                    got = C.c_size_t()
                    while n >= 4096 and not k32.ReadProcessMemory(W.HANDLE(hproc), C.c_void_p(rsp), stackbuf, n, C.byref(got)):
                        n //= 2
                    copy["base"], copy["len"] = rsp, got.value
                    ok = got.value > 0
            finally:
                k32.ResumeThread(W.HANDLE(ht))
        frames = []
        if ok:
            sf = STACKFRAME64()
            sf.AddrPC.Offset = C.c_uint64.from_address(ctx + 0xF8).value
            sf.AddrStack.Offset = C.c_uint64.from_address(ctx + 0x98).value
            sf.AddrFrame.Offset = C.c_uint64.from_address(ctx + 0xA0).value
            sf.AddrPC.Mode = sf.AddrStack.Mode = sf.AddrFrame.Mode = 3
            for _ in range(256):
                if not dbg.StackWalk64(0x8664, W.HANDLE(hproc), W.HANDLE(ht), C.byref(sf), C.c_void_p(ctx), readmem_cb, fta, gmb, None):
                    break
                if not sf.AddrPC.Offset:
                    break
                frames.append(sf.AddrPC.Offset)
        k32.CloseHandle(W.HANDLE(ht))
        named = []
        for address in frames:
            base = dbg.SymGetModuleBase64(W.HANDLE(hproc), address)
            if base and base not in module_names:
                class IMAGEHLP_MODULEW64(C.Structure):
                    _fields_ = [("SizeOfStruct", W.DWORD), ("BaseOfImage", C.c_uint64), ("ImageSize", W.DWORD), ("TimeDateStamp", W.DWORD),
                                ("CheckSum", W.DWORD), ("NumSyms", W.DWORD), ("SymType", C.c_int), ("ModuleName", W.WCHAR * 32),
                                ("ImageName", W.WCHAR * 256), ("LoadedImageName", W.WCHAR * 256)]
                mi = IMAGEHLP_MODULEW64()
                mi.SizeOfStruct = C.sizeof(mi)
                dbg.SymGetModuleInfoW64.argtypes = [W.HANDLE, C.c_uint64, C.POINTER(IMAGEHLP_MODULEW64)]
                module_names[base] = mi.ModuleName if dbg.SymGetModuleInfoW64(W.HANDLE(hproc), base, C.byref(mi)) else f"{base:x}"
            si = SYMBOL_INFOW()
            si.SizeOfStruct = 88
            si.MaxNameLen = 511
            disp = C.c_uint64()
            symbol = si.Name if dbg.SymFromAddrW(W.HANDLE(hproc), address, C.byref(disp), C.byref(si)) else f"+0x{address - base:x}" if base else hex(address)
            named.append(f"{module_names.get(base, '?')}!{symbol[:160]}")
        # Outermost first, the generic thread start frames left out.
        skip = ("ntdll!RtlUserThreadStart", "KERNEL32!BaseThreadInitThunk", "ucrtbase!thread_start")
        outer = [f for f in reversed(named) if not f.startswith(skip)]
        # The innermost frame shows where it sits (wait, spin or work).
        out[tid] = {"outer": outer[:frames_kept], "top": named[:3]}
    dbg.SymCleanup(W.HANDLE(hproc))
    k32.CloseHandle(W.HANDLE(hproc))
    return out


def take_identified(out, path, done):
    """Copies an identification pass's stacks into the census."""
    if path and Path(path).exists():
        for tid, frames in json.loads(Path(path).read_text()).items():
            out.write(json.dumps({"kind": "identify", "tid": int(tid), **frames}) + "\n")
        out.flush()


def record(args):
    exe = args.exe.lower()
    me = os.getpid()
    # Above the game (cs-test runs it above normal): the sampler must see states when the machine is saturated.
    k32.SetPriorityClass(W.HANDLE(k32.GetCurrentProcess()), 0x80)  # HIGH_PRIORITY_CLASS
    snap = Snapshot()
    ncpu = k32.GetActiveProcessorCount(0xFFFF)
    deadline = time.monotonic() + args.wait_s
    pid = args.pid or None
    while pid is None:
        for p, name, _ in snap.processes():
            if name.lower() == exe:
                pid = p
                break
        if pid is None:
            if time.monotonic() > deadline:
                sys.exit(f"no {args.exe} within {args.wait_s} s")
            time.sleep(0.2)
    if args.affinity:
        h = k32.OpenProcess(0x0200 | 0x0400, False, pid)  # PROCESS_SET_INFORMATION | QUERY
        mask = (1 << args.affinity) - 1
        ok = k32.SetProcessAffinityMask(W.HANDLE(h), C.c_size_t(mask))
        k32.CloseHandle(W.HANDLE(h))
        print(f"affinity {args.affinity} CPUs: {'set' if ok else 'failed'}", flush=True)
    modules = Modules(pid)
    modules_at = time.monotonic()
    out = open(args.out, "w", encoding="utf-8")
    out.write(json.dumps({"kind": "header", "pid": pid, "cpus": ncpu, "interval_ms": args.interval_ms, "affinity": args.affinity}) + "\n")
    names = {}
    starts = {}
    named_at = {}
    t0 = time.monotonic()
    interval = args.interval_ms / 1000.0
    second_start = time.perf_counter_ns()
    acc = {}  # tid -> [samples by state class: running, ready, waiting, other; samples runnable at I-1's priority while over the CPUs]
    over_samples = 0  # samples in which the game had more runnable threads at I-1's priority than CPUs
    over_cpus = args.affinity or ncpu  # the CPUs I-1 compares with, from the affinity mask once a second
    hist = np.zeros(129, dtype=np.int64)  # machine-wide runnable counts
    hist_hi = np.zeros(129, dtype=np.int64)  # the same at priority 8 and above
    game_hist = np.zeros(129, dtype=np.int64)
    # The game's runnable threads at its class's normal priority or above (the invariant's I-1).
    game_hist_hi = np.zeros(129, dtype=np.int64)
    others_runnable = 0
    samples = 0
    last_cpu = {}
    ident_proc, ident_path, ident_done, ident_at = None, None, set(), 0.0
    own_cpu0 = time.process_time()
    rng = random.Random(1)
    while True:
        # Sleeps end on timer ticks, as do the waits of every thread that sleeps or paces: a sample taken right at the tick
        # sees those threads just woken. A random spin of up to 2 ms after the sleep takes the sample off the tick.
        spin_until = time.perf_counter() + rng.uniform(0.0, 0.002)
        while time.perf_counter() < spin_until:
            pass
        t_sample = time.perf_counter()
        runnable, runnable_hi, game, game_base = snap.runnable(pid, me)
        if game is None or (args.max_s and time.monotonic() - t0 > args.max_s):
            break
        samples += 1
        states = game["state"]
        game_mask = np.isin(states, RUNNABLE)
        game_runnable = int(game_mask.sum())
        hi_mask = game_mask & (game["base_priority"] >= game_base)
        game_runnable_hi = int(hi_mask.sum())
        over = game_runnable_hi > over_cpus
        over_samples += over
        hist[min(runnable, 128)] += 1
        hist_hi[min(runnable_hi, 128)] += 1
        game_hist[min(game_runnable, 128)] += 1
        game_hist_hi[min(game_runnable_hi, 128)] += 1
        others_runnable += runnable - game_runnable
        for tid, state, hi in zip(game["tid"].tolist(), states.tolist(), hi_mask.tolist()):
            a = acc.get(tid)
            if a is None:
                a = acc[tid] = [0, 0, 0, 0, 0]
            a[0 if state == 2 else 1 if state in READY else 2 if state == 5 else 3] += 1
            if over and hi:
                a[4] += 1
        now_ns = time.perf_counter_ns()
        if now_ns - second_start >= 1_000_000_000:
            rows = []
            now_m = time.monotonic()
            for rec in game:
                tid = int(rec["tid"])
                cpu = int(rec["kernel"]) + int(rec["user"])
                prev = last_cpu.get(tid)
                last_cpu[tid] = (cpu, int(rec["switches"]))
                if tid not in names or (not names[tid] and now_m - named_at.get(tid, 0) > 5):
                    names[tid], starts[tid] = thread_name(tid)
                    named_at[tid] = now_m
                    if modules.name(starts[tid]).startswith("0x") and now_m - modules_at > 5:
                        modules.refresh()
                        modules_at = now_m
                    out.write(json.dumps({"kind": "thread", "tid": tid, "name": names[tid], "start": modules.name(starts[tid]),
                                          "created": int(rec["create"]), "base_priority": int(rec["base_priority"])}) + "\n")
                a = acc.get(tid, [0, 0, 0, 0, 0])
                rows.append([tid, (cpu - prev[0]) if prev else 0, (int(rec["switches"]) - prev[1]) if prev else 0,
                             int(rec["priority"]), *a])
            second_cpus = affinity_cpus(pid)
            over_cpus = second_cpus or over_cpus
            nz = np.nonzero(hist)[0]
            gz = np.nonzero(game_hist)[0]
            hz = np.nonzero(hist_hi)[0]
            ghz = np.nonzero(game_hist_hi)[0]
            out.write(json.dumps({"kind": "second", "t_ns": now_ns, "start_ns": second_start, "samples": samples,
                                  "hist": {int(i): int(hist[i]) for i in nz}, "hist_hi": {int(i): int(hist_hi[i]) for i in hz}, "game_hist": {int(i): int(game_hist[i]) for i in gz},
                                  "game_hist_hi": {int(i): int(game_hist_hi[i]) for i in ghz}, "cpus": second_cpus,
                                  "others_runnable": others_runnable, "over_samples": over_samples, "threads": rows}) + "\n")
            out.flush()
            second_start = now_ns
            acc = {}
            hist[:] = 0
            hist_hi[:] = 0
            game_hist[:] = 0
            game_hist_hi[:] = 0
            others_runnable = 0
            over_samples = 0
            samples = 0
        # Symbol loads take seconds: identification runs in a second process, so sampling goes on. After the first pass, threads
        # made later are identified in further passes, one at a time, every 10 s.
        if args.identify_at_s and time.monotonic() - t0 >= args.identify_at_s and time.monotonic() - ident_at >= 10:
            if ident_proc is None or ident_proc.poll() is not None:
                if ident_proc is not None:
                    take_identified(out, ident_path, ident_done)
                todo = [int(t) for t in game["tid"] if int(t) not in ident_done]
                if todo:
                    ident_path = f"{args.out}.identify{len(ident_done)}.json"
                    ident_proc = subprocess.Popen([sys.executable, __file__, "identify", str(pid), ident_path, *map(str, todo)])
                    ident_done.update(todo)
                else:
                    ident_proc = None
                ident_at = time.monotonic()
        rest = interval - (time.perf_counter() - t_sample)
        if rest > 0:
            time.sleep(rest)
    if ident_proc is not None:
        ident_proc.wait(timeout=600)
        if Path(ident_path).exists():
            for tid, frames in json.loads(Path(ident_path).read_text()).items():
                out.write(json.dumps({"kind": "identify", "tid": int(tid), **frames}) + "\n")
    out.write(json.dumps({"kind": "end", "sampler_cpu_s": time.process_time() - own_cpu0, "wall_s": time.monotonic() - t0}) + "\n")
    out.close()


def load(path):
    header, threads, seconds, ident, end = None, {}, [], {}, None
    with open(path, encoding="utf-8") as f:
        for line in f:
            try:
                d = json.loads(line)
            except json.JSONDecodeError:
                continue
            kind = d["kind"]
            if kind == "header":
                header = d
            elif kind == "thread":
                threads[d["tid"]] = d
            elif kind == "second":
                seconds.append(d)
            elif kind == "identify":
                ident[d["tid"]] = d
            elif kind == "end":
                end = d
    return header, threads, seconds, ident, end


def marks_from_run(run):
    """(end_ns, mark) of the updates that carry a test mark, from the stall probe's table."""
    path = Path(run) / "stall-updates.csv"
    if not path.exists():
        return []
    out = []
    with open(path, newline="", encoding="utf-8") as f:
        for row in csv.DictReader(f):
            if row.get("mark"):
                out.append((int(row["end_ns"]), row["mark"]))
    return out


# The thread inventory's roles (data/thread-roles.json).
ROLES_PATH = Path(__file__).resolve().parent / "data" / "thread-roles.json"
DRIVER_MODULES = ("nvoglv64", "nvwgf2umx", "nvcuda64", "nvdiagclt64", "NvMessageBus", "NvTelemetryAPI64", "amdihk64", "amdvlk64",
                  "amdxx64", "D3D12Core", "nvgpucomp64", "XAudio2_7", "DSOUND", "inputhost", "sl.", "nvngx", "bink2w64",
                  "graphics-hook64", "gameoverlayrenderer64", "CRYPT32")
# I-3 counts threads with at least this much CPU.
I3_MIN_CORES = 0.01
SERVING_ROLE = "Skyrim JobListManager serving thread"


def load_roles(path=ROLES_PATH):
    return json.loads(Path(path).read_text(encoding="utf-8"))["roles"]


def _patterns(value):
    return [value] if isinstance(value, str) else list(value or [])


def role_of(tid, threads, ident, main_tid, roles):
    """The first inventory row with a key that matches the thread, or None."""
    name = threads.get(tid, {}).get("name") or ""
    frames = ident.get(tid, {}).get("outer", [])
    offsets = [int(f.split("+0x", 1)[1], 16) for f in frames if f.startswith("SkyrimSE!+0x")]
    for row in roles:
        match = row["match"]
        if match.get("main") and tid == main_tid:
            return row
        if name and any(fnmatch.fnmatchcase(name, p) for p in _patterns(match.get("name"))):
            return row
        if any(fnmatch.fnmatchcase(f, p) for p in _patterns(match.get("creator")) for f in frames):
            return row
        if "skyrim" in match:
            lo, hi = (int(x, 16) for x in match["skyrim"])
            if any(lo <= o < hi for o in offsets):
                return row
    return None


def cs_owned(tid, threads, ident):
    """Whether CommunityShaders.dll (CS, ORG, OMS) started the thread: its start address or its outermost frames. A thread
    that starts in Skyrim (a BSThread) is Skyrim's, whatever a broken stack walk found."""
    start = threads.get(tid, {}).get("start", "").lower()
    if start.startswith("communityshaders"):
        return True
    if start.startswith("skyrimse"):
        return False
    return any(f.startswith("CommunityShaders!") and "tracy::" not in f for f in ident.get(tid, {}).get("outer", [])[:3])


def label(tid, threads, ident, main_tid=None, roles=()):
    """A readable role: the inventory's, the thread's name, CS's lambda, Skyrim's thread procedure, or the module that started it."""
    row = role_of(tid, threads, ident, main_tid, roles)
    if row:
        return row["role"]
    t = threads.get(tid, {})
    name = t.get("name") or ""
    if name:
        return name
    frames = ident.get(tid, {}).get("outer", [])
    for f in frames:
        if "std::thread::_Invoke<std::tuple<`" in f:
            inner = f.split("std::thread::_Invoke<std::tuple<`", 1)[1]
            return "CS thread: " + inner.split("'", 1)[0]
    for f in frames:
        if f.startswith("SkyrimSE!+0x") and not f.startswith("SkyrimSE!+0xcd0d"):
            return "Skyrim thread " + f.split("!", 1)[1]
        if "CommunityShaders!" in f and "std::" not in f:
            return "CS: " + f.split("!", 1)[1][:80]
    start = t.get("start", "?")
    module = start.split("+")[0].removesuffix(".dll").removesuffix(".DLL")
    if frames:
        first = frames[0].split("!")[0]
        if first not in ("ucrtbase", "ntdll", "?"):
            module = first
        elif len(frames) > 1:
            module = frames[1].split("!")[0]
    if module.startswith(DRIVER_MODULES):
        return f"driver/runtime: {module}"
    if module in ("ntdll",):
        return "Windows thread pool"
    if module.lower() in ("skyrimse", "skyrimse.exe"):
        return "Skyrim thread " + start
    return f"plugin: {module}"


def hist_stats(h, cpus):
    total = sum(h.values()) or 1
    mean = sum(k * v for k, v in h.items()) / total
    over = sum(v for k, v in h.items() if k > cpus) / total
    acc, p95 = 0, 0
    for k in sorted(h):
        acc += h[k]
        if acc >= 0.95 * total:
            p95 = k
            break
    return {"mean": round(mean, 2), "over_cpus": round(over, 4), "p95": p95}


def merged(seconds, key):
    out = {}
    for s in seconds:
        for k, v in s.get(key, {}).items():
            out[int(k)] = out.get(int(k), 0) + v
    return out


def segment_cpus(seconds, header):
    """The CPUs the game could use in these seconds: the fewest its affinity mask allowed, else the header's."""
    seen = [s["cpus"] for s in seconds if s.get("cpus")]
    return min(seen) if seen else (header.get("affinity") or header["cpus"])


def summarize(seconds, threads, ident, cpus, roles=()):
    main_tid = min(threads.values(), key=lambda t: t["created"])["tid"] if threads else None
    samples = sum(s["samples"] for s in seconds)
    wall = (seconds[-1]["t_ns"] - seconds[0]["start_ns"]) / 1e9 if seconds else 0
    # I-1 holds over every 1-second window: the worst second's 95th percentile.
    worst_p95 = max((hist_stats({int(k): v for k, v in s["game_hist_hi"].items()}, cpus)["p95"] for s in seconds if s.get("game_hist_hi")),
                    default=0)
    per = {}
    over_samples = sum(s.get("over_samples", 0) for s in seconds)
    for s in seconds:
        for tid, cpu, cs, pri, run_n, ready_n, wait_n, other_n, *rest in s["threads"]:
            p = per.setdefault(tid, {"cpu": 0, "cs": 0, "run": 0, "ready": 0, "wait": 0, "n": 0, "pri": pri, "over": 0})
            p["over"] += rest[0] if rest else 0
            p["cpu"] += cpu
            p["cs"] += cs
            p["run"] += run_n
            p["ready"] += ready_n
            p["wait"] += wait_n
            p["n"] += run_n + ready_n + wait_n + other_n
            p["pri"] = pri
    rows = []
    for tid, p in per.items():
        n = p["n"] or 1
        row = role_of(tid, threads, ident, main_tid, roles)
        rows.append({"tid": tid, "label": label(tid, threads, ident, main_tid, roles), "role": row["role"] if row else None,
                     "owner": row["owner"] if row else ("CS" if cs_owned(tid, threads, ident) else None),
                     "critical": bool(row and row.get("critical")),
                     "identified": tid in ident or bool(threads.get(tid, {}).get("name")),
                     "cores": round(p["cpu"] / 1e7 / max(wall, 1e-9), 3),
                     "running": round(p["run"] / n, 4), "ready": round(p["ready"] / n, 4), "switches_s": round(p["cs"] / max(wall, 1e-9)),
                     "in_over": round(p["over"] / over_samples, 4) if over_samples else 0.0,
                     "priority": p["pri"], "start": threads.get(tid, {}).get("start", ""),
                     "creator": ident.get(tid, {}).get("outer", [])[:4], "top": ident.get(tid, {}).get("top", [])[:2]})
    rows.sort(key=lambda r: -(r["cores"] + r["ready"]))
    groups = {}
    for r in rows:
        key = r["role"] or r["label"].rstrip("0123456789 ")
        g = groups.setdefault(key, {"group": key, "threads": 0, "cores": 0.0, "ready_max": 0.0, "ready_sum": 0.0, "in_over": 0.0})
        g["threads"] += 1
        g["in_over"] = round(g["in_over"] + r["in_over"], 3)
        g["cores"] = round(g["cores"] + r["cores"], 3)
        g["ready_max"] = max(g["ready_max"], r["ready"])
        g["ready_sum"] = round(g["ready_sum"] + r["ready"], 4)
    game_hi = hist_stats(merged(seconds, "game_hist_hi"), cpus)
    # I-2: the frame-critical roles, and the serving thread's for comparison.
    watched = {}
    for r in rows:
        if r["critical"] or r["role"] == SERVING_ROLE:
            c = watched.setdefault(r["role"], {"critical": r["critical"], "threads": 0, "ready": 0.0, "running": 0.0, "cores": 0.0})
            c["threads"] += 1
            c["ready"] = max(c["ready"], r["ready"])
            c["running"] = max(c["running"], r["running"])
            c["cores"] = round(c["cores"] + r["cores"], 3)
    sched = {
        "cpus": cpus,
        "i1": {"runnable_mean": game_hi["mean"], "runnable_p95": game_hi["p95"], "worst_second_p95": worst_p95,
               "over_share": game_hi["over_cpus"]},
        "i2": watched,
        "top": [{k: r[k] for k in ("label", "cores", "running", "ready", "priority")} for r in rows[:5]],
    }
    return {"groups": sorted(groups.values(), key=lambda g: -g["cores"]), "wall_s": round(wall, 1), "samples": samples,
            "machine": hist_stats(merged(seconds, "hist"), cpus), "machine_hi": hist_stats(merged(seconds, "hist_hi"), cpus),
            "game": hist_stats(merged(seconds, "game_hist"), cpus), "game_cores": round(sum(r["cores"] for r in rows), 2),
            "sched": sched, "threads": rows}


def inventory_check(summary):
    """I-3 over a whole recording: CS threads with CPU that match no inventory row, and busy threads nothing could identify."""
    busy = [r for r in summary["threads"] if r["cores"] >= I3_MIN_CORES]
    unknown = [{"label": r["label"], "cores": r["cores"], "start": r["start"], "creator": r["creator"][:2]} for r in busy
               if r["role"] is None and r["owner"] == "CS"]
    unidentified = [{"label": r["label"], "cores": r["cores"], "start": r["start"]} for r in busy if r["role"] is None and not r["identified"]]
    return {"min_cores": I3_MIN_CORES, "unknown": unknown, "unidentified": unidentified}


def segments_of(seconds, run):
    """(name, seconds) per test mark when the run folder has the stall probe's table, else one segment, "all"."""
    marks = marks_from_run(run) if run else []
    if not marks:
        return [("all", seconds)]
    out = []
    bounds = marks + [(1 << 62, "end")]
    for (start, name), (stop, _) in zip(bounds, bounds[1:]):
        inside = [s for s in seconds if s["start_ns"] >= start and s["t_ns"] <= stop]
        if inside:
            out.append((name, inside))
    return out


def build_report(census, run=None, roles_path=ROLES_PATH):
    """The report: per segment its summary with the invariant's numbers ("sched"), and I-3 over the whole recording."""
    header, threads, seconds, ident, end = load(census)
    roles = load_roles(roles_path)
    out = {"cpus": header["cpus"], "affinity": header.get("affinity", 0), "sampler": end, "segments": {}}
    for name, secs in segments_of(seconds, run):
        out["segments"][name] = summarize(secs, threads, ident, segment_cpus(secs, header), roles)
    whole = summarize(seconds, threads, ident, segment_cpus(seconds, header), roles) if seconds else {"threads": []}
    out["i3"] = inventory_check(whole)
    return out


def report(args):
    out = build_report(args.census, args.run)
    for name, summary in out["segments"].items():
        cpus = summary["sched"]["cpus"]
        m, h, g, i1 = summary["machine"], summary["machine_hi"], summary["game"], summary["sched"]["i1"]
        print(f"== {name}: {summary['wall_s']} s, {summary['samples']} samples; {cpus} CPUs")
        print(f"   machine runnable mean {m['mean']}, p95 {m['p95']}, over {cpus} in {m['over_cpus'] * 100:.1f}% of samples; "
              f"at priority 8+: mean {h['mean']}, p95 {h['p95']}, over in {h['over_cpus'] * 100:.1f}%")
        print(f"   game runnable mean {g['mean']}, p95 {g['p95']}; game CPU {summary['game_cores']} cores")
        print(f"   I-1 (normal priority and above): mean {i1['runnable_mean']}, p95 {i1['runnable_p95']}, worst second's p95 "
              f"{i1['worst_second_p95']}, over {cpus} in {i1['over_share'] * 100:.1f}%")
        print("   I-2 ready: " + ", ".join(f"{role} {c['ready'] * 100:.1f}%" for role, c in summary["sched"]["i2"].items()))
        # "runnable when over": how many of the role's threads were runnable, on average, in the samples where I-1 was over the CPUs.
        print(f"   by role: {'threads':>7} {'cores':>6} {'ready (sum of shares)':>21} {'max ready%':>10} {'runnable when over':>18}")
        for grp in summary["groups"][: args.top]:
            if grp["cores"] >= 0.005 or grp["ready_sum"] >= 0.005:
                print(f"   {grp['threads']:16d} {grp['cores']:6.2f} {grp['ready_sum']:21.3f} {grp['ready_max'] * 100:10.1f} {grp.get('in_over', 0.0):18.2f}  {grp['group']}")
        print(f"   {'cores':>6} {'run%':>5} {'ready%':>6} {'cs/s':>6} {'pri':>3}  thread")
        for r in summary["threads"][: args.top]:
            print(f"   {r['cores']:6.3f} {r['running'] * 100:5.1f} {r['ready'] * 100:6.1f} {r['switches_s']:6d} {r['priority']:3d}  "
                  f"{r['tid']:>6} {r['label'][:110]}")
    i3 = out["i3"]
    print(f"I-3: {len(i3['unknown'])} CS threads outside the inventory" + "".join(f"\n   {u['cores']:.3f} {u['label']}" for u in i3["unknown"]))
    if i3["unidentified"]:
        print(f"   {len(i3['unidentified'])} busy threads not identified: " + ", ".join(u["label"] for u in i3["unidentified"]))
    if out["sampler"]:
        print(f"sampler CPU {out['sampler']['sampler_cpu_s']:.1f} s over {out['sampler']['wall_s']:.0f} s")
    if args.json:
        Path(args.json).write_text(json.dumps(out, indent=1))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    r = sub.add_parser("record")
    r.add_argument("out")
    r.add_argument("--exe", default="SkyrimSE.exe")
    r.add_argument("--interval-ms", type=float, default=40.0)
    r.add_argument("--wait-s", type=float, default=900.0)
    r.add_argument("--identify-at-s", type=float, default=90.0)
    r.add_argument("--affinity", type=int, default=0)
    r.add_argument("--max-s", type=float, default=0.0)
    r.add_argument("--pid", type=int, default=0, help="the game's process (else the first one named --exe)")
    i = sub.add_parser("identify")
    i.add_argument("pid", type=int)
    i.add_argument("out")
    i.add_argument("tids", nargs="*", type=int)
    p = sub.add_parser("report")
    p.add_argument("census")
    p.add_argument("--run")
    p.add_argument("--top", type=int, default=40)
    p.add_argument("--json")
    args = ap.parse_args()
    if args.cmd == "record":
        record(args)
    elif args.cmd == "identify":
        snap = Snapshot()
        _, _, game, _ = snap.runnable(args.pid, os.getpid())
        live = [int(t) for t in game["tid"]] if game is not None else []
        found = identify(args.pid, [t for t in live if not args.tids or t in args.tids])
        Path(args.out).write_text(json.dumps(found))
    else:
        report(args)


if __name__ == "__main__":
    main()
