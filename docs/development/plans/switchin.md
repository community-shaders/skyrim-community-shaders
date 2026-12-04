# switchin: the D3D12 kept-list hang and staged-build switch-ins (2026-12-04)

Lead `switchin`, branch `fix/switchin-hang`, base org_integration a6fd814e1 (decision 417 plus frameupload's diagnostics). The
item: the native D3D12 hang in `plans/d3d12hang.md` (the sun glare's ExecuteIndirect, sometimes Atmosphere and Fog's composite,
never finishes; about 1 run in 6 of `native-d3d12+clouds-layers` with `org.d3d12_keep_lists=true`). The clue from listlife k11 and
frameupload c17: each hang began about 20 ms after the staged builds of epochs 13 and 14 attached and their replaced graphs were
torn down. Paused by the user: the reproduction resumes on the RX 6600, where a glare crash was also seen.

## Answer so far

No cause found: the hang did not reproduce on this base.

| Set | Build | Switches | Runs | Hangs |
| --- | --- | --- | --- | --- |
| sw-k1..k16 | check v1 (at every resubmission) | keeps on, check | 16 | 0 |
| sw-m1, n1-n2, p1-p10 | check v2/v3 (lighter) | keeps on, check | 13 | 0 |
| sw-base1, q1-q5 | same build, check off | keeps on, submit log | 6 | 0 |
| sw-s1-s2, t1 | stress config | keeps on, submit log | 3 | 0 |

- The 19 clean clouds-layers runs with light or no checks would happen by chance about 3% of the time at the old rate. Check v1 cost
  40 ms a frame of submission time and proves nothing; the later versions cost about 0.5 ms (`[Pacing]` submit 4.3 ms against
  3.9 ms with the check off).
- Timing moved: these runs show about 180 fps in the world (`[FGTEST]`), listlife k11 and frameupload c17 about 156-162. The hang
  is timing-sensitive (a 30 us spin per kept resubmission hid it in listlife), so the base's faster frames may hide it too.
  The CS changes since a107b129e are cleanups and presentation interpolation (decisions 414, 416, 417); no submodule changed. I
  found nothing in them that touches kept lists, the glare or the composite. The a107b129e A/B was not run (user pause).
- Every run still had the trigger: one in-world switch-in of epochs 13 and 14 (about 2.6 s after `coc`).
- `switchin-stress` gave 31 in-world switch-ins of epoch 13 alone and 17 of epoch 18 per run (SSGI and DoF toggles), with no
  hang. Only the 13-and-14 switch-in has been seen before a hang.

## What the check showed in clean runs

Kept lists (whole-copy recordings and inline late lists) do name resources whose heap bytes the next build places new resources
over: SSS, SSGI, Post Processing and ImageSpace transients in the frame alias arena (about 1,000 such events a run, all at
switch-ins, `cs.subsurface.*`, `cs.ssgi.*`, `cs.pp.*`, `cs.engine.imagespace.post.*`). This is the arena's design: a new build's
reservation shares its lane's bytes with the build it replaces. No event named the glare's or the composite's list; their
resources (kMAIN, its depth, the Z-prepass copy) are not arena placements. Whether the old and new builds' frames can overlap
on the GPU over those bytes (across queues, with no aliasing barrier between the two graphs' resources) was not settled.

## The check: `org.kept_list_check` (BASICRHI_KEPT_LIST_CHECK, off by default)

- BasicRHI D3D12. Lists recorded on the graph host's submitting thread (ORG's inline late lists, the kept ones) note what they
  bake: the resources named by barriers, indirect argument and count buffers, vertex and index buffers, attachments and copies
  (handle, ID3D12Resource, heap and byte range), the render target and depth descriptors copied at record time, push-index table
  slots, and root constant values that may be heap indices. Device-wide, the check logs every placement (heap, range), every
  resource freed and every descriptor written, each with an event number.
- At a stall report (the stuck submissions) and a lost device (each queue's last three submissions), every list submitted more
  than once since its reset is compared with the events since it was closed: a handle freed or naming another resource, a
  placement over its resource's bytes, a slot written again. Lines start `BasicRHI kept list check:`, one summary per list.
  Nothing runs at submission.
- Use it with the submit log: `--set org.kept_list_check=1 --set env.BASICRHI_DX12_SUBMIT_LOG=1`. Until the main checkout's
  `switches.json` is regenerated, `--set env.BASICRHI_DX12_SUBMIT_LOG=1k` turns on both.
- Not covered: bindless indices inside latched constants (the glare's Physical Sky handles and its vertex and index buffer view
  refs in `DrawConstants`); state of the old graph's frames still in flight.

## Stress config

`tools/cs-test/configs/switchin-stress.toml`: clouds-layers' scene, then SSGI resolution, SSGI blur and DoF toggled every 90
frames (48 toggles). Compose it by path: `native-d3d12+<path to the file>`.

## Next steps (RX 6600)

1. Reproduce first: `native-d3d12+clouds-layers` with `org.d3d12_keep_lists=true` and the check plus submit log; the glare
   crash seen there may be the same defect at a rate worth testing.
2. On a hang, read the check's lines for the stuck submission's glare or composite list and the glare's indirect words (the caps
   are 64 per list, 1,024 per submission now).
3. If the check is silent, extend it to the latched indices (log each slot a bindless index in the glare's latch names, with its
   write event), and test the cross-graph alias overlap above: whether an old build's frame on another queue can still run over
   the bytes the new build's first frame writes.
4. Then the decision-413 workaround (re-recording on D3D12) can be reconsidered; `org.d3d12_keep_lists` and
   `org.kept_list_delay_us` stay until then.

Diagnostic runs deleted. Stage `switchin` kept.
