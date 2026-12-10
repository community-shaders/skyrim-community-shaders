# oneoff-crashes: the Garbage job crash and the Sky update crash

Lead `oneoffs`, 2026-12-10, branch `fix/oneoff-crashes` (feat/render-camera e5c61eb3fa), worktree
`org-port-worktrees/wt-a`. Ids are Address Library ids, SE / AE; addresses are AE 1.6.1170 image addresses. Crash Logger's
function names are wrong for most engine frames; the ids below come from `tools/re/sgids.py` and the AE decompiles.

## 1. Guest crash in the Sky update under Improved Camera

Run `1210-142740-flycrash2-guest-fcseed3-fc2-gv3b`, 5 frames after world-ready.

| Frame | Id | What |
|---|---|---|
| 0 | AE 69172 +0x40 | `BSFixedString` read (`mov rax,[rcx]`, rcx 0x880): the weather's aurora model path, `currentWeather + 0x880`, with `currentWeather` null |
| 1 | AE 26236 +0x33 | `Sky::UpdateAurora`: reads `Sky::currentWeather` (+0x48) with no null check |
| 2 | AE 26229 +0x5DE | `Sky::Update`, the full-sky branch (mode not interior): UpdateWeather, UpdateColors, UpdateFog, ..., UpdateAurora |
| 3 | SkySync.cpp:370 | SkySync's detour on 26229, passing through to the engine |
| 4 | ImprovedCameraSE MiscHook.cpp | Improved Camera's call hook on the Sky job's call of 26229, passing through |

There is no `NiLookAtInterpolator`: that was Crash Logger's name for 69172. The Sky job (AE 36584, "Sky" in the serving thread's
job table, the last list) runs on a job thread while the main thread presents. The crash came 30 ms after step 5 of the config,
`weather SkyrimClear`. The test command locked the weather through `EditorWindow::LockWeather`, whose `GameThread::Run`
ran the lock inline: the test runner's steps run at Present on the main thread, outside the ImGui frame, and
`GameThread::CanWriteNow` counted that as a safe write point. The lock calls `Sky::ForceWeather` (AE 26243), which starts with
`Sky::ResetWeather` (clears `currentWeather`) and stores the new weather after it, and `Util::ForceWeather` then resets the
aurora root and model handle. The Sky job's `Sky::Update` read the cleared weather.

Neither Improved Camera nor SkySync has a part in it: both only pass the call through. The cause is CS's test runner writing
the sky beside the Sky job.

**Fix** (`fix(testing): post test commands' game writes`): `GameThread::BesideJobsScope` marks main-thread code that runs while
the frame's jobs may run beside it; `GameThread::Run` posts there instead of writing. `Testing::OnGamePresent` opens it around
the steps and queued commands, so their engine writes run at the main tick, after the frame-job wait, as the other commands'
game work already did (`AddTask`). The lock's own state (the atomics) is set at once; `MaintainWeatherLock` lands at the next
main tick.

**Evidence.** A probe config (`wxrace`, in this session's scratchpad: AI off, then `weather` alternating SkyrimCloudy_A and
SkyrimClear every frame for 600 frames) on the base build crashed both times, in `Sky::Update` (AE 26232 +0x608, reading
the weather's colours at +0x698 through the null weather, the same path through Improved Camera and SkySync):
`1210-163846-oneoffs-base-guest-wxrace-oo-wx-base-g1` (298 frames after world-ready) and `oo-wx-base-g2` (33 frames). With
the fix, `oo-wx-fix-g1`, `oo-wx-fix-g2` (guest) and `oo-wx-fix-nvk1` (native Vulkan) ran all 600 weather steps and passed,
`ui_engine_writes` 0.

**Left.** Other `GameThread::Run` callers that may run on the main thread at a guest Present outside the ImGui frame (Physical
Sky's thunder and lightning ground pick, the resize's screen-size write) still write inline there. They are not test-runner
paths and were not seen to fail; a general rule (posting everything from the render half of a guest frame) is a design call.

## 2. Guest crash in the Garbage job during a flight

Run `1210-151047-cellcrash-probe-guest-cellload-s4-cc-probe2-g-s4`, `crash-2026-12-10-15-11-49.log`, 180 frames after
world-ready, 2 CPUs, the cellload flight at seed 4 (2500 units/s, six legs).

| Frame | Id | What |
|---|---|---|
| 0 | AE 76207 +0x6D | `NiAVObject` bone lookup by name: `call [rax+0x150]` (`GetObjectByName`) on the root; the root's first word is a heap pointer (freed) |
| 1 | AE 15661 +0xFE | the biped's part removal: for a weapon (`formType 0x29`) whose 3D still has a parent, looks the weapon's bone up on `BipedAnim::root` (+0x08) |
| 2 | AE 15659 +0xD2 | `BipedAnim::RemoveAllParts` |
| 3 | AE 15656 +0x17 | `BipedAnim::Dtor` |
| 4 | AE 36477 +0x6A | the GarbageCollector's biped queue pop (queue at +0x68): drops the queue's reference, destroys the biped at zero |
| 5 | AE 36468 +0xEA | `GarbageCollector::Update`: eight queue functions round-robin under a time budget |
| 6 | AE 39077 | the Garbage job, on a CS host thread (EngineJobs) |

R15 is the weapon's parent (`mov r15,[partClone+0x30]` at 0x140212813), the NiNode `WeaponDagger`, alive with its name and
RTTI; the actor was `Daynil`. R13+8 is the root, freed.

**Engine order.** When an actor lets go of its 3D (`TESObjectREFR::Set3D` with null, AE 19729),
`Character::SetBiped` (vfunc 0x81, AE 40264) hands the old biped to the biped queue (SE 35497 / AE 36464, the only caller), and for a
non-player actor Set3D hands the root to the NiObject queue (`GarbageCollector::AddNiObject`, AE 36462, queue +0x50). The root pointer in
the biped is raw. `GarbageCollector::Update` (AE 36468) pops one entry of each queue per round, LIFO, starting at a rotating
index, so for one actor the root can come off first. Its release frees the root; if nothing else holds the skeleton, the bones
go with it and each child's parent is cleared, so the weapon has no parent and the part removal skips the lookup. The crash
needs both: the root released before the biped, and a node between the weapon and the root (here `WeaponDagger` or one of its
ancestors) held by something else, so the weapon's parent survives.

**How often.** The fixed build counts it (exit report `biped_root_lifetime`). In one guest cellload-s4 flight with 2 CPUs
(`oo-cl-fix-g1`): 980 bipeds queued, 23 destroyed after their root's last engine reference was gone (the pin was the last),
8 of those with an attached weapon, 0 with a node below the root held elsewhere. So the engine's order releases the root first
routinely in a fast flight; the second condition is the rare one.
A second guest flight (`oo-cl-fix-g2`) counted 976, 20, 7 and 0. A native Vulkan flight (`oo-cl-fix-nvk2`) counted 971, 35, 12
and **3**: three bipeds whose root only the pin kept, with a weapon attached under a bone that had other holders
(`WeaponSword` twice and `WeaponDagger` once, each at 5 references, 13 s into the flight, on two threads). Without the pin
each of those is the crash's exact state: the root freed, the weapon's parent bone alive, the lookup through the root. The crash did not come back on the base build in two flights
(`oo-cl-base-g1`, `oo-cl-base-g2`): the rare second condition decides it, and the fix cannot be shown to stop a crash that
was not reproduced. It is shown to remove the first condition.

**Who holds the bone.** Not determined. The bones had 4 references besides their parent's. The engine's process data keeps
the weapon bone raw (`MiddleHighProcessData::weaponBone`), so it is not that. A d3d11 flight meant to compare (`oo-cl-fix-d11`)
stopped at the loading screen on DCLF's copy-group barrier fatal, a d3d11-only path not chased (and DCLF runs there too, so it
would not have separated CS from the engine). CS holds engine nodes in several places (DCLF's node events and switch events hold
NiPointers until the scene pass drains them, ScenePublish and WriterPublish hold nodes for a publish, kept records), and the
engine's task queue holds nodes it detaches. The fix's counter logs the first nodes it finds held, with their reference count,
for the next time it happens.

**Fix** (`fix(engine): keep a queued biped's root alive`): `BipedRootLifetimeFix` (an engine fix, both runtimes) detours the
biped queue add to take a reference to `biped->root` before the add, and `BipedAnim::Dtor` to drop it after the destructor
ran. The biped then owns its root while it waits, which is the order the part removal assumes, whoever holds the bones. A root
released by the pin is destroyed on the thread that destroyed the biped, the Garbage job's thread for a queued biped, as the
NiObject queue would. The destructor's hook goes in first: a pin is never taken that nothing drops.

**Not covered.** A biped destroyed outside the queue (direct `BipedAnim::Dtor` calls from Reset3D, the actor destructor) after
its root was released elsewhere. None was seen.

## Runs

| Run | Build | Result |
|---|---|---|
| `1210-163846-oneoffs-base-guest-wxrace-oo-wx-base-g1` | base | crashed, 298 frames after world-ready, Sky::Update with a null weather |
| `oo-wx-base-g2` | base | crashed, 33 frames after world-ready, the same |
| `1210-164311-oneoffs-guest-wxrace-oo-wx-fix-g1` | fix | passed, 600 weather steps |
| `oo-wx-fix-g2` | fix | passed |
| `oo-wx-fix-nvk1` | fix, native Vulkan | passed |
| `oo-cl-base-g1`, `oo-cl-base-g2` | base, guest cellload-s4, 2 CPUs | passed (the Garbage crash is rare) |
| `1210-164919-oneoffs-guest-cellload-s4-oo-cl-fix-g1` | fix, guest cellload-s4, 2 CPUs | passed; 980 queued, 23 last reference, 8 weapon, 0 held |
| `oo-cl-fix-g2` | fix, the same | passed; 976, 20, 7, 0 |
| `oo-cl-fix-nvk1` | fix, native Vulkan cellload-s4, 2 CPUs | the process ended at boot during Vulkan device creation, no crash log (before any game code the fix touches; the open "native exits silently" entry) |
| `1210-170906-oneoffs-native-vulkan-cellload-s4-oo-cl-fix-nvk2` | fix, native Vulkan cellload-s4, 2 CPUs | passed; 971 queued, 35 last reference, 12 weapon, 3 held: the crash's whole condition, caught by the pin |

## Decisions taken without the user

- The weather race is fixed at the test runner's Present (a scope), not in each command and not for every main-thread Present
  caller of `GameThread::Run`.
- The Garbage crash is treated as an engine ordering hazard with a guard in CS (the pin), since the holder of the bone was not
  caught; the pin is correct whoever holds it.
