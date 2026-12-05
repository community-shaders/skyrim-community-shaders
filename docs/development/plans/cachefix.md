# cachefix: lab runs recompiling shaders ("artifact invalid")

Lead: cachefix, branch `fix/shader-cache-invalid` (ORGModuleServices branch of the same name), base 8f0a4e221 (decision 433).

## Symptom

Every lab run compiled shaders again. Store summaries showed the misses as "artifact invalid" with clean variant
records: "1175 requests: 748 hits, 41 absorbed, 386 compiled ... 0 no record, 0 root changed, 0 dependency changed,
427 artifact invalid".

## What the caches held

An offline reader of the store's index and packs (parses `index.a`/`index.b`, replays the startup pack scan, checks
every entry's record header) on the lab caches, 2026-12-04 23:00:

| cache | finding |
| --- | --- |
| `ShaderCaches\dir4` (gen 28) | pack `664`: index end 67,100,798, file 59,956,968. 518 entries past the file's end, 2,153 variants on them. Pack `665` (the next one) present and whole. |
| `ShaderCache` (the first shared cache, before per-stage caches) | the same shape: pack `65d` index end 67,021,534, file 30,756,683; `65e` new and whole. |
| `ShaderCaches\splitfeat`, slot copies | packs consistent, but about 30,000 built variant records whose compile key has no artifact in the table and no record in any pack (left by earlier losses of the same kind; nothing removed them). |

Every record in every pack was in the table and every header matched, so it was not a format mixup, compaction, or a
damaged record. The pattern is always the same: the pack that was active when a run started is short in the shared
cache, while the index (from the same run) points past its end and the pack the run rolled over to is whole.

## Cause

`lab.mirror` decided which files changed from the folder listing (`os.scandir` entry size and time). Windows updates a
file's listing entry only when its last handle closes. A game appends to the active pack through a handle it keeps open
for its whole life. When the merge ran while that handle was still open, the listing still showed the pack's old size and
time, equal to the shared copy's (copy2 keeps times), so the pack was skipped, while the index (closed after each save)
and the new pack were copied. The next start dropped every entry past the pack's real end ("artifact invalid" for their
variants), compiled them again into the same active pack, and the next merge lost them again.

The handle was still open because "the game is gone" was judged by `GetExitCodeProcess`: a process told to end reports its
exit code at once and is then torn down with its handles open (the old merge rule already noted that a self-terminating
game's teardown can outlast `EXIT_WAIT_S`). `tests/test_lab.py::test_merge_copies_a_pack_appended_through_an_open_handle`
reproduces it: it fails with listing stats and passes with the fix. A two-process probe (overlapped writes, like
`PackFile`) showed the listing at the copy's old size and time while the writer lived, and right once it was killed.

The variant records then stayed forever: the store dropped lost artifact entries at startup but kept the variant
records that pointed at them.

## Fix

- cs-test `lab.mirror(..., exact=True)` for the shader cache (seed, prepare, merge): sizes and times come from each file
  (`os.stat`), not the listing. Mod mirrors keep the fast listing.
- cs-test `procs.alive` waits on the process object (SYNCHRONIZE) instead of the exit code, and `pids_of` lists only live
  processes. The runner waits up to 60 s for the slot's game to be gone before the merge; a game still there keeps nothing.
- ORGModuleServices store: startup removes built variant records whose artifact is gone (logged as "orphan variants
  removed"), and the open line reports entries lost because their pack is gone or short ("lost"). `ReadArtifact` misses
  are counted by reason, and the summary prints them when there are any ("Invalid: N no entry, N other format, N pack
  missing, N record check, N decode").
- Keeping a stopped run's cache (72cd0e8cb) is safe with these: the store tolerates a killed writer (two index copies,
  torn tails, the index never names unwritten bytes); what was unsafe was copying while the dying game held its files.

## Evidence

Stage `cachefix` (this branch, run with this branch's cs-test), boot runs on slot 0. Before each run after the first the
slot's cache state was reset so it took the stage's shared copy (the path that lost packs before).

| run | store open | compiled (shader compilation / DCLF derived / second compilation) |
| --- | --- | --- |
| cf-v1 native-vulkan | 29,820 orphan variants removed (from splitfeat's seed), 0 lost | 0 / 0 / 1 (an old orphan) |
| cf-v2 native-vulkan | 0 lost, 0 orphans | 0 / 0 / 0 |
| cf-d1 native-d3d12 | 0 lost | 255 / 423 / 1632 (D3D12 shaders stale on this stage, "dependency changed") |
| cf-v3 native-vulkan | 0 lost | 0 / 0 / 0 |
| cf-d2 native-d3d12 | 0 lost | 0 / 0 / 0 |

After the runs the offline reader finds the shared `cachefix` cache whole: every pack at least as long as the index says,
no orphan variants. ORGShaderStoreTests pass (new checks: lost pack counted, orphan record removed, miss reported as
"no record"); cs-test unit tests pass (191).

The other stage caches (dir4: pack 664 short) lose those entries once at their next open and compile them once.

## What is left

- Parallel runs on one stage: the first to finish puts its cache back, the others' work is dropped ("not kept"), so their
  shaders compile again next time (as "no record" or "dependency changed", not "artifact invalid"). A store-level import
  of a rejected slot's packs would keep it.
