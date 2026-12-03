# loadframes: one-frame defects after loads, statics without a room, X4000 warnings

Lead `loadframes`, 2026-12-03, branch `fix/after-load-frames` from `org_integration` 9452b9403. Entries in
`dclf-open-defects.md`: "One-frame defects after loads (from texpop, 2026-12-02)", "Visible lighting defects" (rooms), and the
hlslkit cleanup from texpop's a62f24bb8.

## 3. X4000 in ExtendedMaterials::GetTerrainLayerMipLevel

**Cause.** The function returned early inside a `[branch]` (`if (hasHeightMap) return ...; return ...;`). FXC reads the early
return as a possibly uninitialized result and warns X4000 once per terrain variant that inlines it.

**Fix.** One return: the branch assigns a local in both arms (`ExtendedMaterialsTerrain.hlsli`).

**Evidence.** hlslkit (FXC, the CI config, `--changed-files ExtendedMaterials/ExtendedMaterialsTerrain.hlsli`, 535 Lighting
variants): base 12 X4000, fix 0 warnings and 0 errors with `--max-warnings 0`. Behaviour: the same 535 variants compiled
optimized (`--strip-debug-defines --optimization-level 3`) before and after: 523 identical; the 12 terrain variants differ only in
five `endif` + `if_z rN.c` pairs (each re-testing the condition of the `if_nz rN.c` just before) becoming `else`. Same program.

## 1b. Land quads without seams after a neighbour loads

**Cause.** The entry named brand-new quads, but the frames that lose seams are mostly quads that already had them. Loading a land
record rebuilds its quads and their neighbours (`LandscapeSeamsFix::TESObjectLAND_SetupMaterial`), and a rebuild gives the quad new
resources: a new weights texture view, which the import lane has never bound. texpop's hold (decision 359) keeps a binding only for
the same view, so the capture put an invalid row until the answer came, and the quad drew with the engine's vertex weights, without
seams.

**Fix (31860a366).** The capture keeps putting the quad's last complete value (its row and bindings still hold the old resources)
until every texture of the new source is bound, then switches. A brand-new quad has nothing to hold and still waits for its first
binding, as it waits for its resources; that is the same wait d3d11 has while the build lane makes them.

**Evidence** (temporary logging, not committed; runs on stage `lf`):
- `native-vulkan+loadframes` (1203-032527 `lf-t1-a`): at the load, 9 rebuilt quads held for 1-3 captures each.
- `native-vulkan+stall-run` (1203-0422 `lf-seams`, the player outrunning the cell preloader): in 17 s after world-ready, 39 quads
  held, 376 captures in all (the log stopped at 400), most for 1-9 captures and 9 quads for 27-30 captures (about half a second).
  Without the hold each of those captures was a frame without seams at a cell's edge.
- `LandscapeSeams.cpp` compiles on its own (cl with the Opt flags, object only).

## 1a. The player's arm in another pose for one frame

Not fixed. Narrowed.

**Reproduction.** `loadframes` (new config: two 150-frame bursts from world-ready). It needs two games loading at once: three of
four runs whose world-ready came within 6 s of another run's showed it (1203-030724 `lf-pair-b` f66, 1203-034034 `lf-t2-a` f68 and
`lf-t2-c` f142; `lf-pair-a` did not). Runs alone did not, with a 10-16 process stress at below normal or normal priority (17 runs
in native Vulkan, with and without `cs.motion_interp`, and 2 in guest), nor with `run.affinity=4` (3 runs; one hung from starvation,
see below). The lab's second slot is usually busy, so a pair overlaps by chance.

**What it is.** The defect frame always falls at snapshot 234-252 after the load (texpop's was 236). The part that moves is the
sheathed sword at the hip and the forearm beside it (diffs of f067/f068/f069 in `lf-t2-a`); the frames before and after agree.
In `lf-pair-b` the defect frame is a repeat render of snapshot 252 whose first render was correct; in `lf-t2-a`/`lf-t2-c` it is a
fresh snapshot.

**Ruled out.**
- The player's records. Temporary logging of every player record (source, thread, publish order, a checksum of the palette rows,
  and in the second build the two unskinned geometries' rows): every record comes from the player's 3D update on the main thread,
  apart from three `foreign` and one `republish` record during the load; the palette checksum runs smoothly through snapshots
  232-242 in `lf-t2-a` (and 230-240 in `lf-t2-c`), with no record out of line. So the CPU side hands DCLF a smooth pose.
- The interpolation clock: no re-anchor in the defect runs (`[PresClock]` exit line: 1 anchor, the first sample), and texpop saw
  the defect before interpolation existed (5e722c65d), and in guest.
- Texture streaming (texpop) and DCLF commit skips.

**Next.** The wrong pose enters after the record: in FrameValues' staging, the journal to the frame slots' backings, or the
motion vectors. Two cheap tests, both needing an overlapping pair: `--set cs.motion_interp=false` (does a repeat render still
change?), and an upscaler off (`flicker-none`; a wrong previous palette only moves TAA's history). Then per-render logging of the
player's palette blocks and unskinned rows as uploaded (block offset, current and previous checksums, `notDrawnSince`, the job's
snapshot). A harness option that starts two runs together, or a lab with both slots free, would make it repeatable.

**Hang seen on the way.** `lf-t4-1` (`run.affinity=4` with 16 normal-priority stress processes): the render thread did not present
for 15.6 s. The game had four CPUs against sixteen busy processes; not chased.

## 2. Statics without a room for 1-3 frames after a load

Not built: the GPU room resolve is a substantial change across DCLF's core. Design and size below.

**Why today's path lags.** Light Limit Fix's room index is DCLF's one ancestor value (`Api/AncestorValues.h`): at a join the scene
lane walks to the object's nearest `BSMultiBoundRoom`/`BSPortalSharedNode` and writes the room's number from a copy of Light Limit
Fix's map (`roomNodes`, node -> index) into the record word. Light Limit Fix's map lists only rooms that a light reaches, and it is
rebuilt in Prepass; DCLF copies it at EarlyPrepass, and the scene lane applies the copy on its next pass. So any room that gains
its first light (every room right after a load) reaches DCLF's records one to three frames late, and with room -1 a
portal-strict light is not gated. No join-time map can fix this: the map's content depends on this frame's lights.

**Design.**
1. The record word holds a stable key slot, not Light Limit Fix's number. Core gives every key node it meets at a join a dense
   slot (1-based, 0 = none) for the node's life and frees it when the node leaves the scene (the event scene's detach). A slot
   does not depend on lights, so a record never needs a rewrite when the lit set changes.
2. A small per-frame table, slot -> value (int32, -1 = none), filled on the render thread after the owning feature's own update
   (Light Limit Fix: after its Prepass `roomNodes` rebuild), by the contribution's `fill` over the live slots. It is uploaded and
   bound before the colour passes of the same frame (a late frame-value pool: the existing pools are kicked from the game half,
   like `landscape-seam-quads`, so a render-side late write is new work for guest, native Vulkan and native D3D12).
3. Shaders: `LightLimitFix.hlsli`'s DCLF `RoomIndexOf()` reads `RoomTable[DCLFObjects[i].RoomIndex]` through a new SRV
   register. One include serves Lighting, Effect, Particle, RunGrass and Water, in FXC, DXC and the native lowerings.
4. CPU readers of the record word (light data parity, FrameAudit, capture parity, the classify paths that compare rooms) resolve
   through the same table.

**Size.** Core ancestor values gain a slot allocator with node lifetime (AncestorValues, Joins, Records, Tables, Walk; 26 files
name the ancestor value today, 78 references), a render-side late table for three graph modes, a register in five shader
families, and the parity readers. Estimated several hundred lines and validation in every mode (rooms, roomswalk, quick,
interiors). **Expected gain:** the remaining 400-3,000 draws of the first report after each interior load, 1-3 frames, become
correct; nothing else changes.

## Runs

All `native-vulkan+loadframes` unless named. Base stage `dir3` (653a38a80): `lf-base-a`..`d`, `lf-base-noi-e`/`f`
(`cs.motion_interp=false`), `guest+loadframes` `lf-base-g-a`/`b`, `lf-pair-a`/`b`, `lf-pairnoi-a`/`b`. Instrumented stage `lf`:
`lf-t1-a`/`b`, `lf-t2-a`..`c`, `t3-0`..`3`, `t4-0`..`2` (`run.affinity=4`), `t5-0`/`1`, `native-vulkan+stall-run` `lf-seams`.
Final build (da3c5b6f2, no temporary logging): `guest+quick`, `native-vulkan+quick`, `native-d3d12+quick` passed
(`lf-q-*`). d3d11 has no DCLF and no Extended Materials change beyond the identical DXBC. Stage `lf` deleted.

## Proposed decision-log line

loadframes: a rebuilt land quad keeps its last complete seam value until the new resources' textures are bound (31860a366); the
X4000 warnings in GetTerrainLayerMipLevel are gone (2c492c747, same optimized DXBC); the after-load arm pose needs two games
loading at once, the player's records are smooth, so it enters in FrameValues or later; the GPU room resolve is designed, not built.
