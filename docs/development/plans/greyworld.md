# Grey world on a load (greyworld)

Lead greyworld, 2026-12-05, base f8b4bbb18 (decision 438), RX 6600, native Vulkan.

## The report

In decision 438's lead runs (`plans/submitwork.md`), the first quick run on a new stage drew a grey world: the load hold
released after about 5 s of "no progress" with material 7510 waiting and 579 texture requests "queued for the import lane".
It did not repeat. Two crash6600 runs at 02:17 and 02:18 the same night show the same thing on a warm stage
(`c66-vkcl2`, `c66-vksweep2`): 426 requests queued with their base windows ready, 0 being imported, for 15 s.

## Cause

The texture import lane (`GpuTextures`, "DCLF texture import") ran on the blocking lane (`Executor::Streaming`). That lane
is two threads at the lowest priority that take jobs in push order. The texture window builds run there too, and a load
posts hundreds of base windows at once (each reads its file). The lane's drain is one job in that queue, so a request whose
base window was ready waited behind every window posted before the drain's wake. Its material stayed withheld. The load
hold saw no material finish for 5 s and released, and the world drew without its objects until the backlog cleared.

The import context was published all along: "parked on an unpublished context" was a misreading of the "queued" stage.
The import step itself is short (answers took 0 ms), so the wait was all queue.

How long the window backlog takes depends on how fast the two threads read: a few ms a window normally, much more while
cold pipeline compiles keep every normal-priority worker busy, or with a cold file cache. That is why it came and went.

A second gap showed once imports kept up: the hold counted only finished pipelines and fewer waiting objects as progress. A
material waits for all its textures' base windows, so while hundreds of windows build its count can stand still for seconds
(a slow disk), and the hold released early even though work was going on.

## Fix

- The import lane runs on the preparation pool (`GpuTextures.cpp`). The drain is serialized, so it takes at most one worker.
  An answer is short: a gated request finds its window made. Two cases still block briefly: a request whose window went
  away builds one (as before), and a guest import waits on DXVK's lock.
- The load hold counts every finished base window as progress (`TextureStreaming::BaseWindowsBuilt`, `LoadHold.cpp`), as it
  already did for pipeline and program builds.
- The hold's "texture requests not answered" line now names the import lane's state (scheduled or idle, context published,
  epochs asked and drained) and the queued and running jobs of the preparation and streaming pools.

## Evidence

Reproduced on demand with `env.CS_DCLF_TEX_STREAM_DELAY_MS=20` (a test switch that delays every window build: a slow disk),
`native-vulkan+quick`, stage greyworld:

- `gw-delay-a` (before): hold released after 5945 ms, "no progress"; 976 requests queued with base ready, import lane
  "scheduled or running", 475 streaming jobs queued ahead of it, the oldest queued 5460 ms. Shot: grey world, no objects.
- `gw-delay-b` (lane moved only): 0 requests queued at the release; the 524 left were waiting for base windows (503 window
  jobs queued). Material waits fell 7595 -> 3309, but the hold still released at 5.8 s. Shot: half the objects.
- `gw-delay-c` (both changes): the hold waited 12.4 s and settled. Shot: the full scene.
- Cold pipeline runs (pipelines-*.bin* deleted from the stage cache, 160-170 s precompile): `gw-cold1` and `gw-cold2`
  before the fix were textured too (the menu waits out the precompile, so the window backlog is gone by the load; the
  grey world needs slow window reads during the load). `gw-cold3` and `gw-cold4` after the fix: passed, hold settled in
  1.4 s, shots textured.
- Decision for main: the import lane moved pools rather than giving the blocking lane priorities (an ORGModuleServices
  change); the precompile code is untouched.

## Left

- Base windows that materials wait on queue behind base windows nobody waits on yet, in push order. With slow reads the
  hold now waits for them rather than drawing grey. Ordering windows by demand is a separate change.
- The hold still ends after 5 s without any progress. With every window built and a material still waiting, that is a real
  stall and the release line names it.
