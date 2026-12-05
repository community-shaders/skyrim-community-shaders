# keptlist: the D3D12 kept-list hang retested on the RTX 5080 (2026-12-05)

Lead `keptlist`, branch `fix/d3d12-kept-lists` in `org-port-worktrees/wt-a`, base org_integration f60112fc8 (decision 455).
The task: retest the native D3D12 hang that decision 413 works around (`plans/d3d12hang.md`, `plans/switchin.md`) with kept
late lists on. If it reproduces, find the cause. If not, remove the workaround.

## Answer

It still reproduces, but rarely: 1 hang in 48 `native-d3d12+clouds-layers` runs with kept lists on. It did not come back in the
other 47, or in 11 runs of a config made to raise the hit rate. No cause found. The workaround stays: D3D12 records late
batches at each submission. Two diagnostic gaps came to light, and both are fixed (BasicRHI `fix/d3d12-stall-diagnostics`).

## Runs (stage `keptlist`, all with kept lists on)

| Set | Build | Config, switches | Runs | Result |
| --- | --- | --- | --- | --- |
| kl-confirm | base | clouds-layers, `org.d3d12_keep_lists`, `org.list_lifetime=1` | 1 | passed; "kept inline lists submitted again 8192 times" confirms keeps on |
| kl-c1..c8 | base | clouds-layers, keeps switch, submit log | 8 | **kl-c1 hung**; c5-c7 ran with the CPUs saturated by a build |
| kl-d1..d6 | markers in the stall report | clouds-layers, `org.kept_list_check`, submit log | 6 | passed (the check still noted nothing) |
| kl-e1..e20 | + check learns recording threads | clouds-layers, check, submit log | 20 | passed |
| kl-f1..f14 | same | clouds-layers, submit log | 14 | passed |
| kl-s1..s3 | same | `switchin-stress`, submit log | 3 | passed |
| kl-l1..l2 | same | `vram-loads`, submit log | 2 | passed |
| kl-a1..a11 | same | attach-loop (below), a1, a8-a11 with the check | 11 | 0 hangs; a1 and a9 crashed on the CPU (below); a3 timed out at the last load under CPU saturation |

From kl-d1 on, the build has the workaround removed (D3D12 keeps lists, as `_notes/keptlist/workaround-removal-*.patch`), so
keeps are on without the switch. Clouds-layers runs one in-world attach of epochs 13 and 14 together. The attach-loop runs
12-32 such attaches each, 283 in all.

## The hang (kl-c1)

- 150 ms after `staged graphs of epochs 13 (build 11), 14 (build 11) attached together` and the teardown of the replaced graphs,
  as in d3d12hang and switchin. The render thread then waited in `PaceQueuedPresent` until the watchdog fired at 15.9 s.
- It is not a fence wait. Queue 0's submission #13907 (40 lists: SSGI, SSS, dynamic cubemaps ... water blend, Atmosphere and Fog's
  composite) waits only on `CS frame values>=1037`, and that timeline had completed 1039. The one before it (#13906) signalled
  its graphics value (completed 142617 = #13906's signal). Every later "not reached" wait on queues 0 and 1 is downstream of
  #13907. The copy queue finished everything. So the GPU ran #13907 and never finished it.
- The device was not removed (no TDR in 15.9 s), so DRED had nothing. #13908 holds the glare draws and sun occlusion, the lists
  seen in d3d12hang's hangs.

## Diagnostic fixes (BasicRHI `fix/d3d12-stall-diagnostics`, d7dd7b5 and 95a6061)

- **Crash markers in the stall report.** D3D12's crash markers live in system memory and stay readable while the GPU is stuck,
  but they were dumped only at a device removal. A stall, which removes nothing, logged no markers ("crash markers: 0 lines").
  `rhi::dx12::DumpTimelineHistories` now dumps them too. A D3D12 stall report now names each queue's unfinished recordings and
  the label each one stopped after.
- **The kept list check noted nothing.** `org.kept_list_check` noted only lists recorded on the thread that made the largest
  graphics submissions. Since decision 438, late batches are recorded on the render thread, so no list was noted. The check
  now learns each thread that recorded a list later submitted again without a reset (up to 32), logs
  `BasicRHI kept list check: noting the lists recorded on thread N`, and notes that thread's later recordings. The recording
  workers are learned too, because whole-copy kept recordings are theirs.

## Kept lists and shared allocators (decision 455)

Checked in code (`CommandListPool`, `PreparedRhiExecutionBatch::RecordInline`): a kept list's pair is held by its packet's
`m_kept`, never in the pool's idle set, so its shard's idle count stays below its list count. `ResetClaimed` resets the
allocator only when every other list of the shard is idle, so a kept list blocks its shard's allocator reset as long as it
lives. The pair goes back to the pool when its packet is destroyed: with its graph after the graph's `done` point, or when a
replaced kept recording's last in-flight run drops it.

## Attach-loop config

`_notes/keptlist/attach-loop.toml` (scratch, not in the repo): clouds-layers' weather and hour, then ten loads alternating
`coc Whiterun` and `coc Riverwood`, each followed by a Volumetric Clouds toggle. Compose it by path. At 600 s it is tight when
other sessions saturate the CPUs (kl-a3).

## Other finding: a CPU crash during loads

kl-a1 and kl-a9 (both with `org.kept_list_check`) crashed during a `coc` load: a call to address 0 on a TBB worker. The stack is a
scan: DCLF `PassCapture::ViewCovered` and `TextureFeedback::ReadNewest` in `ScenePublish.cpp` sit near the top. The 6 attach-loop
runs without the check did not crash. The check's noting makes the recording workers slower, which may expose a race. Not
investigated. The runs are kept.

## What is left

- The hang's cause. The next one, with the markers and the check on, should name the stuck list and label, and say whether a
  resubmitted kept list in #13907 named a resource freed, placed over or rewritten since it was recorded. At the current rate
  (about 1 in 50 runs), that needs a long run series.
- The load crash above.

Evidence kept: `1205-142350-keptlist-native-d3d12-clouds-layers-kl-c1` (the hang), `...-attach-loop-kl-a1`, `...-attach-loop-kl-a9`
(the crashes). Other diagnostic runs deleted. Stage `keptlist` kept.
