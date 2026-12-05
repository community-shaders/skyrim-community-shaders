# chainhooks: chainable hooks in and under Main::Update

Lead chainhooks, 2026-12-04, base c57bf9c4a (decision 425), branch feat/chainable-hooks.

The user's calls (2026-12-04):
- CS must coexist with plugins that hook Main::Update.
- CS must support AE 1.7.104, where the simulation lane stays in lockstep.
- All of CS's Main::Update hooks must be chainable.

Since decision 416, a code check that finds another plugin's patch stops the game at startup (CodeCheck.h).

## Survey 1: CS's hooks in and under Main::Update

Classes:
- **A**, chainable as is: a detour, or a call-site thunk that calls `func` and checks only the opcode.
- **B**, chainable once the check accepts any target: the thunk calls `func`, but the check required the engine's target.
- **C**, a thunk that skips the call: a plugin's hook at that site does not run either on the skipped paths.
- **D**, a byte rewrite: not chainable.

Ids are SE / AE. Offsets are AE unless SE is named.

### Simulation lane (src/Simulation/Lane.cpp)

| Site | What CS does | Class before | Now |
|---|---|---|---|
| Main::Update (35565 / 36564) entry | detour: CBPC's read window, async head jobs | A | A |
| Call sites in Main::Update: dynamic lists' clear +0x29A, StartFrameJobs +0x29F, UpdatePlayer +0x2A7, trees, WaitForJobTask, projectiles, hazards, casters, ImageSpace +0x325, splatter, interface effects, grid +0x825, temp effects +0x8E6, pending projectiles, temp nodes, UpdateTimeManager +0xAA8, the process-list group (1 call on SE, 6 on AE) | thunks that call `func`. Main-only passes skip the lane's calls (LaneCall, LaneCallDelta), and UpdateTimeManager moves to the frame-job wait | A, but C on main-only passes | `RequireChainedCall`: a hook is logged with its module |
| Player parts in the frame jobs: Player animation job 39055 +0xB (call) and +0x1B (tail jump), movement queue 41306 +0x189, NRS AI player 3D +0x19B and equips +0x1AE, the 3D update's stage wait 40522 +0xA1 | thunks that call `func`. Decoupled passes skip them; they run on the main thread instead | A/C | calls chained and logged; the jump keeps the opcode check |
| Tail, stage reset +0x3E (calls 69510) | thunk; kept while a tail waits | **B (was fatal)** | chained |
| Tail, UI gate +0xA7A (35406) | thunk | **B (was fatal)** | chained |
| Tail, NRS AI's lists 39089 +0x18F (41384) | thunk; deferred to the join | **B (was fatal)** | chained |
| Tail, NRS AI's post AI 39089 +0x1DD (36592) | thunk; deferred to the join | **B (was fatal)** | chained |
| Tail, housekeeping +0x7F6 (36567) | thunk. The FaceGen case moves to the join. Its case counter is read from the hook's target | A | chained. The counter is read from the engine's round robin, not from whatever the call holds |
| Tail job detours (39076-39100, 41446, and async 39067, 41447, 39073, 39084) | detours | A | A |
| `PatchReads`: frame-delta and time reads in 19206, 41381, 26998, 18898, 43690, 39457, 78910, 78100, 30450, and async 77851, 39067 | each `movss/subss [rip+global]` becomes a jump to a cave | D (count mismatch fatal) | D. A count that differs where another module's jump sits at the function's entry or in the scanned range: the tail is not overlapped (frame-delta reads), or async acts as queue (time reads). Without such a patch: fatal |
| bhkWorld::SetFrameDelta (76017 / 77850) head | reads where the frame delta is stored | read check (fatal) | a hook at its entry: the tail is not overlapped. Anything else that differs: fatal |
| Texture transform flip +0x227 (SE +0x210, async only) | NOP7 | D (fatal) | another module's jump over it: async acts as queue. Otherwise fatal |

**Chaining order.** SKSE loads plugins in file-name order, and the lane installs at `SKSEPlugin_Load`. A plugin that loads before CS
sits inside CS's `func` chain, so CS's skips also skip it. A plugin that loads after CS wraps CS's thunk and runs every pass.
- cbp.dll loads first. Its entry detour is relocated by CS's Detours detour, so CS opens CBPC's window before CBPC runs. That is
  the order the window needs.
- IED (+0x8E6) loads after CS, so it runs every pass, main-only ones included.

**Detours on an entry that already jumps.** Microsoft Detours relocates an `E9` it finds at an entry, which chains. It follows
an `FF 25` to its target instead. CS's detour then sits on the other module's thunk; that also chains, and CS's code runs first.

### Other ports under the frame paths

| Port | Site | Class | Now |
|---|---|---|---|
| Physics.cpp | detours: 77851, 61410, 39067, 39068, 78100, 78089, 78090, 25818, probes; `bhkRigidBody` vfunc 0x37 (write_vfunc stores the old slot) | A | A |
| PhysicsCost.cpp | ragdoll loop detour 41373 | A | A |
| MainTick.cpp | frame-job wait detour 35409 | A | A |
| CopyGroup.cpp | WaitForJobTask head bytes (reads the stage manager global); SetJobTaskEvent head bytes before a detour (guest, gated) | read/byte checks | unchanged. The global could come from an Address Library id; the detour needs no byte check |
| EngineJobs.cpp | JobList::Begin's two jumps, Submit's two calls, the worker loop's call, Main init's call: write_branch/write_call that never call the engine's target; Wait and CallClear replaced whole; RunJobsInternal's job call rewritten (17 bytes) | C/D, all fatal | unchanged. CS replaces the job system's scheduling, so a plugin's hook there cannot be honoured. No surveyed mod hooks them |
| SideEffects.cpp (native) | Main::Draw: list build, FP cull, clears, VL block jumped over; Renderer::End's frame counter NOP6; fade count jne to jmp; render-unsafe clear (C); high actor culler (C); SetJobTaskEvent detour; three post-render job detours | C/D | unchanged (render half, not Main::Update) |
| StealthLights.cpp (native) | CalculateLightValue (38900 / 39946): LOS call (calls `func`), mask pick, player and NPC light sums (skipped) | B + C | **LOS chained**; the three skipping sites stay fatal |
| FaceTint.cpp (native) | DrawFrame +0x162 and the loading loop's UpdatePending calls: NOP5 | D | unchanged. Alternative: a no-op call thunk, or a gated detour of UpdatePending (26455 / 27041) |
| RenderThread.cpp (native) | DrawFrame (36555) and SetActive (36606) detours; window apply calls (6-byte thunks); Renderer::End's body re-implemented under Reflex (byte read, fatal); Begin's jitter call taken as is | A, plus the End byte read | unchanged |

**DCLF and RenderGraph/Engine** (a separate classification of about 140 sites):
- About 52 are A: observer thunks that call `func`.
- 3 are B: Sun full-frustum, Sun cascade, the StealthLights LOS (now chained).
- About 55 are C: PassCapture's group inserts, culling slots, RoomVisibility, LOD add-roots, fades, and the native-only skips
  (DepthPass, ClearMasks, RenderShadowMasks, casters, RenderScene, WaterEffects).
- 27 are D: Portals, TreeWalk, SceneLists AsNode, WaterEffects, Skeleton clears, SideEffects, FaceTint.

DCLF's `HookSites` already chains wherever its thunk calls on. A conflict turns DCLF off, not the game; in native and guest
that is then fatal through `RequireDclf`. These sites are render paths, not Main::Update's simulation, and are left as they are.

### AE 1.7.104

No 1.7.104 executable is in the lab, so nothing here was checked on it. `Util::Runtime::Checked()` keeps these uninstalled on
anything but AE 1.6.1170 and SE 1.5.97: EngineJobs, Physics, the lane (lockstep) and EngineZones. That covers every Main::Update
site above.

The native-only ports (SideEffects, StealthLights, FaceTint, RenderThread, the DCLF native sites) are not gated by runtime.
They use `REL::Relocate(se, ae)` offsets checked on 1.6.1170. On 1.7.x some offsets move (Upscaling's jitter call is +0x133 on
1.7.99+), so they would hit CodeCheck fatals or patch the wrong code there. Supporting 1.7.104 in native needs that binary and
per-site offsets, or a runtime gate on native mode.

## Survey 2: mods that hook these functions

Sources:
- the installed DLLs (capstone disassembly of their hook installs, Address Library id scans, Ghidra on AE Main::Update at
  0x140645ea0);
- D:\Dev\engine-re's third-party patch table;
- the earlier compat tables (mod-compatibility.md).

Offsets are AE 1.6.1170.

| Mod | Hook | Kind | Timing it needs | Under the lane |
|---|---|---|---|---|
| CBPC | Main::Update entry (hardcoded RVA 0x645EA0) | entry detour | main thread, each pass, before the body; writes NPC physics bones | covered by the entry read window (kept: 416 removed only the CS_SIM_PLUGIN_WINDOW opt-out switch, not the window) |
| HDT-SMP | the main loop's call to Main::Update (36544 +0x160); **Main::Update +0x9DC** (FrameSyncEvent: waits for its tasks, writes bones); a byte at 26998 +0x202 | call thunks; one byte | main thread each pass; its Bullet step runs on its own threads after the update | +0x9DC lies inside the window from the temp effects call (+0x8E6) to the capture, so it is covered. The 26998 byte lies past CS's 0x180 scan |
| Engine Fixes | Main::Update +0x26B (waterflow timer); DrawFrame +0x5D5; 36544 +0x1AE | branch, call thunks | main thread, before the lists' clear; real-time delta | unaffected |
| SSE Display Tweaks | SetFrameDelta 77850 +0x75 (skips the fMaxTime clamp); 36577 +0xA6 sets fMaxTime from the display rate | byte patch, call thunk | per frame | CS's head check reads 14 bytes, so no overlap. But fMaxTime follows the display rate, not the lane step: a coarse step's substep cap is sized for the frame (open question below) |
| Improved Camera | 40522 +0x94, the player's third-person NiAVObject::Update in the 3D update | call thunk | each pass | decoupled, CS runs the player's 3D update inline on the main thread every pass, so it keeps the frame rate |
| TDM, OAR, Precision | Main::Update +0xC26 (the call they take for the nullsub; the real nullsub is +0xC2B), after DrawFrame | call thunks | main thread, each pass, at the update's end | not a lane site: runs every pass. Precision's 77851 +0x407 and 39068 +0xFC are handled by src/Compat/Precision.cpp |
| Immersive Equipment Displays | **temp effects +0x8E6** (a lane site); the epilogue +0xC3C (8-byte branch) | call thunk; epilogue jump | main thread each pass; attaches and detaches display nodes on actor skeletons | loads after CS, so its +0x8E6 hook wraps CS's and runs every pass. Its epilogue writes actor 3D after the capture, beside a running tail: **not covered by a read window** |
| Simple Dual Sheath | epilogue +0xC3C (same code as IED) | epilogue jump | moves sheath and weapon nodes each pass | same: not covered |
| No Grass In Objects | +0xC2B; +0x51 byte; 39098 head `C3` (only in its extend mode, off by default) | thunk; bytes | grass generation only | 39098 is a CS detour; only clashes in that mode |
| po3 Tweaks, SmoothCam | none of these sites | - | - | - |
| Skyrim Souls RE 3.2.0 | +0xAF1 (one byte inside UI::AdvanceMenus's call at +0xAF0) | write_call | - | does not load on 1.6.1170 (its own defect) |

Many DLLs read BSTimer.delta directly: TDM, OAR, Precision, TrueHUD, Improved Camera, Display Tweaks, HDT-SMP, BTPS, Compass
Navigation Overhaul, NGIO, IED, ConsoleUtil and AMR. None patches it. A read during a lane span gets the step's delta. That is
consistent with the work they do there (animation vfuncs on the jobs).

**Result.** No surveyed mod patches any of the five sites that were fatal or the byte-patched sites, so the 416 stop never
fires for them. The real coexistence gap is timing: IED's and SDS's epilogue writes to actor 3D race the tail's world pass.

## Implementation

- `CodeCheck::RequireChainedCall(port, what, site, engine = 0)`: a call to the engine's function, or to any game function
  with 0, passes. A call that leads, through jumps, into another loaded module (CS's own included) is logged
  (`[simulation lane] ... is hooked by X.dll; CS's hook calls through it`), and the thunk calls through it. A call to another
  engine function, or to code in no module, is fatal.
- Helpers in CodeCheck: `ModuleName`, `InGameCode`, `IsHook`, `StartsWithHook`, `ForeignBranchIn`. DCLF's
  `HookSites::ModuleOf` and `InGame` now use them.
- Lane: every call site goes through `RequireChainedCall`, the tail's five included. Byte patches fall back where another
  module's patch is the cause (table above), and stay fatal otherwise.
- StealthLights' LOS call is chained.
- `CS_TEST_CHAIN_HOOK` (`cs.test_chain_hook`, not in Release builds): test hooks on Main::Update's stage reset and temp effects
  calls, written before the lane's. Their counts go in the exit report.

## Evidence

- Build: build\Opt, warnings as errors.
- Runs on stage chainhooks, AE 1.6.1170, with CBPC and HDT-SMP on (the profile's):
  - `1204-194155-chainhooks-native-vulkan-quick-ch-nvk3`: native-vulkan+quick with `cs.test_chain_hook=true`, plus IED, Simple
    Dual Sheath, TDM, OAR and Precision on. Passed, and the shot looks right.
    - The log has `the temp effects at 0x646786 is hooked by CommunityShaders.dll` and `Main::Update's stage reset at 0x645ede
      is hooked by CommunityShaders.dll`. The stage reset was a fatal site before.
    - Exit report: the stage reset hook ran 222 times (paused passes and the join's kept resets included) and the temp effects
      hook 109 times, over 108 passes and 108 overlapped steps.
    - Both read windows were on (CBPC and HDT-SMP). No fatal.
  - `1204-194417-chainhooks-guest-quick-ch-guest`: guest+quick with `cs.test_chain_hook=true`. Passed, and the shot looks right.
    The temp effects chain is logged, the hook ran 108 times over 107 passes, and the stage reset hook ran 150 times (guest has
    no tail, so CS does not hook that site).
- The real mods' hooks at lane sites load after CS (file-name order), so they wrap CS's thunks. No "hooked by" line names them;
  the chain test stands in for a plugin that loads first.
- Not exercised: main-only passes (both runs held about 60 updates a second against the 60 Hz lane), and the fallback paths
  (no mod patches those functions).
- The cs-test schema has the new row only in the main checkout's working copy (main regenerates it at merge).

## Open, for a user decision

Items 1 and 2 were decided on 2026-12-04 and done in [epiwindow.md](epiwindow.md).


1. **IED and SDS epilogue writes** (Main::Update +0xC3C) to actor 3D beside the tail's world pass. Options:
   - a read window at the epilogue while either is loaded, like CBPC's (costs main-thread waits at high NPC counts);
   - an unoverlapped tail while either is loaded (the step joins inside the lane pass);
   - lockstep;
   - nothing until they report writes (external-mod-requirements.md).
2. **Skipping thunks with a plugin's hook behind them.** Lane sites skipped on main-only passes, and the native C-class
   sites, also skip any hook a plugin that loads before CS put there. Should CS log that once per site? Or call through the
   hook alone? (The engine call is behind it, so calling through is not possible without running the engine's work.)
3. **SSE Display Tweaks' dynamic fMaxTime** sizes the Havok cap for the display rate, not the lane step.
4. **1.7.104 in native**: needs the executable and per-site offsets, or a runtime gate that refuses native mode there.
