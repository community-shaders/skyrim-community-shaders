"""expect.holders: the holder table's census (the holders-json step, CommunityShaders-Holders-<n>.json) against a config's limits.

The game writes one census per holders-json step: a row per holder of object lifetimes, with what its holds are bound to
(Frame, Load, World, Record, Process), its items and bytes, counted on the holder's own thread side
(docs/development/lifetimes.md). The checks read one census of the run, the last unless `at` names another:

- world_zero: every World-bound row reads zero, as it must once a world ended (a run that quits to the main menu).
- max_items, max_bytes: { "<row>" = n }. A row named here is held to its limit instead of to zero, so a config states what a
  World row may keep at its menu, and why, in a comment beside it.
- at: the census world_zero and the limits read, counting from 1 (default: the last), for a run that enters a world again after
  its menu census.
- steady: a Process-bound row's items and bytes may not grow between the second census and the last one: a cycle of loads
  or resizes ends where it started. A row whose census names why it `varies` (an allocator's layout, a time window) is skipped.
- menus, menu_growth: menus lists the censuses taken at the main menu after the same world, counting from 1; menu_growth is
  { "<row>" = percent }. Each named row's items at a later menu census may exceed the first one's by at most that percent: what a
  world left behind is let go before the next trip, instead of piling up a world a trip.

A run that wrote no census fails when the config expects one.
"""

import json
import re
from pathlib import Path

EXPECT_FIELDS = {"world_zero": bool, "steady": bool, "max_items": dict, "max_bytes": dict, "at": int, "menus": list,
                 "menu_growth": dict}
CENSUS = re.compile(r"^CommunityShaders-Holders-(\d+)\.json$")


def check_expect(expect):
    """expect.holders' fields and types; returns the error text, or ''."""
    if not isinstance(expect, dict):
        return f"expect.holders must be a table, not {expect!r}"
    for key, value in expect.items():
        want = EXPECT_FIELDS.get(key)
        if want is None:
            return f"unknown key 'expect.holders.{key}' (known: {', '.join(EXPECT_FIELDS)})"
        if want is int and (isinstance(value, bool) or not isinstance(value, int) or value < 1):
            return f"expect.holders.{key} takes a census number of at least 1, not {value!r}"
        if want is bool and not isinstance(value, bool):
            return f"expect.holders.{key} takes true or false, not {value!r}"
        if want is list and (not isinstance(value, list) or len(value) < 2
                             or any(isinstance(n, bool) or not isinstance(n, int) or n < 1 for n in value)):
            return f"expect.holders.{key} takes a list of at least two census numbers, not {value!r}"
        if want is dict:
            if not isinstance(value, dict):
                return f"expect.holders.{key} takes a table of row names to numbers, not {value!r}"
            for row, limit in value.items():
                if isinstance(limit, bool) or not isinstance(limit, int) or limit < 0:
                    return f"expect.holders.{key}.{row} takes a whole number of at least 0, not {limit!r}"
    return ""


def censuses(run_dir):
    """The run's censuses in the order they were written: (number, path)."""
    found = []
    for path in Path(run_dir).glob("CommunityShaders-Holders-*.json"):
        match = CENSUS.match(path.name)
        if match:
            found.append((int(match[1]), path))
    return sorted(found)


def load(path):
    rows = json.loads(Path(path).read_text(encoding="utf-8")).get("rows", [])
    return {row["name"]: row for row in rows}


def evaluate(expect, dumps):
    """The failures of expect against the census dumps (each a {name: row} map, oldest first)."""
    failures = []
    if not dumps:
        return ["holders: the run wrote no holder census (add a holders-json step)"]
    at = expect.get("at")
    if at is not None and at > len(dumps):
        return [f"holders: at = {at} names a census the run did not write (it wrote {len(dumps)})"]
    last = dumps[at - 1] if at else dumps[-1]
    max_items = expect.get("max_items", {})
    max_bytes = expect.get("max_bytes", {})
    for name in list(max_items) + list(max_bytes):
        if name not in last:
            failures.append(f"holders: no row named {name}")
    if expect.get("world_zero"):
        held = [f"{name} {row['items']}" for name, row in sorted(last.items())
                if row.get("bound") == "World" and row.get("items", 0) and name not in max_items]
        if held:
            failures.append(f"holders: World rows held after the world's end: {', '.join(held)}")
    for name, limit in max_items.items():
        if name in last and last[name].get("items", 0) > limit:
            failures.append(f"holders: {name} holds {last[name]['items']} items, more than {limit}")
    for name, limit in max_bytes.items():
        if name in last and last[name].get("bytes", 0) > limit:
            failures.append(f"holders: {name} holds {last[name]['bytes']} bytes, more than {limit}")
    menus = expect.get("menus", [])
    growth = expect.get("menu_growth", {})
    if bool(menus) != bool(growth):
        failures.append("holders: menus and menu_growth go together")
    elif menus:
        if max(menus) > len(dumps):
            failures.append(f"holders: menus names a census the run did not write (it wrote {len(dumps)})")
        else:
            first = dumps[menus[0] - 1]
            for name, percent in growth.items():
                if name not in first:
                    failures.append(f"holders: no row named {name}")
                    continue
                base = first[name].get("items", 0)
                for number in menus[1:]:
                    items = dumps[number - 1].get(name, {}).get("items", 0)
                    if items > base * (100 + percent) / 100:
                        failures.append(f"holders: {name} grew from {base} items at menu census {menus[0]} to {items} at census {number}, "
                                        f"more than {percent}%")
    if expect.get("steady"):
        if len(dumps) < 3:
            failures.append(f"holders: steady needs at least three censuses, the run wrote {len(dumps)}")
        else:
            second, final = dumps[1], dumps[-1]
            grown = []
            for name, row in sorted(final.items()):
                if row.get("bound") != "Process" or row.get("varies") or name not in second:
                    continue
                before = second[name]
                if row.get("items", 0) > before.get("items", 0) or row.get("bytes", 0) > before.get("bytes", 0):
                    grown.append(f"{name} {before.get('items', 0)}->{row.get('items', 0)} items, "
                                 f"{before.get('bytes', 0)}->{row.get('bytes', 0)} bytes")
            if grown:
                failures.append(f"holders: Process rows grew between the second census and the last: {'; '.join(grown)}")
    return failures


def check_run(harness, run_dir):
    """expect.holders against the run's censuses. "failures" is empty when it held."""
    expect = dict(harness.get("holders") or {})
    if not expect:
        return {"checked": False, "failures": []}
    found = censuses(run_dir)
    try:
        dumps = [load(path) for _, path in found]
    except (OSError, ValueError, KeyError) as error:
        return {"checked": True, "failures": [f"holders: a census could not be read: {error}"]}
    failures = evaluate(expect, dumps)
    return {"checked": True, "censuses": len(dumps), "failures": failures}


def text(result):
    if not result or not result.get("checked"):
        return ""
    return f"holders: {result.get('censuses', 0)} censuses, {len(result['failures'])} failures"
