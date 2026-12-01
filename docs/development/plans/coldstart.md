# coldstart: cold first launch, and small items

Lead `coldstart` (phase 1, lead E of [continuation-2026-12-01.md](continuation-2026-12-01.md)), branch `fix/coldstart` from
org_integration `f90c863e9`, worktree `org-port-worktrees/coldstart`. /O2 lab builds (`build/Opt`), stage `coldstart`, AE 1.6.1170,
RTX 5080, 16 CPUs. Every run had `CS_TEST_BACKGROUND=1`; none needed `CS_TEST_KEEP_DISPLAY_ON`.

## Summary

| Item | State |
|---|---|
| 1. `Vram::Debug::TagGameTexture` crash | Fixed: tag writes are serialized (`0ec2df3fc`). |
| 2. References older than `d26d59d75` | 38 configs rerun; 23 failed on their shot references only and were regenerated, 15 still pass. |
| 3. cs-test `test_schema` | Fixed: `switches.json` regenerated from a real dump (`34b4ef4ce`); 178 tests pass. |
| 4. Cold first launch | Cold boots pass in guest, native Vulkan and native D3D12 (and native Vulkan with clouds). One cold-only shot loss fixed (`9b0aa8286`); `cold-boot` config added (`0d2cf1711`). The precompile overhaul is not small: design and times below. |
| 5. Guest "Wait For Shadow Culling" | Still there, smaller: p50 5.4 -> 2.3 ms, and it is a job thread's wait, not the main thread's. Fix not small. |

## 1. The `TagGameTexture` crash

**Cause.** Run `1201-013519-matcap-guest-resize-r4` crashed with a null write in DXVK's `ComPrivateData::insertEntry`
(`com_private_data.cpp:168`), from `SetPrivateData` in `Vram::Debug::TagGameTexture`, reached through the
`BSShaderManager::GetTexture` hook from `LandscapeSeamsFix::Rebuild` on a TBB lane. DXVK's `ComPrivateData` (`extern/dxvk`,
`src/util/com/com_private_data.cpp`) keeps its entries in a plain `std::vector` and has no lock: `setData`, `findEntry` and
`insertEntry` all walk or grow it unguarded. The GetTexture hook runs on loader threads and TBB lanes, so two threads tagging one
texture race on `push_back` and one writes through a stale pointer. The hook is installed in every DXVK mode, not only with
`CS_VRAM_DEBUG`.

**Change.** `TagGameTexture` takes one static mutex around the owner tag and the debug name read and write.

**Left.** CS's other private-data writers (Tripwire's `AttachGraphResource`, the icon loader, DCLF's rejected-view tag) are not
under that lock. They tag CS's own objects or run on the render thread, so none is known to race a game texture. The general fix
is a lock inside DXVK's `ComPrivateData` (D3D11 resources are free-threaded, so DXVK should take one). That is a DXVK change and a
DXVK DLL rollout to the lab mods, so it is left for the director.

## 2. Stale references

The default presets changed upstream and `d26d59d75` (2026-11-30) regenerated only `guest+quick`, `native-vulkan+quick`,
`native-d3d12+quick` and both `first-person-switch` configs. The other 38 configs with references were accepted on 11-26 to
11-28. The presets apply to every run, so all 38 were rerun on this branch (label `rr`):

- **15 still pass:** `guest+menu-book`, `guest+menu-lockpick`, `native-vulkan+cadence-drop-cells`, `+facegen`, `+first-person`,
  `+lens`, `+llf-local-shadows`, `+menu-book`, `+menu-lockpick`, `+native-interior`, `+native-tour`, `+post-effects`,
  `+save-screenshot`, `+shadows-blend`, `+upscalers`. Their references were kept.
- **23 failed on their shot references only** (no other check failed), all brighter by 20-50 in mean lightness, as the quick
  references were in `d26d59d75` (124 -> 159). The shots were looked at: the scenes are right, only the grading and weather differ
  (`native-vulkan+cloud-shadows`' old references were in fog; the new runs are clear; `native-vulkan+rain`'s storm is now the
  bright wet mist that guest and d3d11 `rain` runs on 11-30 also show). These were rerun with `--set 'expect.shot_refs=[]'`
  (label `acc`), every rerun passed, and its shots were accepted (94 references):
  `d3d11+window-resize-stress-taa`, `guest+map`, `guest+map-local`, `guest+menu-loading`, `guest+menu-scenes`,
  `guest+window-resize-stress-taa`, `native-d3d12+map`, `native-d3d12-quick`, and `native-vulkan+` `cloud-shadows`, `map`,
  `map-local`, `menu-items`, `menu-loading`, `menu-scenes`, `native-river`, `rain`, `screen-blood`, `sky-native`, `taa-water`,
  `ui-menus`, `update-cap30`, `update-cap240`, `window-resize-stress-taa`.
- With `shot_refs=[]` the accept takes every shot, so the three shots the configs leave out on purpose
  (`menu-scenes/loading-model` in both modes, `sky-native/river-sky-noon`) were removed from refs.json again.

## 3. The schema test

`test_the_checked_in_schema_is_a_whole_dump` failed because three string switches (`CS_LAND_QUAD_BUILD`,
`CS_NATIVE_PLACED_BUFFERS`, `CS_SIM_LANE_OVERLAP`) carried hand-added `choices` in `switches.json`, which only enum rows may
have. The CS_REFLEX_* switches were already in it. `cs_test.py run list-switches` then `cs_test.py schema <dump>` wrote the
real dump: the three rows lose their choices and `CS_SIM_LANE_WATCH`'s description is current. `python -m pytest
tools/cs-test/tests`: 178 passed.

## 4. Cold first launch

New config `cold-boot` (quick on an emptied slot shader cache; run timeout 1500 s, compile timeout 1200 s; the shared warm
cache is untouched). Times are from `CommunityShaders.log` milestones, with other leads' games and builds running beside.

| Run | Setup batch (2469 ORG programs) | data-loaded | shaders-ready | load (held frame -> world-ready) | Result |
|---|---|---|---|---|---|
| `1201-031544` native-vulkan+cold-boot | 69.1 s | 89 s | 422 s | 44.5 s | passed, shot right |
| `1201-032621` guest+cold-boot | 62.9 s | 80 s | 428 s | 49.5 s | passed, shot right |
| `1201-033525` native-d3d12+cold-boot | 14.7 s | 31 s | 248 s | 30.7 s | passed, shot right |
| `1201-034252` native-vulkan+clouds, cold | 68.7 s | 86 s | 394 s | 69.4 s | passed, shots right |
| warm, for scale (`guest+map rr`) | under 1 s | 26 s | 26 s | about 20 s | |

- **No fatal, no watchdog report, no missing frames.** Frames keep coming through the CS compile (about 60 a second in the main
  menu) and through the load (60 a second from the held frame to world-ready). No `[E]` lines beyond the three every warm run
  has (Grass Optimizations without `ID3D11DeviceContext1`, Effects11's missing ENB file, the Tamriel LOD texture format).
- **511 (the cold loading screen losing its frame schedule)** did not reproduce. ImageSpace's programs are now `ProgramSet`s:
  a step group build that misses one wants it for the next revision and drops the build (`SpecProgram`,
  `ImageSpace.cpp`), so nothing compiles through `GetNow` at the graph's build. No "Setup did not queue it" line exists any
  more. The cold loads drew every frame.
- **557 (cold boot over 120 s before data-loaded)** no longer happens: data-loaded comes at 80-89 s in Vulkan modes and 31 s in
  D3D12. Almost all of it is the setup batch (below). The 120 s load timeout only starts at shaders-ready, and the cold loads take
  31-70 s.
- **One cold-only failure, fixed.** misc18's cold `native-vulkan+quick` (`1130-021621-misc18-native-vulkan-quick-m18-cold`, and
  `1128-215253-dir-native-vulkan-white-late-rel-white-cold`) failed with "the previous shot was not saved after 60 s". The log
  has `[ORG] Screenshot: capture 1 was not read back after 600 capture points; it is lost` 1.9 s after the capture was armed and
  100 ms before the revision that switched the copy's registration in (adopted "400 frames after its first input", slow because
  programs were still compiling). 600 capture points is two seconds at 300 renders a second. A capture is now lost only after both
  600 points and 30 s (`ORGScreenshot.cpp`). My first cold native-vulkan run (before the fix) happened to pass.
- The first try with `guest+quick --set build.shader_cache=cold` timed out: quick's `run.timeout_s = 300` is shorter than a
  cold compile. Hence the `cold-boot` config.

### Where the cold time goes, and the precompile design

1. **The ORG setup batch, before data-loaded: 63-69 s in Vulkan, 15 s in D3D12.** `Programs::JoinSetup("CS's setup")`
   (`RenderGraph/Engine/Engine.cpp`, PostSetup) blocks the main thread while 2469 programs build. The program service runs
   **2 builds at once** (`PlanWaitingPool` in OMS `Async/Lanes.cpp`: half the compile domain's workers, so a build that joins a
   compile another thread owns still has a thread). The same DXC front end runs in both modes, so the 4.5x gap is the Vulkan
   driver's pipeline compile (the Vulkan pipeline cache starts empty).
   - Small option: the thread in `JoinSetup` drains the program queue itself while it waits (3 lanes instead of 2), about 1/3 off.
   - Larger option: at setup nothing else runs, so the pool could widen to the whole compile domain for the setup join, as DCLF's
     `SetBuildFullWidth` does for its startup step. Expected 69 s -> roughly 20-25 s on Vulkan. It needs care with the
     "join a compile another thread owns" case that the half-width rule protects.
   - Both are OMS changes (submodule branch and pin bump). Not done here.
2. **CS's own shader compile (FXC, the upstream path), data-loaded -> shaders-ready: 217-348 s.** 3301 shaders; Lighting pixel
   shaders take 8-13 s each ("Very slow" `[ShaderTiming]` lines). This is upstream behaviour and the bulk of the cold boot.
3. **Programs first needed in the world (DCLF families, sky, water, blood splatter):** they build during the load and the first
   world frames; their draws are left out until built ("not prebuilt ... the manifest lists it from now on", 74 such lines in
   the native-vulkan run). This makes the cold load 30-70 s instead of about 20, and the first world frames miss those draws. The
   manifest then makes the next launch warm.

The full overhaul (queue every program at Setup, compile in parallel, overlap the FXC compile with the ORG batch instead of
blocking before data-loaded) stays redesign-sized: the gain is about a minute of the 5-8 minute cold boot in Vulkan modes, and the
FXC compile dominates.

## 5. Guest "Wait For Shadow Culling"

Run `1201-031450-coldstart-guest-stall-walk-sw-g` (`guest+stall-walk`, `CS_STALL_PROBE=1`) against move-stalls'
`1130-183415-ms-fix5-guest-stall-walk-f5-gw` (before guest-pacing), unpaused updates of the whole run:

| | updates with the wait | wait p50 | wait mean (all updates) | max | `WaitForFrameJobs` mean |
|---|---|---|---|---|---|
| before guest-pacing (f5-gw) | 2619 of 6293 | 5.37 ms | 2.65 ms | 19.4 ms | 1.04 ms |
| now | 3172 of 5993 | 2.29 ms | 2.03 ms | 20.3 ms | 0.52 ms |

- It survived guest-pacing, at less than half its size.
- **It is a job thread's wait, not the main thread's.** "Wait For Shadow Culling" is a list-3 frame job that waits for stage
  event 5. On updates that have it, the main thread spends 6.2 ms (p50) in `Main::DrawFrame` meanwhile and only 0.28 ms (p50,
  mean 0.80) at `WaitForFrameJobs`; on the others 0.17 ms (mean 0.21). So the main-thread cost is about 0.6 ms on lane passes.
- Attribution: in guest the copy group holds stage 5 until its seal, which guest-pacing moved to just before the present. The
  engine raises stage 5 after its shadow pass, early in DrawFrame. So list 3 waits out the rest of DrawFrame's draw, and the
  lists behind it start late.
- Fix size: releasing stage 5 at the shadow pass in guest means ending the copy group's hold of that event before the group
  ends, which is what the group exists to prevent (engine reads outside a member). Not small; the snapshot work (phase 3) is the
  natural place. Expected gain: up to about 0.6 ms of main-thread time on guest lane passes.

## Commits

- `0ec2df3fc` fix(vram): serialize game texture tags
- `34b4ef4ce` test(cs-test): regenerate switches.json from a dump
- `9b0aa8286` fix(screenshot): wait 30 s before a graph capture is lost
- `0d2cf1711` test(cs-test): cold-boot config for a first launch
- `5bb5d3f3d` test(cs-test): references after the default-preset change
- these notes

## Final passes (build `0d2cf1711`, label `fin`)

- `d3d11+quick`, `guest+quick`, `native-vulkan+quick`, `native-d3d12+quick`: passed; the three graph modes match their new
  references. The d3d11 start shot is dark (mean 20.6). Every lead's `d3d11+quick` today reads 10-26 (dir3, matcap, fgcost,
  confirm, resize), so it comes from the base, not this branch; `d3d11+quick` has no reference to catch it.
- `guest+resize` twice (the crash's config): no crash. Both failed `cs.exp-height-fog ran on the graph in 26/31 frames, at
  least 60 expected`, as the base does (`1201-024303-dir3-guest-resize-rs-guest`, matcap's r3 and q); the resize lead's branch
  passes it.

Changed .cpp files compiled on their own (`Vram/Debug.cpp.obj`, `Screenshot/ORGScreenshot.cpp.obj`). Nothing to push in
submodules.

## Proposed decision line

coldstart (phase 1 E): `TagGameTexture` serialized (DXVK's private data has no lock; a DXVK-side lock proposed); `switches.json`
regenerated; 23 stale references regenerated after the default-preset change; cold boots pass in guest, native Vulkan and D3D12,
with a graph screenshot now lost only after 30 s; 511/557 no longer reproduce; the ORG setup batch (63-69 s Vulkan, 15 s D3D12,
2 lanes) and guest's stage-5 hold (~0.6 ms main thread per lane pass) written up, not changed.
