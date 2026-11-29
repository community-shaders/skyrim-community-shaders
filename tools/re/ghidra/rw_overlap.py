# Per update: does DCLF's sampling job (sample_in..sample_out) overlap the engine's animation/movement frame jobs?
import sys, csv, collections, statistics
run = sys.argv[1]
hdr = next(csv.reader(open(run + "/stall-updates.csv")))
names = hdr[12:]
slot = {n: i for i, n in enumerate(names)}
want = {k: slot[k] for k in names if k.startswith("job ")}
inv = {v: k for k, v in want.items()}
updates = []
cur = collections.defaultdict(list)
main = None
for row in csv.DictReader(open(run + "/stall-hops.csv")):
    hop = row["hop"]; t = int(row["ns"])
    if hop == "update_end":
        if main is None: main = row["thread"]
        if row["thread"] == main:
            updates.append(cur); cur = collections.defaultdict(list)
        continue
    if hop == "job_end":
        n = inv.get(int(float(row["value"])))
        if n: cur[n].append(t)
    elif hop == "stage":
        cur["stage%d" % int(float(row["value"]))].append(t)
    else:
        cur[hop].append(t)
watch = ["job 2: Player animation", "job 2: Actor animation", "job 2: Ragdoll animation", "job 2: Actor movement", "job 2: Combat and magic",
         "job 2: VM update", "job 3: UI", "job 3: Process lists", "job 3: Update low list helper 1", "job 3: Quest for events", "job 3: Script clear",
         "job 3: Cell animations", "job 5: Animated cell object update", "job 5: Non render-safe AI", "job 4: Havok reset", "job 4: Particles"]
n = 0; before = collections.Counter(); after_end = collections.Counter(); lag = collections.defaultdict(list)
for u in updates:
    if not u["sample_in"] or not u["capture"]: continue
    n += 1
    si, so, cap = u["sample_in"][0], u["sample_out"][0] if u["sample_out"] else None, u["capture"][0]
    for w in watch:
        for e in u.get(w, []):
            if e > cap:
                after_end[w] += 1  # the job ended after the capture
                if e > si: before[w] += 1  # ... and after the sampling job started
                lag[w].append((e - si) / 1e6)
                break
print(run.split("\\")[-1].split("/")[-1], "updates with a sampling job:", n)
print(f"{'job':40s} {'ends after capture':>20s} {'ends after sample_in':>22s} {'p50 ms after sample_in':>24s}")
for w in watch:
    l = sorted(lag[w]); p = l[len(l)//2] if l else float('nan')
    print(f"{w:40s} {after_end[w]:>10d} ({100*after_end[w]/max(n,1):5.1f}%) {before[w]:>10d} ({100*before[w]/max(n,1):5.1f}%) {p:>12.3f}")
