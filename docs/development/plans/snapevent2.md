# snapevent2: the seal off the main thread, event-driven lights, the missed writers, `free` (phase 3)

Lead `snapevent2`, branch `fix/snap-seal` (org_integration 15a63b6e3), worktree `org-port-worktrees/snapevent2`. Continues
[snapevent.md](snapevent.md). Everything is behind `CS_SIM_SNAPSHOT`, off by default. Ids are Address Library ids, SE / AE.

**Done:** items 1-4, and `free` run and measured (item 5's seed fix). **Not done:** the structure delta (snapsim item 3), and
`free` with the physics plugins' windows (it hangs, below).

## 1. The seal's main-thread cost

The seal composed every changed entry on the main thread (crowd-anim about 1,000 a seal, 248 us). Now:

- **A composer lane on the workers** (`ScenePublish.cpp`, "The composer"). A changed record wakes it. It drains the changed keys,
  composes the entries that read them outside the state lock, and applies them under it. A new kept set is installed there too.
- **Stamps.** Each composition takes a stamp before it reads a record. An entry keeps the newest stamp applied, so a slow composition
  never overwrites a newer one (the take's, the seal's).
- **Few passes.** A burst of writes makes a pass every 0.1 ms at most. A wake is posted for the gap's end, so a burst's last writes
  are composed then, not at the seal. Shards carry a dirty mask, so a drain locks only marked shards.
- **The seal** waits for a pass between its drain and its apply (sealing flag plus an in-flight count), composes what changed since,
  and copies the values. Changed keys are kept in a set, so the seal sorts nothing.
- **Takes** compare their entries with the current table, not the state: the composer may have applied a value since the seal.

| crowd-anim, read, native-vulkan (one sample each) | before (snapevent v4) | after |
|---|---|---|
| seal, main thread | 248 us mean | 27.1 us mean (t-read; 30.5 in c7): composing 10.9, the values copy 13.6, waiting for the composer 0.7, drain 1.2, lights 0.6 |
| entries composed at the seal | about 1,000 a seal | about 13 a seal |
| composer (workers) | - | 18 passes a lane step, 48 us mean (0.9 ms of a worker a step) |
| takes | 8 us | 13 us mean, 0.14 us waiting for the composer's apply |

quick read: 52-59 us in the three graph modes (was 200-207); lane-tour2 read 18.5 us (was 128).
Under `free` the seal is 17-20 us; it also seeds new kept sets there (27 a run, 283 us mean, see 5).

Left: the values copy (13.6 us, 3,600 entries) could become copy-on-write chunks; most chunks change each step in crowd-anim, so
the gain is small.

## 2. Lights

The seal read the shadow scene node's light lists and every light's values. The lights are now kept from events:

| Input | Event |
|---|---|
| membership | `SWF_HOOK_ADD_LIGHT`, `SWF_HOOK_ADD_BSLIGHT` (POST, the calling thread), `SWF_HOOK_REMOVE_LIGHT` (removal taken only when the node's `allowLightRemoveQueues` was set); lights the engine purges without a call are swept by the composer when only the table holds the BSLight |
| position, radius, fade, diffuse | the publishes of the keys their writers move them under (lights are tagged entries in the bound-key index), each light's own `NiAVObject::Update` (a flicker), a rekey when an ancestor attaches |
| values written after the queue call | `SWF_HOOK_PROCESS_QUEUED_LIGHTS` re-reads the lights queued since; Light Limit Fix's `GenDynamic` detour calls `NoteLightWritten` |
| weather-driven colours | `SWF_HOOK_CELL_LIGHT_COLORS` (SE 18464 / AE 18895): the cell job stores NiLight diffuse inline each update (found with a write watch: 880 diffuse differences in quick) |
| hidden | DCLF's scene updates' hidden bit |
| LOD dimmer | not recorded: the main thread writes it once a drawn frame (`CullAndFade`); Light Limit Fix reads it there |

The table holds a BSLight reference (not the NiLight's: the engine's purge reads the NiLight's count). Observe, light fields
differing: quick 0, lod-view 0, lane-combat 1 of 19,492, stall-walk 0 (was 4-5 diffuse and radius each before the hooks). lane-tour2
18,047 of 249k: flickering lights' radius and fade between seals, the main-only passes' step lag (snapscene2 had 4,445 there), and
Light Limit Fix's inverse-square radius, which it writes into the NiLight each capture and recomputes in read mode.

## 3. Missed writers (hardware write watches)

| Difference | Writer (watch) | Fix |
|---|---|---|
| arrows stuck in actors: fade centre, fade bits (lane-combat 48) | `0x14147c6ca` in `FUN_14147c690`, `SWF_HOOK_PROPERTIES_SET_FADE_NODE`, from the projectile's stick: the arrow's properties take the actor's fade node. DCLF's handler pushes a leaf update only for a geometry argument, which carries no fade node | the scene family subscribes the hook's POST and takes the fade node of every watched property under the object |
| butterflies' LOD type bits (lod-view 3) | `papyrus::ObjectReference::DisableImpl` (SE 56037 / AE 56491) stores `+0x153 = (x & 0xF9) \| 9` inline; `EnableImpl` likewise | `SWF_HOOK_REFERENCE_DISABLE` / `_ENABLE` POST: `NoteFade` on the reference's 3D |
| (found on the way) a take drained fade keys and dropped them when the composer had installed a set the seal had not published | | requeued for the seal |

Observe, lane-pass item differences (snapevent's in brackets): quick 0 [7], lane-combat 0 [48], lane-tour2 52 [0], stall-walk 7 [7],
lod-view 3 [3]. The butterflies' 3 are now once per butterfly: Papyrus' Disable runs on its own thread between the take and the
sampling job (the node record holds the new value at the next take). lane-tour2's 52 are the prisoner's items' fade centre in the
dialogue (the actor's fade node bound between publishes), not seen before; stall-walk's 4 sort centre/key are a cooking pot's
(as snapevent's cadence run). Stale bounds at the seal: 0 in every run.

## 4. `NiAVObject::Update`'s publish in SWF

`SWF_HOOK_OBJECT_UPDATE` (SE 68900 / AE 70251, node calls): WriterPublish subscribes its POST (actor roots publish the actor, any
other node publishes the bounds above it, a node with no reference publishes itself). The CS detour stays only for
`CS_WRITER_OBSERVE`'s caller census, which needs the caller's return address (SWF's call events do not carry it).

## 5. `free`

- **The seed.** Under `free` the sampling job no longer seeds a new kept set (`Kept::seedAtSeal`); the seal seeds it at the sync
  point (lane jobs done), the walks spread over the workers, and installs it there. 27 seeds a crowd-anim run, 283 us mean.
- **The structure delta was not done**: written and settling items still read live (1-3% of rows: crowd-anim 0.3%, lane-tour2 0.9%),
  and the structure readers (SceneCapture, FrameRequests, PrimaryCull, Classification, LodSegments, LocalLightCull) still read live in
  copy group members, which race under `free`.

Functional (`free`): quick in d3d11, guest, native-vulkan, native-d3d12 and native-vulkan lane-combat passed (`f1`).

**`free` with the physics plugins' windows hangs** (crowd-anim `t-free`, `t-free2`, 2 of 2; quick and lane-combat passed). The
load order has CBPC and HDT-SMP, so `free` keeps U1's windows (CBPC's at `Main::Update`'s entry, HDT-SMP's from the temp effects
call to the capture). The main thread waits in `Tail::OpenWindow` (Lane.cpp:520, from `MainUpdate::thunk` under HDT-SMP's
`Main::Update` hook) for a tail writer count that never drains; no thread is in a writer span in the dump, so the count leaks.
DCLF then reports the stopped scene pump. Dumps: `C:\Modding\CS-AB\runs\1202-075559-snapevent2-native-vulkan-crowd-anim-t-free`,
`...1202-080907-...-t-free2`. Not chased: it is snapscene2's U1 window path, run here for the first time.

Read is 7-12% below off here (snapevent's read on its build: 606/492/481, a different hour): the publishes, the composer (about
0.9 ms of a worker a lane step) and more read-window waits. `free` without the plugin windows is at or above off (n80 +9%), and
with the asynchronous Havok step +16% at n80 (havokasync's gain needs `free`, as it found). One sample each; the n0 differences
are within noise.

### Rates (crowd-anim, native-vulkan, 16 CPUs, one sample each)

From the `[Lane] window` lines inside each segment (the stall probe's table caps at 32,768 updates, so fast runs lose n80 there).
All five ran quiet (`cpu_load` saturated 0 s), back to back.

| Run | n0 | n40 | n80 | read windows (waited) | writer waits | update-end joins waited |
|---|---|---|---|---|---|---|
| off (`t-off2`) | 701/s | 549/s | 462/s | 13,160 (11,704, 0.17 ms each) | 48,219 (23.4 s) | 0 of 600 |
| read (`t-read2`) | 617/s | 497/s | 432/s | 17,284 (16,307, 0.16 ms each) | 69,141 (36.6 s) | 0 of 600 |
| free, no plugin windows (`t-freenp`) | 705/s | 583/s | 503/s | 0 | 0 | 0 of 600 |
| free + `CS_HAVOK_SPLIT=async` (`t-freeasync`) | 734/s | 590/s | 537/s | 0 | 0 | 0 of 600 |
| off + async (`t-offasync`) | 733/s | 544/s | 454/s | 29,944 (18,050) | 60,393 (27.9 s) | 0 of 600 |

## Commits

CS `fix/snap-seal`: 369fe106b (composer), 0e14c499b (lights, missed writers, object update on SWF, pin), e003beadf (take fix), and
this note. SceneWriterFramework `snap/seal-hooks` from 67c625c: a398a3e (light queues, object update), ecbbce2 (queues'
application), 6b9859f (cell light colours); ABI minor 8; `swf_table_check` on SE 1.5.97, AE 1.6.1170 and AE 1.7.104, ctest 18/18
at each. **Needs pushing:** SWF `snap/seal-hooks`; the CS pin is 6b9859f.

The changed `.cpp` files compile in the unity build (`build\Opt`); ScenePublish, WriterPublish and LightLimitFix were not compiled
alone.

## Runs

Stage `snapevent2` (deleted at the end). `c1`-`c7`: composer development (observe quick, read crowd-anim). `l1`, `w1`-`w3`: lights
and the write watches (temporary code, not committed). `o1`, `o2`: observe set; `r1`: read set; `f1`: free set; `t-*`: crowd-anim
timing. Most runs ran beside other leads' compiles (each result's `cpu_load`); the free/async timing runs and the off/read reruns
ran quiet. No crash or hang outside item 5's.

## Decisions (to confirm)

- **The composer runs eagerly on a worker, throttled to a pass every 0.1 ms.** It costs about 0.9 ms of a worker a lane step in
  crowd-anim (the same compositions the seal made, plus pass overhead) to take about 220 us off the main thread.
- **The LOD dimmer is read on the main thread** where the engine writes it, not recorded.
- **The table holds lights by a BSLight reference**, swept when only it holds them.
- **Under `free` the seal seeds new kept sets** at the sync point (the only point where lane writers are idle), with the workers'
  help; read and observe keep seeding in the sampling job.

## Proposed decision-log line

(next). **snapevent2: the seal off the main thread, lights from events, the missed writers** ([snapevent2.md](snapevent2.md)). A
composer lane on the workers composes changed entries as records change (stamped, so older compositions never win; a pass every
0.1 ms at most); the seal composes only the rest and copies: crowd-anim read 248 -> 27 us, quick 200 -> 55 us. Lights come from
new SWF light-queue hooks, the bound publishes, the queues' application and the cell job's weather colours; the seal reads no
engine memory. Stuck arrows (SetFadeNode) and butterflies (Disable/EnableImpl's inline LOD type) are published; lane-combat's 48
differences are 0. `NiAVObject::Update`'s publish moved to `SWF_HOOK_OBJECT_UPDATE`. SWF `snap/seal-hooks` (ABI minor 8). `free`
seeds kept sets at the seal; with CBPC and HDT-SMP's windows it hangs in crowd-anim (leaked writer count, not chased); without
them crowd-anim runs 705/583/503 (734/590/537 with async Havok). The structure delta is not done. Default stays `off`.
