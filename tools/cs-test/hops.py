"""Reads the stall probe's look hops (CS_STALL_PROBE=1, src/StallProbe.h) from a run folder.

Usage: hops.py <run folder> [--verbose N]

For each "look" step (stall-looks.csv: a look-vector step is logged at its input poll, an angle step at the PlayerCharacter::Update
it went into), counts the player updates (PlayerCharacter::Update starts) from the step to:
- the first movement-agent call that read a non-zero look vector, and the rotation speed it wrote;
- the first hop whose player yaw moved by half the step or more, and which hop that was;
- the first camera capture whose camera yaw moved by half the step or more.
It prints one line per step and the medians per kind, and with --verbose N the hop timeline of the first N steps.
"""
import argparse
import csv
import math
import statistics
from pathlib import Path

YAW_PER_COUNT = 0.00025


def wrap(a):
    return (a + math.pi) % (2 * math.pi) - math.pi


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("run")
    ap.add_argument("--verbose", type=int, default=0)
    args = ap.parse_args()
    folder = Path(args.run)
    hops = []
    with open(folder / "stall-hops.csv", newline="") as f:
        for r in csv.DictReader(f):
            hops.append((int(r["ns"]), int(r["thread"]), r["hop"], float(r["yaw"]), float(r["value"])))
    hops.sort()
    looks = []
    with open(folder / "stall-looks.csv", newline="") as f:
        for r in csv.DictReader(f):
            looks.append((int(r["poll_ns"]), int(r["counts"])))
    looks.sort()
    if not hops:
        print("no hops")
        return
    main_thread = next(h[1] for h in hops if h[2] == "player_in")
    threads = {}
    for h in hops:
        threads.setdefault(h[2], set()).add(h[1])
    print("hop threads:", {k: sorted(("main" if t == main_thread else str(t)) for t in v) for k, v in threads.items()})

    # An angle step is logged inside its PlayerCharacter::Update, right before that call's player_in hop.
    results = {"look": [], "angle": []}
    verbose_left = args.verbose
    for step_ns, counts in looks:
        i = next((k for k, h in enumerate(hops) if h[0] >= step_ns), None)
        if i is None:
            continue
        nxt = hops[i]
        kind = "angle" if nxt[2] == "player_in" and nxt[0] - step_ns < 200_000 else "look"
        amount = counts * YAW_PER_COUNT
        # The yaw and camera yaw just before the step.
        yaw0 = next((h[3] for h in reversed(hops[:i]) if h[2] != "capture"), nxt[3])
        cam0 = next((h[4] for h in reversed(hops[:i]) if h[2] == "capture"), None)
        if kind == "angle":
            yaw0 -= amount  # the step went in before the player_in hop logged the yaw
        updates = 0
        agent = None
        yaw_at = None
        cam_at = None
        timeline = []
        for h in hops[i:]:
            ns, thread, hop, yaw, value = h
            if hop == "player_in":
                updates += 1
            if updates > 4:
                break
            rel = (ns - step_ns) / 1e6
            timeline.append(f"  {rel:7.2f} ms  u{updates}  {'main' if thread == main_thread else thread:>6}  {hop:12s}"
                            f"  yaw {wrap(yaw - yaw0):+.4f}  value {value:+.4f}")
            if agent is None and hop == "agent_in" and abs(value) > 1e-6:
                agent = (updates, rel, value)
            if agent is not None and len(agent) == 3 and hop == "agent_out" and agent[0] == updates:
                agent = agent + (value,)
            if yaw_at is None and abs(wrap(yaw - yaw0)) >= abs(amount) / 2:
                yaw_at = (updates, rel, hop)
            if cam_at is None and hop == "capture" and cam0 is not None and abs(wrap(value - cam0)) >= abs(amount) / 2:
                cam_at = (updates, rel)
        results[kind].append((agent, yaw_at, cam_at))
        print(f"{kind:5s} step {counts:+d} at {step_ns / 1e9:10.3f} s: agent read {agent}  yaw moved {yaw_at}  camera moved {cam_at}")
        if verbose_left > 0:
            verbose_left -= 1
            print("\n".join(timeline))

    for kind, rows in results.items():
        if not rows:
            continue
        print(f"\n{kind} steps: {len(rows)}")
        for name, idx in (("agent read", 0), ("yaw moved", 1), ("camera moved", 2)):
            got = [r[idx] for r in rows if r[idx] is not None]
            if not got:
                print(f"  {name}: never")
                continue
            ups = [g[0] for g in got]
            ms = [g[1] for g in got]
            extra = ""
            if idx == 1:
                extra = "  at " + ", ".join(sorted({g[2] for g in got}))
            print(f"  {name}: {len(got)}/{len(rows)}  update {statistics.median(ups):.0f} (min {min(ups)}, max {max(ups)})"
                  f"  {statistics.median(ms):.1f} ms after the step{extra}")


if __name__ == "__main__":
    main()
