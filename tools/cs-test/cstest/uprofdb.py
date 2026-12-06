"""Reads an AMD uProf session's databases (DuckDB, after `AMDuProfCLI translate`) into per-thread self and inclusive times.

uProf's own report gives inclusive times only for the whole process and annotates every listed function's source, which is slow.
The databases hold every sample with its thread and call-graph node, so one thread's call tree comes straight from them:

- cpu.db UnifiedSampleSeries: one row per sampled (window, thread, function, call-graph node), its event columns the sample's
  weight (CPU_TIME: samples of the timer interval; IBS and PMC configs: their own events).
- callstack.db CallGraphNode: the call graph's nodes, each with its parent and function. A sample's node is its innermost frame;
  its parents up to node 0 are the stack.
- cpu.db Function, Module, ModuleInstance: names. An unresolved function is shown as module!+rva.

The schema is uProf 6.0's and not documented as stable: check() names what is missing when a newer uProf changes it.

Usage: python -m cstest.uprofdb <session folder> <thread id> [focus substring ...]
"""

import collections
import os
import re
import sys
from pathlib import Path

REQUIRED = {
    "cpu": {"UnifiedSampleSeries": {"threadId", "functionId", "cgNodeId", "windowId"}, "Function": {"id", "name", "moduleId"},
            "Module": {"id", "path"}},
    "callstack": {"CallGraphNode": {"nodeId", "parentNodeId", "functionId"}},
}


class SessionError(Exception):
    pass


def connect(session):
    """A DuckDB connection to the session's cpu.db with callstack.db and session.db attached as cs and ss."""
    try:
        import duckdb
    except ImportError as error:
        raise SessionError("the duckdb module is missing: python -m pip install duckdb") from error
    session = Path(session)
    if not (session / "cpu.db").exists():
        raise SessionError(f"no cpu.db in {session}: run AMDuProfCLI translate -i {session} first")
    con = duckdb.connect(str(session / "cpu.db"), read_only=True)
    for name, alias in (("callstack.db", "cs"), ("session.db", "ss")):
        if (session / name).exists():
            con.execute(f"attach if not exists '{session / name}' as {alias} (read_only)")
    return con


def check(con):
    """Raises SessionError naming the tables and columns of REQUIRED that the session lacks."""
    missing = []
    for db, tables in REQUIRED.items():
        schema = "main" if db == "cpu" else "cs"
        for table, columns in tables.items():
            found = {r[0] for r in con.execute(
                "select column_name from information_schema.columns where table_catalog = ? and table_name = ?",
                [db if db == "cpu" else "cs", table]).fetchall()}
            if not found:
                missing.append(f"{schema}.{table}")
            elif columns - found:
                missing.append(f"{schema}.{table}({', '.join(sorted(columns - found))})")
    if missing:
        raise SessionError(f"the session's schema lacks {', '.join(missing)} (a uProf other than 6.0?)")


def event_columns(con):
    """The sample table's event columns and their names: [(column, name)]. Names come from session.db when it is attached."""
    columns = [r[0] for r in con.execute("select column_name from information_schema.columns where table_catalog = 'cpu' and "
                                         "table_name = 'UnifiedSampleSeries' and column_name like 'event#%'").fetchall()]
    names = {}
    try:
        names = dict(con.execute("select columnName, name from ss.EventColumns").fetchall())
    except Exception:  # noqa: BLE001 - session.db is optional
        pass
    return [(c, names.get(c, c)) for c in columns]


# The column a thread's times are weighed by, by event name, first found: CPU time for time-based configs, every sampled op for IBS.
WEIGHTS = ("CPU_TIME", "IBS_ALL_OPS")


def weight_column(con):
    """The event column to weigh samples by: (column, name)."""
    columns = event_columns(con)
    if not columns:
        raise SessionError("the session has no event columns")
    by_name = {name: column for column, name in columns}
    for name in WEIGHTS:
        if name in by_name:
            return by_name[name], name
    return columns[0]


def timer_interval_ms(con):
    """The timer interval of a time-based session in ms (CPU_TIME samples are this long), or None."""
    try:
        row = con.execute("select timerInterval from ss.CollectionConfig").fetchone()
        return float(row[0]) if row and row[0] else None
    except Exception:  # noqa: BLE001
        return None


def pauses(con):
    """Paused stretches (amdProfilePause to amdProfileResume, and before the first resume of a collection started paused) as
    (start ns, end ns), and the collection's (start ns, end ns)."""
    try:
        paused = con.execute("select startNs, endNs from ss.ProfilePauses order by 1").fetchall()
        schedule = con.execute("select startNs, endNs from ss.Schedule").fetchone()
        return paused, schedule
    except Exception:  # noqa: BLE001
        return [], None


class Names(dict):
    """Function id -> display name. An id the Function table lacks is unresolved: uProf makes it (module id << 32) | RVA, shown as
    module!+rva."""

    def __init__(self, modules):
        super().__init__()
        self.modules = modules

    def __missing__(self, fid):
        return f"{self.modules.get(fid >> 32, '?')}!+{fid & 0xFFFFFFFF:#x}"

    def get(self, fid, default=None):
        return self[fid]


def names(con):
    """Function id -> display name (Names), and module id -> file name."""
    modules = {mid: os.path.basename(path or "") for mid, path in con.execute("select id, path from Module").fetchall()}
    result = Names(modules)
    for fid, name, mid in con.execute("select id, name, moduleId from Function").fetchall():
        result[fid] = name or f"{modules.get(mid, '?')}!{fid:#x}"
    return result, modules


class Thread:
    """One thread's samples as a call tree. Weights are in the event's unit (CPU_TIME: samples)."""

    def __init__(self, tid, column):
        self.tid = tid
        self.column = column
        self.total = 0.0
        self.self = collections.Counter()
        self.inclusive = collections.Counter()
        # path (function names from the outermost frame) -> [inclusive, self]
        self.tree = collections.defaultdict(lambda: [0.0, 0.0])
        self.unwound = 0.0  # weight of samples that carried a stack


def load_thread(con, tid, column=None):
    """One thread's call tree from the session. column: the event column to weigh by (default: the first)."""
    check(con)
    column = column or weight_column(con)[0]
    function_names, modules = names(con)
    nodes = {nid: (parent, fid) for nid, parent, fid in con.execute("select nodeId, parentNodeId, functionId from cs.CallGraphNode").fetchall()}
    rows = con.execute(f'select functionId, moduleId, moduleRVA, cgNodeId, sum("{column}") from UnifiedSampleSeries where threadId = ? '
                       f"group by 1, 2, 3, 4", [tid]).fetchall()
    thread = Thread(tid, column)
    stacks = {}

    def stack(node):
        """The node's frames from the outermost, as names."""
        if node in stacks:
            return stacks[node]
        frames = []
        seen = set()
        while node and node in nodes and node not in seen:
            seen.add(node)
            parent, fid = nodes[node]
            frames.append(function_names[fid])
            node = parent
        frames.reverse()
        stacks[node] = frames
        return frames

    for fid, mid, rva, node, weight in rows:
        if not weight:
            continue
        leaf = function_names[fid] if fid in function_names or fid >> 32 else f"{modules.get(mid, '?')}!+{rva:#x}"
        thread.total += weight
        thread.self[leaf] += weight
        frames = stack(node) if node else []
        if frames:
            thread.unwound += weight
            # The node chain ends at the sampled function; a chain that does not is completed with it.
            if frames[-1] != leaf:
                frames = frames + [leaf]
        else:
            frames = [leaf]
        for name in set(frames):
            thread.inclusive[name] += weight
        for depth in range(1, len(frames) + 1):
            thread.tree[tuple(frames[:depth])][0] += weight
        thread.tree[tuple(frames)][1] += weight
    if not thread.total:
        raise SessionError(f"no samples for thread {tid}")
    return thread


def threads(con, column=None):
    """Every thread's total weight: [(tid, weight)], heaviest first."""
    column = column or weight_column(con)[0]
    return con.execute(f'select threadId, sum("{column}") from UnifiedSampleSeries group by 1 order by 2 desc').fetchall()


def focus(thread, needle):
    """Every call path through a function whose name contains needle, merged at its outermost occurrence on each path:
    {subpath from that function: [inclusive, self]}."""
    merged = collections.defaultdict(lambda: [0.0, 0.0])
    for path, (inc, own) in thread.tree.items():
        at = next((i for i, name in enumerate(path) if needle in name), None)
        if at is None:
            continue
        # Tree nodes with different prefixes hold different samples, so their sums add. Cutting each path at the needle's
        # outermost frame keeps a recursive call from being counted again below itself.
        merged[path[at:]][0] += inc
        merged[path[at:]][1] += own
    return merged


def callers(thread, needle):
    """Who calls functions whose name contains needle: {caller: inclusive weight through it}."""
    result = collections.Counter()
    for path, (inc, own) in thread.tree.items():
        if own and any(needle in name for name in path):
            at = next(i for i, name in enumerate(path) if needle in name)
            result[path[at - 1] if at else "<root>"] += own
    return result


def owner(function):
    """A function's owner for the rollup: its module for unsymbolled code, else its outermost namespace or class."""
    if "!" in function and "(" not in function:
        return function.split("!")[0]
    name = re.sub(r"^(static |virtual )?((const |struct |class |enum |unsigned )*[\w:<>,\* &]+?[ \*&]+)?(?=[\w:`']+(::|\())", "", function)
    name = name.lstrip("`'")
    head = re.split(r"::|\(|<", name, maxsplit=1)[0]
    return head or function[:40]


# IBS op ratios a function: (heading, numerator event, denominator event, format). Counts are sampled ops, cycles are summed
# over them, so each ratio is the sampled ops' own: cycles an op, a share of the branches or loads.
IBS_RATIOS = (
    ("cyc/op", "IBS_TAG_TO_RETIRE_CYCLES", "IBS_ALL_OPS", "{:7.1f}"),
    ("br%", "IBS_BR", "IBS_ALL_OPS", "{:6.1%}"),
    ("misp%", "IBS_BR_MISP", "IBS_BR", "{:6.1%}"),
    ("ldst%", "IBS_LOAD_STORE", "IBS_ALL_OPS", "{:6.1%}"),
    ("dcmiss%", "IBS_L1_DC_MISS", "IBS_LOAD_STORE", "{:7.1%}"),
    ("misslat", "IBS_LD_L1_DC_MISS_LAT", "IBS_LD_L1_DC_MISS", "{:7.0f}"),
    ("dram", "IBS_LD_DRAM_HIT", None, "{:5.0f}"),
    ("lock", "IBS_LOCKED_OP", None, "{:5.0f}"),
)


def ibs_lines(con, tid, top):
    """Per-function IBS op ratios of one thread (its functions with the most sampled ops), or [] for a session without IBS ops."""
    by_name = {name: column for column, name in event_columns(con)}
    if "IBS_ALL_OPS" not in by_name:
        return []
    events = sorted({e for _, a, b, _ in IBS_RATIOS for e in (a, b) if e and e in by_name})
    function_names, modules = names(con)
    sums = ", ".join(f'sum("{by_name[e]}")' for e in events)
    rows = con.execute(f"select functionId, moduleId, min(moduleRVA), {sums} from UnifiedSampleSeries where threadId = ? group by 1, 2",
                       [tid]).fetchall()
    per = collections.defaultdict(collections.Counter)
    for fid, mid, rva, *values in rows:
        leaf = function_names[fid] if fid in function_names or fid >> 32 else f"{modules.get(mid, '?')}!+{rva:#x}"
        for event, value in zip(events, values):
            per[leaf][event] += value or 0
    total = sum(c["IBS_ALL_OPS"] for c in per.values()) or 1
    ratios = [r for r in IBS_RATIOS if r[1] in by_name and (r[2] is None or r[2] in by_name)]
    lines = ["", "-- IBS ops by function (sampled ops; cyc/op: tag to retire; misslat: L1 miss load latency in cycles)",
             f"{'ops':>7} {'%':>6}  " + " ".join(f"{h:>7}" for h, *_ in ratios) + "  function"]
    for name, c in sorted(per.items(), key=lambda kv: -kv[1]["IBS_ALL_OPS"])[:top]:
        cells = []
        for _, num, den, fmt in ratios:
            value = c[num] if den is None else (c[num] / c[den] if c[den] else None)
            cells.append(f"{'-':>7}" if value is None else f"{fmt.format(value):>7}")
        lines.append(f"{c['IBS_ALL_OPS']:7.0f} {c['IBS_ALL_OPS'] / total:6.1%}  " + " ".join(cells) + f"  {short(name)}")
    return lines


def tree_lines(tree, scale, unit, minimum, root=(), limit=None):
    """A tree {path: [inclusive, self]} as indented lines below root, children by inclusive weight; minimum in display units."""
    children = collections.defaultdict(list)
    for path in tree:
        if len(path) > len(root) and path[:len(root)] == root:
            children[path[:-1]].append(path)
    lines = []

    def walk(parent, depth):
        for path in sorted(children[parent], key=lambda p: -tree[p][0]):
            inc, own = tree[path][0] * scale, tree[path][1] * scale
            if inc < minimum:
                continue
            lines.append(f"{'  ' * depth}{inc:8.3f} ({own:7.3f}) {unit}  {short(path[-1])}")
            if limit and len(lines) >= limit:
                return
            walk(path, depth + 1)

    walk(root, 0)
    return lines


def short(name, width=160):
    return name if len(name) <= width else name[: width - 3] + "..."


def report(session, tid, focuses=(), seconds=None, frames=None, top=60, tree_min=None):
    """A text report of one thread: self and inclusive rankings, an owner rollup, IBS op ratios for IBS sessions, the call tree
    and each focus's merged subtree; and its numbers as a dict. CPU time is shown as ms a frame when frames is given, else ms a
    second of sampled time; other events as sampled counts (a frame when frames is given)."""
    con = connect(session)
    column, event = weight_column(con)
    thread = load_thread(con, tid, column)
    interval = timer_interval_ms(con) if event == "CPU_TIME" else None
    paused, schedule = pauses(con)
    sampled_s = None
    if schedule:
        sampled_s = max(0.0, (schedule[1] - schedule[0]) - sum(max(0, b - a) for a, b in paused)) / 1e9
    seconds = sampled_s or seconds
    if interval:
        weight_ms = interval
        if frames:
            scale, unit = weight_ms / frames, "ms/f"
        elif seconds:
            scale, unit = weight_ms / seconds, "ms/s"
        else:
            scale, unit = weight_ms, "ms"
    else:
        scale, unit = (1.0 / frames, "ops/f") if frames else (1.0, "ops")
    tree_min = tree_min if tree_min is not None else (0.01 if unit.startswith("ms") else 0.03 if frames else 2)
    head = f"thread {tid}: {thread.total:.0f} {event} samples"
    if interval:
        head += f" ({thread.total * interval:.1f} ms of CPU)"
    head += f", {thread.unwound / thread.total * 100:.0f}% with a call stack; weights in {unit}"
    if frames:
        head += f" over {frames} frames"
    if seconds:
        head += f" over {seconds:.2f} s sampled"
    lines = [head]
    if paused:
        lines.append(f"profiling paused {len(paused)} times: only the windows between are sampled (CS_UPROF_WINDOW)")
    lines += ["", "-- by owner (namespace, class or module), self"]
    owners = collections.Counter()
    for name, w in thread.self.items():
        owners[owner(name)] += w
    lines += [f"{w * scale:8.3f} {unit} {w / thread.total * 100:6.2f}%  {short(n)}" for n, w in owners.most_common(top // 2)]
    lines += ["", "-- self"]
    lines += [f"{w * scale:8.3f} {unit} {w / thread.total * 100:6.2f}%  {short(n)}" for n, w in thread.self.most_common(top)]
    lines += ["", "-- inclusive"]
    lines += [f"{w * scale:8.3f} {unit} {w / thread.total * 100:6.2f}%  {short(n)}" for n, w in thread.inclusive.most_common(top)]
    lines += ibs_lines(con, tid, top)
    for needle in focuses:
        merged = focus(thread, needle)
        lines += ["", f"-- focus '{needle}': every call path through it, merged at its outermost frame; inclusive (self)"]
        lines += tree_lines(merged, scale, unit, tree_min) or ["  (no samples)"]
        lines += ["", f"   callers of '{needle}' (self time below it, by immediate caller)"]
        lines += [f"  {w * scale:8.3f} {unit}  {short(c)}" for c, w in callers(thread, needle).most_common(15)]
    lines += ["", "-- call tree from the thread's root; inclusive (self)"]
    lines += tree_lines(thread.tree, scale, unit, tree_min * 5)
    numbers = {"thread": tid, "event": event, "unit": unit, "samples": thread.total, "frames": frames, "sampled_s": seconds,
               "paused": len(paused), "unwound": thread.unwound / thread.total,
               "self": [{"function": n, "value": w * scale} for n, w in thread.self.most_common(top)],
               "inclusive": [{"function": n, "value": w * scale} for n, w in thread.inclusive.most_common(top)]}
    return "\n".join(lines) + "\n", numbers


if __name__ == "__main__":
    if len(sys.argv) < 3:
        print(__doc__)
        sys.exit(2)
    text, _ = report(sys.argv[1], int(sys.argv[2]), sys.argv[3:])
    sys.stdout.write(text)
