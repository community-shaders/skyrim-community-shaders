import sys, csv, collections
run = sys.argv[1]
hdr = next(csv.reader(open(run + "/stall-updates.csv"))); names = hdr[12:]
inv = {i: n for i, n in enumerate(names) if n.startswith("job ")}
l3 = {n for n in inv.values() if n.startswith("job 2:")}
l4 = {"job 3: Quest for events", "job 3: UI", "job 3: Process lists", "job 3: Update low list helper 1", "job 3: Script clear"}
updates = []; cur = collections.defaultdict(list); main = None
for row in csv.DictReader(open(run + "/stall-hops.csv")):
    hop = row["hop"]; t = int(row["ns"])
    if hop == "update_end":
        main = main or row["thread"]
        if row["thread"] == main: updates.append(cur); cur = collections.defaultdict(list)
        continue
    if hop == "job_end":
        n = inv.get(int(float(row["value"])))
        if n: cur[n].append(t)
    elif hop == "stage": cur["stage%d" % int(float(row["value"]))].append(t)
    else: cur[hop].append(t)
def pct(l, p): l = sorted(l); return l[min(len(l)-1, int(p*len(l)))] if l else float("nan")
d3, d4, ds, dw = [], [], [], []
for u in updates:
    if not u["capture"] or not u["sample_in"] or not u["sample_out"]: continue
    cap = u["capture"][0]
    e3 = [max(v) for k, v in u.items() if k in l3 and v]; e4 = [max(v) for k, v in u.items() if k in l4 and v]
    if not e3 or not e4: continue
    d3.append((max(e3) - cap) / 1e6); d4.append((max(e4) - cap) / 1e6); ds.append((u["sample_in"][0] - cap) / 1e6)
    dw.append((u["sample_out"][0] - cap) / 1e6)
print(run.split("/")[-1][-14:], "n", len(d3))
for name, l in [("list 3 end - capture", d3), ("list 4 pre-shadow end - capture", d4), ("sample start - capture", ds), ("sample end (close waits) - capture", dw)]:
    print(f"  {name:34s} p10 {pct(l,.1):6.2f}  p50 {pct(l,.5):6.2f}  p90 {pct(l,.9):6.2f}  p99 {pct(l,.99):6.2f} ms")
print("  list 4 pre-shadow ends after sampling start:", sum(1 for a, b in zip(d4, ds) if a > b), "of", len(d4))
